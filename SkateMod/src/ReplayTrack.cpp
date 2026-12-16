// Skating in Fortnite replays.
//
// A Fortnite replay is not a video: it saves game data (where each player is, which Fortnite animation
// plays) and rebuilds the match when it is watched. Skating is not in it: while skating the character's
// position is not sent (Client.cpp: Fortnite would drag the skater back), and the board and the Skate 3
// pose only exist in this mod. So while the game records a replay, the client also writes a "skate track"
// for it, Replays\<replay name>.skatetrack in the mod folder: the pose shown (the posed Fortnite bones and
// the board pieces, as world transforms), 30 times a second while skating, on the replay's own clock
// (UReplaySubsystem::GetReplayCurrentTime: the clock the replay plays back on).
//
// Watching a replay with the mod injected (role REPLAY: no game connection, the replay driver playing it
// back), the track for that replay is loaded and the replay's copy of the player (same PlayerId) is posed
// from it each frame, with the same hidden pose mesh and board as live skating (Avatar.cpp). It follows
// the replay's clock, so pause, rewind, slow motion and every replay camera work. The skate HUD the
// player saw (trickline and score, Hall of Meat with its x-ray, marker menu, prop overlay) is saved too
// and can be shown over the replay (key 9, mod_settings replay_hud). So is what the skate sounds were made
// from: the replay plays them through the same sound program as live skating (sound/SkaterSound.h). The
// object dropper's objects only exist in the mod too: each is saved from when it is put down, with every
// move, until it is taken away, and the replay puts the same pieces into its own world (DropperWorld.h).
//
// Finding the track of a replay: by the replay's name; else by the time the replay started recording (in
// its file header; Fortnite names new replays after that time, and the track keeps it too), which also
// finds a replay saved under a new name.
//
// File: "SKTRACK1", then chunks [u32 raw size][u32 stored size][stored bytes], each XPRESS-Huffman
// compressed (stored size == raw size: not compressed). The chunks' raw bytes are one stream of records:
//   'H' i32 PlayerId, i64 recording start (FDateTime ticks, local time), u16-length replay name
//                                            a replay's track starts (in a chunk of its own)
//   'S' f32 time, u8 bone count + u8-length names, u8 board piece count, u8 has-geometry [geometry],
//       u16-length wrap path                 skate mode started (the geometry only when it changed)
//   'P' f32 time, f32 x y z (character), u8 flags (1 body posed, 2 wrap on the deck, 4 body scaled),
//       [f32 body scale, with flag 4: the even-scale body fit], i16 values, each the change from the
//       session's previous sample
//   'V' f32 time, u8 kind, u8-length text    a trickline event (Hud::FrameEvent)
//   'G' f32 time, u16 size, bytes            the HUD's numbers (Hud::Frame), XOR the session's previous ones;
//                                            written whenever something on screen changes
//   'X' f32 time, u8 bones, u8 has-pivots [3 f32 per bone], f32 x y z (character), i16 values, each the
//       change from the previous 'X'         the Hall of Meat x-ray while it shows (0 bones: gone)
//   'A' f32 time, u8 parts, then each part that is there (bit):
//       1: u16 size, bytes                   what one update of Skate 3's sound program reads (SoundState),
//                                            XOR the session's previous one; 30 times a second
//       2: u8, u8, f32                       (no longer written)
//       4: u8 count, u8-length names         HUD sounds (Hall of Meat, object dropper)
//   'D' f32 time, u32 object, u8 what (1 it is there, 2 its piece follows, 4 its place follows),
//       [u8-length piece id], [3 f64 position in cm, 4 f32 rotation x y z w]
//                                            an object of the object dropper: put down, moved, made another
//                                            piece, or taken away (what 0). Not part of a skating part: the
//                                            objects stay when skate mode ends
//   'E' f32 time                             skate mode ended
// Sample values: the character's yaw, then per bone and board piece its position relative to the
// character in 0.05 cm steps and its rotation (quaternion x y z w * 32767). X-ray values: per bone the
// same seven, of the bone's joint (its pivot is the joint's place in the skeleton's bind pose).

#include "ReplayTrack.h"
#include "Audio.h"
#include "Avatar.h"
#include "DropperWorld.h"
#include "Hud.h"
#include "KeyBinds.h"

#include <compressapi.h>
#include <io.h>
#include <share.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "cabinet.lib")

using namespace SDK;

namespace
{
    constexpr char Magic[8] = { 'S', 'K', 'T', 'R', 'A', 'C', 'K', '1' };
    constexpr float SampleInterval = 1.f / 30.f;
    constexpr double PosUnit = 0.05;                            // cm per position step: +-16 m around the character
    constexpr uint32_t MaxChunk = 64u << 20;
    constexpr long long TicksPerSecond = 10000000LL;
    constexpr long long TicksTo1601 = 504911232000000000LL;    // FDateTime (year 1) to FILETIME (1601)
    constexpr long long SameMatch = 30 * TicksPerSecond;       // a track and a replay that started this close: the same match

    // What one update of the sounds is made from. Stored as bytes.
    struct SoundState
    {
        SkaterSound::Record Skater;
        float Multiplier;
        uint16_t Layout;       // SoundLayout: raise it when this changes
        uint16_t HallOfMeat;   // 1 in a Hall of Meat bail (older tracks always have 0)
    };
    constexpr uint16_t SoundLayout = 2;   // (1: the sounds the mod made itself, before Skate 3's program ran in it)

    // ---- names and times ----

    std::wstring TrackFolder() { return ModPathW("Replays"); }

    // A replay name as a plain name: no folder, no ".replay".
    std::wstring BaseName(std::wstring Name)
    {
        const size_t Slash = Name.find_last_of(L"\\/");
        if (Slash != std::wstring::npos) Name.erase(0, Slash + 1);
        if (Name.size() > 7 && _wcsicmp(Name.c_str() + Name.size() - 7, L".replay") == 0) Name.resize(Name.size() - 7);
        return Name;
    }

    std::wstring TrackPath(const std::wstring& Name)
    {
        std::wstring Safe = Name.substr(0, 150);
        for (wchar_t& C : Safe)
            if (C < 32 || wcschr(L"\\/:*?\"<>|", C)) C = L'_';
        return TrackFolder() + L"\\" + Safe + L".skatetrack";
    }

    bool FileExists(const std::wstring& Path)
    {
        const DWORD A = GetFileAttributesW(Path.c_str());
        return A != INVALID_FILE_ATTRIBUTES && !(A & FILE_ATTRIBUTE_DIRECTORY);
    }

    // For the log (replay names are plain ASCII).
    std::string Narrow(const std::wstring& W)
    {
        std::string S;
        for (wchar_t C : W) S.push_back(C < 128 ? char(C) : '?');
        return S;
    }

    // Now as Unreal's FDateTime::Now() gives it: local time in 100 ns ticks since year 1 (what replay
    // headers and Fortnite's replay names use).
    long long LocalNowTicks()
    {
        SYSTEMTIME T{};
        GetLocalTime(&T);
        FILETIME F{};
        if (!SystemTimeToFileTime(&T, &F)) return 0;
        return (static_cast<long long>(F.dwHighDateTime) << 32 | F.dwLowDateTime) + TicksTo1601;
    }

    // Fortnite names a new replay after the time it starts recording: UnsavedReplay-2026.01.31-12.00.00.
    std::wstring AutoName(long long Ticks)
    {
        const long long Since1601 = Ticks - TicksTo1601;
        if (Since1601 <= 0) return L"";
        FILETIME F{ DWORD(Since1601 & 0xFFFFFFFF), DWORD(Since1601 >> 32) };
        SYSTEMTIME T{};
        if (!FileTimeToSystemTime(&F, &T)) return L"";
        wchar_t Buf[64];
        swprintf_s(Buf, L"UnsavedReplay-%04u.%02u.%02u-%02u.%02u.%02u", T.wYear, T.wMonth, T.wDay, T.wHour, T.wMinute, T.wSecond);
        return Buf;
    }

    // ---- the background writer: the game thread never waits for the disk ----

    struct WriteCommand
    {
        enum Kind { Open, Chunk, Close } Op;
        std::string Data;      // Chunk: raw record bytes
        std::wstring Path;     // Open
    };
    std::mutex WriterLock;
    std::condition_variable WriterWake;
    std::deque<WriteCommand> WriterQueue;
    size_t WriterBytes = 0;
    bool bWriterStarted = false;

    // Opens a track to add to. One already there (a replay name used again) is kept, cut back to its last
    // whole chunk (the game may have closed in the middle of writing one).
    FILE* OpenTrackFile(const std::wstring& Path)
    {
        if (FILE* F = _wfsopen(Path.c_str(), L"r+b", _SH_DENYWR))
        {
            const long long Size = _filelengthi64(_fileno(F));
            long long End = 0;
            char Head[8] = {};
            if (Size >= 8 && fread(Head, 1, 8, F) == 8 && memcmp(Head, Magic, 8) == 0)
            {
                End = 8;
                uint32_t Sizes[2];
                while (End + 8 <= Size && fread(Sizes, 4, 2, F) == 2 && Sizes[0] <= MaxChunk && Sizes[1] <= MaxChunk &&
                       End + 8 + Sizes[1] <= Size && _fseeki64(F, Sizes[1], SEEK_CUR) == 0)
                    End += 8 + Sizes[1];
            }
            if (End < Size) _chsize_s(_fileno(F), End);
            _fseeki64(F, 0, SEEK_END);
            if (End == 0) fwrite(Magic, 1, 8, F);
            return F;
        }
        FILE* F = _wfsopen(Path.c_str(), L"wb", _SH_DENYWR);
        if (F) fwrite(Magic, 1, 8, F);
        return F;
    }

    DWORD WINAPI WriterThread(LPVOID)
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        COMPRESSOR_HANDLE Compressor = nullptr;
        if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &Compressor))
            Compressor = nullptr;
        FILE* F = nullptr;
        std::vector<uint8_t> Packed;
        for (;;)
        {
            std::deque<WriteCommand> Batch;
            {
                std::unique_lock<std::mutex> L(WriterLock);
                WriterWake.wait(L, [] { return !WriterQueue.empty(); });
                Batch.swap(WriterQueue);
                WriterBytes = 0;
            }
            for (WriteCommand& C : Batch)
            {
                if (C.Op == WriteCommand::Open)
                {
                    if (F) fclose(F);
                    CreateDirectoryW(TrackFolder().c_str(), nullptr);
                    F = OpenTrackFile(C.Path);
                    if (!F) Log("[replay] could not open the skate track for writing (error %d)", errno);
                }
                else if (C.Op == WriteCommand::Chunk && F && !C.Data.empty())
                {
                    const SIZE_T Raw = C.Data.size();
                    SIZE_T Stored = 0;
                    const void* Out = C.Data.data();
                    Packed.resize(Raw + Raw / 2 + 4096);
                    if (Compressor && Compress(Compressor, C.Data.data(), Raw, Packed.data(), Packed.size(), &Stored) && Stored < Raw)
                        Out = Packed.data();
                    else
                        Stored = Raw;
                    const uint32_t Sizes[2] = { uint32_t(Raw), uint32_t(Stored) };
                    fwrite(Sizes, 4, 2, F);
                    fwrite(Out, 1, Stored, F);
                }
                else if (C.Op == WriteCommand::Close && F)
                {
                    fclose(F);
                    F = nullptr;
                }
            }
            if (F) fflush(F);
        }
    }

    void Send(WriteCommand C)
    {
        {
            std::lock_guard<std::mutex> L(WriterLock);
            if (!bWriterStarted)
            {
                bWriterStarted = true;
                if (HANDLE H = CreateThread(nullptr, 0, WriterThread, nullptr, 0, nullptr)) CloseHandle(H);
            }
            if (C.Op == WriteCommand::Chunk)
            {
                if (WriterBytes > (64u << 20)) return;   // the disk stopped taking data: drop it
                WriterBytes += C.Data.size();
            }
            WriterQueue.push_back(std::move(C));
        }
        WriterWake.notify_one();
    }

    // ---- writing records ----

    template <typename T> void Put(std::string& S, const T& V) { S.append(reinterpret_cast<const char*>(&V), sizeof(T)); }
    void PutBytes(std::string& S, const void* P, size_t N) { if (N) S.append(static_cast<const char*>(P), N); }

    int16_t Quantize(double V)
    {
        if (!(V == V)) return 0;   // NaN
        V = std::round(V);
        return int16_t(V < -32767.0 ? -32767.0 : V > 32767.0 ? 32767.0 : V);
    }

    uint64_t GeometryHash(const std::vector<Avatar::BoardPartData>& Parts)
    {
        uint64_t H = 1469598103934665603ull;
        auto Mix = [&](const void* P, size_t N)
        {
            const uint8_t* B = static_cast<const uint8_t*>(P);
            for (size_t i = 0; i < N; i++) { H ^= B[i]; H *= 1099511628211ull; }
        };
        for (const Avatar::BoardPartData& P : Parts)
        {
            Mix(&P.Texture, 4);
            Mix(P.Positions.data(), P.Positions.size() * 4);
            Mix(P.Indices.data(), P.Indices.size() * 4);
        }
        return H | 1;   // never 0: 0 means "no geometry written yet"
    }

    // The replay subsystem of a world (looked up again when the world changes, at most once a second).
    struct SubsystemCache
    {
        UWorld* World = nullptr;
        UReplaySubsystem* Subsystem = nullptr;
        int32 Index = -1;
        ULONGLONG TriedAt = 0;
    };

    UReplaySubsystem* Replays(UWorld* World, SubsystemCache& C)
    {
        if (World == C.World && C.Subsystem && UObject::GObjects->GetByIndex(C.Index) == C.Subsystem)
            return C.Subsystem;
        const ULONGLONG Now = GetTickCount64();
        if (World == C.World && Now - C.TriedAt < 1000)
            return nullptr;
        C.World = World;
        C.TriedAt = Now;
        C.Subsystem = nullptr;
        UGameInstanceSubsystem* S = USubsystemBlueprintLibrary::GetGameInstanceSubsystem(World, UReplaySubsystem::StaticClass());
        if (S && S->IsA(UReplaySubsystem::StaticClass()))
        {
            C.Subsystem = static_cast<UReplaySubsystem*>(S);
            C.Index = S->Index;
        }
        return C.Subsystem;
    }

    // ---- the recorder (client, while skating) ----

    // An object of the object dropper as last written.
    struct SavedObject
    {
        std::string Id;
        FVector At{};
        DropperWorld::Quat Turn;
        bool bSeen = false;
    };

    struct
    {
        SubsystemCache Cache;
        bool bOpen = false;             // a track is open: the game is recording a replay
        std::wstring Active;            // the name the game gives that replay ("" while it gives none)
        ULONGLONG NameCheckedAt = 0;
        std::string Pending;            // records not yet handed to the writer
        ULONGLONG ChunkAt = 0;
        bool bSession = false;
        int Bones = 0, Pieces = 0, Samples = 0;
        float SessionTime = 0.f, LastTime = -1.f;
        std::vector<int16_t> Prev, Values;
        uint64_t Geometry = 0;          // the board geometry already in this track
        std::map<int, SavedObject> Objects;   // the dropped objects already in this track, by their handle
        // The HUD: the numbers as last written and when; the x-ray's last values.
        Hud::Frame HudSaved{};
        float HudTime = -1.f;
        std::vector<Hud::FrameEvent> Events;
        bool bXray = false;
        std::vector<int16_t> XrayPrev;
        // The sounds: this frame's time (bFrame: it is being recorded), what was last written.
        bool bFrame = false;
        float FrameTime = 0.f;
        SoundState Sound;
    } Rec;

    void FlushPending(bool bNow)
    {
        if (Rec.Pending.empty()) return;
        const ULONGLONG Now = GetTickCount64();
        if (!bNow && Rec.Pending.size() < 48 * 1024 && Now - Rec.ChunkAt < 1000) return;
        Rec.ChunkAt = Now;
        WriteCommand C{ WriteCommand::Chunk };
        C.Data.swap(Rec.Pending);
        Send(std::move(C));
    }

    // Active: the replay's name ("" if the game gives none); Start: when it started recording.
    void OpenTrack(const std::wstring& Active, long long Start, ACharacter* Character)
    {
        // Named after the replay; when the game gives no name while recording, after the time the
        // recording started, as Fortnite names replays.
        std::wstring File = !Active.empty() ? Active : AutoName(Start);
        if (File.empty()) File = L"UnnamedReplay";
        Rec.bOpen = true;
        Rec.Active = Active;
        Rec.Geometry = 0;
        Rec.Objects.clear();
        Rec.bSession = false;
        Rec.Pending.clear();
        WriteCommand C{ WriteCommand::Open };
        C.Path = TrackPath(File);
        Send(std::move(C));
        const int32 PlayerId = Character && Character->PlayerState ? Character->PlayerState->PlayerId : -1;
        const std::string Name = Narrow(Active).substr(0, 1000);
        Rec.Pending.push_back('H');
        Put(Rec.Pending, PlayerId);
        Put(Rec.Pending, Start);
        Put(Rec.Pending, uint16_t(Name.size()));
        PutBytes(Rec.Pending, Name.data(), Name.size());
        FlushPending(true);   // a chunk of its own: finding a replay's track by time reads only this
        const std::string Given = Active.empty() ? std::string("the game gives it no name yet") : "named " + Name;
        Log("[replay] the game is recording a replay (%s): skating is saved to Replays\\%s.skatetrack (player id %d)",
            Given.c_str(), Narrow(File).c_str(), PlayerId);
    }

    void BeginSession(float Time, int Bones, int Pieces)
    {
        std::string& S = Rec.Pending;
        S.push_back('S');
        Put(S, Time);
        const std::vector<std::string> Names = Avatar::BoneNames();
        Put(S, uint8_t(Bones));
        for (int i = 0; i < Bones; i++)
        {
            const std::string N = i < int(Names.size()) ? Names[size_t(i)].substr(0, 255) : std::string();
            Put(S, uint8_t(N.size()));
            PutBytes(S, N.data(), N.size());
        }
        Put(S, uint8_t(Pieces));
        const std::vector<Avatar::BoardPartData>& Parts = Avatar::BoardGeometry();
        const uint64_t Hash = GeometryHash(Parts);
        Put(S, uint8_t(Hash != Rec.Geometry ? 1 : 0));
        if (Hash != Rec.Geometry)
        {
            Put(S, uint32_t(Parts.size()));
            for (const Avatar::BoardPartData& P : Parts)
            {
                const size_t Vertices = std::min({ P.Positions.size() / 3, P.Normals.size() / 3, P.Uvs.size() / 2 });
                Put(S, P.Texture);
                Put(S, uint32_t(Vertices));
                Put(S, uint32_t(P.Indices.size()));
                PutBytes(S, P.Positions.data(), Vertices * 3 * 4);
                PutBytes(S, P.Normals.data(), Vertices * 3 * 4);
                PutBytes(S, P.Uvs.data(), Vertices * 2 * 4);
                PutBytes(S, P.Indices.data(), P.Indices.size() * 4);
            }
            Rec.Geometry = Hash;
        }
        const std::string Wrap = Avatar::WrapPath().substr(0, 65535);
        Put(S, uint16_t(Wrap.size()));
        PutBytes(S, Wrap.data(), Wrap.size());
        Rec.bSession = true;
        Rec.Bones = Bones;
        Rec.Pieces = Pieces;
        Rec.Samples = 0;
        Rec.SessionTime = Time;
        Rec.LastTime = -1.f;
        Rec.Prev.assign(size_t(1 + 7 * (Bones + Pieces)), 0);
        Rec.HudSaved = {};
        Rec.HudTime = -1.f;
        Rec.bXray = false;
        Rec.XrayPrev.clear();
        memset(&Rec.Sound, 0, sizeof(Rec.Sound));
        SkaterSound::Record Before;
        bool bMeat = false;
        while (SkaterSound::Take(Before, bMeat)) {}   // updates from before this session
    }

    void WriteSample(float Time, const FVector& At, float Yaw, const FTransform* Bones, const FTransform* Pieces, bool bPosed, bool bWrap)
    {
        const float Ax = float(At.X), Ay = float(At.Y), Az = float(At.Z);
        const size_t K = Rec.Prev.size();
        Rec.Values.resize(K);
        int16_t* Q = Rec.Values.data();
        Q[0] = Quantize(std::remainder(double(Yaw), 360.0) / 180.0 * 32767.0);
        size_t k = 1;
        auto Add = [&](const FTransform& X)
        {
            Q[k + 0] = Quantize((X.Translation.X - Ax) / PosUnit);
            Q[k + 1] = Quantize((X.Translation.Y - Ay) / PosUnit);
            Q[k + 2] = Quantize((X.Translation.Z - Az) / PosUnit);
            double R[4] = { X.Rotation.X, X.Rotation.Y, X.Rotation.Z, X.Rotation.W };
            const double L = std::sqrt(R[0] * R[0] + R[1] * R[1] + R[2] * R[2] + R[3] * R[3]);
            if (L > 1e-9) for (double& C : R) C /= L;
            else { R[0] = R[1] = R[2] = 0; R[3] = 1; }
            // q and -q are the same rotation: keep the sign nearest the last sample (small changes to store).
            const int16_t* P = &Rec.Prev[k + 3];
            if (R[0] * P[0] + R[1] * P[1] + R[2] * P[2] + R[3] * P[3] < 0)
                for (double& C : R) C = -C;
            for (int i = 0; i < 4; i++) Q[k + 3 + size_t(i)] = Quantize(R[i] * 32767.0);
            k += 7;
        };
        for (int i = 0; i < Rec.Bones; i++) Add(Bones[i]);
        for (int i = 0; i < Rec.Pieces; i++) Add(Pieces[i]);

        // The even-scale body fit scales every bone alike (Avatar::SetBodyFit); positions and rotations
        // alone would lose it.
        const float Scale = Rec.Bones > 0 ? float(Bones[0].Scale3D.X) : 1.f;
        const bool bScaled = std::isfinite(Scale) && std::fabs(Scale - 1.f) > 1e-4f;

        std::string& S = Rec.Pending;
        S.push_back('P');
        Put(S, Time);
        Put(S, Ax);
        Put(S, Ay);
        Put(S, Az);
        Put(S, uint8_t((bPosed ? 1 : 0) | (bWrap ? 2 : 0) | (bScaled ? 4 : 0)));
        if (bScaled) Put(S, Scale);
        for (size_t i = 0; i < K; i++)
            Put(S, int16_t(uint16_t(Q[i]) - uint16_t(Rec.Prev[i])));
        Rec.Prev.swap(Rec.Values);
        Rec.LastTime = Time;
        Rec.Samples++;
    }

    // The HUD numbers that only count up or down while something is going on.
    Hud::Frame SteadyPart(Hud::Frame F)
    {
        if (F.Flags & Hud::FrameSequenceActive) F.Sequence = 0;
        F.LineSeconds = 0;
        F.MarkerProgress = 0;
        if (F.Flags & Hud::FrameHomActive)
        {
            F.HomScore = 0;
            for (int i = 0; i < 5; i++) F.HomMetrics[i] = F.HomPoints[i] = 0;
        }
        return F;
    }

    // This frame's HUD: every trickline event, and the numbers as soon as anything else on screen changes
    // (a landed trick's CLEAN / SKETCHY lasts one step), the counting ones at the sample rate.
    void WriteHud(float Time)
    {
        std::string& S = Rec.Pending;
        Hud::TakeEvents(Rec.Events);
        for (const Hud::FrameEvent& E : Rec.Events)
        {
            const std::string T = E.Text.substr(0, 255);
            S.push_back('V');
            Put(S, Time);
            Put(S, uint8_t(E.Kind));
            Put(S, uint8_t(T.size()));
            PutBytes(S, T.data(), T.size());
        }
        const Hud::Frame F = Hud::Capture();
        if (memcmp(&F, &Rec.HudSaved, sizeof(F)) == 0) return;
        const Hud::Frame A = SteadyPart(F), B = SteadyPart(Rec.HudSaved);
        const bool bSteadySame = memcmp(&A, &B, sizeof(A)) == 0;
        if (bSteadySame && Rec.HudTime >= 0.f && Time >= Rec.HudTime && Time - Rec.HudTime < SampleInterval - 0.002f) return;
        S.push_back('G');
        Put(S, Time);
        Put(S, uint16_t(sizeof(F)));
        const char* Now = reinterpret_cast<const char*>(&F);
        const char* Was = reinterpret_cast<const char*>(&Rec.HudSaved);
        for (size_t i = 0; i < sizeof(F); i++) S.push_back(char(Now[i] ^ Was[i]));
        Rec.HudSaved = F;
        Rec.HudTime = Time;
    }

    // The x-ray skeleton at this sample (with the pose): each bone's joint and rotation.
    void WriteXray(float Time, const FVector& At)
    {
        int Bones = 0;
        const float* Pivots = nullptr;
        const float* Skin = Hud::XrayPose(Bones, Pivots);
        if (!Skin || Bones <= 0 || Bones > 255)
        {
            if (Rec.bXray)
            {
                Rec.Pending.push_back('X');
                Put(Rec.Pending, Time);
                Put(Rec.Pending, uint8_t(0));
            }
            Rec.bXray = false;
            return;
        }
        std::string& S = Rec.Pending;
        const size_t K = size_t(Bones) * 7;
        const bool bPivots = Rec.XrayPrev.size() != K;
        if (bPivots) Rec.XrayPrev.assign(K, 0);
        const float Ax = float(At.X), Ay = float(At.Y), Az = float(At.Z);
        S.push_back('X');
        Put(S, Time);
        Put(S, uint8_t(Bones));
        Put(S, uint8_t(bPivots ? 1 : 0));
        if (bPivots) PutBytes(S, Pivots, size_t(Bones) * 3 * 4);
        Put(S, Ax);
        Put(S, Ay);
        Put(S, Az);
        for (int i = 0; i < Bones; i++)
        {
            const Mat4 M = Mat4::FromArray(Skin + size_t(i) * 16);
            const Vec3 P = M.TransformPoint({ Pivots[i * 3], Pivots[i * 3 + 1], Pivots[i * 3 + 2] });
            const FQuat Rq = QuatFromMatrix(M);
            double R[4] = { Rq.X, Rq.Y, Rq.Z, Rq.W };
            int16_t* Prev = &Rec.XrayPrev[size_t(i) * 7];
            if (R[0] * Prev[3] + R[1] * Prev[4] + R[2] * Prev[5] + R[3] * Prev[6] < 0)
                for (double& Q : R) Q = -Q;
            const int16_t Now[7] = { Quantize((P.X - Ax) / PosUnit), Quantize((P.Y - Ay) / PosUnit), Quantize((P.Z - Az) / PosUnit),
                                     Quantize(R[0] * 32767.0), Quantize(R[1] * 32767.0), Quantize(R[2] * 32767.0), Quantize(R[3] * 32767.0) };
            for (int k = 0; k < 7; k++)
            {
                Put(S, int16_t(uint16_t(Now[k]) - uint16_t(Prev[k])));
                Prev[k] = Now[k];
            }
        }
        Rec.bXray = true;
    }

    // The object dropper's objects: what changed since they were last written. One is in the replay from when it is
    // put down (until then it only hangs at the dropper's cursor); picked up again, it is followed on its way.
    void WriteObjects(float Time)
    {
        std::string& S = Rec.Pending;
        auto Begin = [&](int Handle, int What)
        {
            S.push_back('D');
            Put(S, Time);
            Put(S, uint32_t(Handle));
            Put(S, uint8_t(What));
        };
        for (auto& Known : Rec.Objects) Known.second.bSeen = false;
        for (const DropperWorld::Placed& P : DropperWorld::All())
        {
            const auto Known = Rec.Objects.find(P.Handle);
            const bool bNew = Known == Rec.Objects.end();
            if (bNew && P.bGhost) continue;
            SavedObject& O = bNew ? Rec.Objects[P.Handle] : Known->second;
            O.bSeen = true;
            const bool bPiece = bNew || O.Id != P.Id;
            // (moves too small to see are left out: 0.2 mm, or a turn of 0.002 degrees)
            const double Moved = std::fabs(P.Position.X - O.At.X) + std::fabs(P.Position.Y - O.At.Y) + std::fabs(P.Position.Z - O.At.Z)
                + 1000.0 * (std::fabs(P.Rotation.X - O.Turn.X) + std::fabs(P.Rotation.Y - O.Turn.Y) + std::fabs(P.Rotation.Z - O.Turn.Z) + std::fabs(P.Rotation.W - O.Turn.W));
            const bool bPlace = bNew || Moved > 0.02;
            if (!bPiece && !bPlace) continue;
            Begin(P.Handle, 1 | (bPiece ? 2 : 0) | (bPlace ? 4 : 0));
            if (bPiece)
            {
                const std::string Id = P.Id.substr(0, 255);
                Put(S, uint8_t(Id.size()));
                PutBytes(S, Id.data(), Id.size());
                O.Id = P.Id;
            }
            if (bPlace)
            {
                for (double V : { P.Position.X, P.Position.Y, P.Position.Z }) Put(S, V);
                for (double V : { P.Rotation.X, P.Rotation.Y, P.Rotation.Z, P.Rotation.W }) Put(S, float(V));
                O.At = P.Position;
                O.Turn = P.Rotation;
            }
        }
        for (auto It = Rec.Objects.begin(); It != Rec.Objects.end();)
        {
            if (It->second.bSeen) { ++It; continue; }
            Begin(It->first, 0);
            It = Rec.Objects.erase(It);
        }
    }

    // ---- reading a track ----

    // One line of a session's HUD: a trickline event (Index into HudTexts) or the numbers (into HudFrames).
    struct HudRecord
    {
        float Time = 0;
        bool bEvent = false;
        uint8_t Kind = 0;
        uint32_t Index = 0;
    };
    struct SoundRecord
    {
        float Time = 0;
        uint32_t State = 0;                               // into SoundStates
        bool bUpdate = false;                             // the program runs with that state now
        uint8_t FeCount = 0;
        uint32_t Fe = 0;                                  // into SoundNames, FeCount of them
    };
    struct XraySample
    {
        float Time = 0;
        int Bones = 0;                                    // 0: not showing from here on
        float Where[3] = {};
        size_t At = 0;                                    // its values in XrayValues (7 per bone)
    };

    struct Session
    {
        int Bones = 0, Pieces = 0;
        size_t K = 0;                                     // values per sample
        std::vector<std::string> BoneNames;
        std::shared_ptr<const std::vector<Avatar::BoardPartData>> Board;
        std::string Wrap;
        std::vector<float> Times, Where;                  // Where: the character, 3 per sample
        std::vector<uint8_t> Flags;
        std::vector<float> Scales;                        // the body's scale per sample (1: not scaled)
        std::vector<int16_t> Values;                      // K per sample
        std::vector<HudRecord> HudLog;                    // the skate HUD, in time order
        std::vector<std::string> HudTexts;
        std::vector<Hud::Frame> HudFrames;
        std::vector<XraySample> Xray;
        std::vector<int16_t> XrayValues;
        std::vector<float> XrayPivots;                    // 3 per bone
        std::vector<SoundRecord> Sounds;                  // in time order
        std::vector<SoundState> SoundStates;
        std::vector<std::string> SoundNames;
        bool bOtherSounds = false;                        // saved by another version of the mod: can't be played
    };

    // An object of the object dropper through the match: which piece it was and where, each from a key's time on.
    struct ObjectKey
    {
        float Time = 0;
        bool bThere = false;
        uint32_t Piece = 0;                               // into ObjectIds
        FVector At{};
        DropperWorld::Quat Turn;
    };
    struct ObjectStory
    {
        uint32_t Number = 0;
        std::vector<ObjectKey> Keys;                      // in time order
    };

    // One replay's skating: an 'H' record and what follows it. A track holds one, unless a replay name
    // was used again.
    struct Recording
    {
        int32 PlayerId = -1;
        long long StartTicks = 0;
        std::string Name;
        std::vector<Session> Sessions;
        std::vector<ObjectStory> Objects;
        std::vector<std::string> ObjectIds;               // the pieces used (catalog ids)
    };

    struct Reader
    {
        const char* P;
        const char* End;
        bool bOk = true;

        bool Need(size_t N)
        {
            if (bOk && size_t(End - P) >= N) return true;
            bOk = false;
            P = End;
            return false;
        }
        template <typename T> T Get()
        {
            T V{};
            if (Need(sizeof(T))) { memcpy(&V, P, sizeof(T)); P += sizeof(T); }
            return V;
        }
        std::string Text(size_t N)
        {
            std::string S;
            if (Need(N)) { S.assign(P, N); P += N; }
            return S;
        }
        template <typename T> void Fill(std::vector<T>& V, size_t N)
        {
            if (!bOk || N > size_t(End - P) / sizeof(T)) { bOk = false; P = End; return; }
            V.resize(N);
            if (N) memcpy(V.data(), P, N * sizeof(T));
            P += N * sizeof(T);
        }
    };

    void ParseTrack(const std::string& Stream, std::vector<Recording>& Out)
    {
        Reader R{ Stream.data(), Stream.data() + Stream.size() };
        std::shared_ptr<const std::vector<Avatar::BoardPartData>> Board;
        Session* Cur = nullptr;
        std::vector<int16_t> Prev, XrayPrev;
        Hud::Frame HudPrev{};
        SoundState SoundPrev;
        memset(&SoundPrev, 0, sizeof(SoundPrev));
        while (R.bOk && R.P < R.End)
        {
            const char Type = R.Get<char>();
            if (Type == 'H')
            {
                Recording Rc;
                Rc.PlayerId = R.Get<int32>();
                Rc.StartTicks = R.Get<long long>();
                Rc.Name = R.Text(R.Get<uint16_t>());
                if (!R.bOk) break;
                Out.push_back(std::move(Rc));
                Board.reset();
                Cur = nullptr;
            }
            else if (Type == 'S' && !Out.empty())
            {
                Session S;
                R.Get<float>();   // start time (that of the first sample)
                S.Bones = R.Get<uint8_t>();
                for (int i = 0; i < S.Bones && R.bOk; i++)
                    S.BoneNames.push_back(R.Text(R.Get<uint8_t>()));
                S.Pieces = R.Get<uint8_t>();
                if (R.Get<uint8_t>())
                {
                    auto Parts = std::make_shared<std::vector<Avatar::BoardPartData>>();
                    const uint32_t Count = R.Get<uint32_t>();
                    for (uint32_t i = 0; i < Count && R.bOk; i++)
                    {
                        Avatar::BoardPartData D;
                        D.Texture = R.Get<uint32_t>();
                        const uint32_t Vertices = R.Get<uint32_t>(), Indices = R.Get<uint32_t>();
                        R.Fill(D.Positions, size_t(Vertices) * 3);
                        R.Fill(D.Normals, size_t(Vertices) * 3);
                        R.Fill(D.Uvs, size_t(Vertices) * 2);
                        R.Fill(D.Indices, Indices);
                        Parts->push_back(std::move(D));
                    }
                    Board = Parts;
                }
                S.Board = Board;
                S.Wrap = R.Text(R.Get<uint16_t>());
                S.K = size_t(1 + 7 * (S.Bones + S.Pieces));
                if (!R.bOk) break;
                Out.back().Sessions.push_back(std::move(S));
                Cur = &Out.back().Sessions.back();
                Prev.assign(Cur->K, 0);
                XrayPrev.clear();
                HudPrev = {};
                memset(&SoundPrev, 0, sizeof(SoundPrev));
            }
            else if (Type == 'P' && Cur)
            {
                const float Time = R.Get<float>();
                const float W[3] = { R.Get<float>(), R.Get<float>(), R.Get<float>() };
                const uint8_t Flags = R.Get<uint8_t>();
                float Scale = (Flags & 4) ? R.Get<float>() : 1.f;
                if (!std::isfinite(Scale) || Scale < 0.25f || Scale > 4.f) Scale = 1.f;
                if (!R.Need(Cur->K * 2)) break;
                for (size_t i = 0; i < Cur->K; i++)
                {
                    int16_t D;
                    memcpy(&D, R.P + i * 2, 2);
                    Prev[i] = int16_t(uint16_t(Prev[i]) + uint16_t(D));
                }
                R.P += Cur->K * 2;
                if (!Cur->Times.empty() && Time < Cur->Times.back()) continue;   // the clock went back: skip it
                Cur->Times.push_back(Time);
                Cur->Where.insert(Cur->Where.end(), W, W + 3);
                Cur->Flags.push_back(Flags);
                Cur->Scales.push_back(Scale);
                Cur->Values.insert(Cur->Values.end(), Prev.begin(), Prev.end());
            }
            else if (Type == 'V')
            {
                const float Time = R.Get<float>();
                const uint8_t Kind = R.Get<uint8_t>();
                std::string Text = R.Text(R.Get<uint8_t>());
                if (!Cur || !R.bOk) continue;
                Cur->HudLog.push_back({ Time, true, Kind, uint32_t(Cur->HudTexts.size()) });
                Cur->HudTexts.push_back(std::move(Text));
            }
            else if (Type == 'G')
            {
                const float Time = R.Get<float>();
                const size_t Size = R.Get<uint16_t>();
                if (!R.Need(Size)) break;
                char* P = reinterpret_cast<char*>(&HudPrev);
                for (size_t i = 0; i < Size && i < sizeof(HudPrev); i++) P[i] = char(P[i] ^ R.P[i]);
                R.P += Size;
                if (!Cur) continue;
                Cur->HudLog.push_back({ Time, false, 0, uint32_t(Cur->HudFrames.size()) });
                Cur->HudFrames.push_back(HudPrev);
            }
            else if (Type == 'X')
            {
                XraySample X;
                X.Time = R.Get<float>();
                X.Bones = R.Get<uint8_t>();
                if (X.Bones > 0)
                {
                    const size_t K = size_t(X.Bones) * 7;
                    if (R.Get<uint8_t>())
                    {
                        std::vector<float> Pivots;
                        R.Fill(Pivots, size_t(X.Bones) * 3);
                        if (Cur) Cur->XrayPivots = std::move(Pivots);
                        XrayPrev.assign(K, 0);
                    }
                    for (float& W : X.Where) W = R.Get<float>();
                    std::vector<int16_t> D;
                    R.Fill(D, K);
                    if (!R.bOk || XrayPrev.size() != K) break;
                    for (size_t i = 0; i < K; i++) XrayPrev[i] = int16_t(uint16_t(XrayPrev[i]) + uint16_t(D[i]));
                }
                if (!Cur) continue;
                X.At = Cur->XrayValues.size();
                if (X.Bones > 0) Cur->XrayValues.insert(Cur->XrayValues.end(), XrayPrev.begin(), XrayPrev.end());
                Cur->Xray.push_back(X);
            }
            else if (Type == 'A')
            {
                SoundRecord A;
                A.Time = R.Get<float>();
                const uint8_t Parts = R.Get<uint8_t>();
                bool bNew = false;
                if (Parts & 1)
                {
                    const size_t Size = R.Get<uint16_t>();
                    if (!R.Need(Size)) break;
                    if ((bNew = Size == sizeof(SoundPrev)))
                    {
                        char* P = reinterpret_cast<char*>(&SoundPrev);
                        for (size_t i = 0; i < Size; i++) P[i] = char(P[i] ^ R.P[i]);
                    }
                    else if (Cur) Cur->bOtherSounds = true;
                    R.P += Size;
                }
                if (Parts & 2)
                {
                    R.Get<uint8_t>();
                    R.Get<uint8_t>();
                    R.Get<float>();
                }
                std::vector<std::string> Names;
                if (Parts & 4)
                {
                    const int Count = R.Get<uint8_t>();
                    for (int i = 0; i < Count && R.bOk; i++) Names.push_back(R.Text(R.Get<uint8_t>()));
                }
                // (Another layout, from another version of the mod: that session stays silent.)
                if (!Cur || !R.bOk || SoundPrev.Layout != SoundLayout) continue;
                if (bNew) Cur->SoundStates.push_back(SoundPrev);
                if (Cur->SoundStates.empty()) continue;
                A.State = uint32_t(Cur->SoundStates.size() - 1);
                A.bUpdate = bNew;
                A.Fe = uint32_t(Cur->SoundNames.size());
                A.FeCount = uint8_t(Names.size());
                for (std::string& N : Names) Cur->SoundNames.push_back(std::move(N));
                Cur->Sounds.push_back(A);
            }
            else if (Type == 'D')
            {
                const float Time = R.Get<float>();
                const uint32_t Number = R.Get<uint32_t>();
                const uint8_t What = R.Get<uint8_t>();
                std::string Id;
                double P[3] = {};
                float Q[4] = {};
                if (What & 2) Id = R.Text(R.Get<uint8_t>());
                if (What & 4)
                {
                    for (double& V : P) V = R.Get<double>();
                    for (float& V : Q) V = R.Get<float>();
                }
                if (!R.bOk) break;
                if (Out.empty()) continue;
                Recording& Rc = Out.back();
                auto Story = std::find_if(Rc.Objects.begin(), Rc.Objects.end(), [&](const ObjectStory& O) { return O.Number == Number; });
                if (Story == Rc.Objects.end())
                {
                    Rc.Objects.push_back({ Number, {} });
                    Story = Rc.Objects.end() - 1;
                }
                ObjectKey K = Story->Keys.empty() ? ObjectKey{} : Story->Keys.back();
                K.Time = Story->Keys.empty() ? Time : std::max(Time, K.Time);   // (the clock never goes back here)
                K.bThere = (What & 1) != 0;
                if (What & 2)
                {
                    const auto Known = std::find(Rc.ObjectIds.begin(), Rc.ObjectIds.end(), Id);
                    K.Piece = uint32_t(Known - Rc.ObjectIds.begin());
                    if (Known == Rc.ObjectIds.end()) Rc.ObjectIds.push_back(Id);
                }
                if ((What & 4) && std::isfinite(P[0] + P[1] + P[2]) && std::isfinite(Q[0] + Q[1] + Q[2] + Q[3]))
                {
                    K.At = FVector{ P[0], P[1], P[2] };
                    K.Turn = { Q[0], Q[1], Q[2], Q[3] };
                }
                else if (Story->Keys.empty()) K.bThere = false;                 // nowhere to put it
                if (K.Piece >= Rc.ObjectIds.size()) K.bThere = false;
                Story->Keys.push_back(K);
            }
            else if (Type == 'E')
            {
                R.Get<float>();
                Cur = nullptr;
            }
            else
                break;   // unknown record (or a sample without its session): the rest can't be read
        }
        for (Recording& Rc : Out)
        {
            auto& S = Rc.Sessions;
            S.erase(std::remove_if(S.begin(), S.end(), [](const Session& X) { return X.Times.empty(); }), S.end());
            for (Session& X : S)
            {
                std::stable_sort(X.HudLog.begin(), X.HudLog.end(), [](const HudRecord& A, const HudRecord& B) { return A.Time < B.Time; });
                std::stable_sort(X.Sounds.begin(), X.Sounds.end(), [](const SoundRecord& A, const SoundRecord& B) { return A.Time < B.Time; });
            }
            std::sort(S.begin(), S.end(), [](const Session& A, const Session& B) { return A.Times.front() < B.Times.front(); });
        }
    }

    // A track's record stream (bFirstChunk: only the first chunk, which holds the 'H' record alone).
    bool ReadStream(const std::wstring& Path, std::string& Stream, bool bFirstChunk, std::string& Why)
    {
        FILE* F = _wfsopen(Path.c_str(), L"rb", _SH_DENYNO);
        if (!F) { Why = "could not open it"; return false; }
        char Head[8] = {};
        if (fread(Head, 1, 8, F) != 8 || memcmp(Head, Magic, 8) != 0)
        {
            fclose(F);
            Why = "not a skate track";
            return false;
        }
        DECOMPRESSOR_HANDLE D = nullptr;
        if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &D))
            D = nullptr;
        std::vector<char> Buf;
        uint32_t Sizes[2];
        while (fread(Sizes, 4, 2, F) == 2 && Sizes[0] <= MaxChunk && Sizes[1] <= MaxChunk && Sizes[0] && Sizes[1])
        {
            Buf.resize(Sizes[1]);
            if (fread(Buf.data(), 1, Sizes[1], F) != Sizes[1]) break;   // cut short
            const size_t At = Stream.size();
            if (Sizes[1] == Sizes[0])
                Stream.append(Buf.data(), Sizes[0]);
            else
            {
                Stream.resize(At + Sizes[0]);
                SIZE_T Got = 0;
                if (!D || !Decompress(D, Buf.data(), Sizes[1], Stream.data() + At, Sizes[0], &Got) || Got != Sizes[0])
                {
                    Stream.resize(At);
                    break;
                }
            }
            if (bFirstChunk) break;
        }
        fclose(F);
        if (D) CloseDecompressor(D);
        return true;
    }

    // When the replay in a track started recording (its first 'H' record; 0 if unknown).
    long long TrackStart(const std::wstring& Path)
    {
        std::string Stream, Why;
        if (!ReadStream(Path, Stream, true, Why) || Stream.size() < 13 || Stream[0] != 'H') return 0;
        long long Ticks = 0;
        memcpy(&Ticks, Stream.data() + 5, 8);
        return Ticks;
    }

    // Which recording in a track is the replay that started recording at Want (FDateTime ticks, 0 if
    // unknown): the one that started within 30 s of it; without a time to go by, the newest. -1: none.
    int Pick(const std::vector<Recording>& All, long long Want)
    {
        if (Want > 0)
        {
            int Best = -1;
            bool bTimed = false;
            for (size_t i = 0; i < All.size(); i++)
            {
                if (All[i].StartTicks <= 0) continue;
                bTimed = true;
                const long long D = llabs(All[i].StartTicks - Want);
                if (D <= SameMatch && (Best < 0 || D < llabs(All[size_t(Best)].StartTicks - Want))) Best = int(i);
            }
            if (bTimed) return Best;
        }
        return All.empty() ? -1 : int(All.size()) - 1;
    }

    // When a replay started recording (FDateTime ticks, local time), from its file header (Unreal's local
    // replay file, version 7 in this build). False if it can't be read.
    bool ReplayRecordedAt(const std::wstring& Path, long long& Ticks)
    {
        HANDLE H = CreateFileW(Path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        if (H == INVALID_HANDLE_VALUE) return false;
        char Buf[4096];
        DWORD Got = 0;
        const BOOL bRead = ReadFile(H, Buf, sizeof(Buf), &Got, nullptr);
        CloseHandle(H);
        if (!bRead) return false;
        Reader R{ Buf, Buf + Got };
        if (R.Get<uint32_t>() != 0x1CA2E27Fu) return false;
        const uint32_t Version = R.Get<uint32_t>();
        if (Version < 3) return false;                  // older files have no recording time
        if (Version >= 7)                               // custom versions: (guid, version) pairs
        {
            const int32 Count = R.Get<int32>();
            if (Count < 0 || Count > 64 || !R.Need(size_t(Count) * 20)) return false;
            R.P += size_t(Count) * 20;
        }
        R.Get<int32>();                                 // length in ms
        R.Get<uint32_t>();                              // network version
        R.Get<uint32_t>();                              // changelist
        const int32 NameLength = R.Get<int32>();        // friendly name, UTF-16 when negative
        const size_t NameBytes = NameLength < 0 ? size_t(-int64_t(NameLength)) * 2 : size_t(NameLength);
        if (NameBytes > 4096 || !R.Need(NameBytes)) return false;
        R.P += NameBytes;
        R.Get<uint32_t>();                              // still being recorded
        Ticks = R.Get<long long>();
        return R.bOk && Ticks > 0;
    }

    // ---- loading a track (its own thread: a long match's track is several megabytes) ----

    struct LoadJob
    {
        std::wstring Name, Demos;
        int Generation;
    };
    std::mutex LoadLock;
    int LoadedGeneration = 0;                 // the newest load finished
    std::shared_ptr<Recording> Loaded;
    std::string LoadedNote;
    int NextGeneration = 0;                   // game thread only

    DWORD WINAPI LoadThread(LPVOID Param)
    {
        std::unique_ptr<LoadJob> Job(static_cast<LoadJob*>(Param));
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        long long Want = 0;
        if (Job->Demos.empty() || !ReplayRecordedAt(Job->Demos + Job->Name + L".replay", Want))
            Want = 0;

        std::shared_ptr<Recording> Found;
        std::string Note;
        auto Try = [&](const std::wstring& Path) -> bool
        {
            if (!FileExists(Path)) return false;
            const std::string File = Narrow(Path.substr(Path.find_last_of(L'\\') + 1));
            std::string Stream, Why;
            if (!ReadStream(Path, Stream, false, Why))
            {
                Note = "skate track " + File + " could not be read: " + Why;
                return false;
            }
            std::vector<Recording> All;
            ParseTrack(Stream, All);
            const int Index = Pick(All, Want);
            if (Index < 0)
            {
                Note = "skate track " + File + " is from another match";
                return false;
            }
            if (All[size_t(Index)].Sessions.empty())
            {
                Note = "skate track " + File + " has no skating that can be shown";
                return false;
            }
            Found = std::make_shared<Recording>(std::move(All[size_t(Index)]));
            double Seconds = 0;
            bool bHud = false, bSound = false, bOther = false;
            for (const Session& S : Found->Sessions)
            {
                Seconds += double(S.Times.back() - S.Times.front());
                bHud |= !S.HudLog.empty();
                bSound |= !S.Sounds.empty();
                bOther |= S.bOtherSounds;
            }
            char Buf[512];
            snprintf(Buf, sizeof(Buf), "skate track %s: %zu skating parts, %.0f s of skating, player id %d, skate HUD %s, sounds %s, %zu dropped object(s)", File.c_str(),
                     Found->Sessions.size(), Seconds, Found->PlayerId, bHud ? "saved" : "not saved", bSound ? "saved" : bOther ? "from another version of the mod (silent)" : "not saved",
                     Found->Objects.size());
            Note = Buf;
            return true;
        };

        // The track named after the replay; then one named after the time it started recording (the game
        // gave no name while recording, or the replay was saved under another name).
        std::vector<std::wstring> Tried{ TrackPath(Job->Name) };
        if (Want > 0)
            for (int Offset : { 0, -1, 1, -2, 2 })
            {
                const std::wstring Auto = AutoName(Want + Offset * TicksPerSecond);
                if (!Auto.empty() && std::find(Tried.begin(), Tried.end(), TrackPath(Auto)) == Tried.end())
                    Tried.push_back(TrackPath(Auto));
            }
        bool bOk = false;
        for (const std::wstring& Path : Tried)
            if ((bOk = Try(Path))) break;

        // Last: any track whose replay started recording within 30 s of this one, nearest first.
        if (!bOk && Want > 0)
        {
            std::vector<std::pair<long long, std::wstring>> Near;
            WIN32_FIND_DATAW F;
            HANDLE H = FindFirstFileW((TrackFolder() + L"\\*.skatetrack").c_str(), &F);
            if (H != INVALID_HANDLE_VALUE)
            {
                do
                {
                    if (F.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    const std::wstring Path = TrackFolder() + L"\\" + F.cFileName;
                    if (std::find(Tried.begin(), Tried.end(), Path) != Tried.end()) continue;
                    const long long Start = TrackStart(Path);
                    if (Start > 0 && llabs(Start - Want) <= SameMatch) Near.emplace_back(llabs(Start - Want), Path);
                } while (FindNextFileW(H, &F));
                FindClose(H);
            }
            std::sort(Near.begin(), Near.end());
            for (const auto& N : Near)
                if ((bOk = Try(N.second))) break;
        }
        if (!bOk && Note.empty())
            Note = Want > 0 ? "no skate track for it (no skating saved in that match)" : "no skate track for it (and its recording time could not be read)";

        std::lock_guard<std::mutex> L(LoadLock);
        if (Job->Generation > LoadedGeneration)
        {
            LoadedGeneration = Job->Generation;
            Loaded = bOk ? Found : nullptr;
            LoadedNote = Note;
        }
        return 0;
    }

    // Fortnite's replay folder (<Saved>\Demos\), where the replay being watched is.
    std::wstring DemosFolder()
    {
        std::wstring Saved = UKismetSystemLibrary::GetProjectSavedDirectory().ToWString();
        for (wchar_t& C : Saved)
            if (C == L'/') C = L'\\';
        if (Saved.size() < 3 || Saved[1] != L':')
        {
            wchar_t Local[MAX_PATH];
            const DWORD N = GetEnvironmentVariableW(L"LOCALAPPDATA", Local, MAX_PATH);
            Saved = (N && N < MAX_PATH) ? std::wstring(Local) + L"\\FortniteGame\\Saved\\" : std::wstring();
        }
        if (Saved.empty()) return Saved;
        if (Saved.back() != L'\\') Saved += L'\\';
        return Saved + L"Demos\\";
    }

    // ---- playback (watching a replay) ----

    // A dropped object in the replay's world.
    struct ShownObject
    {
        int Handle = 0;                       // its DropperWorld handle (0: not there)
        uint32_t Piece = 0;                   // which piece it shows, and where
        FVector At{};
        DropperWorld::Quat Turn;
        ULONGLONG MovedAt = 0;                // when it last moved (0: it rests)
        ULONGLONG TryAt = 0;                  // it could not be put in: not again before then
        int Tries = 0;
    };

    struct
    {
        UWorld* World = nullptr;
        SubsystemCache Cache;
        std::wstring Name;                    // the replay being watched
        ULONGLONG NameCheckedAt = 0;
        bool bNoNameLogged = false;
        int Generation = 0;                   // the load this replay waits for (0: none)
        std::shared_ptr<Recording> Track;
        ACharacter* Pawn = nullptr;           // the character being posed (null: none)
        int32 PawnIndex = -1;
        const Session* Shown = nullptr;       // the skating it shows
        ULONGLONG SearchAt = 0;
        UCharacterMovementComponent* Move = nullptr;
        int32 MoveIndex = -1;
        bool bMoveActive = false, bMoveTick = false;
        AActor* Weapon = nullptr;             // the held item (hidden while skating, as when it was played)
        int32 WeaponIndex = -1;
        bool bWeaponHidden = false;           // hidden by us (else the replay had it hidden already)
        std::vector<FTransform> Bones, Pieces;
        FVector LastAt{};                     // where the character was last put
        bool bClock = false;                  // this frame: a track, and the replay's time
        float NowTime = 0;
        const Session* Now = nullptr;         // the skating at that time (null: none)
        struct
        {
            bool bOn = false;
            const Session* S = nullptr;       // what it shows up to Time
            size_t Next = 0;                  // the next HudLog line
            float Time = 0;
            Hud::Frame Frame{};
        } Hud;
        bool bHudKeyWasDown = false;
        std::vector<float> Skin;
        struct
        {
            bool bOn = false;
            const Session* S = nullptr;       // the skating being heard, up to Time
            size_t Next = 0;                  // the next of its Sounds
            float Time = 0;
            ULONGLONG MovedAt = 0;            // when the replay's clock last moved
            ULONGLONG JumpedAt = 0;           // when it last jumped
            bool bHeld = false;               // it stands still (paused): silent
        } Sound;
        std::vector<ShownObject> Objects;     // one for each of the track's Objects
        ULONGLONG ObjectsCheckedAt = 0;
    } Play;

    // The skate HUD over replays (key 9): mod_settings replay_hud.
    int ShowHud = -1;   // -1: not read yet

    int ReadSetting(const char* Wanted, int Default)
    {
        std::ifstream In(ModPath("skate-data\\settings\\mod_settings.txt"));
        std::string Line;
        while (std::getline(In, Line))
        {
            std::istringstream L(Line);
            std::string Key;
            int Value = 0;
            if (L >> Key >> Value && Key == Wanted) return Value;
        }
        return Default;
    }

    // Still the live object in its slot, and not being destroyed (a rewind rebuilds the replay's actors).
    bool Alive(UObject* Object, int32 Index)
    {
        return Object && Index >= 0 && Index < UObject::GObjects->Num() && UObject::GObjects->GetByIndex(Index) == Object &&
               UKismetSystemLibrary::IsValid(Object);
    }

    AActor* HeldItem(ACharacter* Character)
    {
        static UClass* FortPawn = UObject::FindClassFast("FortPawn");
        if (!Character || !FortPawn || !Character->IsA(FortPawn)) return nullptr;
        AActor* W = *reinterpret_cast<AActor**>(reinterpret_cast<uint8*>(Character) + 0x9F8);   // AFortPawn::CurrentWeapon
        return W && W->IsA(AActor::StaticClass()) ? W : nullptr;
    }

    void ShowWeaponAgain()
    {
        if (Play.Weapon && Play.bWeaponHidden && Alive(Play.Weapon, Play.WeaponIndex))
            Play.Weapon->SetActorHiddenInGame(false);
        Play.Weapon = nullptr;
        Play.WeaponIndex = -1;
        Play.bWeaponHidden = false;
    }

    void HideHeldItem()
    {
        AActor* W = HeldItem(Play.Pawn);
        if (W != Play.Weapon)
        {
            ShowWeaponAgain();   // switched items: the old one back to how the replay has it
            Play.Weapon = W;
            Play.WeaponIndex = W ? W->Index : -1;
        }
        if (W && !W->bHidden)
        {
            W->SetActorHiddenInGame(true);
            Play.bWeaponHidden = true;
        }
    }

    // bTouch false: the character may be gone (world closed, rewind), so only forget it.
    void StopPosing(bool bTouch)
    {
        if (!Play.Pawn) return;
        const bool bAlive = bTouch && Alive(Play.Pawn, Play.PawnIndex);
        Avatar::EndReplay(Play.Pawn, bAlive);
        if (bAlive && Play.Move && Alive(Play.Move, Play.MoveIndex))
        {
            if (Play.bMoveActive) Play.Move->Activate(false);
            Play.Move->SetComponentTickEnabled(Play.bMoveTick);
        }
        if (bTouch)
            ShowWeaponAgain();
        Play.Pawn = nullptr;
        Play.PawnIndex = -1;
        Play.Shown = nullptr;
        Play.Move = nullptr;
        Play.MoveIndex = -1;
        Play.Weapon = nullptr;
        Play.WeaponIndex = -1;
        Play.bWeaponHidden = false;
    }

    bool BeginPosing(ACharacter* Pawn, const Session& S)
    {
        std::vector<Avatar::BoardPartData> Parts;
        if (S.Board)
            Parts.assign(S.Board->begin(), S.Board->begin() + std::min(S.Board->size(), size_t(S.Pieces)));
        if (!Avatar::BeginReplay(Pawn, S.BoneNames, Parts, S.Wrap))
        {
            Avatar::EndReplay(Pawn, false);
            return false;
        }
        Play.Pawn = Pawn;
        Play.PawnIndex = Pawn->Index;
        Play.Shown = &S;
        // Fortnite's movement on the replay's copy of the player would pull it down between frames (it
        // finds no floor under a skater in the air): paused while the recording places it.
        if (UCharacterMovementComponent* Move = Pawn->CharacterMovement)
        {
            Play.Move = Move;
            Play.MoveIndex = Move->Index;
            Play.bMoveActive = Move->IsActive();
            Play.bMoveTick = Move->IsComponentTickEnabled();
            Move->SetComponentTickEnabled(false);
            Move->Deactivate();
        }
        return true;
    }

    const Session* SessionAt(const Recording& T, float Time)
    {
        for (const Session& S : T.Sessions)
            if (Time >= S.Times.front() && Time <= S.Times.back())
                return &S;
        return nullptr;
    }

    ACharacter* LiveCharacter(APawn* P)
    {
        return P && P->IsA(ACharacter::StaticClass()) && Alive(P, P->Index) ? static_cast<ACharacter*>(P) : nullptr;
    }

    // The replay's copy of the player who recorded the track: the same PlayerId; failing that, the
    // character standing where this skating started (the replay has no positions while skating, so its
    // copy of the player waits there), within 3 m.
    ACharacter* FindPlayer(UWorld* World, int32 PlayerId, const Session& S)
    {
        if (PlayerId >= 0 && World->GameState)
        {
            const TArray<APlayerState*>& Players = World->GameState->PlayerArray;
            for (int i = 0; i < Players.Num(); i++)
                if (APlayerState* PS = Players[i]; PS && PS->PlayerId == PlayerId)
                    if (ACharacter* C = LiveCharacter(PS->PawnPrivate))
                        return C;
        }
        TArray<AActor*> All;
        UGameplayStatics::GetAllActorsOfClass(World, ACharacter::StaticClass(), &All);
        ACharacter* Nearest = nullptr;
        double Best = 300.0 * 300.0;
        for (int i = 0; i < All.Num(); i++)
        {
            ACharacter* C = LiveCharacter(static_cast<APawn*>(All[i]));
            if (!C) continue;
            if (PlayerId >= 0 && C->PlayerState && C->PlayerState->PlayerId == PlayerId)
                return C;
            const FVector At = C->K2_GetActorLocation();
            const double Dx = At.X - S.Where[0], Dy = At.Y - S.Where[1], Dz = At.Z - S.Where[2];
            const double D = Dx * Dx + Dy * Dy + Dz * Dz;
            if (D < Best) { Best = D; Nearest = C; }
        }
        return Nearest;
    }

    // The pose at Time, between the two samples around it, on the character.
    void ApplySample(const Session& S, float Time)
    {
        const size_t N = S.Times.size();
        size_t I1 = size_t(std::upper_bound(S.Times.begin(), S.Times.end(), Time) - S.Times.begin());
        const size_t I0 = I1 ? I1 - 1 : 0;
        if (I1 >= N) I1 = N - 1;
        const float T0 = S.Times[I0], T1 = S.Times[I1];
        const double A = (I1 != I0 && T1 > T0) ? std::clamp(double(Time - T0) / double(T1 - T0), 0.0, 1.0) : 0.0;
        const int16_t* Q0 = &S.Values[I0 * S.K];
        const int16_t* Q1 = &S.Values[I1 * S.K];
        const float* W0 = &S.Where[I0 * 3];
        const float* W1 = &S.Where[I1 * 3];
        auto Mix = [&](double X, double Y) { return X + (Y - X) * A; };

        const double Yaw0 = Q0[0] * 180.0 / 32767.0, Yaw1 = Q1[0] * 180.0 / 32767.0;
        const FVector At{ Mix(W0[0], W1[0]), Mix(W0[1], W1[1]), Mix(W0[2], W1[2]) };
        const FRotator Facing{ 0.0, Yaw0 + std::remainder(Yaw1 - Yaw0, 360.0) * A, 0.0 };
        // A normal move, as while skating (Client.cpp), unless the replay was moved to another moment.
        const double Jx = At.X - Play.LastAt.X, Jy = At.Y - Play.LastAt.Y, Jz = At.Z - Play.LastAt.Z;
        const bool bJumped = Jx * Jx + Jy * Jy + Jz * Jz > 1000.0 * 1000.0;
        Play.LastAt = At;
        Play.Pawn->K2_SetActorLocationAndRotation(At, Facing, false, nullptr, bJumped || !Avatar::OutfitPhysicsOn());

        const size_t Near = A < 0.5 ? I0 : I1;   // per-sample settings: the nearer sample's
        const double BodyScale = Near < S.Scales.size() ? double(S.Scales[Near]) : 1.0;
        Play.Bones.resize(size_t(S.Bones));
        Play.Pieces.resize(size_t(S.Pieces));
        for (int j = 0; j < S.Bones + S.Pieces; j++)
        {
            const size_t B = size_t(1 + 7 * j);
            FTransform& X = j < S.Bones ? Play.Bones[size_t(j)] : Play.Pieces[size_t(j - S.Bones)];
            X.Translation = FVector{ Mix(W0[0] + Q0[B] * PosUnit, W1[0] + Q1[B] * PosUnit),
                                     Mix(W0[1] + Q0[B + 1] * PosUnit, W1[1] + Q1[B + 1] * PosUnit),
                                     Mix(W0[2] + Q0[B + 2] * PosUnit, W1[2] + Q1[B + 2] * PosUnit) };
            double R0[4], R1[4], Dot = 0;
            for (int i = 0; i < 4; i++)
            {
                R0[i] = Q0[B + 3 + size_t(i)] / 32767.0;
                R1[i] = Q1[B + 3 + size_t(i)] / 32767.0;
                Dot += R0[i] * R1[i];
            }
            double R[4], L = 0;
            for (int i = 0; i < 4; i++)
            {
                R[i] = Mix(R0[i], Dot < 0 ? -R1[i] : R1[i]);
                L += R[i] * R[i];
            }
            L = std::sqrt(L);
            if (L < 1e-6) { R[0] = R[1] = R[2] = 0; R[3] = 1; L = 1; }
            X.Rotation.X = R[0] / L;
            X.Rotation.Y = R[1] / L;
            X.Rotation.Z = R[2] / L;
            X.Rotation.W = R[3] / L;
            const double Sc = j < S.Bones ? BodyScale : 1.0;   // the board is never scaled
            X.Scale3D = FVector{ Sc, Sc, Sc };
        }
        const uint8_t Flags = S.Flags[Near];
        Avatar::ApplyReplay(Play.Pawn, Play.Bones.data(), S.Bones, Play.Pieces.data(), S.Pieces, (Flags & 1) != 0, (Flags & 2) != 0);
        HideHeldItem();
    }

    // ---- the object dropper's objects ----

    // Which piece an object was at Time and where; false: it wasn't there.
    bool ObjectAt(const ObjectStory& O, float Time, uint32_t& Piece, FVector& At, DropperWorld::Quat& Turn)
    {
        const auto Next = std::upper_bound(O.Keys.begin(), O.Keys.end(), Time, [](float T, const ObjectKey& K) { return T < K.Time; });
        if (Next == O.Keys.begin() || !(Next - 1)->bThere) return false;
        const ObjectKey& A = *(Next - 1);
        Piece = A.Piece;
        At = A.At;
        Turn = A.Turn;
        if (Next == O.Keys.end() || !Next->bThere || Next->Piece != A.Piece) return true;
        // On its way to where it was a sample later. (One that rested until then leaves only now.)
        const ObjectKey& B = *Next;
        const float From = std::max(A.Time, B.Time - 2.f * SampleInterval);
        const double Dx = B.At.X - A.At.X, Dy = B.At.Y - A.At.Y, Dz = B.At.Z - A.At.Z;
        if (Time <= From || Dx * Dx + Dy * Dy + Dz * Dz > 300.0 * 300.0) return true;   // (put somewhere else at once: no slide)
        const double F = double(Time - From) / double(B.Time - From);
        At = FVector{ A.At.X + Dx * F, A.At.Y + Dy * F, A.At.Z + Dz * F };
        const double Sign = A.Turn.X * B.Turn.X + A.Turn.Y * B.Turn.Y + A.Turn.Z * B.Turn.Z + A.Turn.W * B.Turn.W < 0 ? -1.0 : 1.0;
        DropperWorld::Quat Q{ A.Turn.X + (Sign * B.Turn.X - A.Turn.X) * F, A.Turn.Y + (Sign * B.Turn.Y - A.Turn.Y) * F,
                              A.Turn.Z + (Sign * B.Turn.Z - A.Turn.Z) * F, A.Turn.W + (Sign * B.Turn.W - A.Turn.W) * F };
        const double L = std::sqrt(Q.X * Q.X + Q.Y * Q.Y + Q.Z * Q.Z + Q.W * Q.W);
        if (L > 1e-6) Turn = { Q.X / L, Q.Y / L, Q.Z / L, Q.W / L };
        return true;
    }

    void TakeOut(ShownObject& S)
    {
        if (S.Handle)
        {
            DropperWorld::IsShown(S.Handle);   // (an actor the replay already destroyed is not touched)
            DropperWorld::Remove(S.Handle);
        }
        S = {};
    }

    // bTouch false: the replay's world is gone, and the objects with it.
    void StopObjects(bool bTouch)
    {
        if (bTouch)
            for (ShownObject& S : Play.Objects) TakeOut(S);
        Play.Objects.clear();
        DropperWorld::Forget();
    }

    // The objects as they were at the replay's time: put in, moved and taken out as in the match. A jump destroys
    // what is in the replay's world: they are then put in again, the nearest first, a few each frame (a big ramp
    // takes a while to make).
    void TickObjects(UWorld* World)
    {
        if (!Play.bClock || !Play.Track || Play.Track->Objects.empty()) return;
        const Recording& T = *Play.Track;
        if (Play.Objects.size() != T.Objects.size()) Play.Objects.assign(T.Objects.size(), {});
        const ULONGLONG Now = GetTickCount64();
        const bool bCheck = Now - Play.ObjectsCheckedAt >= 200;
        if (bCheck) Play.ObjectsCheckedAt = Now;
        APlayerController* PC = GetLocalController(World);
        const FVector Eye = PC && PC->PlayerCameraManager ? PC->PlayerCameraManager->GetCameraLocation() : FVector{};

        struct Want { double Far; size_t Index; uint32_t Piece; FVector At; DropperWorld::Quat Turn; };
        std::vector<Want> Missing;
        size_t There = 0;
        for (size_t i = 0; i < Play.Objects.size(); i++)
        {
            ShownObject& S = Play.Objects[i];
            uint32_t Piece = 0;
            FVector At{};
            DropperWorld::Quat Turn;
            if (!ObjectAt(T.Objects[i], Play.NowTime, Piece, At, Turn))
            {
                TakeOut(S);
                continue;
            }
            const bool bMoved = S.Handle && (At.X != S.At.X || At.Y != S.At.Y || At.Z != S.At.Z ||
                                             Turn.X != S.Turn.X || Turn.Y != S.Turn.Y || Turn.Z != S.Turn.Z || Turn.W != S.Turn.W);
            if (S.Handle && (S.Piece != Piece || ((bCheck || bMoved || S.MovedAt) && !DropperWorld::IsShown(S.Handle))))
                TakeOut(S);
            if (!S.Handle)
            {
                const double Dx = At.X - Eye.X, Dy = At.Y - Eye.Y, Dz = At.Z - Eye.Z;
                if (S.Tries < 5 && Now >= S.TryAt) Missing.push_back({ Dx * Dx + Dy * Dy + Dz * Dz, i, Piece, At, Turn });
                continue;
            }
            There++;
            if (bMoved)
            {
                S.At = At;
                S.Turn = Turn;
                S.MovedAt = Now;
            }
            if (S.MovedAt)
            {
                const bool bMoving = Now - S.MovedAt < 250;
                DropperWorld::ApplyPhysicsPose(S.Handle, At, Turn, bMoving);
                if (!bMoving) S.MovedAt = 0;
            }
        }
        if (Missing.empty()) return;

        std::sort(Missing.begin(), Missing.end(), [](const Want& A, const Want& B) { return A.Far < B.Far; });
        LARGE_INTEGER F, T0, T1;
        QueryPerformanceFrequency(&F);
        QueryPerformanceCounter(&T0);
        size_t Done = 0;
        for (const Want& W : Missing)
        {
            ShownObject& S = Play.Objects[W.Index];
            S.Piece = W.Piece;
            S.At = W.At;
            S.Turn = W.Turn;
            S.Handle = DropperWorld::Add(World, T.ObjectIds[W.Piece], W.At, W.Turn);
            if (S.Handle && DropperWorld::IsShown(S.Handle))
            {
                S.Tries = 0;
                There++;
            }
            else   // no such piece here, or no actor for it
            {
                if (S.Handle) DropperWorld::Remove(S.Handle);
                S.Handle = 0;
                S.Tries++;
                S.TryAt = Now + 1000;
            }
            Done++;
            QueryPerformanceCounter(&T1);
            if (double(T1.QuadPart - T0.QuadPart) * 1000.0 / double(F.QuadPart) > 8.0) break;
        }
        static int Logged = 0;
        if (Done == Missing.size() && Logged++ < 40)
            Log("[replay] %zu object(s) from the object dropper in the replay at %.1f s", There, double(Play.NowTime));
    }

    // ---- the recorded skate HUD ----

    // Nothing to see: no trick, no line running, no bail, no menu.
    bool HudEmpty(const Hud::Frame& F)
    {
        return !(F.Flags & (Hud::FrameSequenceActive | Hud::FrameHomActive | Hud::FrameMarkerMenu | Hud::FrameOverlay)) &&
               F.Sequence <= 0.f && F.LineSeconds <= 0.f && F.MarkerProgress <= 0.f;
    }

    // The HUD from where it is to To, through everything recorded in between.
    void RunHud(const Session& S, float To)
    {
        auto& H = Play.Hud;
        while (H.Next < S.HudLog.size() && S.HudLog[H.Next].Time <= To)
        {
            const HudRecord& R = S.HudLog[H.Next++];
            if (R.bEvent)
            {
                Hud::ReplayEvent(R.Kind, S.HudTexts[R.Index]);
                continue;
            }
            H.Frame = S.HudFrames[R.Index];
            Hud::ReplayStep(&H.Frame, std::max(0.f, R.Time - H.Time));
            H.Time = std::max(H.Time, R.Time);
        }
        if (To > H.Time) Hud::ReplayStep(&H.Frame, To - H.Time);
        H.Time = To;
    }

    // The HUD as it was at Time (after a jump, or when it is switched on): played quickly from the last
    // moment it was empty, so the display has every trick of a line still going.
    void SeekHud(const Session& S, float Time)
    {
        Hud::ReplayReset();
        float Start = S.Times.front(), EmptyFrom = Start;
        bool bEmpty = true;
        for (const HudRecord& R : S.HudLog)
        {
            if (R.Time > Time) break;
            if (R.bEvent) continue;
            const bool bNow = HudEmpty(S.HudFrames[R.Index]);
            if (!bNow && bEmpty && R.Time - EmptyFrom >= 2.5f) Start = R.Time - 0.1f;
            if (bNow && !bEmpty) EmptyFrom = R.Time;
            bEmpty = bNow;
        }
        if (bEmpty && Time - EmptyFrom >= 4.f) Start = Time;   // whatever was there has left the screen
        Start = std::clamp(Start, std::min(S.Times.front(), Time), Time);
        Start = std::max(Start, Time - 90.f);
        auto& H = Play.Hud;
        H.Frame = {};
        H.Next = 0;
        while (H.Next < S.HudLog.size() && S.HudLog[H.Next].Time <= Start)
        {
            if (!S.HudLog[H.Next].bEvent) H.Frame = S.HudFrames[S.HudLog[H.Next].Index];
            H.Next++;
        }
        H.Time = Start;
        Hud::ReplayStep(&H.Frame, 0.f);
        for (float T = Start; T < Time;)
        {
            T = std::min(T + 1.f / 30.f, Time);
            RunHud(S, T);
        }
    }

    // The Hall of Meat x-ray's bones at Time (between its two samples).
    void ShowXray(const Session& S, float Time)
    {
        size_t I1 = size_t(std::upper_bound(S.Xray.begin(), S.Xray.end(), Time, [](float T, const XraySample& X) { return T < X.Time; }) - S.Xray.begin());
        const XraySample* A = I1 ? &S.Xray[I1 - 1] : nullptr;
        if (!A || A->Bones <= 0 || Time - A->Time > 0.25f || S.XrayPivots.size() != size_t(A->Bones) * 3)
        {
            Hud::ReplayXray(nullptr, 0);
            return;
        }
        const XraySample* B = I1 < S.Xray.size() ? &S.Xray[I1] : A;
        if (B->Bones != A->Bones || B->Time - A->Time > 0.25f) B = A;
        const double F = B->Time > A->Time ? std::clamp(double(Time - A->Time) / double(B->Time - A->Time), 0.0, 1.0) : 0.0;
        Play.Skin.resize(size_t(A->Bones) * 16);
        for (int i = 0; i < A->Bones; i++)
        {
            const int16_t* Qa = &S.XrayValues[A->At + size_t(i) * 7];
            const int16_t* Qb = &S.XrayValues[B->At + size_t(i) * 7];
            double P[3], R[4], Dot = 0, L = 0;
            for (int k = 0; k < 3; k++)
            {
                const double Pa = A->Where[k] + Qa[k] * PosUnit, Pb = B->Where[k] + Qb[k] * PosUnit;
                P[k] = Pa + (Pb - Pa) * F;
            }
            for (int k = 0; k < 4; k++) Dot += double(Qa[3 + k]) * Qb[3 + k];
            for (int k = 0; k < 4; k++)
            {
                const double Ra = Qa[3 + k] / 32767.0, Rb = (Dot < 0 ? -Qb[3 + k] : Qb[3 + k]) / 32767.0;
                R[k] = Ra + (Rb - Ra) * F;
                L += R[k] * R[k];
            }
            L = std::sqrt(L);
            if (L < 1e-6) { R[0] = R[1] = R[2] = 0; R[3] = L = 1; }
            FQuat Q{};
            Q.X = R[0] / L; Q.Y = R[1] / L; Q.Z = R[2] / L; Q.W = R[3] / L;
            Mat4 M = MatrixFromQuat(Q);
            const Vec3 Pivot{ S.XrayPivots[size_t(i) * 3], S.XrayPivots[size_t(i) * 3 + 1], S.XrayPivots[size_t(i) * 3 + 2] };
            const Vec3 Turned = M.TransformVector(Pivot);
            M.SetTranslation({ float(P[0]) - Turned.X, float(P[1]) - Turned.Y, float(P[2]) - Turned.Z });
            memcpy(&Play.Skin[size_t(i) * 16], M.M, sizeof(M.M));
        }
        Hud::ReplayXray(Play.Skin.data(), A->Bones);
    }

    void StopHud()
    {
        Hud::ReplayStop();
        Play.Hud = {};
    }

    // Key 9 and the recorded HUD at the replay's time; pausing holds it, jumps rebuild it.
    void TickHud()
    {
        if (ShowHud < 0) ShowHud = ReadSetting("replay_hud", 0) ? 1 : 0;
        const bool bKey = KeyBinds::PressedNow(KeyBinds::ReplayHud);
        if (bKey && !Play.bHudKeyWasDown)
        {
            ShowHud = ShowHud ? 0 : 1;
            Client::SaveModSetting("replay_hud", ShowHud);
            bool bSaved = false;
            if (Play.Track)
                for (const Session& S : Play.Track->Sessions) bSaved |= !S.HudLog.empty();
            Hud::Notice(!ShowHud ? L"SKATE HUD: OFF" : bSaved ? L"SKATE HUD: ON"
                : Play.Track ? L"SKATE HUD: ON (THIS REPLAY WAS SAVED WITHOUT ONE)" : L"SKATE HUD: ON (NO SKATING SAVED WITH THIS REPLAY)");
            Log("[replay] skate HUD %s", ShowHud ? "on" : "off");
        }
        Play.bHudKeyWasDown = bKey;

        auto& H = Play.Hud;
        if (!ShowHud || !Play.bClock)
        {
            if (H.bOn) StopHud();
            return;
        }
        const Session* S = Play.Now && !Play.Now->HudLog.empty() ? Play.Now : nullptr;
        // (A clock that slips back a little is not a jump: the display just holds.)
        const bool bSlip = H.bOn && Play.NowTime < H.Time && H.Time - Play.NowTime < 0.25f;
        const float Time = bSlip ? H.Time : Play.NowTime;
        const bool bJump = !H.bOn || Time < H.Time || Time - H.Time > 1.5f;
        if (S && S == H.S && !bJump)
            RunHud(*S, Time);
        else if (S && !bJump && !H.S && Time - S->Times.front() < 1.f)
        {
            // Skate mode starts here: the display starts empty.
            H.Next = 0;
            H.Frame = {};
            Hud::ReplayStep(&H.Frame, 0.f);
            RunHud(*S, Time);
        }
        else if (S)
            SeekHud(*S, Time);
        else if (bJump)
            Hud::ReplayReset();
        else if (Time > H.Time)
            Hud::ReplayStep(nullptr, Time - H.Time);   // skate mode is off: the display leaves
        H.bOn = true;
        H.S = S;
        H.Time = Time;
        if (S) ShowXray(*S, Time);
        else Hud::ReplayXray(nullptr, 0);
    }

    // ---- the recorded skate sounds ----

    // Where the replay's camera hears from, in Skate 3's space: metres, the second number is the height.
    struct Ears { float Rows[4][3]; };   // right, up, forward, position
    Ears EarsNow(UWorld* World)
    {
        static Ears E{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 0, 0, 0 } } };
        APlayerController* PC = GetLocalController(World);
        if (!PC || !PC->PlayerCameraManager) return E;
        const FVector At = PC->PlayerCameraManager->GetCameraLocation();
        const FRotator Turn = PC->PlayerCameraManager->GetCameraRotation();
        const double Rad = 3.14159265358979 / 180.0;
        const double Sp = std::sin(Turn.Pitch * Rad), Cp = std::cos(Turn.Pitch * Rad), Sy = std::sin(Turn.Yaw * Rad), Cy = std::cos(Turn.Yaw * Rad);
        const double Sr = std::sin(Turn.Roll * Rad), Cr = std::cos(Turn.Roll * Rad);
        const double F[3] = { Cp * Cy, Sp, Cp * Sy }, U[3] = { -(Cr * Sp * Cy + Sr * Sy), Cr * Cp, Cy * Sr - Cr * Sp * Sy }, P[3] = { At.X / 100.0, At.Z / 100.0, At.Y / 100.0 };
        for (int i = 0; i < 3; i++)
        {
            const int j = (i + 1) % 3, k = (i + 2) % 3;
            E.Rows[0][i] = float(U[j] * F[k] - U[k] * F[j]);
            E.Rows[1][i] = float(U[i]);
            E.Rows[2][i] = float(F[i]);
            E.Rows[3][i] = float(P[i]);
        }
        return E;
    }

    // One recorded moment: its update of the sound program, and the skate screens' sounds.
    void HearSound(const Session& S, size_t Index, const Ears& E)
    {
        const SoundRecord& R = S.Sounds[Index];
        const SoundState& X = S.SoundStates[R.State];
        if (R.bUpdate) SkaterSound::Play(X.Skater, X.Multiplier, X.HallOfMeat != 0, E.Rows);
        const char* Names[16];
        Audio::Cues C{ X.Multiplier, Names, 0 };
        for (int i = 0; i < R.FeCount && i < 16; i++) Names[C.FeCount++] = S.SoundNames[size_t(R.Fe) + size_t(i)].c_str();
        Audio::Update(C);
    }

    // Joins the skating in its middle: what is going on at that moment fades in.
    void JoinSound(const Session& S, size_t Index, const Ears& E)
    {
        const SoundState& X = S.SoundStates[S.Sounds[Index].State];
        Audio::StartReplay(true, X.Multiplier);
        for (int i = 0; i < 4; i++) SkaterSound::Play(X.Skater, X.Multiplier, X.HallOfMeat != 0, E.Rows);   // (run unheard: SkaterSound.cpp)
    }

    // Skate 3's program makes sounds quieter with distance by itself. This only ends the ones that have no
    // place (wind, clothes) when the replay's camera is nowhere near: from 40 m, none from 120 m.
    float NearnessAt(UWorld* World, const Session& S, float Time)
    {
        APlayerController* PC = GetLocalController(World);
        if (!PC || !PC->PlayerCameraManager) return 1.f;
        const FVector Eye = PC->PlayerCameraManager->GetCameraLocation();
        const size_t After = size_t(std::upper_bound(S.Times.begin(), S.Times.end(), Time) - S.Times.begin());
        const float* W = &S.Where[(After ? After - 1 : 0) * 3];
        const double Dx = Eye.X - W[0], Dy = Eye.Y - W[1], Dz = Eye.Z - W[2];
        const double Metres = std::sqrt(Dx * Dx + Dy * Dy + Dz * Dz) / 100.0;
        return float(std::clamp((120.0 - Metres) / 80.0, 0.0, 1.0));
    }

    void StopSound()
    {
        if (Play.Sound.bOn) Audio::Stop();
        Play.Sound = {};
    }

    // The sounds at the replay's time. They run in real time (slow motion slows what happens, not the
    // sounds), hold while the replay is paused, and a jump only brings in what goes on at its new place.
    void TickSound(UWorld* World)
    {
        auto& H = Play.Sound;
        const Session* S = Play.bClock && Play.Now && !Play.Now->Sounds.empty() && Audio::Ready() ? Play.Now : nullptr;
        if (!S)
        {
            StopSound();
            return;
        }
        const Ears E = EarsNow(World);
        const ULONGLONG Now = GetTickCount64();
        const float Time = Play.NowTime, Passed = Time - H.Time;
        if (!H.bOn || S != H.S || Passed < -0.25f || Passed > 0.5f)
        {
            // Searched through while paused, or wound on very fast: silent until it plays on.
            const bool bJumping = H.bOn && (H.bHeld || Now - H.JumpedAt < 300);
            StopSound();
            H.bOn = true;
            H.S = S;
            H.Time = Time;
            H.MovedAt = H.JumpedAt = Now;
            H.Next = size_t(std::upper_bound(S->Sounds.begin(), S->Sounds.end(), Time, [](float T, const SoundRecord& R) { return T < R.Time; }) - S->Sounds.begin());
            if (bJumping)
                H.bHeld = true;
            else if (Time - S->Sounds.front().Time < 0.25f)
            {
                Audio::StartReplay(false, 1.f);   // skate mode starts here: everything from its first moment
                H.Next = 0;
                Log("[replay] skate sounds from the start of the skating, %.1f s", double(Time));
            }
            else
            {
                JoinSound(*S, H.Next - 1, E);
                Log("[replay] skate sounds from %.1f s", double(Time));
            }
        }
        else if (Passed > 0.f)
        {
            if (H.bHeld)   // plays on
            {
                H.bHeld = false;
                if (H.Next) JoinSound(*S, H.Next - 1, E);
                else Audio::StartReplay(false, 1.f);
            }
            H.Time = Time;
            H.MovedAt = Now;
        }
        else if (!H.bHeld && Now - H.MovedAt > 100)
        {
            H.bHeld = true;
            Audio::Stop();
        }
        Audio::SetNearness(NearnessAt(World, *S, Time));

        for (; H.Next < S->Sounds.size() && S->Sounds[H.Next].Time <= H.Time; H.Next++) HearSound(*S, H.Next, E);
    }

    void StartLoad(const std::wstring& Name)
    {
        auto* Job = new LoadJob{ Name, DemosFolder(), ++NextGeneration };
        Play.Generation = Job->Generation;
        if (HANDLE H = CreateThread(nullptr, 0, LoadThread, Job, 0, nullptr))
            CloseHandle(H);
        else
        {
            delete Job;
            Play.Generation = 0;
            Log("[replay] could not start loading the skate track");
        }
    }
}

// This frame into the open track, at the replay's time.
static void RecordAt(float Time, const FVector& Location, float Yaw)
{
    const FTransform* Bones = nullptr;
    const FTransform* Pieces = nullptr;
    int BoneCount = 0, PieceCount = 0;
    bool bPosed = false, bWrap = false;
    if (!Avatar::Snapshot(Bones, BoneCount, Pieces, PieceCount, bPosed, bWrap) || BoneCount > 255 || PieceCount > 255)
        return;
    if (Rec.bSession && (BoneCount != Rec.Bones || PieceCount != Rec.Pieces))
        ReplayTrack::EndSession();
    if (!Rec.bSession)
        BeginSession(Time, BoneCount, PieceCount);
    Rec.bFrame = true;
    Rec.FrameTime = Time;
    WriteHud(Time);
    if (Rec.LastTime >= 0.f && Time >= Rec.LastTime && Time - Rec.LastTime < SampleInterval - 0.002f)
        return;
    WriteSample(Time, Location, Yaw, Bones, Pieces, bPosed, bWrap);
    WriteXray(Time, Location);
    WriteObjects(Time);
    FlushPending(false);
}

void ReplayTrack::RecordFrame(UWorld* World, ACharacter* Character, const FVector& Location, float Yaw)
{
    Rec.bFrame = false;
    UReplaySubsystem* Subsystem = Replays(World, Rec.Cache);
    if (!Subsystem || !Subsystem->IsRecording())
    {
        StopRecording();
        Hud::TakeEvents(Rec.Events);   // nobody records them
        return;
    }
    const float Time = Subsystem->GetReplayCurrentTime();
    const ULONGLONG Now = GetTickCount64();
    if (!Rec.bOpen || Now - Rec.NameCheckedAt >= 2000)
    {
        Rec.NameCheckedAt = Now;
        const std::wstring Active = BaseName(Subsystem->GetActiveReplayName().ToWString());
        if (Rec.bOpen && !Active.empty() && !Rec.Active.empty() && Active != Rec.Active)
            StopRecording();   // the game moved on to another replay
        if (!Rec.bOpen)
        {
            const long long NowTicks = LocalNowTicks();
            OpenTrack(Active, NowTicks > 0 ? NowTicks - std::llround(double(Time) * double(TicksPerSecond)) : 0, Character);
        }
        else if (Rec.Active.empty() && !Active.empty())
        {
            Rec.Active = Active;
            Log("[replay] the replay being recorded is now named %s (its skate track keeps its first name)", Narrow(Active).c_str());
        }
    }

    RecordAt(Time, Location, Yaw);
}

// One 'A' record: an update of the sound program (State, or null) and the skate screens' sounds of this frame.
static void WriteSound(const SoundState* State, const Audio::Cues& C, int FeCount)
{
    std::string& S = Rec.Pending;
    S.push_back('A');
    Put(S, Rec.FrameTime);
    Put(S, uint8_t((State ? 1 : 0) | (FeCount > 0 ? 4 : 0)));
    if (State)
    {
        Put(S, uint16_t(sizeof(*State)));
        const char* A = reinterpret_cast<const char*>(State);
        char* B = reinterpret_cast<char*>(&Rec.Sound);
        for (size_t i = 0; i < sizeof(*State); i++) { S.push_back(char(A[i] ^ B[i])); B[i] = A[i]; }
    }
    if (FeCount > 0)
    {
        Put(S, uint8_t(FeCount));
        for (int i = 0; i < FeCount; i++)
        {
            const std::string N = std::string(C.Fe[i] ? C.Fe[i] : "").substr(0, 255);
            Put(S, uint8_t(N.size()));
            PutBytes(S, N.data(), N.size());
        }
    }
}

void ReplayTrack::RecordSound(const Audio::Cues& C)
{
    if (!Rec.bFrame || !Rec.bSession)
        return;
    Rec.bFrame = false;
    int FeCount = std::clamp(C.FeCount, 0, 16);
    SoundState Now;
    Now.Multiplier = C.Multiplier;
    Now.Layout = SoundLayout;
    bool bMeat = false;
    while (SkaterSound::Take(Now.Skater, bMeat))
    {
        Now.HallOfMeat = bMeat ? 1 : 0;
        WriteSound(&Now, C, FeCount);
        FeCount = 0;
    }
    if (FeCount > 0) WriteSound(nullptr, C, FeCount);
}

void ReplayTrack::EndSession()
{
    if (!Rec.bSession)
        return;
    Hud::TakeEvents(Rec.Events);   // the last frame's, not to turn up in the next session
    WriteObjects(Rec.FrameTime);   // (an object dropper still open was closed: what was carried is back in its place or gone)
    Rec.Pending.push_back('E');
    Put(Rec.Pending, Rec.LastTime >= 0.f ? Rec.LastTime : Rec.SessionTime);
    Rec.bSession = false;
    Log("[replay] skating saved for the replay: %d samples, %.1f s", Rec.Samples,
        Rec.LastTime >= 0.f ? double(Rec.LastTime - Rec.SessionTime) : 0.0);
    FlushPending(true);
}

void ReplayTrack::StopRecording()
{
    if (!Rec.bOpen)
        return;
    EndSession();
    FlushPending(true);
    Send(WriteCommand{ WriteCommand::Close });
    Log("[replay] the replay recording ended: skate track closed");
    Rec.bOpen = false;
    Rec.Active.clear();
}

// The recorded body and board on the replay's player; leaves this frame's replay time for the HUD.
static void PlaybackPose(UWorld* World)
{
    Play.bClock = false;
    Play.Now = nullptr;
    if (World != Play.World)
    {
        // Another world (another replay, or the same one started over): the old one's objects are gone.
        StopPosing(false);
        StopObjects(false);
        StopHud();
        StopSound();
        Play.World = World;
        Play.Name.clear();
        Play.NameCheckedAt = 0;
        Play.bNoNameLogged = false;
        Play.Track.reset();
        Play.Generation = 0;
    }
    ReplayTrack::StopRecording();   // a match's track still open (watching right after the match): it is finished

    UReplaySubsystem* Subsystem = Replays(World, Play.Cache);
    if (!Subsystem)
        return;
    const ULONGLONG Now = GetTickCount64();
    if (!Play.NameCheckedAt || Now - Play.NameCheckedAt >= 1000)
    {
        Play.NameCheckedAt = Now;
        if (!Subsystem->IsPlaying())
        {
            StopPosing(true);
            return;
        }
        const std::wstring Name = BaseName(Subsystem->GetActiveReplayName().ToWString());
        if (Name.empty())
        {
            if (!Play.bNoNameLogged)
            {
                Play.bNoNameLogged = true;
                Log("[replay] the replay being watched has no name: its skate track can't be found");
            }
        }
        else if (Name != Play.Name)
        {
            StopPosing(true);
            StopObjects(true);
            StopHud();
            StopSound();
            Play.Name = Name;
            Play.Track.reset();
            StartLoad(Name);
        }
    }
    if (Play.Generation)
    {
        std::lock_guard<std::mutex> L(LoadLock);
        if (LoadedGeneration < Play.Generation)
            return;   // still loading
        Play.Track = Loaded;
        Play.Generation = 0;
        Log("[replay] watching %s: %s", Narrow(Play.Name).c_str(), LoadedNote.c_str());
        if (Play.Track && std::any_of(Play.Track->Sessions.begin(), Play.Track->Sessions.end(), [](const Session& S) { return !S.Sounds.empty(); }))
            Audio::Preload();   // the sound banks, if no match loaded them before (in the background)
    }
    if (!Play.Track)
        return;

    const float Time = Subsystem->GetReplayCurrentTime();
    const Session* S = SessionAt(*Play.Track, Time);
    Play.bClock = true;
    Play.NowTime = Time;
    Play.Now = S;
    if (!S)
    {
        if (Play.Pawn)
        {
            Log("[replay] skating ends at %.1f s", double(Time));
            StopPosing(true);
        }
        return;
    }
    if (Play.Pawn && !Alive(Play.Pawn, Play.PawnIndex))
        StopPosing(false);   // the replay rebuilt its characters (rewind): pose the new copy
    ACharacter* Pawn = Play.Pawn;
    if (!Pawn)
    {
        if (Now < Play.SearchAt)
            return;
        Play.SearchAt = Now + 500;
        Pawn = FindPlayer(World, Play.Track->PlayerId, *S);
        if (!Pawn)
            return;
    }
    // After a jump the replay makes a new character, which first stands there on a plain base body. Its own
    // one, with other bones, comes with its outfit: the skater has to be set up again on that.
    const bool bNewBody = Pawn == Play.Pawn && Avatar::BodyChanged(Pawn);
    if (Pawn != Play.Pawn || S != Play.Shown || bNewBody)
    {
        StopPosing(true);
        if (!BeginPosing(Pawn, *S))
        {
            Play.SearchAt = Now + 2000;
            return;
        }
        Log("[replay] %s %s at %.1f s", bNewBody ? "the outfit's own body arrived: skating set up again on" : "showing skating on",
            Pawn->GetName().c_str(), double(Time));
    }
    ApplySample(*S, Time);
}

void ReplayTrack::PlaybackTick(UWorld* World, float DeltaSeconds)
{
    PlaybackPose(World);
    TickObjects(World);
    TickHud();
    TickSound(World);
}

void ReplayTrack::DrawHud(UCanvas* Canvas)
{
    Hud::DrawReplay(Canvas, Play.Hud.bOn);
}

void ReplayTrack::PlaybackStop()
{
    StopPosing(false);
    StopObjects(false);
    StopHud();
    StopSound();
    Play.bClock = false;
    Play.Now = nullptr;
    Play.World = nullptr;
    Play.Cache = {};
    Play.Name.clear();
    Play.NameCheckedAt = 0;
    Play.Track.reset();
    Play.Generation = 0;
}
