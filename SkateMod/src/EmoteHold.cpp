#include "EmoteHold.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

using namespace SDK;

namespace
{
    // ATLAS 27.11 (Dumper-7 SDK, FortniteGame_classes.hpp).
    constexpr size_t ActivelyMovingOffset = 0x109E;      // AFortPlayerController, bit 0 bIsPlayerActivelyMoving
    constexpr size_t CancellableCountOffset = 0x10A0;    // AFortPlayerController::InMovementCancellableAction (int32)
    constexpr size_t LeashLocationOffset = 0x3930;       // AFortPlayerControllerZone::MovementCancellableActionLeashLocation
    constexpr size_t StartLeashLocationOffset = 0x3948;  // AFortPlayerControllerZone::MovementCancellableActionStartingLeashLocation
    constexpr size_t PawnAbilitiesOffset = 0x1360;       // AFortPawn::AbilitySystemComponent
    // UAbilitySystemComponent::ActivatableAbilities.Items, FGameplayAbilitySpec and UGameplayAbility (GameplayAbilities_*.hpp).
    constexpr size_t AbilityItemsOffset = 0x3F0 + 0x108, SpecSize = 0xF8;
    constexpr size_t SpecAbilityOffset = 0x10, SpecInstancesOffset = 0x80, SpecReplicatedInstancesOffset = 0x90;
    constexpr size_t AbilityActiveOffset = 0x398;        // UGameplayAbility::bIsActive

    UClass* FortControllerClass()
    {
        static UClass* C = UObject::FindClassFast("FortPlayerController");
        return C;
    }
    UClass* ZoneControllerClass()
    {
        static UClass* C = UObject::FindClassFast("FortPlayerControllerZone");
        return C;
    }
    template <typename T> T& At(void* Object, size_t Offset) { return *reinterpret_cast<T*>(static_cast<uint8*>(Object) + Offset); }

    struct RawArray { uint8* Data; int32 Num, Max; };

    // An emote's ability (GAB_Emote_Generic_C, its transformation version and the like), by class name, asked once per class.
    bool IsEmote(const UObject* Ability)
    {
        static std::unordered_map<const UClass*, bool> Known;
        const auto It = Known.find(Ability->Class);
        if (It != Known.end()) return It->second;
        return Known[Ability->Class] = Ability->Class->GetName().find("Emote") != std::string::npos;
    }

    // The running emote abilities of a character, newest last.
    void FindRunning(ACharacter* Character, std::vector<UObject*>& Out)
    {
        static UClass* FortPawn = nullptr;
        if (!FortPawn) FortPawn = UObject::FindClassFast("FortPawn");
        if (!Character || !FortPawn || !Character->IsA(FortPawn)) return;
        void* Component = At<void*>(Character, PawnAbilitiesOffset);
        if (!Component) return;
        const RawArray& Specs = At<RawArray>(Component, AbilityItemsOffset);
        if (!Specs.Data || Specs.Num <= 0 || Specs.Num > 4096) return;
        for (int32 i = 0; i < Specs.Num; i++)
        {
            uint8* Spec = Specs.Data + size_t(i) * SpecSize;
            const UObject* Ability = At<UObject*>(Spec, SpecAbilityOffset);
            if (!Ability || !Ability->Class || !IsEmote(Ability)) continue;
            for (const size_t Offset : { SpecInstancesOffset, SpecReplicatedInstancesOffset })
            {
                const RawArray& Instances = At<RawArray>(Spec, Offset);
                if (!Instances.Data || Instances.Num <= 0 || Instances.Num > 64) continue;
                for (int32 k = 0; k < Instances.Num; k++)
                {
                    UObject* One = reinterpret_cast<UObject**>(Instances.Data)[k];
                    if (One && At<bool>(One, AbilityActiveOffset) && std::find(Out.begin(), Out.end(), One) == Out.end())
                        Out.push_back(One);
                }
            }
        }
    }

    // Takes what Fortnite counted since the last look into Hold::Parked and leaves its counter at 0.
    void Settle(APlayerController* PC, EmoteHold::Hold& H, const char* Side)
    {
        int32& Count = At<int32>(PC, CancellableCountOffset);
        if (Count == 0) return;
        const int32 Change = Count;
        H.Parked += Change;
        Count = 0;
        // Fortnite counts an end only while its counter is not negative. Parked at 0, several emotes that end between two
        // looks count as one, and the rest stayed in the count for good (seen: 3 of 4). The abilities know.
        if (Change < 0)
        {
            const int Still = EmoteHold::Running(PC->Pawn && PC->Pawn->IsA(ACharacter::StaticClass()) ? static_cast<ACharacter*>(PC->Pawn) : nullptr);
            if (H.Parked > Still) H.Parked = Still;
            if (H.Parked < 0) H.Parked = 0;
        }
        Log("[emote] %s: emote %s while skating (parked %d)", Side, Change > 0 ? "started" : "ended", H.Parked);
    }
}

int EmoteHold::Running(ACharacter* Character)
{
    static std::vector<UObject*> List;
    List.clear();
    FindRunning(Character, List);
    return int(List.size());
}

int EmoteHold::Stop(ACharacter* Character, const char* Side, const char* Why)
{
    std::vector<UObject*> List;
    FindRunning(Character, List);
    static UFunction* Cancel = nullptr;
    if (!Cancel && !List.empty()) Cancel = List.front()->Class->GetFunction("GameplayAbility", "K2_CancelAbility");
    int Ended = 0;
    for (UObject* One : List)
    {
        if (!Cancel || !At<bool>(One, AbilityActiveOffset)) continue;   // ended together with the one before it
        One->ProcessEvent(Cancel, nullptr);
        if (!At<bool>(One, AbilityActiveOffset)) Ended++;
    }
    if (!List.empty())
        Log("[emote] %s: %s: %d of %zu emote(s) ended%s", Side, Why, Ended, List.size(), Cancel ? "" : " (K2_CancelAbility not found)");
    return int(List.size());
}

void EmoteHold::WhileSkating(APlayerController* PC, const FVector& PawnAt, Hold& H, const char* Side)
{
    if (!PC || !FortControllerClass() || !PC->IsA(FortControllerClass()))
        return;
    if (!H.bHolding)
    {
        H.bHolding = true;
        Log("[emote] %s: holding movement-cancellable emotes while skating (count %d)", Side, At<int32>(PC, CancellableCountOffset));
    }
    Settle(PC, H, Side);
    At<uint8>(PC, ActivelyMovingOffset) &= uint8(~1u);
    if (ZoneControllerClass() && PC->IsA(ZoneControllerClass()))
    {
        At<FVector>(PC, LeashLocationOffset) = PawnAt;
        At<FVector>(PC, StartLeashLocationOffset) = PawnAt;
    }
}

void EmoteHold::Release(APlayerController* PC, Hold& H, const char* Side)
{
    if (!H.bHolding)
        return;
    H.bHolding = false;
    if (PC && FortControllerClass() && PC->IsA(FortControllerClass()))
    {
        Settle(PC, H, Side);
        At<int32>(PC, CancellableCountOffset) = H.Parked;
        if (ZoneControllerClass() && PC->IsA(ZoneControllerClass()))
        {
            // A still-running emote is leashed from where skating ended.
            const FVector Here = PC->Pawn ? PC->Pawn->K2_GetActorLocation() : FVector{};
            At<FVector>(PC, LeashLocationOffset) = Here;
            At<FVector>(PC, StartLeashLocationOffset) = Here;
        }
    }
    Log("[emote] %s: skating ended, %d emote(s) back to Fortnite's movement cancelling", Side, H.Parked);
    H.Parked = 0;
}
