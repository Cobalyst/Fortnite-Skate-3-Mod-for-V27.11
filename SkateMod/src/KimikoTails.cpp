// Kimiko with all 7 tails. Her body mesh (F_MED_SunbeamQuest) has 7 tails, A to G; her post-process anim
// blueprint (F_MED_SunbeamQuest_PostProcess_AnimBP_C) shrinks tails B and E to nothing with two ModifyBone
// nodes whose Scale pin is 0 and is re-evaluated every frame. On her "off, all 5 tails" style (the Parts
// style channel's Stage3) those two nodes get ScaleMode = Ignore, so the two tails keep their normal size
// and still swing (the Trail nodes in the same graph). Runs in the game client, once a second, for every
// player wearing that style.

#include "Common.h"
#include "KimikoTails.h"

#include <unordered_map>

using namespace SDK;

namespace
{
    template <typename T> T At(const void* Base, uintptr_t Offset) { return *reinterpret_cast<const T*>(reinterpret_cast<const uint8*>(Base) + Offset); }
    struct RawArray { uint8* Data; int32 Num, Max; };

    // The pawn's chosen outfit style on the Parts channel: its loadout's CharacterVariantChannels (+0x50,
    // FMcpVariantChannelInfo 0x40: channel tag +0, active tag +4). CosmeticLoadout 0x30F0 or the replicated
    // BaseCosmeticLoadout 0x2D90.
    std::string PartsStyle(APawn* Pawn)
    {
        for (uintptr_t Loadout : { uintptr_t(0x30F0), uintptr_t(0x2D90) })
        {
            const RawArray Channels = At<RawArray>(Pawn, Loadout + 0x50);
            for (int i = 0; i < Channels.Num && i < 16; i++)
                if (reinterpret_cast<const FName*>(Channels.Data + i * 0x40)->ToString().find("Channel.Parts") != std::string::npos)
                    return reinterpret_cast<const FName*>(Channels.Data + i * 0x40 + 4)->ToString();
        }
        return "";
    }

    // ModifyBone nodes (AnimNode_ModifyBone: BoneToModify 0xC8, ScaleMode 0x122) on tail B / E of an anim
    // instance (its class's AnimGraphNode_* struct properties). Returns how many it switched.
    int ShowHiddenTails(UObject* Instance)
    {
        int Switched = 0;
        for (UStruct* C = Instance ? static_cast<UStruct*>(Instance->Class) : nullptr; C; C = C->SuperStruct)
        {
            const std::string Name = C->GetName();
            if (Name.size() < 2 || Name.compare(Name.size() - 2, 2, "_C") != 0) break;   // blueprint classes only
            for (FField* F = C->ChildProperties; F; F = F->Next)
            {
                if (!F->ClassPrivate || F->ClassPrivate->Name.ToString() != "StructProperty") continue;
                auto* P = static_cast<FProperty*>(F);
                UStruct* Node = *reinterpret_cast<UStruct**>(reinterpret_cast<uint8*>(P) + 0x68);   // FStructProperty::Struct
                if (!Node || Node->GetName() != "AnimNode_ModifyBone") continue;
                uint8* Data = reinterpret_cast<uint8*>(Instance) + P->Offset;
                const std::string Bone = reinterpret_cast<const FName*>(Data + 0xC8)->ToString();
                if ((Bone.find("tail_B") == std::string::npos && Bone.find("tail_E") == std::string::npos) || Data[0x122] == 0) continue;
                Data[0x122] = 0;   // EBoneModificationMode::BMM_Ignore
                Switched++;
            }
        }
        return Switched;
    }
}

namespace KimikoTails
{
    void Tick(UWorld* World)
    {
        static ULONGLONG Next = 0;
        const ULONGLONG Now = GetTickCount64();
        if (Now < Next || !World || !World->GameState) return;
        Next = Now + 1000;
        static std::unordered_map<APawn*, bool> Logged;
        static UClass* SkelClass = USkeletalMeshComponent::StaticClass();
        AGameStateBase* GS = World->GameState;
        for (int i = 0; i < GS->PlayerArray.Num(); i++)
        {
            APlayerState* PS = GS->PlayerArray[i];
            APawn* Pawn = PS ? PS->PawnPrivate : nullptr;
            if (!Pawn || UObject::GObjects->GetByIndex(Pawn->Index) != Pawn) continue;
            const std::string Style = PartsStyle(Pawn);
            if (Style.size() < 6 || Style.compare(Style.size() - 6, 6, "Stage3") != 0) continue;
            const TArray<UActorComponent*> Comps = Pawn->K2_GetComponentsByClass(SkelClass);
            for (int k = 0; k < Comps.Num(); k++)
            {
                auto* Mesh = static_cast<USkeletalMeshComponent*>(Comps[k]);
                UObject* Asset = Mesh ? At<UObject*>(Mesh, 0x5C0) : nullptr;   // USkinnedMeshComponent::SkinnedAsset
                if (!Asset || Asset->GetName() != "F_MED_SunbeamQuest") continue;
                UObject* PostProcess = At<UObject*>(Mesh, 0x910);             // PostProcessAnimInstance
                const int Switched = ShowHiddenTails(PostProcess);
                if (Switched && !Logged[Pawn])
                {
                    Logged[Pawn] = true;
                    Log("[kimiko] %s: all 7 tails shown (%d tail nodes)", PS->GetName().c_str(), Switched);
                }
            }
        }
    }
}
