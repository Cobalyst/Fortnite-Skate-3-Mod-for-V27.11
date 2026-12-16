#include "Audio.h"
#include "Common.h"

#include "../../third_party/miniaudio/miniaudio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// The sounds of the skater (board, wheels, rails, body, clothes, wind) are made by Skate 3's own sound program,
// see sound/SkaterSound.h: nothing about them is decided here. This file adds the sounds of the skate screens
// (multiplier, Hall of Meat, object dropper): single Skate 3 samples, listed in skate-data/sounds/sounds.txt.
namespace
{
    const std::string ConfigPath = ModPath("skate-data\\sounds\\sounds.txt");

    ma_engine Mixer;
    std::atomic<bool> bReady{ false };
    bool bTried = false;
    std::string Folder;
    float MasterVolume = 1.f;                                // of the screens' sounds
    std::unordered_map<std::string, std::vector<std::string>> Events;
    std::mt19937 Rng{ 1234 };

    float Random(float Lo, float Hi) { return std::uniform_real_distribution<float>(Lo, Hi)(Rng); }

    // ---- Skate 3 SPLC banks (single sounds, e.g. sk8_menu.bnk) ----
    // Header "SPLC", version 3, data offset, event count, group count, 0, sample count (big endian).
    // Events (0x24 bytes from 0x40): u16 id, u16 layer count, volume, pitch, pitch spread, ...
    // Groups (0x48 bytes) list up to 32 event ids, one picked at random. Ids >= event count are
    // groups. Then each event's layers in order: u16 1, u16 0, u8 n, u8 mode, u16 0, n entries of
    // 0x48 bytes (u16 sample, u16 0, 17 floats: [0] gain, [4] delay seconds, ...), u32 0. Every
    // layer plays one of its entries; layers sound together. Samples are decoded to
    // skate-data/sounds/full/<bank>_NNN.wav (tools/carve_splc.py, same order as the bank).
    const std::string SplcRoot = ModPath("skate-data\\extracted\\audio_all");
    const std::string SplcWavs = ModPath("skate-data\\sounds\\full");
    struct SplcEntry { uint16_t Sample; float Gain, Delay; };
    struct SplcEvent { float Volume = 1, Pitch = 1, Spread = 0; std::vector<std::vector<SplcEntry>> Layers; };
    struct SplcBank { std::string Name; std::vector<SplcEvent> Events; std::vector<std::vector<uint16_t>> Groups; };
    std::unordered_map<std::string, SplcBank> SplcBanks;
    struct SplcCue { std::string Bank; std::vector<int> Ids; float Gain = 1; };
    std::unordered_map<std::string, std::vector<SplcCue>> SplcCues;  // sounds.txt: splc <cue> <bank> <gain> <id> ...

    uint32_t Be32(const uint8_t* P) { return uint32_t(P[0]) << 24 | uint32_t(P[1]) << 16 | uint32_t(P[2]) << 8 | P[3]; }
    uint16_t Be16(const uint8_t* P) { return uint16_t(P[0] << 8 | P[1]); }
    float BeF(const uint8_t* P) { const uint32_t U = Be32(P); float F; memcpy(&F, &U, 4); return F; }

    const SplcBank* LoadSplc(const std::string& Name)
    {
        auto It = SplcBanks.find(Name);
        if (It != SplcBanks.end()) return It->second.Events.empty() ? nullptr : &It->second;
        SplcBank& B = SplcBanks[Name];
        B.Name = Name;
        std::ifstream In(std::string(SplcRoot) + "\\" + Name + ".bnk", std::ios::binary);
        if (!In) { Log("Audio: SPLC bank %s not found", Name.c_str()); return nullptr; }
        In.seekg(0, std::ios::end);
        const size_t Size = size_t(In.tellg());
        if (Size < 0x40) return nullptr;
        In.seekg(0);
        std::vector<uint8_t> D(Size);
        In.read(reinterpret_cast<char*>(D.data()), std::streamsize(Size));
        if (memcmp(D.data(), "SPLC", 4) != 0) return nullptr;
        const uint32_t Data = Be32(&D[8]), NEv = Be32(&D[12]), NGr = Be32(&D[16]);
        if (0x40 + size_t(NEv) * 0x24 + size_t(NGr) * 0x48 > Data || Data > Size) return nullptr;
        std::vector<int> LayerCount(NEv);
        B.Events.resize(NEv);
        for (uint32_t i = 0; i < NEv; i++)
        {
            const uint8_t* E = &D[0x40 + i * 0x24];
            LayerCount[i] = Be16(E + 2);
            B.Events[i].Volume = BeF(E + 4);
            B.Events[i].Pitch = BeF(E + 8);
            B.Events[i].Spread = BeF(E + 12);
        }
        const size_t GroupBase = 0x40 + size_t(NEv) * 0x24 - 8;
        B.Groups.resize(NGr);
        for (uint32_t g = 0; g < NGr; g++)
            for (int k = 0; k < 32; k++)
            {
                const uint16_t Id = Be16(&D[GroupBase + g * 0x48 + 8 + k * 2]);
                if (Id != 0xffff) B.Groups[g].push_back(Id);
            }
        size_t O = GroupBase + size_t(NGr) * 0x48 + 8;
        for (uint32_t i = 0; i < NEv; i++)
            for (int l = 0; l < LayerCount[i]; l++)
            {
                if (O + 8 > Data) { Log("Audio: SPLC %s layers overrun", Name.c_str()); B.Events.clear(); return nullptr; }
                const int N = D[O + 4];
                std::vector<SplcEntry> Layer;
                for (int k = 0; k < N && O + 8 + size_t(k + 1) * 0x48 <= Data; k++)
                {
                    const uint8_t* P = &D[O + 8 + k * 0x48];
                    Layer.push_back({ Be16(P), BeF(P + 4), BeF(P + 4 + 4 * 4) });
                }
                if (!Layer.empty()) B.Events[i].Layers.push_back(std::move(Layer));
                O += 8 + size_t(N) * 0x48 + 4;
            }
        Log("Audio: SPLC %s: %u events, %u groups", Name.c_str(), NEv, NGr);
        return &B;
    }

    // ---- one-shots (sounds.txt) ----
    struct Shot { ma_sound Sound{}; bool bUsed = false; };
    std::array<Shot, 64> Shots;
    // Keeps decoded one-shot files cached. Never played, not attached to the mixer, and never
    // freed (they live as long as the engine), so the audio thread can't touch freed memory.
    std::vector<ma_sound*> Pinned;

    void PinFile(const std::string& Path)
    {
        ma_sound* S = new ma_sound{};
        if (ma_sound_init_from_file(&Mixer, Path.c_str(), MA_SOUND_FLAG_DECODE | MA_SOUND_FLAG_NO_DEFAULT_ATTACHMENT,
                                    nullptr, nullptr, S) == MA_SUCCESS)
            Pinned.push_back(S);
        else
            delete S;
    }

    bool LoadConfig()
    {
        std::ifstream In(ConfigPath);
        if (!In) { Log("Audio: %s not found", ConfigPath.c_str()); return false; }
        std::string Line;
        while (std::getline(In, Line))
        {
            std::istringstream L(Line);
            std::string Key;
            L >> Key;
            if (Key.empty() || Key[0] == '#') continue;
            if (Key == "folder")   // relative to skate-data\sounds (an absolute path still works)
            {
                std::getline(L >> std::ws, Folder);
                if (!(Folder.size() > 1 && (Folder[1] == ':' || Folder[0] == '\\' || Folder[0] == '/'))) Folder = ModPath("skate-data\\sounds\\") + Folder;
                continue;
            }
            if (Key == "volume") { L >> MasterVolume; continue; }
            if (Key == "splc")  // splc <cue> <bank> <gain> <event or group id> ...  (all ids sound together)
            {
                std::string Cue;
                SplcCue C;
                L >> Cue >> C.Bank >> C.Gain;
                int Id;
                while (L >> Id) C.Ids.push_back(Id);
                if (!C.Ids.empty()) SplcCues[Cue].push_back(C);
                continue;
            }
            std::string File;
            auto& List = Events[Key];
            while (L >> File) List.push_back(File);
        }
        return !Folder.empty();
    }

    std::string Pick(const char* Event)
    {
        auto It = Events.find(Event);
        if (It == Events.end() || It->second.empty()) return {};
        const auto& List = It->second;
        return Folder + "\\" + List[std::uniform_int_distribution<size_t>(0, List.size() - 1)(Rng)];
    }

    // Decodes every file a one-shot cue can play (on the loading thread), so playing them later
    // never touches the disk.
    void CollectSplc(const SplcBank& B, int Id, std::vector<std::string>& Out, int Depth = 0)
    {
        const int NEv = int(B.Events.size());
        if (Id >= NEv)
        {
            const int G = Id - NEv;
            if (G < int(B.Groups.size()) && Depth < 4)
                for (int E : B.Groups[G]) CollectSplc(B, E, Out, Depth + 1);
            return;
        }
        if (Id < 0) return;
        char Path[512];
        for (const auto& Layer : B.Events[Id].Layers)
            for (const auto& X : Layer)
            {
                snprintf(Path, sizeof(Path), "%s\\%s_%03u.wav", SplcWavs.c_str(), B.Name.c_str(), unsigned(X.Sample));
                Out.push_back(Path);
            }
    }

    void PreloadOneShots()
    {
        std::vector<std::string> Files;
        for (auto& [Cue, List] : SplcCues)
            for (auto& C : List)
            {
                auto B = SplcBanks.find(C.Bank);
                if (B != SplcBanks.end())
                    for (int Id : C.Ids) CollectSplc(B->second, Id, Files);
            }
        for (auto& [Key, List] : Events)
            for (auto& F : List) Files.push_back(Folder + "\\" + F);
        std::sort(Files.begin(), Files.end());
        Files.erase(std::unique(Files.begin(), Files.end()), Files.end());
        for (auto& F : Files) PinFile(F);
        Log("Audio: %zu sounds of the skate screens loaded", Pinned.size());
    }

    void PlayFile(const std::string& Path, float Volume, float Pitch, float DelaySeconds = 0.f)
    {
        Shot* Free = nullptr;
        for (Shot& S : Shots)
        {
            if (S.bUsed && ma_sound_at_end(&S.Sound))
            {
                ma_sound_uninit(&S.Sound);
                S.bUsed = false;
            }
            if (!S.bUsed && !Free) Free = &S;
        }
        if (!Free) return;  // all one-shot slots busy
        if (ma_sound_init_from_file(&Mixer, Path.c_str(), MA_SOUND_FLAG_DECODE, nullptr, nullptr, &Free->Sound) != MA_SUCCESS)
            return;
        ma_sound_set_volume(&Free->Sound, Volume);
        ma_sound_set_pitch(&Free->Sound, Pitch);
        if (DelaySeconds > 0.0005f)
            ma_sound_set_start_time_in_milliseconds(&Free->Sound,
                ma_engine_get_time_in_milliseconds(&Mixer) + ma_uint64(DelaySeconds * 1000.f));
        ma_sound_start(&Free->Sound);
        Free->bUsed = true;
    }

    // One SPLC id: an event (all its layers) or a group (one of its events at random).
    void PlaySplcId(const SplcBank& B, int Id, float Volume, float Pitch, int Depth = 0)
    {
        const int NEv = int(B.Events.size());
        if (Id >= NEv)
        {
            const int G = Id - NEv;
            if (G >= int(B.Groups.size()) || B.Groups[G].empty() || Depth > 3) return;
            const auto& List = B.Groups[G];
            PlaySplcId(B, List[std::uniform_int_distribution<size_t>(0, List.size() - 1)(Rng)], Volume, Pitch, Depth + 1);
            return;
        }
        if (Id < 0) return;
        const SplcEvent& E = B.Events[Id];
        // Pitch spread: up to +Spread (0.122 = 2 semitones, 0.189 = 3) around the event's pitch.
        const float P = Pitch * E.Pitch * (1.f + Random(-0.5f, 0.5f) * E.Spread);
        char Path[512];
        for (const auto& Layer : E.Layers)
        {
            const SplcEntry& X = Layer[std::uniform_int_distribution<size_t>(0, Layer.size() - 1)(Rng)];
            snprintf(Path, sizeof(Path), "%s\\%s_%03u.wav", SplcWavs.c_str(), B.Name.c_str(), unsigned(X.Sample));
            PlayFile(Path, Volume * E.Volume * X.Gain, P, X.Delay);
        }
    }

    void Play(const char* Event, float Volume, float Pitch = 1.f)
    {
        auto Cue = SplcCues.find(Event);
        if (Cue != SplcCues.end())
        {
            const auto& List = Cue->second;
            const SplcCue& C = List[std::uniform_int_distribution<size_t>(0, List.size() - 1)(Rng)];
            auto B = SplcBanks.find(C.Bank);
            if (B == SplcBanks.end() || B->second.Events.empty()) return;
            for (int Id : C.Ids) PlaySplcId(B->second, Id, Volume * C.Gain, Pitch);
            return;
        }
        const std::string Path = Pick(Event);
        if (Path.empty()) return;
        PlayFile(Path, Volume, Pitch);
    }

    // ---- the skater ----
    SkEngine* LiveEngine = nullptr;                          // skating: its sounds are wanted ...
    bool bLive = false;                                      // ... and have begun
    float GameVolume = 1.f, Nearness = 1.f, LastMultiplier = 1.f;

    void ApplyVolume() { SkaterSound::SetVolume(GameVolume * Nearness); }

    // Sounds never break skating: a fault turns the screens' sounds off for the session (the skater's have
    // their own thread and their own guard).
    bool bBroken = false;
    void Broke(const char* Where, unsigned Code)
    {
        bBroken = true;
        Log("Audio: exception 0x%08X in %s; the sounds of the skate screens are off for this session", Code, Where);
    }

    void InitScreens()
    {
        if (bTried) return;
        bTried = true;
        LoadConfig();
        ma_engine_config C = ma_engine_config_init();
#ifdef SKATE_SILENT                                          // offline tests: never through the speakers
        static ma_context Null;
        const ma_backend Backend = ma_backend_null;
        if (ma_context_init(&Backend, 1, nullptr, &Null) != MA_SUCCESS) return;
        C.pContext = &Null;
#endif
        if (ma_engine_init(&C, &Mixer) != MA_SUCCESS)
        {
            Log("Audio: could not open the sound device");
            return;
        }
        ma_engine_set_volume(&Mixer, MasterVolume);
        for (auto& [Cue, List] : SplcCues)
            for (auto& S : List) LoadSplc(S.Bank);
        PreloadOneShots();
        bReady = true;
    }

    void UpdateScreens(const Audio::Cues& Hud)
    {
        if (!bReady) return;
        // Score multiplier stingers (sk8_menu bank): one per level reached, listed in sounds.txt as mult_1.5, mult_2, ...
        if (Hud.Multiplier > LastMultiplier + 0.2f)
        {
            char Key[32];
            snprintf(Key, sizeof(Key), "mult_%g", std::round(Hud.Multiplier * 2.f) / 2.f);
            Play(Key, 1.f);
        }
        LastMultiplier = Hud.Multiplier;
        // Skate 3's 'fe' entries (Hall of Meat, object dropper); their volumes are in sounds.txt.
        for (int i = 0; i < Hud.FeCount; i++) Play(Hud.Fe[i], 1.f);
        // (Skate 3 is silent when a line ends, the multiplier runs out or a line is lost.)
    }
}

static void OpenSkater() { SkaterSound::Open(ModPathW("skate-data\\sounds\\engine\\skate_sound.bin").c_str()); }

// Loads everything on a background thread. Called as soon as the mod knows it is the client.
void Audio::Preload()
{
    static bool bLoading = false;
    if (bLoading) return;
    bLoading = true;
    std::thread([] {
        // loads while a match runs: lowest CPU priority and background disk / memory priority
        // (Client.cpp LoadEngine: normal disk priority starved Fortnite's streamed sounds)
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        __try { InitScreens(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { Log("Audio: exception 0x%08X while loading", GetExceptionCode()); }
        __try { OpenSkater(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { Log("[sound] exception 0x%08X while loading", GetExceptionCode()); }
    }).detach();
}

bool Audio::Ready() { return SkaterSound::Ready(); }

void Audio::Start(SkEngine* E)
{
    Preload();   // no-op once loading has begun; skating starts right away, the sounds join when they are loaded
    LiveEngine = E;
    bLive = false;
    LastMultiplier = 1.f;
    Nearness = 1.f;
    ApplyVolume();
}

void Audio::Stop()
{
    LiveEngine = nullptr;
    bLive = false;
    SkaterSound::Stop();
}

void Audio::Update(const Cues& Hud)
{
    if (LiveEngine && !bLive && SkaterSound::Ready())
    {
        SkaterSound::StartLive(LiveEngine);
        bLive = true;
    }
    if (bBroken) return;
    __try { UpdateScreens(Hud); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Broke("Update", GetExceptionCode()); }
}

void Audio::StartReplay(bool bJoin, float Multiplier)
{
    LiveEngine = nullptr;
    bLive = false;
    LastMultiplier = Multiplier;
    SkaterSound::StartReplay(bJoin);
}

void Audio::SetGameVolume(float Volume, float Dt)
{
    if (!(Volume >= 0.f)) return;   // (not a number either)
    static float Now = -1.f, Applied = -1.f;
    Volume = std::min(Volume, 1.f);
    const float Step = std::clamp(Dt, 0.f, 0.1f) * 8.f;   // full range in an eighth of a second: no clicks while a slider moves
    Now = Now < 0.f ? Volume : Now + std::clamp(Volume - Now, -Step, Step);
    GameVolume = Now;
    ApplyVolume();
    if (bReady && !bBroken && Now != Applied)
    {
        ma_engine_set_volume(&Mixer, MasterVolume * Now);
        Applied = Now;
    }
}

void Audio::SetNearness(float Gain)
{
    Nearness = Gain >= 0.f ? std::min(Gain, 1.f) : 0.f;
    ApplyVolume();
}
