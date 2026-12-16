// See SkateSound.h. Everything that depends on the original program (addresses, its memory) comes from the state file.
#include <Windows.h>
#include "SkateSound.h"
#include "PpcFast.h"
#include "../../../SkateEngine/skate_engine.h"
#include <algorithm>
#include <bit>
#include <cstdio>

namespace SkateSound
{
    using Ppc::u32; using Ppc::u64; using Ppc::u8;

    namespace
    {
        // The console's system functions (numbers below 100: XmaContexts::Call).
        enum Native : u32 { Quiet = 100, TlsGet, TlsSet, Clock, Load, Loaded, Result, Other = 200 };
        constexpr u32 FirstFast = 300;                     // native versions of inner loops, PpcFast.h
        struct Header { char Magic[4]; u32 Version, Words, Natives, Ranges, Stubs, Tls, Pages, Files; };

        // Things that are true for a single physics tick; the sound update sees every second tick only, so they are kept for it.
        struct Event { u8 Bundle; u32 Offset; };
        constexpr Event Events[] = { { 2, 0x1b8 }, { 13, 0x3b }, { 13, 0x3c }, { 13, 0x3d }, { 13, 0x3e } };
        constexpr u32 Pop = 10, PopOffset = 0x18;          // strength of the pop, made by the audio filler in the tick of Events[0]
        constexpr u32 Scoring = 15, MultiplierOffset = 0x38, Capabilities = 0xcc, BailScored = 0x3937;
        constexpr u32 CameraSlot = 0xff;                   // the engine's camera among its sound values: not a block of the program

        struct Handle
        {
            HANDLE H;
            explicit Handle(const wchar_t* Name) : H(CreateFileW(Name, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
            ~Handle() { if (H != INVALID_HANDLE_VALUE) CloseHandle(H); }
            bool Read(void* To, size_t N) { DWORD Got = 0; return H != INVALID_HANDLE_VALUE && ReadFile(H, To, DWORD(N), &Got, nullptr) && Got == N; }
            bool Seek(u64 At) { LARGE_INTEGER L; L.QuadPart = LONGLONG(At); return SetFilePointerEx(H, L, nullptr, FILE_BEGIN) != 0; }
        };
    }

    bool Player::CanRun()
    {
        int A[4]; __cpuid(A, 0); if (A[0] < 7) return false;
        __cpuidex(A, 1, 0); const bool Fma = (A[2] >> 12) & 1, Osx = (A[2] >> 27) & 1, Avx = (A[2] >> 28) & 1;
        __cpuidex(A, 7, 0); const bool Avx2 = (A[1] >> 5) & 1;
        return Fma && Osx && Avx && Avx2 && (_xgetbv(0) & 6) == 6;
    }

    bool Player::Fail(const char* Text) { if (Why.empty()) Why = Text; bOpen = false; return false; }

    bool Player::Open(const wchar_t* Path)
    {
        bOpen = false; Why.clear(); Files.clear();
        Handle F(Path); Header H;
        if (!F.Read(&H, sizeof H) || memcmp(H.Magic, "SKSS", 4) || H.Version != 1 || H.Words != sizeof W / 4) return Fail("no sound data");
        struct Pair { u32 A, B; }; struct Name { char Text[60]; u32 Size; };
        std::vector<Pair> Natives(H.Natives), Ranges(H.Ranges), Stubs(H.Stubs), Slots(H.Tls); std::vector<Name> Names(H.Files); Pages.assign(H.Pages, 0);
        auto Get = [&](auto& V) { return V.empty() || F.Read(V.data(), V.size() * sizeof V[0]); };
        if (!F.Read(&W, sizeof W) || !Get(Natives) || !Get(Ranges) || !Get(Stubs) || !Get(Slots) || !Get(Names) || !Get(Pages)) return Fail("sound data cut short");
        const size_t Head = sizeof H + sizeof W + (Natives.size() + Ranges.size() + Stubs.size() + Slots.size()) * 8 + Names.size() * 64 + Pages.size() * 4;
        if (!Machine.Open()) return Fail("no address space for the sound program");
        for (const Pair& P : Ranges)
            if (!(P.B & 1)) Machine.Allow(P.A, P.B);       // usable once touched
            else if (!Machine.Commit(P.A, P.B & ~1u)) return Fail("no memory for the sound program");   // known to be needed
        if (!F.Seek((Head + 4095) & ~size_t(4095))) return Fail("sound data cut short");
        Start.resize(Pages.size() * 4096);
        if (!F.Read(Start.data(), Start.size())) return Fail("sound data cut short");
        u32 Block = 0;
        for (const u32 P : Pages)                          // in blocks of 64 KB: a page that is not in the file holds zeroes
            if ((P & ~0xffffu) != Block && !Machine.Commit(Block = P & ~0xffffu, 0x10000)) return Fail("no memory for the sound program");
        // what this file itself writes to
        if (!Machine.Commit(W.Bundles & ~4095u, W.BundleCount * W.BundleSize + 4096) || !Machine.Commit(W.Record & ~4095u, 0x2000) || !Machine.Commit(W.Camera & ~4095u, 0x2000)) return Fail("no memory for the sound program");
        for (const Name& N : Names)
        {
            File X; X.Name.assign(N.Text, strnlen(N.Text, sizeof N.Text)); X.Data.resize(N.Size);
            if (!F.Read(X.Data.data(), N.Size)) return Fail("sound data cut short");
            Files.push_back(std::move(X));
        }
        for (const Pair& P : Natives)
            if (P.B < FirstFast) Machine.Hook(P.A, System, P.B);
            else if (P.B - FirstFast < u32(Ppc::FastCount)) Machine.Fast(P.A, Ppc::FastFunctions[P.B - FirstFast]);
        for (const Pair& P : Stubs) Machine.Stub(P.A, P.B);
        memset(StartTls, 0, sizeof StartTls); for (const Pair& P : Slots) if (P.A < 64) StartTls[P.A] = P.B;
        Machine.StackTop = W.StackTop; Machine.ThreadBlock = W.ThreadBlock; Machine.Owner = this;
        return Restart();
    }

    bool Player::Restart()
    {
        if (Start.empty() || !Machine.Base) return false;
        Machine.Clear();
        for (size_t i = 0; i < Pages.size(); i++) memcpy(Machine.Base + Pages[i], Start.data() + i * 4096, 4096);
        Machine.C.fpscr = W.Fpscr; Machine.C.vscr = W.Vscr; HeapTop = W.HeapTop;
        memcpy(Tls, StartTls, sizeof Tls);
        Xma.Reset(Machine.Base, W.XmaBlock, W.Contexts);
        Requests.clear(); Why.clear(); Samples = 0; TickCount = Latched = PopStrength = Updates = 0; Unknown = 0;
        memset(Last, 0, sizeof Last);
        return bOpen = true;
    }

    u64 Player::System(Ppc::Cpu& C, Ppc::Machine& M, u32 Kind)
    {
        Player& P = *static_cast<Player*>(M.Owner);
        const u32 A = u32(C.r[3]), B = u32(C.r[4]), D = u32(C.r[5]), E = u32(C.r[6]);
        if (Kind < Quiet) return P.Xma.Call(int(Kind), A, B, D);
        switch (Kind)
        {
        case Quiet: return 0;
        case TlsGet: return A < 64 ? P.Tls[A] : 0;
        case TlsSet: if (A < 64) P.Tls[A] = B; return 1;
        case Clock: return P.Samples / 48;                 // milliseconds
        case Load:                                         // (manager, path, buffer, size) -> request
        {
            char Name[128]; u32 n = 0;                     // the file's name without its folder, small letters
            for (u32 i = 0; i < 256; i++)
            {
                const char c = char(M.R8(B + i)); if (!c) break;
                if (c == '/' || c == '\\' || c == '|') n = 0; else if (n < 127) Name[n++] = char(c >= 'A' && c <= 'Z' ? c + 32 : c);
            }
            Name[n] = 0;
            Request R{ P.HeapTop, 0, 0 }; P.HeapTop += 0x160;
            for (const File& X : P.Files)
                if (X.Name == Name) { R.Address = D; R.Size = std::min(u32(X.Data.size()), E); for (u32 i = 0; i < R.Size; i += 4096) M.Touch(D + i); if (R.Size) M.Touch(D + R.Size - 1); memcpy(M.Base + D, X.Data.data(), R.Size); }
            P.Requests.push_back(R);
            return R.Handle;
        }
        case Loaded:                                       // 2 = done, 1 = there is no such file
            for (const Request& R : P.Requests) if (R.Handle == A) return R.Address ? 2 : 1;
            return 0;
        case Result:                                       // (request, address*, size*)
            for (size_t i = 0; i < P.Requests.size(); i++)
                if (P.Requests[i].Handle == A)
                {
                    if (B) M.W32(B, P.Requests[i].Address);
                    if (D) M.W32(D, P.Requests[i].Size);
                    P.Requests.erase(P.Requests.begin() + ptrdiff_t(i)); break;
                }
            return 0;
        }
        P.Unknown++;
        return 0;
    }

    bool Player::Run(u32 Function, std::initializer_list<u32> Args, double F1)
    {
        Machine.C.Tb = Samples * 3125 / 3;                 // 50 MHz clock
        const Ppc::Result R = Machine.Call(Function, Args, F1);
        if (R == Ppc::Result::Returned) return true;
        char Text[160]; snprintf(Text, sizeof Text, "sound program stopped (%d) in %08x at %08x, caller %08x, memory %08x, instruction %08x", int(R), Function, Machine.C.pc, u32(Machine.C.lr), Machine.C.Fault, Machine.C.BadOp);
        return Fail(Text);
    }

    bool Player::Tick(const SkSoundSlot* Slots, const u32* Values, u32 Count)
    {
        if (!bOpen) return false;
        Ppc::Machine& M = Machine;
        float Cam[12]; u32 CamSeen = 0;
        for (u32 i = 0; i < Count; i++)
        {
            const SkSoundSlot& S = Slots[i]; const u32 X = Values[i];
            if (S.bundle == CameraSlot) { if (S.offset < 48) { memcpy(&Cam[S.offset / 4], &X, 4); CamSeen++; } continue; }
            if (S.bundle >= W.BundleCount || S.offset + 4u > W.BundleSize) continue;
            const u32 A = W.Bundles + S.bundle * W.BundleSize + S.offset;
            if (S.size == 4) M.W32(A, X); else if (S.size == 2) M.W16(A, Ppc::u16(X)); else M.W8(A, u8(X));
        }
        if (CamSeen == 12 && Cam[3] * Cam[3] + Cam[4] * Cam[4] + Cam[5] * Cam[5] > 0.5f) Listener(reinterpret_cast<const float(*)[3]>(Cam));   // (zeroes: there is no camera)
        if (!Run(W.FillAudio, { W.Filler })) return false;
        const auto At = [&](u32 Bundle, u32 Offset) { return W.Bundles + Bundle * W.BundleSize + Offset; };
        for (u32 i = 0; i < std::size(Events); i++)
            if (M.R8(At(Events[i].Bundle, Events[i].Offset))) { Latched |= 1u << i; if (!i) PopStrength = M.R32(At(Pop, PopOffset)); }
        if (++TickCount & 1) return false;

        for (u32 i = 0; i < std::size(Events); i++) if (Latched >> i & 1) M.W8(At(Events[i].Bundle, Events[i].Offset), 1);
        if (Latched & 1) M.W32(At(Pop, PopOffset), PopStrength);
        Latched = 0;
        // the record of one skater, then what the game's table builder adds to it
        const u32 R = W.Record;
        memset(M.Base + R, 0, RecordSize);
        if (!Run(W.FillRecord, { W.Table, W.Player, R, 1 })) return false;
        M.W32(R + 0xa8, M.R32(R + 0xa8) | 0x100); M.W32(R + 0xac, M.R32(R + 0xac) | 0x04000000); M.W32(R + 0x214, 0xffffffff);
        memcpy(Last, M.Base + R, RecordSize);
        bMeat = (M.R32(At(Scoring, Capabilities)) & 0x30) && M.R8(At(Scoring, BailScored));
        Level(std::bit_cast<float>(M.R32(At(Scoring, MultiplierOffset))), bMeat);
        return Update();
    }

    bool Player::Frame(const uint8_t* Record, float Multiplier, bool bHallOfMeat)
    {
        if (!bOpen) return false;
        memcpy(Machine.Base + W.Record, Record, RecordSize);
        Level(Multiplier, bHallOfMeat);
        return Update();
    }

    // What the program wants to know besides the record, the way the game's table builder (8277F998) tells it. The board
    // sounds different with a score multiplier, most of all with x3: the program's mixer turns that up and down by
    // itself. And in a Hall of Meat bail the bones crunch when the body hits something. (The builder has one more bit for
    // the Hall of Meat, 0x02000000. Only its slow motion uses that, which the mod does not have.)
    void Player::Level(float X, bool bHallOfMeat)
    {
        const u32 Flags = W.Table + 0x60;
        Machine.W32(Flags, Machine.R32(Flags) & ~0x0400E000u | (X >= 3.f ? 0x2000u : X >= 2.f ? 0x4000u : X >= 1.5f ? 0x8000u : 0u) | (bHallOfMeat ? 0x04000000u : 0u));
    }

    // Up to x3 that takes 11 seconds. The object that passes it on to the mixer (SFXObj_Music) does it in one long step.
    bool Player::Settle()
    {
        if (!bOpen) return false;
        const u32 Object = Machine.R32(Machine.R32(0x83073504) + 0x440);
        return Object > W.XmaBlock && Object < W.HeapTop && Machine.R32(Object) == 0x822f6fb0 && Run(0x824bf0a8, { Object }, 60.0);
    }

    // The program's sound update. It takes the camera's speed (for the Doppler effect) from the camera's last two
    // positions, and only when the game's frame number has changed - which it always has here. With a wrong speed the
    // pitch of everything drops by octaves and sweeps back up: after a start, and after a cut to another place (faster
    // than the program's speed of sound, 275 m/s), the camera therefore counts as standing still.
    bool Player::Update()
    {
        Ppc::Machine& M = Machine;
        const u32 Ear = M.R32(W.Ear), At = W.Camera + 48;  // where it was heard from last, and now
        constexpr float Cut = 275.f / 30.f;
        float Way = 0.f;
        for (u32 c = 0; c < 12; c += 4) { const float D = M.RF(At + c) - M.RF(Ear + c); Way += D * D; }
        if (!Updates++ || !(Way < Cut * Cut)) memcpy(M.Base + Ear, M.Base + At, 16);
        M.W32(Ear + 0x80, 1);                              // the frame number it saw last: not the one it will get (0)
        return Run(W.Update, { W.AudioSystem, 0, 0, 1 }, 1 / 30.0);
    }

    void Player::Listener(const float Rows[4][3])
    {
        if (!bOpen) return;
        for (u32 r = 0; r < 4; r++)
        {
            for (u32 c = 0; c < 3; c++) Machine.WF(W.Camera + 16 * r + 4 * c, Rows[r][c]);
            Machine.WF(W.Camera + 16 * r + 12, r == 3 ? 1.f : 0.f);
        }
    }

    bool Player::Mix(float* Out)
    {
        memset(Out, 0, sizeof(float) * BlockSamples * Channels);
        if (!bOpen || !Run(W.MixBegin, { W.System }) || !Run(W.MixBlock, { W.Dac })) return false;
        Samples += BlockSamples;
        if (!u32(Machine.C.r[3])) return true;             // nothing plays
        const u32 A = Machine.R32(W.Dac + 0x54) + Machine.R32(W.Dac + 0x5c) * (BlockSamples * Channels * 4);
        for (u32 i = 0; i < BlockSamples * Channels; i++) Out[i] = Machine.RF(A + 4 * i);
        return true;
    }
}
