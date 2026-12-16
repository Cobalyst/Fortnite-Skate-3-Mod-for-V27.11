#pragma once

#include "EngineApi.h"
#include "sound/SkaterSound.h"

// The mod's sounds, on the default output device. The skater's come from Skate 3's own sound program
// (sound/SkaterSound.h); this adds the sounds of the skate screens and ties both to Fortnite's volume.
namespace Audio
{
    // The sounds of the skate screens, per frame.
    struct Cues
    {
        float Multiplier = 1.f;
        const char* const* Fe = nullptr;  // Skate 3 front-end sounds (sounds.txt cue names)
        int FeCount = 0;
    };

    void Preload();                     // start loading in the background
    bool Ready();                       // the skater's sounds are loaded (never, without a sound device)
    void Start(SkEngine* Engine);       // entering skate mode: the sounds follow this engine's ticks
    void Stop();                        // leaving skate mode, or a replay's skating: they fade out
    void Update(const Cues& Hud);       // every frame while skating (or while recorded skating plays)

    // Replays: recorded skating begins. bJoin: in its middle (a jump, or playing on after a pause): what was
    // already going on at that moment fades in. Its updates then go to SkaterSound::Play.
    void StartReplay(bool bJoin, float Multiplier);

    // How loud Fortnite plays its own sound effects (its volume sliders, 0..1), every frame: everything the
    // mod plays is scaled by it.
    void SetGameVolume(float Volume, float Dt);
    // How much of the skater's own sounds reaches the listener (0..1), for a replay camera far away from the
    // skater. The skate screens' sounds are not affected.
    void SetNearness(float Gain);
}
