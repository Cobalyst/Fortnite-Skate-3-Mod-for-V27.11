#include <unordered_set>
#include "Avatar.h"
#include "EngineApi.h"
#include "DropperWorld.h"
#include "BodyPose.h"
#include "OutfitPhysics.h"

#include "SDK/ProceduralMeshComponent_classes.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace SDK;

namespace
{
    // Fortnite bone -> Skate 3 bone, with the child of each used to line up bone directions.
    struct BonePair { const char* Fn; const char* Skate; const char* FnChild; const char* SkateChild; };
    constexpr BonePair Pairs[] =
    {
        { "pelvis",     "HIPS",          "spine_01",   "SPINE" },
        { "spine_01",   "SPINE",         "spine_02",   "SPINE1" },
        { "spine_02",   "SPINE1",        "spine_03",   "SPINE2" },
        { "spine_03",   "SPINE2",        "spine_04",   "SPINE3" },
        { "spine_04",   "SPINE3",        "neck_01",    "NECK" },
        { "neck_01",    "NECK",          "head",       "HEAD" },
        { "head",       "HEAD",          nullptr,      nullptr },
        { "clavicle_l", "LEFTSHOULDER",  "upperarm_l", "LEFTARM" },
        { "upperarm_l", "LEFTARM",       "lowerarm_l", "LEFTFOREARM" },
        { "lowerarm_l", "LEFTFOREARM",   "hand_l",     "LEFTHAND" },
        { "hand_l",     "LEFTHAND",      nullptr,      nullptr },
        { "clavicle_r", "RIGHTSHOULDER", "upperarm_r", "RIGHTARM" },
        { "upperarm_r", "RIGHTARM",      "lowerarm_r", "RIGHTFOREARM" },
        { "lowerarm_r", "RIGHTFOREARM",  "hand_r",     "RIGHTHAND" },
        { "hand_r",     "RIGHTHAND",     nullptr,      nullptr },
        { "thigh_l",    "LEFTUPLEG",     "calf_l",     "LEFTLEG" },
        { "calf_l",     "LEFTLEG",       "foot_l",     "LEFTFOOT" },
        { "foot_l",     "LEFTFOOT",      "ball_l",     "LEFTTOEBASE" },
        { "ball_l",     "LEFTTOEBASE",   nullptr,      nullptr },
        { "thigh_r",    "RIGHTUPLEG",    "calf_r",     "RIGHTLEG" },
        { "calf_r",     "RIGHTLEG",      "foot_r",     "RIGHTFOOT" },
        { "foot_r",     "RIGHTFOOT",     "ball_r",     "RIGHTTOEBASE" },
        { "ball_r",     "RIGHTTOEBASE",  nullptr,      nullptr },
    };

    const std::wstring BoardTexture[] =
    {
        ModPathW("skate-data\\board\\tex0.png"),
        ModPathW("skate-data\\board\\tex1.png"),
        ModPathW("skate-data\\board\\tex2.png"),
    };

    struct MappedBone
    {
        int   FnIndex;
        FName FnName;
        int   SkateIndex;
        Mat4  Offset;  // skate world -> Fortnite bone world
        // Body fit modes other than Skate 3 shape: the nearest mapped Fortnite ancestor (index in
        // Mapped, -1 = none) and where this bone sits in that ancestor's space in Fortnite's reference pose.
        int   Ancestor = -1;
        Vec3  Rest;
    };

    // mod_settings body_fit (Avatar::BodyFitMode). FnScale: the scale Fortnite shows the character at (its mesh
    // in the world). BodyScale: the one scale that makes it as tall as Skate 3's skeleton (even scale).
    int FitNow = Avatar::FitFortnite;
    float FnScale = 1.f;
    float BodyScale = 1.f;

    // Measures a character mesh as it is shown: from each posed bone to the posed bone above it (along the bones in
    // between, so a bent neck or spine does not count as a shorter one), against the model's own length. Only for
    // the log, the sizes are built from the model itself. It measures the bones, not what the engine's by-name
    // lookups give (GetBoneTransform, GetSocketLocation): those return an attachment point of that name first, and
    // Fortnite's body has a "Foot_L" and a "Foot_R", 9.4 cm from the ankles. (With them the legs seemed 19% longer
    // in Fortnite than in the model, and the even scale came out smaller than Fortnite's size.)
    struct Ruler
    {
        struct Length { std::string Name; std::vector<int> Chain; float Model = 0, Shown = 0; };
        const UObject* Asset = nullptr;
        std::vector<FName> Names;
        std::vector<Mat4> Ref;          // the model's reference pose, seen from its root bone
        std::vector<Length> Lengths;

        bool Measure(USkinnedMeshComponent* Mesh);
    };
    Ruler BodyRuler, OutfitRuler;   // the base body; the visible outfit part with the feet
    ULONGLONG SkatedAt = 0;         // when the character last left the skater's pose
    int SizeCheckIn = 0;            // frames until the size on screen is measured and logged (0: not waiting)
    int FootL = -1, FootR = -1;     // Mapped indices of the feet
    std::vector<Mat4> Shown;        // this frame's bone world transforms (Mapped order)
    std::vector<Vec3> FitPositions;

    struct Follower
    {
        USkinnedMeshComponent* Component;
        USkinnedMeshComponent* OriginalLeader;
        int32 Index;   // GObjects slot: Fortnite can destroy and rebuild outfit parts at any time
        // Fortnite's outfit physics (OutfitPhysics.h): the part stays on its own animation, which copies the
        // skater's pose and adds its swinging bones and cloth, instead of following the pose mesh.
        bool bOwn = false;
        bool bRefused = false;     // its own animation did not end up in the skater's pose: pose mesh only
        bool bSeen = false;        // seen in the skater's pose on its own animation (logged once)
        ULONGLONG Since = 0, OffSince = 0;

        bool Alive() const { return Component && UObject::GObjects->GetByIndex(Index) == Component; }
    };

    struct BoardPiece
    {
        UProceduralMeshComponent* Mesh;
        uint32_t Bone;
        uint32_t Texture;   // Skate 3 board texture (0 = the deck graphic)
        int Sections;       // mesh sections (MakeBoardMeshes)
    };
    // The deck's two mesh sections: its faces, and the rim around them (the other pieces have one section).
    enum DeckSection : int { DeckFaces = 0, DeckRim = 1 };
    USkeletalMeshComponent* Body = nullptr;
    UPoseableMeshComponent* Poser = nullptr;
    const UObject* PosedAsset = nullptr;   // the mesh Body had when the skater was set up on it (BodyChanged)
    ULONGLONG PosedAt = 0;                 // when that was
    std::vector<MappedBone> Mapped;

    bool bOutfitPhysics = true;           // mod_settings fortnite_physics
    BodyPose::Skeleton BodyBones;         // the base body's skeleton, with the bones the skater poses
    std::vector<FTransform> SkaterPose;   // this frame's pose of every bone, in the body mesh's space

    // Body fit modes other than Skate 3 shape: every bone keeps the rotation Skate 3 gives it, but sits
    // off its mapped ancestor by the Fortnite reference offset (times the even scale), so the body keeps
    // its own proportions. Then the whole body moves so the feet are on Skate 3's feet. Mapped is in
    // Fortnite bone order, so every ancestor is placed before its children.
    void FitBody(std::vector<Mat4>& W)
    {
        const float S = FitNow == Avatar::FitEvenScale ? BodyScale : FnScale;
        FitPositions.resize(W.size());
        for (size_t i = 0; i < W.size(); i++)
        {
            const int A = Mapped[i].Ancestor;
            FitPositions[i] = (A < 0 || A >= int(i)) ? W[i].Translation()
                : FitPositions[size_t(A)] + W[size_t(A)].Rotation().TransformVector(Mapped[i].Rest) * S;
        }
        Vec3 Shift{};
        int Feet = 0;
        for (const int F : { FootL, FootR })
            if (F >= 0 && F < int(W.size())) { Shift = Shift + (W[size_t(F)].Translation() - FitPositions[size_t(F)]); Feet++; }
        if (Feet) Shift = Shift * (1.f / float(Feet));
        for (size_t i = 0; i < W.size(); i++)
            W[i].SetTranslation(FitPositions[i] + Shift);
    }

    std::vector<Follower> Followers;
    std::vector<BoardPiece> Board;
    bool bBoardWrap = true;                        // mod_settings.txt board_wrap
    UMaterialInstanceDynamic* WrapDeck = nullptr;  // the wrap on the deck (SetupWrapDeck; null = no wrap)
    UMaterialInstanceDynamic* WrapRim = nullptr;   // and on its rim (null = the same as the faces)

    UMaterialInstanceDynamic* PlainBoardMaterial(ACharacter* Character, uint32_t Texture);
    UMaterialInstanceDynamic* BoardMaterial(ACharacter* Character, uint32_t Texture);

    void ApplyBoardMaterials(ACharacter* Character)
    {
        for (BoardPiece& P : Board)
        {
            const bool bWrap = P.Texture == 0 && bBoardWrap && WrapDeck;
            for (int s = 0; s < P.Sections; s++)
            {
                UMaterialInterface* Use = !bWrap ? nullptr : s == DeckRim && WrapRim ? WrapRim : WrapDeck;
                // Skate 3's own board textures (skate-data/board/tex0-2.png) on a lit material; flat colours
                // only if a texture cannot be loaded.
                if (!Use) Use = BoardMaterial(Character, P.Texture);
                if (!Use) Use = PlainBoardMaterial(Character, P.Texture);
                if (Use && P.Mesh) P.Mesh->SetMaterial(s, Use);
            }
        }
    }

    std::vector<float> SkateBones;
    bool bLeading = false;
    bool bLoggedSkeleton = false;
    std::string LastMontage;
    UMaterialInstanceDynamic* BoardMaterials[3] = {};

    // Replays (ReplayTrack.cpp). For the recorder: this frame's shown pose as world transforms (Mapped
    // order, then Board order), the board's meshes and the wrap on the deck. When playing a replay back:
    // the bones the recording sets, and the live board-graphic setting to put back afterwards.
    std::vector<FTransform> LastBones, LastPieces;
    std::vector<Avatar::BoardPartData> Geometry;
    std::string LastWrapPath;
    std::vector<FName> ReplayBones;
    bool bLiveBoardWrap = true;
    bool bReplayShown = false;

    FName Name(const char* Text)
    {
        std::wstring Wide(Text, Text + strlen(Text));
        return UKismetStringLibrary::Conv_StringToName(FString(Wide.c_str()));
    }

    FTransform Identity()
    {
        FTransform T{};
        T.Rotation.W = 1;
        T.Scale3D = FVector{ 1, 1, 1 };
        return T;
    }

    template<typename T>
    TArray<T> View(std::vector<T>& V) { return TArray<T>(V.data(), int32(V.size()), int32(V.size())); }

    int SkateBone(const char* Wanted)
    {
        const uint32_t N = Api.BoneCount(Engine);
        for (uint32_t i = 0; i < N; i++)
            if (strcmp(Api.BoneName(Engine, i), Wanted) == 0)
                return int(i);
        return -1;
    }

    Mat4 SkateBind(int Index)
    {
        float M[16];
        return Index >= 0 && Api.BoneBind(Engine, uint32_t(Index), M) ? Mat4::FromArray(M) : Mat4{};
    }

    // Upright frame of a skeleton from hips, head and the two upper arms.
    Mat4 BodyFrame(const Vec3& Hips, const Vec3& Head, const Vec3& LeftArm, const Vec3& RightArm)
    {
        const Vec3 Up = (Head - Hips).Normal();
        Vec3 Left = LeftArm - RightArm;
        Left = (Left - Up * Left.Dot(Up)).Normal();
        return Mat4::FromBasis(Left.Cross(Up), Left, Up);
    }

    void SetLeading(bool bLead)
    {
        for (const Follower& F : Followers)
        {
            if (!F.Alive() || F.bOwn) continue;   // on its own animation, skating or not
            if (bLead)
                F.Component->SetLeaderPoseComponent(Poser, true, true);
            else
                F.Component->SetLeaderPoseComponent(F.OriginalLeader, true, true);
        }
        OutfitPhysics::SetActive(bLead);
        bLeading = bLead;
    }

    // ---- Fortnite's outfit physics (OutfitPhysics.h) ----

    bool PhysicsWanted() { return bOutfitPhysics && OutfitPhysics::Ready(); }

    // The body's skeleton for the whole pose. Posed: the body's bone of each transform the skater gives.
    void BuildBodyBones(const std::vector<int>& Posed)
    {
        const int Count = Body->GetNumBones();
        std::vector<std::string> Names;
        std::vector<int> Parents;
        std::vector<FTransform> Ref;
        for (int i = 0; i < Count; i++)
        {
            const FName BoneName = Body->GetBoneName(i);
            Names.push_back(BoneName.ToString());
            Parents.push_back(Body->GetBoneIndex(Body->GetParentBone(BoneName)));
            Ref.push_back(Body->GetRefPoseTransform(i));
        }
        BodyBones.Build(Names, Parents, Ref, Posed);
        SkaterPose.clear();
    }

    // The skater's bones (world transforms) as the body's whole pose, handed to the parts' own animation.
    void FillSkaterPose(const FTransform* World, size_t N)
    {
        if (!PhysicsWanted() || BodyBones.Bones.empty()) return;
        BodyBones.Fill(World, N, Body->K2_GetComponentToWorld(), SkaterPose);
        OutfitPhysics::SetPose(SkaterPose, PosedAsset);
    }

    // Part animations (by class name) that did not end up in the skater's pose, and how often: after the second
    // time one is not tried again, or the outfit would show a wrong pose for a moment at every start.
    std::vector<std::pair<int32, int>> Refusals;

    int32 AnimClassOf(USkinnedMeshComponent* Part)
    {
        const UAnimInstance* Anim = Part->IsA(USkeletalMeshComponent::StaticClass()) ? static_cast<USkeletalMeshComponent*>(Part)->AnimScriptInstance : nullptr;
        return Anim && Anim->Class ? Anim->Class->Name.ComparisonIndex : 0;
    }

    void CountRefusal(USkinnedMeshComponent* Part)
    {
        const int32 Class = AnimClassOf(Part);
        for (auto& [Known, Count] : Refusals)
            if (Known == Class) { Count++; return; }
        Refusals.push_back({ Class, 1 });
    }

    // The part's own animation copies the body's pose (or that of another part which does).
    bool TakesThePose(const Follower& F, int MinAsks, ULONGLONG Within)
    {
        if (F.bRefused || F.Component == Body || F.OriginalLeader || !F.Component->IsA(USkeletalMeshComponent::StaticClass()))
            return false;
        if (!Refusals.empty())
        {
            const int32 Class = AnimClassOf(F.Component);
            for (const auto& [Known, Count] : Refusals)
                if (Known == Class && Count >= 2) return false;
        }
        const OutfitPhysics::Ask A = OutfitPhysics::LastAsk(F.Component);
        if (A.Count < MinAsks || GetTickCount64() - A.At > Within) return false;
        if (A.bBody) return true;
        return std::any_of(Followers.begin(), Followers.end(), [&](const Follower& O) { return O.bOwn && O.Index == A.Source; });
    }

    // How far (cm) the part's main bones are from the pose handed over, less what each may differ by.
    float PartOff(USkinnedMeshComponent* Part, std::string* List)
    {
        struct Check { const char* Bone; float Allowed; };
        static constexpr Check Checks[] = { { "pelvis", 12.f }, { "foot_l", 12.f }, { "foot_r", 12.f }, { "hand_l", 20.f }, { "hand_r", 20.f }, { "head", 25.f } };
        static const std::vector<FName> CheckNames = []
        {
            std::vector<FName> V;
            for (const Check& C : Checks) V.push_back(Name(C.Bone));
            return V;
        }();
        float Worst = -1000.f;
        for (size_t i = 0; i < CheckNames.size(); i++)
        {
            const int32 At = Body->GetBoneIndex(CheckNames[i]);
            if (At < 0 || size_t(At) >= SkaterPose.size() || Part->GetBoneIndex(CheckNames[i]) < 0) continue;
            const FTransform Has = Part->GetBoneTransform(CheckNames[i], ERelativeTransformSpace::RTS_Component);
            const float Off = float(BodyPose::Distance(Has, SkaterPose[size_t(At)]));
            Worst = std::max(Worst, Off - Checks[i].Allowed);
            if (List)
            {
                char Text[64];
                snprintf(Text, sizeof(Text), "%s %.1f, ", Checks[i].Bone, Off);
                *List += Text;
            }
        }
        return Worst;
    }

    std::string AnimOf(USkinnedMeshComponent* Part)
    {
        if (!Part->IsA(USkeletalMeshComponent::StaticClass())) return "no animation";
        auto* Mesh = static_cast<USkeletalMeshComponent*>(Part);
        auto ClassOf = [](UAnimInstance* A) { return A && A->Class ? A->Class->GetName() : std::string("none"); };
        return "animation " + ClassOf(Mesh->AnimScriptInstance) + ", physics blueprint " + ClassOf(Mesh->PostProcessAnimInstance);
    }

    // Every frame, before the new pose is made: parts whose own animation asks for the body's pose go on it,
    // and one that does not end up in the pose goes back to the pose mesh. SkaterPose is still the pose
    // those animations were given.
    void TickOutfitPhysics()
    {
        if (!bLeading || !Poser) return;
        const ULONGLONG Now = GetTickCount64();
        static ULONGLONG LastCheck = 0;
        const bool bCheck = Now - LastCheck >= 100;
        if (bCheck) LastCheck = Now;
        const bool bWanted = PhysicsWanted();
        for (Follower& F : Followers)
        {
            if (!F.Alive()) continue;
            if (!F.bOwn)
            {
                if (!bWanted || SkaterPose.empty() || !TakesThePose(F, 2, 250)) continue;
                F.bOwn = true;
                F.Since = Now;
                F.OffSince = 0;
                F.Component->SetLeaderPoseComponent(F.OriginalLeader, true, true);
                Log("[outfit] %s: on its own animation, with Fortnite's physics (%s)", F.Component->GetName().c_str(), AnimOf(F.Component).c_str());
                continue;
            }
            const char* Why = bWanted ? nullptr : "outfit physics switched off";
            if (bWanted && bCheck && Now - F.Since > 300 && !SkaterPose.empty())
            {
                std::string List;
                const float Off = PartOff(F.Component, F.bSeen ? nullptr : &List);
                if (Off <= 0.f)
                {
                    F.OffSince = 0;
                    if (!F.bSeen) { F.bSeen = true; Log("[outfit] %s: in the skater's pose (cm off: %s)", F.Component->GetName().c_str(), List.c_str()); }
                }
                else if (!F.Component->WasRecentlyRendered(0.2f)) F.OffSince = 0;   // not drawn: Fortnite may not animate it
                else if (!F.OffSince) F.OffSince = Now;
                else if (Now - F.OffSince > 500)
                {
                    // Still asking, yet somewhere else: its animation does not show the pose. Not asking any more
                    // (a paused replay moved to another moment): it can come back when it animates again.
                    F.bRefused = TakesThePose(F, 1, 250);
                    Why = F.bRefused ? "its own animation does not follow the skater" : "its own animation stands still";
                    if (F.bRefused) CountRefusal(F.Component);
                    List.clear();
                    PartOff(F.Component, &List);
                    Log("[outfit] %s: cm off the skater's pose: %s", F.Component->GetName().c_str(), List.c_str());
                }
            }
            if (!Why) continue;
            F.bOwn = false;
            F.Component->SetLeaderPoseComponent(Poser, true, true);
            Log("[outfit] %s: follows the pose mesh, no physics (%s)", F.Component->GetName().c_str(), Why);
        }
    }

    // Fortnite rebuilds or re-links outfit parts during a session (loadout refresh, respawn after a
    // bail, weapon swaps). A part that went back to following the base Mesh shows the A-pose: the
    // base only copies the poser, so it has no pose of its own to give. Once a second, every part
    // with the character skeleton is put back on the poser and new parts are added; parts that
    // were destroyed are dropped. Logged when anything changes, with the part count (a growing
    // count would mean parts pile up on the character). Ten times a second at first: a new character's
    // outfit arrives in pieces (a replay moved to another moment).
    void RelinkParts(ACharacter* Character)
    {
        static ULONGLONG Last = 0;
        const ULONGLONG Now = GetTickCount64();
        if (!bLeading || !Poser || !Body || Now - Last < (Now - PosedAt < 5000 ? 100u : 1000u)) return;
        Last = Now;
        Followers.erase(std::remove_if(Followers.begin(), Followers.end(), [](const Follower& F) { return !F.Alive(); }), Followers.end());
        const FName PelvisName = Name("pelvis");
        TArray<UActorComponent*> Components = Character->K2_GetComponentsByClass(USkinnedMeshComponent::StaticClass());
        int Relinked = 0, Added = 0;
        for (int i = 0; i < Components.Num(); i++)
        {
            auto* Skinned = static_cast<USkinnedMeshComponent*>(Components[i]);
            if (!Skinned || Skinned == Poser || !Skinned->GetSkinnedAsset()) continue;
            if (Skinned != Body && Skinned->GetBoneIndex(PelvisName) < 0) continue;
            auto It = std::find_if(Followers.begin(), Followers.end(), [&](const Follower& F) { return F.Component == Skinned; });
            if (It == Followers.end())
            {
                USkinnedMeshComponent* Leader = Skinned->LeaderPoseComponent.Get();
                Followers.push_back({ Skinned, Leader == Poser ? (Skinned == Body ? nullptr : Body) : Leader, Skinned->Index });
                Added++;
            }
            It = std::find_if(Followers.begin(), Followers.end(), [&](const Follower& F) { return F.Component == Skinned; });
            USkinnedMeshComponent* Wanted = It->bOwn ? It->OriginalLeader : Poser;
            if (Skinned->LeaderPoseComponent.Get() != Wanted)
            {
                Skinned->SetLeaderPoseComponent(Wanted, true, true);
                Relinked++;
            }
        }
        static int LastCount = -1;
        if (Relinked || Added || Components.Num() != LastCount)
            Log("[avatar] %d skinned parts on the character, %zu follow the skater pose; re-linked %d, new %d",
                Components.Num(), Followers.size(), Relinked, Added);
        LastCount = Components.Num();
    }

    // The lengths as the mesh shows them now, in the world (Shown). False if it has none of the posed bones.
    bool Ruler::Measure(USkinnedMeshComponent* Mesh)
    {
        const UObject* Has = Mesh ? Mesh->GetSkinnedAsset() : nullptr;
        if (!Has) return false;
        if (Asset != Has)
        {
            *this = Ruler{};
            Asset = Has;
            const int Count = Mesh->GetNumBones();
            std::vector<int> Parent(size_t(Count), -1);
            std::vector<char> Posed(size_t(Count), 0);
            for (int i = 0; i < Count; i++)
            {
                Names.push_back(Mesh->GetBoneName(i));
                const int Up = i ? Mesh->GetBoneIndex(Mesh->GetParentBone(Names.back())) : -1;
                Parent[size_t(i)] = Up < i ? Up : -1;
                Ref.push_back(Parent[size_t(i)] >= 0 ? Ref[size_t(Up)] * FromTransform(Mesh->GetRefPoseTransform(i)) : Mat4{});
            }
            for (const BonePair& P : Pairs)
                if (const int32 i = Mesh->GetBoneIndex(Name(P.Fn)); i >= 0 && i < Count) Posed[size_t(i)] = 1;
            for (int i = 0; i < Count; i++)
            {
                if (!Posed[size_t(i)]) continue;
                Length L;
                L.Name = Names[size_t(i)].ToString();
                L.Chain.push_back(i);
                int Up = Parent[size_t(i)];
                for (; Up >= 0; Up = Parent[size_t(Up)])
                {
                    L.Model += (Ref[size_t(Up)].Translation() - Ref[size_t(L.Chain.back())].Translation()).Length();
                    L.Chain.push_back(Up);
                    if (Posed[size_t(Up)]) break;
                }
                if (Up >= 0 && L.Model > 1.f) Lengths.push_back(L);   // (none posed above the pelvis)
            }
        }
        if (Lengths.empty()) return false;
        // Each bone against its place in the reference pose, both seen from the root.
        auto At = [&](int i)
        {
            const FVector Off = Mesh->GetDeltaTransformFromRefPose(Names[size_t(i)], Names[0]).Translation;
            return Ref[size_t(i)].TransformPoint(Vec3{ float(Off.X), float(Off.Y), float(Off.Z) });
        };
        const float Scale = float(Mesh->K2_GetComponentToWorld().Scale3D.Z);
        for (Length& L : Lengths)
        {
            L.Shown = 0.f;
            Vec3 Last = At(L.Chain[0]);
            for (size_t c = 1; c < L.Chain.size(); c++)
            {
                const Vec3 Next = At(L.Chain[c]);
                L.Shown += (Next - Last).Length() * Scale;
                Last = Next;
            }
        }
        return true;
    }

    // The shortest and the longest of the shown lengths against the base body's model at this scale.
    std::string SizeText(const Ruler& Shown, float Scale)
    {
        float Low = 1e9f, High = 0.f;
        std::string LowName, HighName;
        for (const Ruler::Length& L : Shown.Lengths)
            for (const Ruler::Length& M : BodyRuler.Lengths)
            {
                if (_stricmp(M.Name.c_str(), L.Name.c_str()) != 0) continue;
                const float R = L.Shown / (M.Model * Scale);
                if (R < Low) { Low = R; LowName = L.Name; }
                if (R > High) { High = R; HighName = L.Name; }
            }
        char Text[160];
        snprintf(Text, sizeof(Text), "x%.3f (%s) to x%.3f (%s)", Low, LowName.c_str(), High, HighName.c_str());
        return High > 0.f ? Text : "not measured";
    }

    // The same for the visible outfit part with the feet, if this is it (else empty).
    std::string OutfitSizeText(USkinnedMeshComponent* Part, float Scale)
    {
        static const FName Pelvis = Name("pelvis"), Foot = Name("foot_l");
        if (Part->GetBoneIndex(Pelvis) < 0 || Part->GetBoneIndex(Foot) < 0 || !OutfitRuler.Measure(Part)) return "";
        return ", the visible outfit (" + Part->GetName() + ") " + SizeText(OutfitRuler, Scale);
    }

    bool BuildRetarget()
    {
        Mapped.clear();
        const int Count = Body->GetNumBones();

        // Reference pose of the Fortnite skeleton in component space.
        std::vector<Mat4> Ref(Count);
        std::vector<int> Parent(Count, -1);
        std::vector<std::string> Names(Count);
        for (int i = 0; i < Count; i++)
        {
            const FName BoneName = Body->GetBoneName(i);
            Names[i] = BoneName.ToString();
            Parent[i] = Body->GetBoneIndex(Body->GetParentBone(BoneName));
            const Mat4 Local = FromTransform(Body->GetRefPoseTransform(i));
            Ref[i] = Parent[i] >= 0 && Parent[i] < i ? Ref[Parent[i]] * Local : Local;
        }
        if (!bLoggedSkeleton)
        {
            bLoggedSkeleton = true;
            std::string List;
            for (int i = 0; i < Count; i++)
                List += Names[i] + "(" + std::to_string(Parent[i]) + ") ";
            Log("Fortnite skeleton: %d bones: %s", Count, List.c_str());
        }
        auto FnBone = [&](const char* Wanted) -> int
        {
            for (int i = 0; i < Count; i++)
                if (Names[i] == Wanted) return i;
            return -1;
        };

        const int Pelvis = FnBone("pelvis"), Head = FnBone("head"), ArmL = FnBone("upperarm_l"), ArmR = FnBone("upperarm_r");
        const int SHips = SkateBone("HIPS"), SHead = SkateBone("HEAD"), SArmL = SkateBone("LEFTARM"), SArmR = SkateBone("RIGHTARM");
        if (Pelvis < 0 || Head < 0 || ArmL < 0 || ArmR < 0 || SHips < 0 || SHead < 0 || SArmL < 0 || SArmR < 0)
        {
            Log("Retarget: missing core bones (fortnite %d %d %d %d, skate %d %d %d %d)", Pelvis, Head, ArmL, ArmR, SHips, SHead, SArmL, SArmR);
            return false;
        }

        // Rotation taking the Fortnite reference body onto the skate reference body.
        const Mat4 FnFrame = BodyFrame(Ref[Pelvis].Translation(), Ref[Head].Translation(), Ref[ArmL].Translation(), Ref[ArmR].Translation());
        const Mat4 SkFrame = BodyFrame(SkateBind(SHips).Translation(), SkateBind(SHead).Translation(),
            SkateBind(SArmL).Translation(), SkateBind(SArmR).Translation());
        const Mat4 Align = SkFrame * FnFrame.RigidInverse();

        std::vector<Mat4> Fits(Count, Align);
        std::string Missing;
        for (const BonePair& P : Pairs)
        {
            const int F = FnBone(P.Fn), S = SkateBone(P.Skate);
            if (F < 0 || S < 0) { Missing += std::string(P.Fn) + " "; continue; }

            // Line up this bone's direction (towards its child) with the skate bone's.
            Mat4 Fit = Parent[F] >= 0 ? Fits[Parent[F]] : Align;
            const int FC = P.FnChild ? FnBone(P.FnChild) : -1, SC = P.SkateChild ? SkateBone(P.SkateChild) : -1;
            if (FC >= 0 && SC >= 0)
            {
                const Vec3 DirF = Align.TransformVector(Ref[FC].Translation() - Ref[F].Translation()).Normal();
                const Vec3 DirS = (SkateBind(SC).Translation() - SkateBind(S).Translation()).Normal();
                Fit = Mat4::Arc(DirF, DirS) * Align;
            }
            Fit.SetTranslation(Vec3{});
            Fit.SetTranslation(SkateBind(S).Translation() - Fit.TransformVector(Ref[F].Translation()));
            Fits[F] = Fit;

            MappedBone M;
            M.FnIndex = F;
            M.FnName = Body->GetBoneName(F);
            M.SkateIndex = S;
            M.Offset = SkateBind(S).RigidInverse() * Fit * Ref[F];
            Mapped.push_back(M);
        }
        // Parents before children, so each bone is set relative to an up-to-date parent.
        std::sort(Mapped.begin(), Mapped.end(), [](const MappedBone& A, const MappedBone& B) { return A.FnIndex < B.FnIndex; });
        Log("Retarget: %zu bones mapped%s%s", Mapped.size(), Missing.empty() ? "" : ", missing: ", Missing.c_str());

        // Body fit (Avatar::SetBodyFit): each bone's place off its nearest mapped Fortnite ancestor in the
        // model's reference pose, the feet, and the even scale (Skate 3's height / Fortnite's). The model's own
        // lengths are what Fortnite shows: its animations are made for them and change none.
        std::vector<int> MappedOf(size_t(Count), -1);
        for (size_t m = 0; m < Mapped.size(); m++) MappedOf[size_t(Mapped[m].FnIndex)] = int(m);
        FootL = FootR = -1;
        for (size_t m = 0; m < Mapped.size(); m++)
        {
            MappedBone& M = Mapped[m];
            M.Ancestor = -1;
            int Up = Parent[size_t(M.FnIndex)];
            for (int Guard = 0; Up >= 0 && Up < Count && Guard < Count; Guard++, Up = Parent[size_t(Up)])
                if (MappedOf[size_t(Up)] >= 0) { M.Ancestor = MappedOf[size_t(Up)]; break; }
            M.Rest = M.Ancestor >= 0 ? Ref[size_t(Mapped[size_t(M.Ancestor)].FnIndex)].RigidInverse().TransformPoint(Ref[size_t(M.FnIndex)].Translation())
                                     : Vec3{};
            if (Names[size_t(M.FnIndex)] == "foot_l") FootL = int(m);
            if (Names[size_t(M.FnIndex)] == "foot_r") FootR = int(m);
        }
        auto FnLength = [&](const char* A, const char* B)
        {
            const int a = FnBone(A), b = FnBone(B);
            return a >= 0 && b >= 0 ? (Ref[size_t(b)].Translation() - Ref[size_t(a)].Translation()).Length() : 0.f;
        };
        auto SkLength = [&](const char* A, const char* B)
        {
            const int a = SkateBone(A), b = SkateBone(B);
            return a >= 0 && b >= 0 ? (SkateBind(b).Translation() - SkateBind(a).Translation()).Length() : 0.f;
        };
        const float FnLegs = FnLength("thigh_l", "calf_l") + FnLength("calf_l", "foot_l") + FnLength("thigh_r", "calf_r") + FnLength("calf_r", "foot_r");
        const float SkLegs = SkLength("LEFTUPLEG", "LEFTLEG") + SkLength("LEFTLEG", "LEFTFOOT") + SkLength("RIGHTUPLEG", "RIGHTLEG") + SkLength("RIGHTLEG", "RIGHTFOOT");

        // How tall each skeleton stands: the head joint's height in the reference poses, which both stand upright on
        // height 0. (The even scale used to match the legs only. Fortnite's are longer and its torso is shorter,
        // so the whole character came out smaller, not bigger: x0.92 - x0.95.)
        const float Ankle = FootL >= 0 && FootR >= 0 ? 0.5f * (Ref[size_t(Mapped[size_t(FootL)].FnIndex)].Translation().Z
                                                             + Ref[size_t(Mapped[size_t(FootR)].FnIndex)].Translation().Z) : 0.f;
        const float FnHeight = Ref[size_t(Head)].Translation().Z, SkHeight = SkateBind(SHead).Translation().Z;
        const bool bHeights = FnHeight > 80.f && FnHeight < 300.f && SkHeight > 80.f && SkHeight < 300.f && Ankle > 0.f && Ankle < 25.f;
        FnScale = float(Body->K2_GetComponentToWorld().Scale3D.Z);
        if (!(FnScale > 0.2f && FnScale < 5.f)) FnScale = 1.f;
        BodyScale = bHeights ? std::clamp(SkHeight / FnHeight, 0.5f, 2.f) : FnScale;
        Log("Body fit: standing height to the head joint: Fortnite %.1f cm (shown at x%.3f), Skate 3 %.1f cm -> even scale x%.3f%s; ankle %.1f / %.1f cm; "
            "leg %.1f / %.1f cm; hips to head %.1f / %.1f cm; feet %d %d",
            FnHeight, FnScale, SkHeight, BodyScale, bHeights ? "" : " (heights not usable: Fortnite's size)", Ankle,
            SkateBind(SkateBone("LEFTFOOT")).Translation().Z, FnLegs * 0.5f, SkLegs * 0.5f,
            (Ref[size_t(Head)].Translation() - Ref[size_t(Pelvis)].Translation()).Length(),
            (SkateBind(SHead).Translation() - SkateBind(SHips).Translation()).Length(), FootL, FootR);
        return !Mapped.empty();
    }

    UMaterialInstanceDynamic* BoardMaterial(ACharacter* Character, uint32_t Texture)
    {
        if (Texture >= 3) Texture = 0;
        if (BoardMaterials[Texture])
            return BoardMaterials[Texture];

        static UMaterialInterface* Parent = nullptr;
        if (!Parent)
            Parent = FindMaterialByName("Widget3DPassThrough_Opaque");
        UTexture2D* Tex = UKismetRenderingLibrary::ImportFileAsTexture2D(Character, FString(BoardTexture[Texture].c_str()));
        // Lit (shaded by Fortnite's lights, like the placed objects); the unlit pass-through only
        // when no lit material takes the texture.
        if (Tex)
            if (UMaterialInstanceDynamic* Lit = DropperWorld::LitMaterial(Character, Tex))
            {
                KeepAlive(Tex);
                Log("Board texture %u: lit material", Texture);
                BoardMaterials[Texture] = Lit;
                return Lit;
            }
        if (!Parent || !Tex)
        {
            Log("Board material: parent %p texture %p (texture %u)", Parent, Tex, Texture);
            return nullptr;
        }
        UMaterialInstanceDynamic* M = UKismetMaterialLibrary::CreateDynamicMaterialInstance(Character, Parent, FName(), EMIDCreationFlags::None);
        if (M)
        {
            M->SetTextureParameterValue(Name("SlateUI"), Tex);
            KeepAlive(M);     // cached here while the wrap is shown instead (key 7)
            KeepAlive(Tex);
        }
        Log("Board texture %u: %dx%d %p, material %p reads back texture %p", Texture,
            Tex->Blueprint_GetSizeX(), Tex->Blueprint_GetSizeY(), Tex, M, M ? M->K2_GetTextureParameterValue(Name("SlateUI")) : nullptr);
        BoardMaterials[Texture] = M;
        return M;
    }

    // The player's equipped Fortnite wrap (locker "Wraps"), for the deck. AFortPlayerPawn::
    // CosmeticLoadout (FFortAthenaLoadout) at 0x30F0: ItemWrapOverride +0xB8, ItemWraps +0xC0;
    // UAthenaItemWrapDefinition::ItemWrapMaterial (soft pointer) at 0x7B0.
    //
    // Fortnite never puts that material on an item as it is. Its asset data holds versions of it made for each kind
    // of item (vehicle, weapon, character); the item gets its version, and with it the item's own textures. The
    // one that matters is the customization mask: red = the wrap, blue = the wrap's plain trim colour, green =
    // creases (127 = none). The deck gets the vehicle version, set up like Fortnite's own board, the Driftboard
    // (MI_HoverBoard_BR and its mask T_Jackal_Athena_CM). Its shader lays the wrap on from above, along the mesh's
    // own axes (nose = x), and moves it with the game's clock, so nothing has to be done per frame.
    // (Tried before: the wrap's material as it is with an all-white mask. White is trim colour everywhere,
    // which is near black for the wrap it was tried with, so it was taken for a material that cannot render here.)
    UMaterialInterface* WrapMaterial = nullptr;  // the equipped wrap's own material (set by WrapTextureOf)

    // A plain opaque lit material that renders on procedural meshes in the cooked game. (The UI
    // pass-through material used before has no shaders for this mesh type: Unreal drew its grey
    // checker "default material" instead.)
    UMaterialInterface* PlainMaterial()
    {
        static UMaterialInterface* Plain = nullptr;
        static bool bTried = false;
        if (!Plain && !bTried)
        {
            bTried = true;
            Plain = FindMaterialByName("BasicShapeMaterial");   // (FindObjectFast found its package)
            if (!Plain)
            {
                const FSoftObjectPath Path = UKismetSystemLibrary::MakeSoftObjectPath(FString(L"/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
                UObject* O = UKismetSystemLibrary::LoadAsset_Blocking(UKismetSystemLibrary::Conv_SoftObjPathToSoftObjRef(Path));
                if (O && O->IsA(UMaterialInterface::StaticClass())) Plain = static_cast<UMaterialInterface*>(O);
            }
            Log("Board: plain material %s", Plain ? Plain->GetFullName().c_str() : "NOT FOUND");
            if (Plain) KeepAlive(Plain);
        }
        return Plain;
    }

    // Flat colours of the Skate 3 board textures (their average colour; tex0 = deck, 1 = trucks, 2 = wheels).
    UMaterialInstanceDynamic* PlainBoardMaterial(ACharacter* Character, uint32_t Texture)
    {
        static UMaterialInstanceDynamic* Made[3] = {};
        if (Texture >= 3) Texture = 0;
        if (Made[Texture]) return Made[Texture];
        UMaterialInterface* Plain = PlainMaterial();
        if (!Plain) return nullptr;
        static const FLinearColor Colors[3] = {
            { 74 / 255.f, 81 / 255.f, 93 / 255.f, 1 }, { 139 / 255.f, 140 / 255.f, 146 / 255.f, 1 }, { 153 / 255.f, 150 / 255.f, 145 / 255.f, 1 } };
        UMaterialInstanceDynamic* M = UKismetMaterialLibrary::CreateDynamicMaterialInstance(Character, Plain, FName(), EMIDCreationFlags::None);
        if (M)
        {
            auto Lin = [](float c) { return std::pow(c, 2.2f); };
            const FLinearColor& C = Colors[Texture];
            M->SetVectorParameterValue(Name("Color"), FLinearColor{ Lin(C.R), Lin(C.G), Lin(C.B), 1 });
            KeepAlive(M);
        }
        Made[Texture] = M;
        return M;
    }

    // The material on the item the player is holding: Fortnite applies the equipped wrap to it, so
    // it is the wrap exactly as it looks on the weapon.
    // Static mesh parts first (their materials have shaders for the board's mesh type).
    UMaterialInterface* HeldItemMaterial(ACharacter* Character)
    {
        static UClass* FortPawn = UObject::FindClassFast("FortPawn");
        if (!FortPawn || !Character->IsA(FortPawn)) return nullptr;
        AActor* Weapon = *reinterpret_cast<AActor**>(reinterpret_cast<uint8*>(Character) + 0x9F8);
        if (!Weapon || !Weapon->IsA(AActor::StaticClass())) return nullptr;
        UMaterialInterface* Best = nullptr;
        int BestScore = -1;
        std::string List;
        TArray<UActorComponent*> Comps = Weapon->K2_GetComponentsByClass(UMeshComponent::StaticClass());
        for (int i = 0; i < Comps.Num(); i++)
        {
            UMeshComponent* M = static_cast<UMeshComponent*>(Comps[i]);
            if (!M) continue;
            UMaterialInterface* Mat = M->GetMaterial(0);
            if (!Mat) continue;
            const bool bStatic = M->IsA(UStaticMeshComponent::StaticClass());
            List += M->GetName() + (bStatic ? "[static]=" : "[skeletal]=") + Mat->GetName() + " ";
            const int Score = (bStatic ? 2 : 1) + (M->IsVisible() ? 1 : 0);
            if (Score > BestScore) { BestScore = Score; Best = Mat; }
        }
        Log("Held item %s: meshes %s-> deck uses %s", Weapon->GetName().c_str(), List.empty() ? "(none) " : List.c_str(),
            Best ? Best->GetName().c_str() : "(none)");
        return Best;
    }

    bool bDumpWrap = false;   // set with the wrap survey: the deck's wrap texture is saved as Logs\wrap_<name>.png

    // Draws the texture into a render target and saves it, so what the deck gets can be looked at.
    void DumpWrapTexture(UObject* Context, UTexture* T)
    {
        if (!bDumpWrap || !T) return;
        UTextureRenderTarget2D* Rt = UKismetRenderingLibrary::CreateRenderTarget2D(Context, 512, 512, ETextureRenderTargetFormat::RTF_RGBA8,
                                                                                   FLinearColor{ 0, 0, 0, 1 }, false, false);
        if (!Rt) { Log("[wrap survey] could not make a render target"); return; }
        UCanvas* Canvas = nullptr;
        FVector2D Size{};
        FDrawToRenderTargetContext Ctx{};
        UKismetRenderingLibrary::BeginDrawCanvasToRenderTarget(Context, Rt, &Canvas, &Size, &Ctx);
        if (Canvas)
            Canvas->K2_DrawTexture(T, FVector2D{ 0, 0 }, FVector2D{ 512, 512 }, FVector2D{ 0, 0 }, FVector2D{ 1, 1 },
                                   FLinearColor{ 1, 1, 1, 1 }, EBlendMode::BLEND_Opaque, 0.f, FVector2D{ 0.5, 0.5 });
        UKismetRenderingLibrary::EndDrawCanvasToRenderTarget(Context, Ctx);
        const std::wstring Dir = ModPathW("Logs");
        const std::string N = "wrap_" + T->GetName();
        UKismetRenderingLibrary::ExportRenderTarget(Context, Rt, FString(Dir.c_str()), FString(std::wstring(N.begin(), N.end()).c_str()));
        Log("[wrap survey] saved the deck texture as Logs\\%s", N.c_str());
    }

    // The wrap texture the board deck shows: of the wrap material's texture parameters (and its parents'), the
    // main colour / pattern layer. List gets every parameter (for the log).
    UTexture* PickWrapTexture(UMaterialInterface* Material, std::string& List)
    {
        // Wraps are layered material instances: the wrap's own layer on top of shared parents whose texture slots
        // hold generic defaults (black / white fillers, a zebra or cactus pattern...). The wrap's art is in its
        // own layer, so the first layer (from the wrap down) that has a real picture wins; within a layer the
        // main pattern slot beats second layers, decals and glow pictures. Checked on all 679 wraps:
        // over half of them gave a black filler or a parent's default with the earlier rule.
        auto Has = [](const std::string& S, const char* W) { return S.find(W) != std::string::npos; };
        auto Ends = [](const std::string& S, const char* W)
        {
            const size_t L = strlen(W);
            return S.size() >= L && S.compare(S.size() - L, L, W) == 0;
        };
        auto EndsDigits = [&](const std::string& S, const char* W)   // "_bc", "_bc2", "_d", "_d1"...
        {
            size_t E = S.size();
            while (E > 0 && isdigit(static_cast<unsigned char>(S[E - 1]))) E--;
            return Ends(S.substr(0, E), W);
        };
        std::string Own = Material ? Material->GetName() : std::string();
        for (char& C : Own) C = char(tolower(C));
        auto Filler = [&](const std::string& T)
        {
            // Template textures copied into many wraps' own layers (their real art is in other slots), unless
            // the wrap really is that pattern (Zebra, the Cactus wraps).
            if ((T == "t_wrap_zebra_d" || T == "t_wrap_zebra_n") && !Has(Own, "zebra")) return true;
            if (T == "t_wrap_cactusrocker_bc" && !Has(Own, "cactus")) return true;
            static const char* Exact[] = { "t_blacksrgb", "t_whitesrgb", "t_greysrgb", "uvcheaker", "defaultdiffuse", "3pxrgbimage",
                                           "t_blackmask", "flatnormal", "flatnormalblue", "defaultnormal", "t_black", "t_white", "t_grey",
                                           "t_gray", "whitesquaretexture", "blacksquaretexture" };
            for (const char* E : Exact) if (T == E) return true;
            return T.rfind("t_thinfilm", 0) == 0 || T.rfind("t_vertgradient", 0) == 0 || T.rfind("placeholder", 0) == 0 ||
                   T.rfind("t_default", 0) == 0;
        };
        auto Score = [&](const std::string& N, const std::string& T) -> int
        {
            if (Filler(T)) return 0;
            if (Has(N, "emissive") && !Has(N, "grad") && !Has(N, "mask") && !Has(N, "msk") && !Has(T, "grad") && !Has(T, "mask") &&
                (EndsDigits(T, "_e") || Has(T, "emissive")))
                return 2;   // a glow picture: the art of neon-style wraps
            if (Has(N, "logo") && !Has(N, "mask") && !Has(N, "msk") && !Has(N, "normal") && !Has(T, "mask") && !Has(T, "msk") &&
                !Ends(T, "_n") && !Ends(T, "_m"))
                return 2;   // a logo picture (Neon Graffiti Lava)
            if (Has(T, "normal") || Ends(T, "_n") || Ends(T, "_nrm") || Has(T, "mask") || Has(T, "grad") || EndsDigits(T, "_m"))
                return 0;
            static const char* NotColour[] = { "normal", "mask", "msk", "grad", "film", "emissive", "spec", "rough", "metal", "fresnel",
                                               "warpuv", "grunge", "edgewear", "distortion" };
            for (const char* W : NotColour) if (Has(N, W)) return 0;
            if (Ends(N, "_m")) return 0;
            const bool Colour = Has(N, "diffuse") || Has(N, "basecolor") || Has(N, "base color") || Has(N, "albedo") || Has(N, "_bc") ||
                                Has(N, "basecolour") || EndsDigits(T, "_bc") || EndsDigits(T, "_d") || Has(T, "_diffuse");
            if (!Colour) return 1;
            if (Has(N, "triplaner_01_diffuse") || Has(N, "tops_01__tex_basecolor") || Has(N, "ts_basecolor_01")) return 6;
            if (N == "wrap_diffuse" || Has(N, "sideproejction 01 diffuse") || Has(N, "carocker__text_bc")) return 5;
            if (Has(N, "decal")) return 4;
            if (Has(N, "drip") || Has(N, "overlay") || Has(N, "detail") || Has(N, "triplaner_02") || Has(N, "tops_02") ||
                Has(N, "ts_basecolor_02") || Has(N, "secondary") || Has(N, "animated"))
                return 3;
            return 4;
        };
        std::unordered_set<std::string> Seen;   // a parameter set on a layer above overrides the parents' value
        int Depth = 0;
        for (UMaterialInterface* M = Material; M && M->IsA(UMaterialInstance::StaticClass());
             M = static_cast<UMaterialInstance*>(M)->Parent, Depth++)
        {
            UTexture* Best = nullptr;
            int BestScore = 1;   // only real pictures (2 and up)
            List += "[d" + std::to_string(Depth) + "] ";
            for (const FTextureParameterValue& P : static_cast<UMaterialInstance*>(M)->TextureParameterValues)
            {
                if (!P.ParameterValue) continue;
                std::string N = P.ParameterInfo.Name.ToString();
                std::string T = P.ParameterValue->GetName();
                List += N + "=" + T + " ";
                for (char& C : N) C = char(tolower(C));
                for (char& C : T) C = char(tolower(C));
                if (!Seen.insert(N).second) continue;
                int S = Score(N, T);
                // Virtual textures can't be sampled by the plain material the board uses.
                if ((reinterpret_cast<const uint8*>(P.ParameterValue)[0xFE] & 0x04) != 0) { List += "(virtual) "; S = 0; }
                if (S > BestScore) { BestScore = S; Best = P.ParameterValue; }
            }
            if (Best) return Best;
        }
        return nullptr;
    }

    // The wrap on a pawn's loadout (the vehicle wrap slot, else the first wrap). Live skating reads the
    // player's own CosmeticLoadout (0x30F0, not replicated); a replay only has the replicated copy,
    // BaseCosmeticLoadout (0x2D90, the same FFortAthenaLoadout).
    UObject* EquippedWrap(ACharacter* Character, bool bReplicatedToo)
    {
        constexpr uintptr_t OverrideOffset = 0xB8, WrapsOffset = 0xC0;
        static UClass* PlayerPawnClass = UObject::FindClassFast("FortPlayerPawn");
        if (!PlayerPawnClass || !Character->IsA(PlayerPawnClass))
            return nullptr;
        const uintptr_t Loadouts[2] = { 0x30F0, 0x2D90 };
        for (int k = 0; k < (bReplicatedToo ? 2 : 1); k++)
        {
            uint8* Loadout = reinterpret_cast<uint8*>(Character) + Loadouts[k];
            UObject* Wrap = *reinterpret_cast<UObject**>(Loadout + OverrideOffset);
            const auto& Wraps = *reinterpret_cast<TArray<UObject*>*>(Loadout + WrapsOffset);
            for (int i = 0; i < Wraps.Num() && !Wrap; i++)
                Wrap = Wraps[i];  // slot 0 is the vehicle wrap
            if (Wrap) return Wrap;
        }
        return nullptr;
    }

    // An asset's object path ("/Game/.../Name.Name") from its full name ("Class /Game/.../Name.Name").
    std::string ObjectPath(UObject* Object)
    {
        const std::string Full = Object ? Object->GetFullName() : std::string();
        const size_t Space = Full.find(' ');
        return Space == std::string::npos ? Full : Full.substr(Space + 1);
    }

    UTexture* WrapTextureOf(UObject* Wrap);

    UTexture* WrapTexture(ACharacter* Character)
    {
        LastWrapPath.clear();
        UObject* Wrap = EquippedWrap(Character, false);
        if (!Wrap)
        {
            Log("Wrap: none equipped");
            return nullptr;
        }
        LastWrapPath = ObjectPath(Wrap);
        return WrapTextureOf(Wrap);
    }

    // A wrap's main picture (sets WrapMaterial). The deck shows it when the wrap's real material cannot be used.
    UTexture* WrapTextureOf(UObject* Wrap)
    {
        constexpr uintptr_t MaterialOffset = 0x7B0;
        const auto& Soft = *reinterpret_cast<TSoftObjectPtr<UObject>*>(reinterpret_cast<uint8*>(Wrap) + MaterialOffset);
        UObject* Material = UKismetSystemLibrary::LoadAsset_Blocking(Soft);
        if (!Material || !Material->IsA(UMaterialInstance::StaticClass()))
        {
            Log("Wrap %s: material %s is not a material instance", Wrap->GetName().c_str(), Material ? Material->GetFullName().c_str() : "(did not load)");
            return nullptr;
        }

        WrapMaterial = static_cast<UMaterialInterface*>(Material);
        std::string List;
        UTexture* Best = PickWrapTexture(static_cast<UMaterialInterface*>(Material), List);
        Log("Wrap %s (%s): textures %s-> main picture %s", Wrap->GetName().c_str(), Material->GetName().c_str(),
            List.empty() ? "(none) " : List.c_str(), Best ? Best->GetName().c_str() : "(none)");
        return Best;
    }

    // The version of a wrap's material that Fortnite made for vehicles (null if it has none).
    UMaterialInterface* VehicleVersion(UMaterialInterface* Wrap)
    {
        static UClass* DataClass = UObject::FindClassFast("FortItemWrapMaterialAssetData");
        constexpr uintptr_t VehicleOpaqueOffset = 0x28;   // UFortItemWrapMaterialAssetData::GeneratedMaterial_Vehicle_Opaque
        if (!Wrap || !DataClass) return nullptr;
        for (UAssetUserData* Data : Wrap->AssetUserData)
            if (Data && Data->IsA(DataClass))
                return *reinterpret_cast<UMaterialInterface**>(reinterpret_cast<uint8*>(Data) + VehicleOpaqueOffset);
        return nullptr;
    }

    // The customization mask of the deck's faces (the wrap) or of its rim (the wrap's trim colour), with the values
    // the Driftboard's mask has there. One value each, so a small render target that is only cleared to it:
    // these numbers are data, and an imported picture would be read as colours (sRGB) and change them.
    UTexture* DeckMask(bool bRim)
    {
        static UTextureRenderTarget2D* Made[2] = {};
        UTextureRenderTarget2D*& Mask = Made[bRim ? 1 : 0];
        if (Mask) return Mask;
        // Kept for good, so it has to belong to the game: owned by a match, it would keep that match's world loaded.
        UWorld* World = UWorld::GetWorld();
        UObject* Game = World ? World->OwningGameInstance : nullptr;
        if (!Game) return nullptr;
        const FLinearColor Value = bRim ? FLinearColor{ 0, 128 / 255.f, 1, 1 } : FLinearColor{ 1, 127 / 255.f, 0, 1 };
        UTextureRenderTarget2D* Rt = UKismetRenderingLibrary::CreateRenderTarget2D(Game, 4, 4, ETextureRenderTargetFormat::RTF_RGBA8,
                                                                                   Value, false, false);
        if (!Rt) return nullptr;
        KeepAlive(Rt);
        UKismetRenderingLibrary::ClearRenderTarget2D(Game, Rt, Value);
        const FColor Is = UKismetRenderingLibrary::ReadRenderTargetPixel(Game, Rt, 1, 1);
        Log("[wrap] %s mask reads (%d %d %d), should be %s", bRim ? "rim" : "faces", int(Is.R), int(Is.G), int(Is.B),
            bRim ? "(0 128 255)" : "(255 127 0)");
        Mask = Rt;
        return Mask;
    }

    // Where a wrap's picture lies on the deck. Fortnite sets this for each item; a skateboard is not one of them.
    // The picture is square and as long as the deck, so the deck shows only the middle 23 % of its height. Inset = cm
    // from the deck's ends to the picture's: 0 = the picture once from tail to nose; more makes it smaller, so that more
    // of it fits the deck's width, but past its ends it starts again, on a third of all wraps with a hard line across
    // nose and tail. Shift = how far the deck's middle line lies beside the picture's, in parts of the picture.
    // Everything is 0 except for these wraps, whose figures the deck's long edges would cut (measured on all 678).
    struct PicturePlace { float Inset, Shift; };
    PicturePlace WrapPlace(const std::string& Wrap)
    {
        static const struct { float Inset, Shift; const char* Wraps; } Places[] = {   // names without MI_WeaponWrap_
            { 13.f,   .00f, "DriftSummer MirageHike SharkAttack EvilAstronaut Donut BrightGunnerRemix EyeballOctopus AstroMap "
                           "ValentineHearts AgentSherbert" },
            {  0.f,  -.32f, "SpaceFighter" },
            {  0.f,  -.20f, "Plasticine" },
            {  0.f,  -.14f, "CoyoteTrail GoldenSkeleton" },
            {  0.f,  -.12f, "CombatDoll NeonTiki NeoTag QuantumShot" },
            {  0.f,  -.06f, "Hazard Innovator SlipStream UFOBeam" },
            {  0.f,  -.04f, "GameBuddies" },
            {  0.f,   .04f, "Ephemeral GnomeCandle TaxiUpgradedMulticolor" },
            {  0.f,   .06f, "BadEgg Bites Bruce BuffCatFanB Comp26 Dummeez Ensemble Invader Jade LightningDragon ProdigyFire "
                           "ProdigySage Realm RebelClaw SlicedBread SnowSoldierFashion StripedGlyph" },
            {  0.f,   .08f, "AlienPrism Amour BlazerVeil BrawnyBass Bunny2 CardboardCrew CatburglarSummer ChillCat Chisel CinderMax "
                           "Corkboard CubeNinja Division Firecracker FishKite FoxWarrior FutureSamuraiSummer Gumball HeadSet "
                           "IndieBucket Intertwine IslandNomad LocalZilla_Blue MaskedWarriorSpring MeteorWoman NeonCircuit OpenEnded "
                           "Peppermint PinkSpike PostParty ProfessorPup RetroSpeed RippedHarvester StealthWoodland Summer23_B "
                           "TearScar WickedDuck" },
            {  0.f,   .10f, "BuffCatFan Candor DazzleV2 DoodleColors EctoCat Footsteps GrandSchemeB GrandSchemeC GrandSchemeD "
                           "GrandSchemeE GrandSchemeF GroovySplash LoveQueen MechPilotShark PinkDaisies Psyche PumpkinPunk "
                           "RuckusMini SeventiesDen SneakerPrint SnowKnight StarStrayGalaxy SunbeamQuest SunBurst Titanium TwinDark "
                           "Wasabi WingedMedieval" },
            {  0.f,   .12f, "Barcode BirdNest BlueGlaze Chainmail ChromeDJ Handlebar LopexSnow MasterKey Motorcyclist Mummy "
                           "PaperAirplane PizzaParty RaiderPink_Sherbet RedPepper SharpFang SpaceChimp StrangeCosmos Suspenders "
                           "TeriyakiFishPrincess WomensDay23" },
            {  0.f,   .14f, "Alfredo Birufang Conscience Disarray DoodleBuddies Gator HornedJudgement LeatherJacketPurple LoneWolf "
                           "MechanicalEngineer MeoldyUrchin ModernWitch SilentTempo_Blue SilentTempo_Dark SpaceCuddles Sparrow "
                           "SpookyFace StreetSigns SummerVivid" },
            {  0.f,   .16f, "Citadel CometWinter CrazyEight CyberArmor NeonGraffitiLava SilentTempo_Light ToonStars" },
            {  0.f,   .18f, "AllKnowing Circuit FuzzyBearSummer Lexa Turtleneck ValentineFashion" },
            {  0.f,   .20f, "MythToon SkullPunk" },
        };
        const std::string Short = Wrap.rfind("MI_WeaponWrap_", 0) == 0 ? Wrap.substr(14) : Wrap;
        for (const auto& P : Places)
            for (const char* N = P.Wraps; *N; N += strspn(N, " "))
            {
                const size_t Len = strcspn(N, " ");
                if (Len == Short.size() && _strnicmp(N, Short.c_str(), Len) == 0) return { P.Inset, P.Shift };
                N += Len;
            }
        return { 0.f, 0.f };
    }

    // The wrap as Fortnite shows it on a vehicle, moving layers included (sets WrapDeck and WrapRim). False when that
    // is not possible for this wrap (the reason is logged): the deck then shows the wrap's main picture.
    bool SetupRealWrap(ACharacter* Character)
    {
        if (!WrapMaterial) return false;
        if (Client::ModSetting("board_wrap_picture", 0) != 0)
        {
            Log("[wrap] board_wrap_picture is on: the wrap's main picture only");
            return false;
        }
        UMaterialInterface* Version = VehicleVersion(WrapMaterial);
        UMaterial* Master = Version ? Version->GetBaseMaterial() : nullptr;
        if (!Master || Master->GetName() != "M_FN_Vehicle_MASTER")   // the inputs set below are this material's
        {
            Log("[wrap] %s: %s, so the wrap's main picture only", WrapMaterial->GetName().c_str(),
                !Version ? "no vehicle version" : ("vehicle version of an unknown kind (" + (Master ? Master->GetName() : "?") + ")").c_str());
            return false;
        }

        // Made once per wrap and kept: the next board, a replay or going back to a wrap uses them again.
        struct DeckWrap { UMaterialInterface* Version; UMaterialInstanceDynamic* Faces; UMaterialInstanceDynamic* Rim; };
        static std::vector<DeckWrap> Made;
        auto Have = std::find_if(Made.begin(), Made.end(), [&](const DeckWrap& W) { return W.Version == Version; });
        if (Have == Made.end())
        {
            UMaterialInstanceDynamic* New[2] = {};
            for (int i = 0; i < 2; i++)
            {
                UTexture* Mask = DeckMask(i == 1);
                UMaterialInstanceDynamic* M = Mask ? UKismetMaterialLibrary::CreateDynamicMaterialInstance(Character, Version, FName(),
                                                                                                         EMIDCreationFlags::None) : nullptr;
                if (!M)
                {
                    Log("[wrap] %s: could not make %s, so the wrap's main picture only", WrapMaterial->GetName().c_str(), Mask ? "the material" : "the mask");
                    return false;
                }
                M->SetTextureParameterValue(Name("CustomizationMask (_CM)"), Mask);
                const PicturePlace Place = WrapPlace(WrapMaterial->GetName());
                M->SetVectorParameterValue(Name("DO NOT OVERRIDE-OBMIN"), FLinearColor{ Place.Inset, 0, 0, 1 });
                M->SetVectorParameterValue(Name("DO NOT OVERRIDE-OBMAX"), FLinearColor{ -Place.Inset, 0, 0, 1 });
                M->SetVectorParameterValue(Name("DO NOT OVERRIDE-OBCENTER"), FLinearColor{ 0, Place.Shift, 0, 1 });
                New[i] = M;
            }
            KeepAlive(New[0]);
            KeepAlive(New[1]);
            Made.push_back({ Version, New[0], New[1] });
            Have = Made.end() - 1;
        }
        WrapDeck = Have->Faces;
        WrapRim = Have->Rim;
        // Nothing else may be using these textures, and the streamer would keep only their smallest versions loaded.
        WrapDeck->SetForceMipLevelsToBeResident(true, true, 3600.f, 0, true);
        WrapRim->SetForceMipLevelsToBeResident(true, true, 3600.f, 0, true);
        const FLinearColor Trim = WrapRim->K2_GetVectorParameterValue(Name("Simple_Color"));
        const FLinearColor Inset = WrapDeck->K2_GetVectorParameterValue(Name("DO NOT OVERRIDE-OBMIN"));
        const FLinearColor Centre = WrapDeck->K2_GetVectorParameterValue(Name("DO NOT OVERRIDE-OBCENTER"));
        UTexture* Mask = WrapDeck->K2_GetTextureParameterValue(Name("CustomizationMask (_CM)"));
        Log("[wrap] %s: real material on the deck (%s), mask %s, inset %.0f cm, shift %+.2f, trim colour (%.2f %.2f %.2f)", WrapMaterial->GetName().c_str(),
            Version->GetFullName().c_str(), Mask ? Mask->GetName().c_str() : "none", Inset.R, Centre.G, Trim.R, Trim.G, Trim.B);
        return true;
    }

    // The deck material for the wrap WrapTextureOf looked up: its real material, else its main picture T (sets
    // WrapDeck and WrapRim; nothing when there is no wrap).
    void SetupWrapDeck(ACharacter* Character, UTexture* T)
    {
        if (SetupRealWrap(Character)) return;
        UMaterialInstanceDynamic* Wrap = nullptr;
        if (T)
        {
            // Lit first (Fortnite's light and shadows on the deck, as on the placed objects); the
            // unlit pass-through only if no lit material takes the texture.
            if (T->IsA(UTexture2D::StaticClass()))
                if (UMaterialInstanceDynamic* Lit = DropperWorld::LitMaterial(Character, static_cast<UTexture2D*>(T)))
                {
                    static_cast<UTexture2D*>(T)->SetForceMipLevelsToBeResident(3600.f, 0);
                    Lit->SetForceMipLevelsToBeResident(true, true, 3600.f, 0, true);
                    Log("Wrap texture %s on the lit deck material", T->GetName().c_str());
                    DumpWrapTexture(Character, T);
                    Wrap = Lit;
                    WrapDeck = Lit;
                }
            UMaterialInterface* PassThrough = WrapDeck ? nullptr : FindMaterialByName("Widget3DPassThrough_Opaque");
            if (WrapDeck) {}   // lit
            else if (!PassThrough) Log("Wrap: pass-through material not found");
            else if (!(Wrap = UKismetMaterialLibrary::CreateDynamicMaterialInstance(Character, PassThrough, FName(), EMIDCreationFlags::None)))
                Log("Wrap: could not create the deck material");
            else
                {
                    Wrap->SetTextureParameterValue(Name("SlateUI"), T);
                    // Nothing else in the world uses this texture, so the streamer may keep only its
                    // smallest mips loaded: keep every mip resident while the board exists.
                    if (T->IsA(UTexture2D::StaticClass()))
                        static_cast<UTexture2D*>(T)->SetForceMipLevelsToBeResident(3600.f, 0);
                    Wrap->SetForceMipLevelsToBeResident(true, true, 3600.f, 0, true);
                    const uint8* Raw = reinterpret_cast<const uint8*>(T);
                    UTexture* Back = Wrap->K2_GetTextureParameterValue(Name("SlateUI"));
                    Log("Wrap texture %s: class %s, virtual %d, never-stream %d, LOD group %d, material reads back %s",
                        T->GetName().c_str(), T->Class->GetName().c_str(), (Raw[0xFE] & 0x04) != 0, (Raw[0xBC] & 1) != 0,
                        int(Raw[0xF5]), Back ? Back->GetName().c_str() : "nothing");
                    KeepAlive(Wrap);
                    WrapDeck = Wrap;
                }
        }
    }

    // The skate engine's board pieces, copied (the replay recorder saves them with each recording).
    // Bones: the skate bone each piece follows.
    void ReadEngineBoard(std::vector<Avatar::BoardPartData>& Out, std::vector<uint32_t>& Bones)
    {
        Out.clear();
        Bones.clear();
        const uint32_t Parts = Api.BoardPartCount(Engine);
        for (uint32_t i = 0; i < Parts; i++)
        {
            SkBoardPart Part;
            if (!Api.BoardPart(Engine, i, &Part))
                continue;
            Avatar::BoardPartData D;
            D.Texture = Part.texture;
            D.Positions.assign(Part.positions, Part.positions + size_t(Part.vertex_count) * 3);
            D.Normals.assign(Part.normals, Part.normals + size_t(Part.vertex_count) * 3);
            D.Uvs.assign(Part.uvs, Part.uvs + size_t(Part.vertex_count) * 2);
            D.Indices.assign(Part.indices, Part.indices + Part.index_count);
            Out.push_back(std::move(D));
            Bones.push_back(Part.bone);
        }
    }

    // One procedural mesh per board piece, on the character. Bones: the skate bone each piece follows
    // (live skating); empty for a replay, whose pieces are placed from the recording. False if a mesh
    // component could not be made.
    // The deck is built with its nose along x (the skate bone has it along y) because the wrap's material goes by the
    // mesh's own axes, and its rim is a section of its own; PlacePiece turns it back.
    bool MakeBoardMeshes(ACharacter* Character, const std::vector<Avatar::BoardPartData>& Parts, const std::vector<uint32_t>& Bones)
    {
        Board.clear();
        for (size_t i = 0; i < Parts.size(); i++)
        {
            const Avatar::BoardPartData& Part = Parts[i];
            const uint32_t VertexCount = uint32_t(Part.Positions.size() / 3);
            if (Part.Normals.size() < size_t(VertexCount) * 3 || Part.Uvs.size() < size_t(VertexCount) * 2 ||
                std::any_of(Part.Indices.begin(), Part.Indices.end(), [&](int32_t I) { return I < 0 || uint32_t(I) >= VertexCount; }))
            {
                Log("Board: piece %zu has bad mesh data, skipped", i);
                continue;
            }

            auto* Mesh = static_cast<UProceduralMeshComponent*>(
                Character->AddComponentByClass(UProceduralMeshComponent::StaticClass(), true, Identity(), false));
            if (!Mesh)
            {
                Log("Board: could not create a mesh component");
                return false;
            }

            std::vector<FVector> Vertices(VertexCount), Normals(VertexCount);
            std::vector<FVector2D> UV(VertexCount);
            const bool bDeck = Part.Texture == 0;
            auto Axes = [&](const float* P) { return bDeck ? FVector{ P[1], -P[0], P[2] } : FVector{ P[0], P[1], P[2] }; };
            for (uint32_t v = 0; v < VertexCount; v++)
            {
                Vertices[v] = Axes(&Part.Positions[v * 3]);
                Normals[v] = Axes(&Part.Normals[v * 3]);
                UV[v] = FVector2D{ Part.Uvs[v * 2], Part.Uvs[v * 2 + 1] };
            }
            // On the deck's texture sheet the two faces end at 0.898 and the rim's strip starts at 0.921.
            auto OnRim = [&](int32_t I) { return bDeck && Part.Uvs[size_t(I) * 2] > 0.91f; };
            std::vector<int32> Triangles[2];   // by DeckSection
            for (size_t t = 0; t + 2 < Part.Indices.size(); t += 3)
            {
                const int32_t* I = &Part.Indices[t];
                std::vector<int32>& To = Triangles[OnRim(I[0]) && OnRim(I[1]) && OnRim(I[2]) ? DeckRim : DeckFaces];
                To.insert(To.end(), I, I + 3);
            }
            const int Sections = Triangles[DeckRim].empty() ? 1 : 2;
            // Everything Fortnite's materials may read: white vertex colours (weapon materials use
            // them as masks; missing colours turned the wrap black), every UV channel, tangents.
            std::vector<FLinearColor> Colors(VertexCount, FLinearColor{ 1, 1, 1, 1 });
            std::vector<FProcMeshTangent> Tangents(VertexCount);
            for (uint32_t v = 0; v < VertexCount; v++)
            {
                const FVector& N = Normals[v];
                FVector T = std::fabs(N.Z) < 0.9 ? FVector{ -N.Y, N.X, 0 } : FVector{ 1, 0, 0 };
                const double L = std::sqrt(T.X * T.X + T.Y * T.Y + T.Z * T.Z);
                if (L > 1e-6) T = FVector{ T.X / L, T.Y / L, T.Z / L };
                Tangents[v].TangentX = T;
                Tangents[v].bFlipTangentY = false;
            }
            for (int s = 0; s < Sections; s++)
                Mesh->CreateMeshSection_LinearColor(s, View(Vertices), View(Triangles[s]), View(Normals), View(UV),
                    View(UV), View(UV), View(UV), View(Colors), View(Tangents), false, false);
            if (bDeck)
            {
                Mesh->bForceMipStreaming = 1;
                Mesh->PrestreamTextures(3600.f, true, 0);
            }
            Board.push_back({ Mesh, i < Bones.size() ? Bones[i] : 0u, Part.Texture, Sections });
        }
        return true;
    }

    // Where the deck's mesh goes for its skate bone's place: built with the nose along x instead of y, so a quarter turn
    // about the deck's own up axis first (the bone's rotation times a yaw of 90 degrees).
    FTransform DeckPlace(const FTransform& Bone)
    {
        constexpr double H = 0.70710678118654752;
        const FQuat& Q = Bone.Rotation;
        FTransform T = Bone;
        T.Rotation.X = H * (Q.X + Q.Y);
        T.Rotation.Y = H * (Q.Y - Q.X);
        T.Rotation.Z = H * (Q.Z + Q.W);
        T.Rotation.W = H * (Q.W - Q.Z);
        return T;
    }

    // A board piece on its skate bone's place (live and in replays, whose recordings hold the bones' places).
    void PlacePiece(const BoardPiece& P, const FTransform& Bone)
    {
        P.Mesh->K2_SetWorldTransform(P.Texture == 0 ? DeckPlace(Bone) : Bone, false, nullptr, true);
    }

    void BuildBoard(ACharacter* Character)
    {
        // Deck pieces (Skate 3 texture 0) wear the player's wrap when one is equipped.
        WrapMaterial = nullptr;
        WrapDeck = WrapRim = nullptr;
        SetupWrapDeck(Character, WrapTexture(Character));

        std::vector<uint32_t> Bones;
        ReadEngineBoard(Geometry, Bones);
        if (!MakeBoardMeshes(Character, Geometry, Bones))
            return;
        ApplyBoardMaterials(Character);
        Log("Board: %zu pieces, deck %s", Board.size(), bBoardWrap && WrapDeck ? "Fortnite wrap" : "Skate 3 graphic");
    }

    // The hidden pose mesh on the character, and every outfit part with the character skeleton
    // following it (Body must be set). False if the component could not be made.
    bool MakePoser(ACharacter* Character)
    {
        Poser = static_cast<UPoseableMeshComponent*>(
            Character->AddComponentByClass(UPoseableMeshComponent::StaticClass(), true, Identity(), false));
        if (!Poser)
        {
            Log("Avatar: could not create the pose component");
            return false;
        }
        Poser->K2_AttachToComponent(Body, FName(), EAttachmentRule::SnapToTarget, EAttachmentRule::SnapToTarget, EAttachmentRule::SnapToTarget, false);
        PosedAsset = Body->GetSkinnedAsset();
        PosedAt = GetTickCount64();
        Poser->SetSkinnedAssetAndUpdate(Body->GetSkinnedAsset(), true);
        Poser->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
        Poser->SetHiddenInGame(true, false);
        // A component created at runtime may start inactive with its tick off; the poser only
        // applies new bone transforms (and the body only copies them) when it ticks.
        Poser->Activate(true);
        Poser->SetComponentTickEnabled(true);
        Log("Avatar: poser active %d tick %d", Poser->IsActive(), Poser->IsComponentTickEnabled());

        // Fortnite characters are layered: Mesh is an invisible base skeleton and the visible outfit
        // parts (body, head, ...) copy its pose with their own animation. Every part that has the
        // character skeleton (a pelvis bone) follows the poser directly instead.
        // (Except the parts whose own animation copies the body's pose: that copy is handed the skater's
        // pose, so they keep their animation and with it Fortnite's physics. See OutfitPhysics.h.)
        OutfitPhysics::Watch(Body);
        const FName PelvisName = Name("pelvis");
        TArray<UActorComponent*> Components = Character->K2_GetComponentsByClass(USkinnedMeshComponent::StaticClass());
        std::string Parts;
        for (int i = 0; i < Components.Num(); i++)
        {
            auto* Skinned = static_cast<USkinnedMeshComponent*>(Components[i]);
            if (!Skinned || Skinned == Poser || !Skinned->GetSkinnedAsset())
                continue;
            if (Skinned != Body && Skinned->GetBoneIndex(PelvisName) < 0)
                continue;  // props with their own skeleton (back bling straps, capes) keep animating
            Followers.push_back({ Skinned, Skinned->LeaderPoseComponent.Get(), Skinned->Index });
            Parts += Skinned->GetName() + " ";
        }
        Log("Avatar: %zu mesh parts follow the skater pose: %s", Followers.size(), Parts.c_str());
        if (PhysicsWanted())
            for (int Pass = 0; Pass < 2; Pass++)   // twice: a part can copy another part
                for (Follower& F : Followers)
                    if (!F.bOwn && TakesThePose(F, 2, 1000))
                    {
                        F.bOwn = true;
                        F.Since = GetTickCount64();
                        Log("[outfit] %s: stays on its own animation, with Fortnite's physics (%s)", F.Component->GetName().c_str(), AnimOf(F.Component).c_str());
                    }
        return true;
    }

    void Clear()
    {
        Body = nullptr;
        Poser = nullptr;
        PosedAsset = nullptr;
        Mapped.clear();
        Followers.clear();
        Board.clear();
        bLeading = false;
        LastBones.clear();
        LastPieces.clear();
        ReplayBones.clear();
        BodyBones.Bones.clear();
        SkaterPose.clear();
        OutfitPhysics::SetActive(false);
        // BoardMaterials stay: they are kept alive (KeepAlive) and reused by the next board.
    }

    // An asset by object path, loaded if needed (null if missing).
    UObject* LoadByPath(const std::string& Path)
    {
        const std::wstring Wide(Path.begin(), Path.end());
        const FSoftObjectPath P = UKismetSystemLibrary::MakeSoftObjectPath(FString(Wide.c_str()));
        return UKismetSystemLibrary::LoadAsset_Blocking(UKismetSystemLibrary::Conv_SoftObjPathToSoftObjRef(P));
    }
}

// The size on screen while skating, on the body and on the visible outfit: "Fortnite size" has to be x1.000 for every
// bone, the even scale one and the same number for every bone.
namespace
{
    void CheckShownSize()
    {
        if (!SizeCheckIn || !bLeading || --SizeCheckIn) return;
        if (!BodyRuler.Measure(Body)) return;
        std::string Outfit;
        for (const Follower& F : Followers)
            if (Outfit.empty() && F.Component != Body && F.Alive()) Outfit = OutfitSizeText(F.Component, FnScale);
        Log("Body size on screen (%s): %s of Fortnite's size%s", FitNow == Avatar::FitEvenScale ? "even scale" : FitNow == Avatar::FitFortnite
            ? "Fortnite size" : "Skate 3 shape", SizeText(BodyRuler, FnScale).c_str(), Outfit.c_str());
    }
}

bool Avatar::Begin(ACharacter* Character)
{
    Clear();
    SizeCheckIn = 60;
    Body = Character->Mesh;
    if (!Body || !Body->GetSkinnedAsset())
    {
        Log("Avatar: character has no body mesh");
        return false;
    }

    if (!BuildRetarget())
    {
        Clear();
        return false;
    }

    if (!MakePoser(Character))
    {
        Clear();
        return false;
    }
    {
        std::vector<int> Posed;
        for (const MappedBone& M : Mapped) Posed.push_back(M.FnIndex);
        BuildBodyBones(Posed);
    }

    SkateBones.resize(size_t(Api.BoneCount(Engine)) * 16);
    Update(Character);
    SetLeading(true);
    BuildBoard(Character);
    return true;
}

bool Avatar::BodyChanged(ACharacter* Character)
{
    if (!Poser || !Body || !PosedAsset || !Character) return false;
    const USkeletalMeshComponent* Mesh = Character->Mesh;
    return Mesh && Mesh->SkinnedAsset && (Mesh != Body || Mesh->SkinnedAsset != PosedAsset);   // none for a moment: wait for it
}

void Avatar::TraceTrick(const char* State, const float* Velocity, float Yaw)
{
    static int BoardRoot = -2, Hips = -2;
    static int Frames = -1;  // frames left to log after the Boneless phase
    if (BoardRoot == -2) { BoardRoot = SkateBone("SKATEBOARD_ROOT"); Hips = SkateBone("HIPS"); }
    if (BoardRoot < 0 || Hips < 0 || SkateBones.empty()) return;
    const bool bBoneless = std::strcmp(State, "Boneless") == 0;
    if (bBoneless) Frames = 36;
    else if (Frames > 0) Frames--;
    if (Frames <= 0) return;
    auto At = [&](int i) { return Mat4::FromArray(&SkateBones[size_t(i) * 16]).Translation(); };
    const Vec3 B = At(BoardRoot), P = At(Hips);
    const float R = Yaw * 3.14159265f / 180.f, Fx = std::cos(R), Fy = std::sin(R);
    const float Dx = B.X - P.X, Dy = B.Y - P.Y;
    Log("[nocomply] %-16s board vs hips: forward %.0f right %.0f up %.0f cm | board speed %.0f cm/s",
        State, Dx * Fx + Dy * Fy, Dx * Fy - Dy * Fx, B.Z - P.Z,
        std::sqrt(Velocity[0] * Velocity[0] + Velocity[1] * Velocity[1] + Velocity[2] * Velocity[2]));
}

void Avatar::Update(ACharacter* Character)
{
    if (!Poser || !Body)
        return;
    CheckShownSize();   // last frame's pose, before this frame's is set
    TickOutfitPhysics();

    Api.GetBones(Engine, SkateBones.data(), uint32_t(SkateBones.size() / 16));
    auto Bone = [&](uint32_t i) { return Mat4::FromArray(&SkateBones[size_t(i) * 16]); };

    // Skate 3 shape: every Fortnite joint on its Skate 3 joint. The other body fits keep those rotations
    // and the character's own proportions (FitBody); even scale also scales every bone (the parts between
    // follow). (LastBones is kept for the replay recorder: what was shown this frame.)
    Shown.resize(Mapped.size());
    for (size_t i = 0; i < Mapped.size(); i++)
        Shown[i] = Bone(Mapped[i].SkateIndex) * Mapped[i].Offset;
    if (FitNow != Avatar::FitSkate3)
        FitBody(Shown);
    const double Scale = FitNow == Avatar::FitEvenScale ? double(BodyScale) : FitNow == Avatar::FitFortnite ? double(FnScale) : 1.0;
    LastBones.resize(Mapped.size());
    for (size_t i = 0; i < Mapped.size(); i++)
    {
        LastBones[i] = ToTransform(Shown[i]);
        LastBones[i].Scale3D = FVector{ Scale, Scale, Scale };
        Poser->SetBoneTransformByName(Mapped[i].FnName, LastBones[i], EBoneSpaces::WorldSpace);
    }
    FillSkaterPose(LastBones.data(), LastBones.size());

    LastPieces.resize(Board.size());
    for (size_t i = 0; i < Board.size(); i++)
    {
        LastPieces[i] = ToTransform(Bone(Board[i].Bone));
        PlacePiece(Board[i], LastPieces[i]);
    }

    // Diagnostics: the board far from the carrying hand (reported "holding the board" glitch).
    {
        static int HandR = -2, BoardRoot = -2, Hips = -2;
        if (HandR == -2) { HandR = SkateBone("RIGHTHAND"); BoardRoot = SkateBone("SKATEBOARD_ROOT"); Hips = SkateBone("HIPS"); }
        static ULONGLONG LastFar = 0;
        if (HandR >= 0 && BoardRoot >= 0 && Hips >= 0)
        {
            const Vec3 H = Bone(uint32_t(HandR)).Translation(), B = Bone(uint32_t(BoardRoot)).Translation(), P = Bone(uint32_t(Hips)).Translation();
            const float Far = (H - B).Length();
            const ULONGLONG Now = GetTickCount64();
            // Only while the board is up at hip height (carried or grabbed), not under the feet.
            if (Far > 60.f && std::fabs(B.Z - P.Z) < 50.f && Now - LastFar > 500)
            {
                LastFar = Now;
                Log("[board] %.0f cm from right hand: hand (%.0f %.0f %.0f) board (%.0f %.0f %.0f) hips (%.0f %.0f %.0f)",
                    Far, H.X, H.Y, H.Z, B.X, B.Y, B.Z, P.X, P.Y, P.Z);
            }
        }
    }

    // Emotes: hand the body back to Fortnite's animation while an emote montage plays.
    UAnimInstance* Anim = Body->GetAnimInstance();
    UAnimMontage* Montage = Anim ? Anim->GetCurrentActiveMontage() : nullptr;
    std::string MontageName = Montage ? Montage->GetName() : "";
    if (MontageName != LastMontage)
    {
        Log("Montage now: %s", MontageName.empty() ? "(none)" : MontageName.c_str());
        LastMontage = MontageName;
    }
    std::string Lower = MontageName;
    for (char& C : Lower) C = char(tolower(C));
    const bool bEmote = Lower.find("emote") != std::string::npos || Lower.find("dance") != std::string::npos;
    if (bEmote && bLeading)
    {
        SetLeading(false);
        Log("Emote playing: showing Fortnite animation while still skating");
    }
    else if (!bEmote && !bLeading)
    {
        SetLeading(true);
    }
    RelinkParts(Character);

    // Once a second: where the pelvis should be, where the poser has it, where the body shows it.
    static float Last = 0;
    const float Now = float(GetTickCount64() % 100000000) / 1000.f;
    if (Now - Last >= 1.f && !Mapped.empty())
    {
        Last = Now;
        const MappedBone& Root = Mapped.front();
        const Vec3 Want = Shown.front().Translation();
        const FTransform Got = Poser->GetBoneTransformByName(Root.FnName, EBoneSpaces::WorldSpace);
        const FVector Shown = Body->GetSocketLocation(Root.FnName);
        Log("[avatar] %s want (%.0f %.0f %.0f) poser (%.0f %.0f %.0f) body (%.0f %.0f %.0f) leading %d tick %d",
            Root.FnName.ToString().c_str(), Want.X, Want.Y, Want.Z, Got.Translation.X, Got.Translation.Y, Got.Translation.Z,
            Shown.X, Shown.Y, Shown.Z, bLeading, Poser->IsComponentTickEnabled());
        if (!Board.empty())
        {
            UProceduralMeshComponent* Deck = Board.front().Mesh;
            const FVector At = Deck->K2_GetComponentLocation();
            const Vec3 Bw = Bone(Board.front().Bone).Translation();
            Log("[avatar] board piece 0 at (%.0f %.0f %.0f), bone (%.0f %.0f %.0f), visible %d, sections %d",
                At.X, At.Y, At.Z, Bw.X, Bw.Y, Bw.Z, Deck->IsVisible(), Deck->GetNumSections());
        }
    }
}

void Avatar::End(ACharacter* Character)
{
    if (Character && Body)
    {
        if (bLeading)
            SetLeading(false);
        for (const BoardPiece& Piece : Board)
            Piece.Mesh->K2_DestroyComponent(Character);
        if (Poser)
            Poser->K2_DestroyComponent(Character);
    }
    SkatedAt = GetTickCount64();
    Clear();
}

void Avatar::WatchSize(ACharacter* Character)
{
    // Once per character model, on Fortnite's own animation (a second after skating at the earliest: the pose is
    // its own again), when the outfit has had time to arrive.
    static ULONGLONG Last = 0;
    static const UObject* Seen = nullptr;
    static int Looks = 0;
    const ULONGLONG Now = GetTickCount64();
    if (!Character || Poser || Now - Last < 250 || Now - SkatedAt < 1000 || !Character->Mesh) return;
    Last = Now;
    USkeletalMeshComponent* Mesh = Character->Mesh;
    const UObject* Asset = Mesh->GetSkinnedAsset();
    if (!Asset || Mesh->LeaderPoseComponent.Get()) return;
    if (Seen != Asset) { Seen = Asset; Looks = 0; }
    if (++Looks != 12 || !BodyRuler.Measure(Mesh)) return;
    const float Scale = float(Mesh->K2_GetComponentToWorld().Scale3D.Z);
    std::string Outfit;
    TArray<UActorComponent*> Parts = Character->K2_GetComponentsByClass(USkinnedMeshComponent::StaticClass());
    for (int i = 0; i < Parts.Num() && Outfit.empty(); i++)
        if (auto* Part = static_cast<USkinnedMeshComponent*>(Parts[i]); Part && Part != Mesh && Part->GetSkinnedAsset())
            Outfit = OutfitSizeText(Part, 1.f);
    Log("Body size in Fortnite: %s at x%.3f, bone lengths %s of the model's%s", Asset->GetName().c_str(), Scale,
        SizeText(BodyRuler, 1.f).c_str(), Outfit.c_str());
}

// ---- replays ----

bool Avatar::Snapshot(const FTransform*& Bones, int& BoneCount, const FTransform*& Pieces, int& PieceCount,
                      bool& bBodyPosed, bool& bWrapShown)
{
    if (!Poser || !Body || LastBones.empty() || LastBones.size() != Mapped.size() || LastPieces.size() != Board.size())
        return false;
    Bones = LastBones.data();
    BoneCount = int(LastBones.size());
    Pieces = LastPieces.data();
    PieceCount = int(LastPieces.size());
    bBodyPosed = bLeading;
    bWrapShown = bBoardWrap && WrapDeck;
    return true;
}

std::vector<std::string> Avatar::BoneNames()
{
    std::vector<std::string> Out;
    for (const MappedBone& M : Mapped) Out.push_back(M.FnName.ToString());
    return Out;
}

const std::vector<Avatar::BoardPartData>& Avatar::BoardGeometry() { return Geometry; }

std::string Avatar::WrapPath() { return LastWrapPath; }

bool Avatar::BeginReplay(ACharacter* Character, const std::vector<std::string>& Bones,
                         const std::vector<BoardPartData>& Parts, const std::string& Path)
{
    Clear();
    if (!bReplayShown) bLiveBoardWrap = bBoardWrap;   // put back by EndReplay
    bReplayShown = true;
    Body = Character ? Character->Mesh : nullptr;
    if (!Body || !Body->GetSkinnedAsset())
    {
        Log("[replay] the character has no body mesh");
        Clear();
        return false;
    }
    for (const std::string& B : Bones) ReplayBones.push_back(Name(B.c_str()));
    bOutfitPhysics = Client::ModSetting("fortnite_physics", 1) != 0;
    if (!MakePoser(Character))
    {
        Clear();
        return false;
    }
    {
        std::vector<int> Posed;
        for (const FName& B : ReplayBones) Posed.push_back(Body->GetBoneIndex(B));
        BuildBodyBones(Posed);
    }
    SetLeading(true);

    // The deck wears the wrap the recording names (the replay's copy of the player only carries
    // the replicated loadout, tried next); Skate 3's graphic when there is none.
    WrapMaterial = nullptr;
    WrapDeck = WrapRim = nullptr;
    static UClass* WrapClass = UObject::FindClassFast("AthenaItemWrapDefinition");
    UObject* Wrap = Path.empty() ? nullptr : LoadByPath(Path);
    if (Wrap && (!WrapClass || !Wrap->IsA(WrapClass))) Wrap = nullptr;
    if (!Wrap) Wrap = EquippedWrap(Character, true);
    if (Wrap) SetupWrapDeck(Character, WrapTextureOf(Wrap));
    if (MakeBoardMeshes(Character, Parts, {}))
        ApplyBoardMaterials(Character);
    Log("[replay] skater shown on %s (body %s, %zu bones): %zu bones posed, %zu board pieces, deck %s", Character->GetName().c_str(),
        PosedAsset->GetName().c_str(), BodyBones.Bones.size(), ReplayBones.size(), Board.size(), WrapDeck ? "wrap available" : "Skate 3 graphic");
    return true;
}

void Avatar::ApplyReplay(ACharacter* Character, const FTransform* Bones, int BoneCount,
                         const FTransform* Pieces, int PieceCount, bool bBodyPosed, bool bWrapShown)
{
    if (!Poser || !Body)
        return;
    TickOutfitPhysics();
    const int NB = std::min(BoneCount, int(ReplayBones.size()));
    for (int i = 0; i < NB; i++)
        Poser->SetBoneTransformByName(ReplayBones[i], Bones[i], EBoneSpaces::WorldSpace);
    FillSkaterPose(Bones, size_t(NB));
    const int NP = std::min(PieceCount, int(Board.size()));
    for (int i = 0; i < NP; i++)
        PlacePiece(Board[i], Pieces[i]);
    // An emote while skating: the replay plays Fortnite's own emote animation (it is in the replay).
    if (bBodyPosed != bLeading)
        SetLeading(bBodyPosed);
    if (bWrapShown != bBoardWrap)
    {
        bBoardWrap = bWrapShown;
        ApplyBoardMaterials(Character);
    }
    RelinkParts(Character);
}

void Avatar::EndReplay(ACharacter* Character, bool bAlive)
{
    if (bAlive && Character && Body)
    {
        if (bLeading)
            SetLeading(false);
        for (const BoardPiece& Piece : Board)
            Piece.Mesh->K2_DestroyComponent(Character);
        if (Poser)
            Poser->K2_DestroyComponent(Character);
    }
    if (bReplayShown)
        bBoardWrap = bLiveBoardWrap;
    bReplayShown = false;
    Clear();
}

void Avatar::SetBoardWrap(ACharacter* Character, bool bWrap)
{
    bBoardWrap = bWrap;
    if (Character && !Board.empty()) ApplyBoardMaterials(Character);
}

bool Avatar::BoardWrap() { return bBoardWrap; }
void Avatar::SetOutfitPhysics(bool bOn) { bOutfitPhysics = bOn; }
bool Avatar::OutfitPhysicsOn() { return PhysicsWanted(); }
void Avatar::SetWrapMaterialMode(bool) {}   // see Avatar.h

void Avatar::SetBodyFit(int Mode)
{
    FitNow = Mode >= 0 && Mode < FitModes ? Mode : FitFortnite;
    SizeCheckIn = 60;
}
int Avatar::BodyFit() { return FitNow; }
float Avatar::EvenScale() { return BodyScale / FnScale; }

// Wrap survey (mod_settings wrap_survey 1): every weapon wrap in the game (asset registry), loaded a few per
// frame, with the texture the board would show, logged as "[wrap survey]". For checking the choice works for
// all wraps, not just the equipped one.
namespace
{
    bool bSurveyWanted = false, bSurveyListed = false;
    size_t SurveyNext = 0;
    struct GetAssetsParams { FTopLevelAssetPath ClassPathName; TArray<FAssetData> OutAssetData; bool bSearchSubClasses; bool ReturnValue; uint8 Pad[6]; };
    GetAssetsParams* SurveyList = nullptr;   // kept (the engine owns its array)
    int SurveyLoaded = 0, SurveyChosen = 0, SurveyNone = 0;

    UObject* RegistryHelpers()
    {
        static UClass* C = UObject::FindClassFast("AssetRegistryHelpers");
        return C ? C->ClassDefaultObject : nullptr;
    }

    UObject* CallGetAsset(const FAssetData& Data)
    {
        static UFunction* F = nullptr;
        UObject* H = RegistryHelpers();
        if (!F && H) F = H->Class->GetFunction("AssetRegistryHelpers", "GetAsset");
        if (!F || !H) return nullptr;
        struct { FAssetData In; UObject* Ret; } P{};
        memcpy(&P.In, &Data, sizeof(FAssetData));
        const auto Flags = F->FunctionFlags;
        F->FunctionFlags |= 0x400;
        H->ProcessEvent(F, &P);
        F->FunctionFlags = Flags;
        return P.Ret;
    }
}

void Avatar::RequestWrapSurvey() { bSurveyWanted = true; bDumpWrap = true; }

bool Avatar::WrapSurveyStep(int Budget)
{
    if (!bSurveyWanted) return false;
    if (!bSurveyListed)
    {
        bSurveyListed = true;
        UObject* H = RegistryHelpers();
        UFunction* GetReg = H ? H->Class->GetFunction("AssetRegistryHelpers", "GetAssetRegistry") : nullptr;
        UFunction* GetByClass = UObject::FindObject<UFunction>("Function AssetRegistry.AssetRegistry.GetAssetsByClass");
        if (!GetReg || !GetByClass) { Log("[wrap survey] asset registry functions not found"); bSurveyWanted = false; return false; }
        struct { FScriptInterface Ret; } R{};
        auto F0 = GetReg->FunctionFlags; GetReg->FunctionFlags |= 0x400; H->ProcessEvent(GetReg, &R); GetReg->FunctionFlags = F0;
        UObject* Registry = R.Ret.GetObjectRef();
        if (!Registry) { Log("[wrap survey] no asset registry"); bSurveyWanted = false; return false; }
        SurveyList = new GetAssetsParams{};
        SurveyList->ClassPathName.PackageName = Name("/Script/FortniteGame");
        SurveyList->ClassPathName.AssetName = Name("AthenaItemWrapDefinition");
        SurveyList->bSearchSubClasses = true;
        auto F1 = GetByClass->FunctionFlags; GetByClass->FunctionFlags |= 0x400; Registry->ProcessEvent(GetByClass, SurveyList); GetByClass->FunctionFlags = F1;
        Log("[wrap survey] %d weapon wraps in the asset registry", SurveyList->OutAssetData.Num());
        return true;
    }
    constexpr uintptr_t MaterialOffset = 0x7B0;
    static UClass* WrapClass = UObject::FindClassFast("AthenaItemWrapDefinition");
    for (int n = 0; n < Budget && SurveyNext < size_t(SurveyList->OutAssetData.Num()); n++, SurveyNext++)
    {
        UObject* Wrap = CallGetAsset(SurveyList->OutAssetData[int(SurveyNext)]);
        if (!Wrap || (WrapClass && !Wrap->IsA(WrapClass))) { Log("[wrap survey] #%zu did not load", SurveyNext); continue; }
        SurveyLoaded++;
        const auto& Soft = *reinterpret_cast<TSoftObjectPtr<UObject>*>(reinterpret_cast<uint8*>(Wrap) + MaterialOffset);
        UObject* Material = UKismetSystemLibrary::LoadAsset_Blocking(Soft);
        if (!Material || !Material->IsA(UMaterialInstance::StaticClass()))
        {
            Log("[wrap survey] %s: material %s", Wrap->GetName().c_str(), Material ? "is not a material instance" : "did not load");
            SurveyNone++;
            continue;
        }
        std::string List;
        UTexture* T = PickWrapTexture(static_cast<UMaterialInterface*>(Material), List);
        if (T) SurveyChosen++; else SurveyNone++;
        Log("[wrap survey] %s (%s): %s| %s", Wrap->GetName().c_str(), Material->GetName().c_str(), T ? T->GetName().c_str() : "NONE",
            List.c_str());
    }
    if (SurveyNext >= size_t(SurveyList->OutAssetData.Num()))
    {
        Log("[wrap survey] done: %d wraps loaded, %d with a deck texture, %d without", SurveyLoaded, SurveyChosen, SurveyNone);
        bSurveyWanted = false;
    }
    return true;
}
