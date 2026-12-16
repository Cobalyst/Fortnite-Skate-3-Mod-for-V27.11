#pragma once

#include "Common.h"
#include <string>
#include <vector>

// Skate 3 trickline HUD: Skate 3's own trickdisplay2 movie (art, animation and ActionScript)
// played by the APT player and fed from the skate engine's ScoreModule (SkateHud.cpp).
namespace Hud
{
    void Start();               // entering skate mode
    void Stop();                // leaving skate mode (the HUD fades out)
    void Poll(float Dt);        // every frame on the game thread: drain engine HUD events
    void Draw(SDK::UCanvas* Canvas);  // every frame, on the game viewport's canvas

    // Trickline sound cues (filled by Poll, consumed by Audio).
    struct Cues
    {
        int Tricks = 0; int Lines = 0; int Bails = 0;
        char Trick[64] = {};         // name of the newest trick (this frame)
        float Spin[3] = {};          // deck angular velocity in its own frame (rad/s)
        float Multiplier = 1.f;
        int Steps = 0;               // audible footsteps (walking) this frame
        int Pushes = 0;              // push-foot ground contact events this frame
        float PushSpeed = 0.f;
        // Hall of Meat front-end sounds this frame (Skate 3 'fe' entries: hom_transition and
        // hom_score_red from the HUD movie, hom_<part> when the x-ray skeleton first shows).
        const char* Fe[4] = {};
        int FeCount = 0;
        // Strongest contact force this frame of the skeleton contact regions Skate 3's skater audio
        // listens to: head, torso, left arm, right arm, left leg, right leg (0 = no contact).
        float BodyForce[6] = {};
    };
    Cues TakeCues();
    // A Skate 3 'fe' sound cue (sounds.txt name; the string must outlive the frame).
    void QueueFeSound(const char* Name);
    // The LB session marker menu is up (LB held while skating).
    bool MarkerMenuOpen();
    // The object dropper may be offered in the marker menu.
    void SetDropperAvailable(bool bAvailable);

    // Session marker counters from the engine: markers placed and gone to so far, and whether one
    // is set now (the prop list follows them).
    void MarkerCounts(uint32_t& Placed, uint32_t& Returned, bool& bSet);
    // Skate 3's action overlay (actionoverlay2) while the skater holds a prop: whether it shows and
    // its five DMO_GetParams flags (see ActionOverlay.h).
    void SetActionOverlay(bool bShow, const bool Params[5]);

    // A short line of text in the middle of the screen (mode toggles), shown for Seconds.
    void Notice(const wchar_t* Text, float Seconds = 2.5f);

    // Hall of Meat x-ray skeleton on / off (mod_settings.txt: xray).
    void SetXray(bool bOn);

    // ---- replays (ReplayTrack.cpp) ----
    // The numbers behind the skate HUD at one moment, as the replay recorder saves them. Saved byte for
    // byte: only ever add fields at the end (an older track then reads them as 0).
    enum FrameFlag : uint32_t
    {
        FrameSequenceActive = 1 << 0, FrameClean = 1 << 1, FrameSketchy = 1 << 2, FrameSwitch = 1 << 3, FrameFakie = 1 << 4,
        FrameHomActive = 1 << 5, FrameHomShown = 1 << 6,
        FrameMarkerMenu = 1 << 7, FrameCanGoTo = 1 << 8, FrameCanPlace = 1 << 9, FrameCanDrop = 1 << 10,
        FrameDropper = 1 << 11,        // the object dropper's screen covered the HUD
        FrameOverlay = 1 << 12,        // the prop overlay, its five parameters in the next five bits
        FrameOverlayParam = 1 << 13,
    };
#pragma pack(push, 1)
    struct Frame
    {
        uint32_t Flags = 0;
        float Sequence = 0, Line = 0, LineSeconds = 0, Multiplier = 0;
        float MarkerProgress = 0;
        float HomScore = 0, HomMetrics[5] = {}, HomPoints[5] = {};
        int8_t HomLevels[25] = {};
    };
#pragma pack(pop)
    struct FrameEvent { int Kind = 0; std::string Text; };
    // Live, after Poll: this frame's HUD, the trickline events since the last call, and the x-ray
    // skeleton's skinning matrices (16 floats per bone, null when it is not showing) with each bone's
    // joint in the bind pose (3 floats).
    Frame Capture();
    void TakeEvents(std::vector<FrameEvent>& Out);
    const float* XrayPose(int& Bones, const float*& Pivots);
    // Watching a replay: the recorded HUD, through the same movies. Step moves it on by replay time (F null:
    // skate mode was off, the display leaves); Reset empties it at once (a jump in the replay).
    void ReplayReset();
    void ReplayEvent(int Kind, const std::string& Text);
    void ReplayStep(const Frame* F, float Seconds);
    void ReplayXray(const float* Skin, int Bones);
    void ReplayStop();                                   // the replay closed, or its HUD was switched off
    void DrawReplay(SDK::UCanvas* Canvas, bool bShow);   // bShow false: only Notice texts
}
