// See SkaterSound.h.
#include <Windows.h>
#include "SkaterSound.h"
#include "SkateSound.h"
#include "../EngineApi.h"
#include "../../../third_party/miniaudio/miniaudio.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

void Log(const char* Fmt, ...);

namespace SkaterSound
{
#ifdef SKATE_SILENT                                        // offline tests: what the speakers would get
    void (*TestOutput)(const float* Stereo, uint32_t Frames) = nullptr;
#endif
    namespace
    {
        constexpr uint32_t Rate = 48000, Block = SkateSound::BlockSamples;
        constexpr uint32_t RingSize = 4096;                // samples, a power of two
        constexpr uint32_t Ahead = 4 * Block;              // kept ready for the device: 21 ms
        constexpr float Step = float(Block) / float(Rate); // seconds of one block

        SkateSound::Player Program;
        ma_device Device;
        HANDLE Wake = nullptr;
        std::atomic<bool> bReady{ false }, bSounding{ false };
        std::atomic<float> Volume{ 1.f };

        // Orders for the thread, and what goes in and out besides the engine's ticks.
        enum class Source { Nobody, Live, Replay };
        struct Order { Source From = Source::Nobody; bool bJoin = false; SkEngine* Engine = nullptr; uint32_t Number = 0; };
        struct Heard { Record R; float Multiplier, Camera[4][3]; bool bHallOfMeat; };
        struct Kept { Record R; bool bHallOfMeat; };
        std::mutex Lock;
        Order Wanted;
        std::deque<Heard> Recorded;                        // replay: updates to play
        std::deque<Kept> Made;                             // live: updates for the replay recorder
        Stats Count;
        double BusySeconds = 0;
        LONGLONG CountedSince = 0;

        // Finished sound: written by the thread, read by the device.
        float Ring[RingSize * 2];
        std::atomic<uint32_t> Written{ 0 }, ReadTo{ 0 };
        std::atomic<int> Gaps{ 0 };

        LONGLONG Now() { LARGE_INTEGER T; QueryPerformanceCounter(&T); return T.QuadPart; }
        double Seconds(LONGLONG Ticks) { static const double F = [] { LARGE_INTEGER X; QueryPerformanceFrequency(&X); return double(X.QuadPart); }(); return double(Ticks) / F; }

        void Output(ma_device*, void* Out, const void*, ma_uint32 Frames)
        {
            static float Gain = 0.f;                       // the gain at the end of the last buffer
            float* F = static_cast<float*>(Out);
            const uint32_t R = ReadTo.load(std::memory_order_relaxed), N = std::min<uint32_t>(Frames, Written.load(std::memory_order_acquire) - R);
            const float Target = Volume.load(std::memory_order_relaxed), Slope = Frames ? (Target - Gain) / float(Frames) : 0.f;
            for (uint32_t i = 0; i < Frames; i++)
            {
                Gain += Slope;
                const uint32_t At = (R + i) % RingSize * 2;
                F[2 * i] = i < N ? std::clamp(Ring[At] * Gain, -1.f, 1.f) : 0.f;
                F[2 * i + 1] = i < N ? std::clamp(Ring[At + 1] * Gain, -1.f, 1.f) : 0.f;
            }
            Gain = Target;
            ReadTo.store(R + N, std::memory_order_release);
#ifdef SKATE_SILENT
            if (TestOutput) TestOutput(F, Frames);
#endif
            if (!bSounding.load(std::memory_order_relaxed)) return;
            if (N < Frames) Gaps.fetch_add(1, std::memory_order_relaxed);
            SetEvent(Wake);
        }

        // ---- the thread ----
        struct Thread
        {
            Order Now_;                                    // what it plays
            std::vector<SkSoundSlot> Slots;
            float Fade = 0.f;                              // 0 = silent
            bool bUsed = false;                            // the program is no longer in its start state
            static constexpr int Joining = 4;              // a replay joined in its middle: this many updates run unheard
            int JoinLeft = 0;                              // ... and so many are left
            int Opens = 0;
            LONGLONG LastInput = 0;
            float Buf[Block * SkateSound::Channels];

            // After a fault: from the saved start state again, a few times.
            bool Repair()
            {
                if (Program.IsOpen()) return true;
                Log("[sound] %s", Program.Error().c_str());
                { std::lock_guard<std::mutex> L(Lock); Count.Restarts++; }
                if (++Opens > 5 || !Program.Restart()) { Log("[sound] skate sounds are off for this session"); return false; }
                return true;
            }

            void Updated()
            {
                std::lock_guard<std::mutex> L(Lock);
                Count.Updates++;
                if (Now_.From != Source::Live) return;
                if (Made.size() >= 16) Made.pop_front();   // no replay is being recorded
                Made.emplace_back();
                memcpy(Made.back().R.data(), Program.Made(), Made.back().R.size());
                Made.back().bHallOfMeat = Program.Meat();
            }

            // Takes in what has happened; false: nothing has.
            bool Input()
            {
                bool bAny = false;
                if (Now_.From == Source::Live)
                {
                    static SkSound S;
                    while (Api.PopSound(Now_.Engine, &S))
                    {
                        bAny = true;
                        if (Slots.size() != S.count) { Slots.resize(S.count); Api.SoundLayout(Slots.data(), S.count); }
                        if (Program.Tick(Slots.data(), S.values, S.count)) Updated();
                    }
                }
                else if (Now_.From == Source::Replay)
                    for (;;)
                    {
                        Heard H;
                        {
                            std::lock_guard<std::mutex> L(Lock);
                            while (Recorded.size() > 8) Recorded.pop_front();   // a jam: only what is new still counts
                            if (Recorded.empty()) break;
                            H = Recorded.front();
                            Recorded.pop_front();
                        }
                        bAny = true;
                        Program.Listener(H.Camera);
                        if (Program.Frame(H.R.data(), H.Multiplier, H.bHallOfMeat)) Updated();
                        if (JoinLeft == Joining) Program.Settle();
                        if (JoinLeft > 0) { JoinLeft--; for (int k = 0; k < 6; k++) Program.Mix(Buf); }
                    }
                if (bAny) { LastInput = Now(); bUsed = true; }
                return bAny;
            }

            // Six channels to two, the standard way: centre and rear at -3 dB, no bass channel.
            void Write(float To)
            {
                const uint32_t W = Written.load(std::memory_order_relaxed);
                const float Slope = (To - Fade) / float(Block);
                for (uint32_t i = 0; i < Block; i++)
                {
                    Fade += Slope;
                    const float* X = Buf + i * SkateSound::Channels;
                    const uint32_t At = (W + i) % RingSize * 2;
                    Ring[At] = (X[0] + 0.70710678f * (X[2] + X[4])) * Fade;
                    Ring[At + 1] = (X[1] + 0.70710678f * (X[2] + X[5])) * Fade;
                }
                Fade = To;
                Written.store(W + Block, std::memory_order_release);
            }

            void Loop()
            {
                for (;;)
                {
                    const LONGLONG T0 = Now();
                    Order O;
                    { std::lock_guard<std::mutex> L(Lock); O = Wanted; }
                    const bool bNew = O.Number != Now_.Number;
                    if (bNew && Fade <= 0.f)               // the old sounds have faded out (or there were none)
                    {
                        bSounding = false;
                        // Every skating begins with the program as it is after its loading: nothing is left over from the
                        // last one, and a replay sounds like the skating it shows.
                        if (bUsed && Program.IsOpen()) Program.Restart();
                        bUsed = false;
                        if (!Repair()) return;
                        Now_ = O;
                        JoinLeft = O.bJoin ? Joining : 0;
                        LastInput = 0;
                        if (O.From == Source::Live)        // ticks kept from before this skating
                        {
                            static SkSound Old;
                            while (Api.PopSound(O.Engine, &Old)) {}
                        }
                        Log("[sound] %s", O.From == Source::Live ? "skating: Skate 3's sound program runs" : O.From == Source::Replay ? "replay: Skate 3's sound program runs" : "stopped");
                    }
                    const bool bEnding = O.Number != Now_.Number;
                    if (!bEnding) Input();
                    // No input for a while (the skater is frozen by a menu, the engine restarts): hold, without a sound.
                    const bool bHold = !LastInput || Seconds(Now() - LastInput) > (Now_.From == Source::Replay ? 0.6 : 0.15);
                    const bool bWant = !bEnding && !bHold && Now_.From != Source::Nobody && JoinLeft <= 0;
                    bSounding = bWant || Fade > 0.f;
                    while (Program.IsOpen() && (bWant || Fade > 0.f) && Written.load(std::memory_order_relaxed) - ReadTo.load(std::memory_order_acquire) < Ahead)
                    {
                        Program.Mix(Buf);
                        Write(bWant ? std::min(1.f, Fade + Step / 0.02f) : std::max(0.f, Fade - Step / 0.12f));
                    }
                    if (!Repair()) return;
                    const double Spent = Seconds(Now() - T0);
                    {
                        std::lock_guard<std::mutex> L(Lock);
                        BusySeconds += Spent;
                        Count.bRunning = bSounding;
                        if (bSounding) Count.WorstMs = std::max(Count.WorstMs, float(Spent * 1000.0));
                    }
                    const bool bIdle = !bSounding && !bEnding && Now_.From == Source::Nobody;
                    WaitForSingleObject(Wake, bIdle ? INFINITE : 10);
                }
            }
        };

        DWORD WINAPI Main(LPVOID)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            if (HMODULE Avrt = LoadLibraryW(L"avrt.dll"))  // Windows' own class for threads that make sound
                if (auto F = reinterpret_cast<HANDLE(WINAPI*)(LPCWSTR, LPDWORD)>(GetProcAddress(Avrt, "AvSetMmThreadCharacteristicsW")))
                {
                    DWORD Task = 0;
                    F(L"Audio", &Task);
                }
            static Thread T;
            __try { T.Loop(); }
            __except (EXCEPTION_EXECUTE_HANDLER) { Log("[sound] exception 0x%08X: skate sounds are off for this session", GetExceptionCode()); }
            bReady = bSounding = false;
            return 0;
        }

        void Give(Source From, bool bJoin, SkEngine* E)
        {
            if (!bReady) return;
            {
                std::lock_guard<std::mutex> L(Lock);
                Wanted = { From, bJoin, E, Wanted.Number + 1 };
                Recorded.clear();
                Made.clear();
            }
            SetEvent(Wake);
        }
    }

    bool Open(const wchar_t* StateFile)
    {
        if (bReady) return true;
        if (!SkateSound::Player::CanRun()) { Log("[sound] this processor lacks AVX2: no skate sounds"); return false; }
        const LONGLONG T = Now();
        if (!Program.Open(StateFile)) { Log("[sound] %s (skate-data\\sounds\\engine\\skate_sound.bin)", Program.Error().c_str()); return false; }
        ma_device_config C = ma_device_config_init(ma_device_type_playback);
        C.playback.format = ma_format_f32;
        C.playback.channels = 2;
        C.sampleRate = Rate;
        C.dataCallback = Output;
        Wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ma_context* Context = nullptr;
#ifdef SKATE_SILENT                                        // offline tests: never through the speakers
        static ma_context Null;
        const ma_backend Backend = ma_backend_null;
        if (ma_context_init(&Backend, 1, nullptr, &Null) != MA_SUCCESS) return false;
        Context = &Null;
#endif
        if (ma_device_init(Context, &C, &Device) != MA_SUCCESS || ma_device_start(&Device) != MA_SUCCESS) { Log("[sound] no sound device: no skate sounds"); return false; }
        CountedSince = Now();
        bReady = true;
        HANDLE H = CreateThread(nullptr, 1 << 20, Main, nullptr, 0, nullptr);
        if (!H) { bReady = false; return false; }
        CloseHandle(H);
        Log("[sound] Skate 3's own sound program is ready (%.0f ms)", Seconds(Now() - T) * 1000.0);
        return true;
    }

    bool Ready() { return bReady; }
    void StartLive(SkEngine* E) { if (E && Api.PopSound && Api.SoundLayout) Give(Source::Live, false, E); }
    void StartReplay(bool bJoin) { Give(Source::Replay, bJoin, nullptr); }
    void Stop()
    {
        { std::lock_guard<std::mutex> L(Lock); if (Wanted.From == Source::Nobody) return; }
        Give(Source::Nobody, false, nullptr);
    }

    void Play(const Record& R, float Multiplier, bool bHallOfMeat, const float Camera[4][3])
    {
        Heard H;
        H.R = R;
        H.Multiplier = Multiplier;
        H.bHallOfMeat = bHallOfMeat;
        memcpy(H.Camera, Camera, sizeof H.Camera);
        std::lock_guard<std::mutex> L(Lock);
        if (Wanted.From != Source::Replay) return;
        if (Recorded.size() >= 64) Recorded.pop_front();
        Recorded.push_back(H);
    }

    bool Take(Record& Out, bool& bHallOfMeat)
    {
        std::lock_guard<std::mutex> L(Lock);
        if (Made.empty()) return false;
        Out = Made.front().R;
        bHallOfMeat = Made.front().bHallOfMeat;
        Made.pop_front();
        return true;
    }

    void SetVolume(float Gain) { Volume = Gain; }

    Stats TakeStats()
    {
        std::lock_guard<std::mutex> L(Lock);
        Stats S = Count;
        const LONGLONG T = Now();
        const double Past = Seconds(T - CountedSince);
        S.Busy = Past > 0.0 ? float(BusySeconds / Past) : 0.f;
        S.Gaps = Gaps.exchange(0);
        Count = {};
        Count.bRunning = S.bRunning;
        BusySeconds = 0;
        CountedSince = T;
        return S;
    }
}
