// The skater's sounds in the game: Skate 3's sound program (SkateSound.h) on a thread of its own and its sound device.
//
// Live, the thread takes every physics tick from the skate engine itself, so a slow game frame cannot change or delay
// a sound; a replay hands in what was recorded. Nothing here waits on the game thread or makes it wait.
#pragma once
#include <array>
#include <cstdint>

struct SkEngine;

namespace SkaterSound
{
    // What the program reads of the skater for one of its 30 updates a second. Recorded for Fortnite's replays.
    using Record = std::array<uint8_t, 0x220>;

    bool Open(const wchar_t* StateFile);       // loads the program, opens the device; slow (disk): on a loading thread
    bool Ready();

    void StartLive(SkEngine* Engine);          // skate mode begins
    void StartReplay(bool bJoin);              // recorded skating begins; bJoin: in its middle, what is under way fades in
    void Stop();                               // the sounds fade out

    // Replays: one recorded update, the score multiplier at that moment, whether it was in a Hall of Meat bail, and where
    // the sounds are heard from (skate space; right, up, forward, position).
    void Play(const Record& R, float Multiplier, bool bHallOfMeat, const float Camera[4][3]);
    // Live: the next update made from the engine's ticks, for the replay recorder. false: none is waiting.
    bool Take(Record& Out, bool& bHallOfMeat);

    void SetVolume(float Gain);

    struct Stats { bool bRunning = false; int Updates = 0, Gaps = 0, Restarts = 0; float Busy = 0, WorstMs = 0; };
    Stats TakeStats();                         // since the last call; Busy: share of one processor core
}
