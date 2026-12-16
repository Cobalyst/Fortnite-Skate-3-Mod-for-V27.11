#pragma once

#include "Common.h"
#include "Math.h"
#include <string>
#include <vector>

// Shows the skater: the Skate 3 pose retargeted onto the Fortnite character, and the
// Skate 3 board built from its own mesh and textures.
//
// The character's body mesh (and every part that follows it) is pointed at a hidden
// UPoseableMeshComponent ("leader pose"), whose bones are set each frame from the skate
// engine. Skins, materials and anything attached to body sockets keep working.
// Outfit parts whose own animation copies the body's pose are handed the skater's pose instead and stay
// on that animation, so Fortnite's tails, cloaks and hair keep moving (OutfitPhysics.h).
// While an emote montage plays the original setup is restored, so emotes play normally
// while the board keeps rolling.
namespace Avatar
{
    // Called once the skater is active (engine loaded, character known).
    bool Begin(SDK::ACharacter* Character);
    // Every frame while skating, after the engine step.
    void Update(SDK::ACharacter* Character);
    // Diagnostics: logs where the board is relative to the hips through a No-Comply / Boneless.
    void TraceTrick(const char* State, const float* Velocity, float Yaw);
    // Leaving skate mode (Character may be null if it was destroyed).
    void End(SDK::ACharacter* Character);
    // Fortnite gave the character another body than the one the skater was set up on. It has other bones, so the
    // skater has to be set up again (End and Begin, or EndReplay and BeginReplay). A new character starts on a
    // plain base body and gets its own when its outfit arrives, up to a second later: after every jump in a replay.
    bool BodyChanged(SDK::ACharacter* Character);
    // The deck graphic: the equipped Fortnite vehicle wrap (true) or Skate 3's own board texture.
    // Applies at once to the current board. The wrap is shown with its real material, as on a vehicle (animated wraps
    // move); mod_settings board_wrap_picture 1 = only its main picture, still.
    void SetBoardWrap(SDK::ACharacter* Character, bool bWrap);
    bool BoardWrap();
    void SetWrapMaterialMode(bool bOn);   // mod_settings board_wrap_material: an old test, does nothing now
    // mod_settings fortnite_physics: the outfit's own physics while skating and in replays of it.
    void SetOutfitPhysics(bool bOn);
    // It is on (and works with this game version). The character then has to be moved as a normal move: Unreal
    // tells cloth and swinging bones to ignore a move marked as a teleport.
    bool OutfitPhysicsOn();
    // How the character's body fits Skate 3's skeleton (mod_settings body_fit, key 8). Only what is
    // shown changes: the skating runs on Skate 3's own skeleton either way.
    //  FitSkate3:    every joint on the Skate 3 joint, limbs stretched to Skate 3's proportions;
    //  FitEvenScale: the character's own proportions, the whole character scaled by one number until it
    //                stands as tall as Skate 3's skeleton;
    //  FitFortnite:  exactly the proportions and size Fortnite shows the character at (default).
    // The last two keep the feet on Skate 3's feet (on the board) and the rest of the body follows.
    enum BodyFitMode : int { FitSkate3 = 0, FitEvenScale = 1, FitFortnite = 2, FitModes = 3 };
    void SetBodyFit(int Mode);
    int BodyFit();
    float EvenScale();   // even scale against Fortnite's size (1 until skating starts)
    // While not skating, every frame: measures the size Fortnite shows the character at.
    void WatchSize(SDK::ACharacter* Character);
    // Wrap survey (mod_settings wrap_survey 1): logs the deck texture every weapon wrap in the game would give.
    void RequestWrapSurvey();
    bool WrapSurveyStep(int Budget);   // game thread, every frame; false when not running

    // ---- replays (ReplayTrack.cpp) ----
    // One rigid piece of the board as the skate engine gives it (in its bone's space).
    struct BoardPartData
    {
        uint32_t Texture = 0;
        std::vector<float> Positions, Normals, Uvs;   // 3, 3 and 2 per vertex
        std::vector<int32_t> Indices;
    };
    // What the skater showed this frame, as world transforms (for the replay recorder): the posed
    // Fortnite bones (names from BoneNames, same order) and the board pieces (BoardGeometry order).
    // bBodyPosed is false while an emote shows Fortnite's own animation. False when nothing is posed.
    bool Snapshot(const SDK::FTransform*& Bones, int& BoneCount, const SDK::FTransform*& Pieces, int& PieceCount,
                  bool& bBodyPosed, bool& bWrapShown);
    std::vector<std::string> BoneNames();
    const std::vector<BoardPartData>& BoardGeometry();
    std::string WrapPath();   // the equipped wrap the deck wears ("" = none)

    // Replay playback: a recorded skater shown on a replay's character (no skate engine needed).
    // The same components as live skating: a hidden pose mesh every outfit part follows, and the board.
    bool BeginReplay(SDK::ACharacter* Character, const std::vector<std::string>& Bones,
                     const std::vector<BoardPartData>& Board, const std::string& WrapPath);
    void ApplyReplay(SDK::ACharacter* Character, const SDK::FTransform* Bones, int BoneCount,
                     const SDK::FTransform* Pieces, int PieceCount, bool bBodyPosed, bool bWrapShown);
    // bAlive false: the character is already gone (replay rewound, world closed): only forget it.
    void EndReplay(SDK::ACharacter* Character, bool bAlive);
}
