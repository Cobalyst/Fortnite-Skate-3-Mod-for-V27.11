#pragma once

#include "Common.h"
#include "Audio.h"

// Skating in Fortnite replays: the client writes a "skate track" next to each replay the game records,
// and the skating is put back on the player when that replay is watched (ReplayTrack.cpp).
namespace ReplayTrack
{
    // Client, every frame while skating, after the skater is posed: adds this frame to the track if the
    // game is recording a replay. Location / Yaw: where the character was put this frame.
    void RecordFrame(SDK::UWorld* World, SDK::ACharacter* Character, const SDK::FVector& Location, float Yaw);
    // Client, every frame while skating: what the sounds were made from since the last one.
    void RecordSound(const Audio::Cues& Cues);
    // Client: skate mode ended.
    void EndSession();
    // Left the match (or the game stopped recording): the track is finished.
    void StopRecording();

    // Watching a replay: every rendered frame.
    void PlaybackTick(SDK::UWorld* World, float DeltaSeconds);
    // Watching a replay: the skate HUD the player saw (key 9 shows / hides it) and its notices.
    void DrawHud(SDK::UCanvas* Canvas);
    // The replay closed: forget it, without touching its objects (they are going away).
    void PlaybackStop();
}
