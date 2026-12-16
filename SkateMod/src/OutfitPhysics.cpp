#include "OutfitPhysics.h"
#include "MinHook.h"

#include <cstring>

using namespace SDK;

namespace
{
    // FortniteClient-Win64-Shipping.exe, 27.11-CL-29739262 (offsets from the exe's base, and the first
    // bytes there: on any other game version nothing is hooked).
    constexpr uintptr_t PreUpdateOffset = 0x1602138;   // FAnimNode_CopyPoseFromMesh::PreUpdate
    constexpr uintptr_t ResizeOffset = 0x1283E2C;      // TArray<FTransform>: room for that many (the game's allocator)
    constexpr uint8 PreUpdateCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
                                        0x48, 0x8D, 0x6C, 0x24, 0xD9, 0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0x7A, 0x20 };
    constexpr uint8 ResizeCode[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x8B, 0xC2, 0x48, 0x8B, 0xD9, 0x85, 0xD2, 0x74, 0x05, 0xE8 };

    // In the node: the mesh it copies (a weak pointer: GObjects index first) and the copied pose.
    constexpr size_t NodeSource = 0x20;
    constexpr size_t NodePose = 0xE0;

    struct PoseArray { FTransform* Data; int32 Num; int32 Max; };
    static_assert(sizeof(FTransform) == 0x60 && sizeof(PoseArray) == 0x10);

    using PreUpdateFn = void(*)(uint8* Node, const UObject* Anim);
    using ResizeFn = void(*)(PoseArray* Array, int32 NewMax);
    PreUpdateFn Original = nullptr;
    ResizeFn Resize = nullptr;
    bool bReady = false;
    DWORD GameThread = 0;
    int Faults = 0;

    USkeletalMeshComponent* Body = nullptr;
    int32 BodyIndex = -1;
    std::vector<FTransform> Pose;
    const UObject* PoseFor = nullptr;        // the body mesh it was made for
    bool bActive = false;
    int Linger = 0;                          // rendered frames the pose stays after switching off
    std::vector<OutfitPhysics::Ask> Asks;

    void Note(const UObject* Part, int32 Source, bool bBody)
    {
        OutfitPhysics::Ask* Slot = nullptr;
        for (OutfitPhysics::Ask& A : Asks)
            if (A.Part == Part) { Slot = &A; break; }
        if (!Slot)
        {
            if (Asks.size() >= 32) Asks.clear();   // parts come and go during a match
            Asks.push_back({});
            Slot = &Asks.back();
            Slot->Part = Part;
        }
        // A part with several copy nodes counts as copying the body as long as one of them does.
        if (bBody || !Slot->bBody) { Slot->Source = Source; Slot->bBody = bBody; }
        Slot->At = GetTickCount64();
        Slot->Count++;
    }

    void Feed(uint8* Node, const UObject* Anim)
    {
        if (!Body || BodyIndex < 0 || UObject::GObjects->GetByIndex(BodyIndex) != Body) return;
        const UObject* Part = Anim ? Anim->Outer : nullptr;
        if (!Part) return;
        const int32 Source = *reinterpret_cast<const int32*>(Node + NodeSource);
        const bool bBody = Source == BodyIndex;
        if (!bBody && Part->Outer != Body->Outer) return;   // another character's
        Note(Part, Source, bBody);

        if (!bBody || Pose.empty() || !(bActive || Linger > 0)) return;
        if (Body->SkinnedAsset != PoseFor) return;   // Fortnite just changed the body: other bones, in another order
        PoseArray& A = *reinterpret_cast<PoseArray*>(Node + NodePose);
        const int32 N = int32(Pose.size());
        // The body following the pose mesh has no bones of its own to copy (0); any other count is
        // another mesh than the pose was made for.
        if (A.Num != 0 && A.Num != N) return;
        if (A.Max < N) Resize(&A, N);
        if (!A.Data || A.Max < N) return;
        memcpy(A.Data, Pose.data(), size_t(N) * sizeof(FTransform));
        A.Num = N;
    }

    void SafeFeed(uint8* Node, const UObject* Anim)
    {
        __try
        {
            Feed(Node, Anim);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (Faults++ < 5) Log("[outfit] exception 0x%08X while handing over the pose (ignored)", GetExceptionCode());
            if (Faults >= 5) bReady = false;   // back to the pose mesh for good
        }
    }

    void HookedPreUpdate(uint8* Node, const UObject* Anim)
    {
        Original(Node, Anim);
        if (bReady && GetCurrentThreadId() == GameThread) SafeFeed(Node, Anim);
    }
}

void OutfitPhysics::Install()
{
    static bool bTried = false;
    if (bTried) return;
    bTried = true;
    GameThread = GetCurrentThreadId();
    uint8* Base = reinterpret_cast<uint8*>(InSDKUtils::GetImageBase());
    uint8* Target = Base + PreUpdateOffset;
    if (memcmp(Target, PreUpdateCode, sizeof(PreUpdateCode)) != 0 || memcmp(Base + ResizeOffset, ResizeCode, sizeof(ResizeCode)) != 0)
    {
        Log("[outfit] this game's animation code is not the known one: outfits stay stiff while skating, as before");
        return;
    }
    Resize = reinterpret_cast<ResizeFn>(Base + ResizeOffset);
    bReady = MH_CreateHook(Target, reinterpret_cast<void*>(&HookedPreUpdate), reinterpret_cast<void**>(&Original)) == MH_OK &&
             MH_EnableHook(Target) == MH_OK;
    Log("[outfit] Fortnite's outfit physics while skating: %s", bReady ? "ready" : "hook FAILED, outfits stay stiff as before");
}

bool OutfitPhysics::Ready() { return bReady; }

void OutfitPhysics::Watch(USkeletalMeshComponent* NewBody)
{
    if (NewBody == Body && (!Body || Body->Index == BodyIndex)) return;
    Body = NewBody;
    BodyIndex = Body ? Body->Index : -1;
    Asks.clear();
    Pose.clear();
    PoseFor = nullptr;
    Linger = 0;
}

void OutfitPhysics::SetPose(const std::vector<FTransform>& NewPose, const UObject* For)
{
    Pose = NewPose;
    PoseFor = For;
}

void OutfitPhysics::SetActive(bool bOn)
{
    if (bActive && !bOn) Linger = 1;
    bActive = bOn;
}

void OutfitPhysics::Frame()
{
    if (Linger > 0) Linger--;
}

OutfitPhysics::Ask OutfitPhysics::LastAsk(const UObject* Part)
{
    for (const Ask& A : Asks)
        if (A.Part == Part) return A;
    return {};
}
