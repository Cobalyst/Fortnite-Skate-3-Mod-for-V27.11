#pragma once

#include "Common.h"

#include <vector>

// Fortnite's own outfit physics while skating: swinging tails, cloaks, hair, straps.
//
// A Fortnite character is an invisible base body (CharacterMesh0) with visible parts on it (body, head,
// face). Each part plays its own animation blueprint: that copies the base body's pose (Unreal's "Copy
// Pose From Mesh" node) and then adds the outfit's physics. Making the parts follow the mod's pose mesh
// directly skips all of that, so outfits went stiff while skating. Instead, the copy step is handed the
// skater's pose here, and the parts stay on their own animation, physics included.
//
// The node takes its copy on the game thread, before the animation threads use it. The skater's pose is
// put in right after that, so nothing is shared with those threads.
namespace OutfitPhysics
{
    void Install();   // game thread, once, never in the server: the hook
    bool Ready();     // false: not the game code known here; parts follow the pose mesh as before

    // The base body whose pose the parts ask for. Asks are counted even while nothing is replaced, so it is
    // known before skating starts which parts can take the skater's pose. Null: none.
    void Watch(SDK::USkeletalMeshComponent* Body);

    // The skater's pose: one transform per bone of the body's mesh, in its component space. For: the mesh it
    // was made for. A body that Fortnite has put on another mesh has other bones and is not handed this pose.
    void SetPose(const std::vector<SDK::FTransform>& Pose, const SDK::UObject* For);

    // On: parts that ask for the body's pose get the skater's. Switched off it stays for one more frame,
    // until the body itself has animated again.
    void SetActive(bool bOn);

    void Frame();     // once per rendered frame, game thread

    // When a part's animation last copied a pose (GetTickCount64, 0 = never), how often, and from which mesh.
    struct Ask
    {
        const SDK::UObject* Part = nullptr;
        SDK::int32 Source = -1;   // GObjects index of the mesh it copied
        bool bBody = false;       // that mesh is the base body
        ULONGLONG At = 0;
        int Count = 0;
    };
    Ask LastAsk(const SDK::UObject* Part);
}
