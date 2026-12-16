#include "NetGuard.h"
#include "Common.h"
#include "MinHook.h"

#include <cstring>
#include <intrin.h>
#include <psapi.h>

namespace
{
    constexpr uintptr_t DestroyNetObjectOffset = 0x67BA470;  // FNetRefHandleManager::InternalDestroyNetObject
    constexpr size_t EntriesOffset = 0x238;                   // this+0x238: net object entries, 0x38 bytes each
    constexpr size_t EntrySize = 0x38;
    constexpr size_t EntryObjectOffset = 0x10;                // entry+0x10: the object it read (+0x44) and crashed on
    const unsigned char Prologue[16] = { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 };

    using DestroyFn = void(__fastcall*)(void*, uint32_t, void*, void*);
    DestroyFn Original = nullptr;
    int Skipped = 0;

    bool EntryHasObject(void* This, uint32_t Index)
    {
        __try
        {
            const unsigned char* Entries = *reinterpret_cast<unsigned char* const*>(static_cast<unsigned char*>(This) + EntriesOffset);
            if (!Entries) return false;
            const unsigned char* Entry = Entries + size_t(int32_t(Index)) * EntrySize;
            return *reinterpret_cast<void* const*>(Entry + EntryObjectOffset) != nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    void __fastcall Destroy(void* This, uint32_t Index, void* A3, void* A4)
    {
        if (!EntryHasObject(This, Index))
        {
            if (Skipped++ < 20) Log("[netguard] skipped destroying net object %u: its data is already gone (would have crashed the server)", Index);
            return;
        }
        Original(This, Index, A3, A4);
    }

    // ---- throwing items ----
    constexpr uintptr_t StepOffset = 0x1168F7C;   // FFrame::Step(UObject* Context, void* Result)
    const unsigned char StepPrologue[] = { 0x48, 0x8B, 0x41, 0x20, 0x4C, 0x8B, 0xDA, 0x44, 0x0F, 0xB6, 0x08 };

    using StepFn = void(__fastcall*)(void*, void*, void*);
    StepFn OriginalStep = nullptr;
    uintptr_t AtlasBase = 0, AtlasSize = 0;   // Magnesium.dll in memory
    int Spared = 0;

    void __fastcall Step(void* Stack, void* Context, void* Result)
    {
        // Only ATLAS's calls: the game's own scripts step without a result all the time, and rightly so.
        const uintptr_t From = reinterpret_cast<uintptr_t>(_ReturnAddress()) - AtlasBase;
        if (Result || From >= AtlasSize)
        {
            OriginalStep(Stack, Context, Result);
            return;
        }
        // Cleared each time, so a text or list written here never meets an old value. An argument that runs
        // another such call gets a place of its own.
        alignas(16) static unsigned char Spare[4][64 * 1024];
        static thread_local unsigned Depth = 0;
        unsigned char* const Place = Spare[Depth & 3];
        std::memset(Place, 0, sizeof(Spare[0]));
        Depth++;
        OriginalStep(Stack, Context, Place);
        Depth--;
        if (Spared++ < 20) Log("[netguard] item call from ATLAS (+0x%llX) skipped an argument safely (throwing an item crashed the server here)", (unsigned long long)From);
    }
}

void NetGuard::Install()
{
    void* Target = reinterpret_cast<void*>(SDK::InSDKUtils::GetImageBase() + DestroyNetObjectOffset);
    if (std::memcmp(Target, Prologue, sizeof(Prologue)) != 0)
    {
        Log("[netguard] InternalDestroyNetObject does not match this build: not installed");
        return;
    }
    const bool bOk = MH_CreateHook(Target, reinterpret_cast<void*>(&Destroy), reinterpret_cast<void**>(&Original)) == MH_OK &&
                     MH_EnableHook(Target) == MH_OK;
    Log("[netguard] net object destroy guard %s", bOk ? "on" : "FAILED");
}

void NetGuard::InstallThrowGuard()
{
    HMODULE Atlas = GetModuleHandleA("Magnesium.dll");
    MODULEINFO Info{};
    if (!Atlas || !K32GetModuleInformation(GetCurrentProcess(), Atlas, &Info, sizeof(Info)))
    {
        Log("[netguard] ATLAS's Magnesium.dll is not in this process: throw guard not needed");
        return;
    }
    AtlasBase = reinterpret_cast<uintptr_t>(Info.lpBaseOfDll);
    AtlasSize = Info.SizeOfImage;
    if (OriginalStep) return;   // a second match in the same process
    void* Target = reinterpret_cast<void*>(SDK::InSDKUtils::GetImageBase() + StepOffset);
    if (std::memcmp(Target, StepPrologue, sizeof(StepPrologue)) != 0)
    {
        // (The bot lobby DLL guards the same place.)
        Log("[netguard] FFrame::Step is already hooked or does not match this build: throw guard not installed");
        return;
    }
    const bool bOk = MH_CreateHook(Target, reinterpret_cast<void*>(&Step), reinterpret_cast<void**>(&OriginalStep)) == MH_OK &&
                     MH_EnableHook(Target) == MH_OK;
    Log("[netguard] throw guard %s (Magnesium.dll at %p, %llu KB)", bOk ? "on: throwing items does not crash the server" : "FAILED",
        Info.lpBaseOfDll, (unsigned long long)(AtlasSize / 1024));
}
