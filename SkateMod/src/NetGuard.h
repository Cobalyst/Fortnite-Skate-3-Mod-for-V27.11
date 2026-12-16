#pragma once

// Guard for an ATLAS 27.11 server crash in Fortnite's network replication (Iris):
// FNetRefHandleManager::InternalDestroyNetObject (exe+0x67BA470) read the object of a net object
// entry that was already null (access violation at 0x44).
// The hosted match server died and the client could no longer move on foot.
// The guard skips destroying an entry that has no object left (nothing to destroy) instead of
// crashing; everything else goes to Fortnite unchanged. Installed only when the function's
// first bytes match this build.
//
// Throwing items (apples, shields, ...) crashed the server: ATLAS's Magnesium.dll replaces the game's "how many
// of this item does the player have" (K2_GetItemQuantityOnPlayer) and skips the argument it does not use with
// FFrame::Step(Stack, Object, nullptr). Step runs the argument's script code, and the throw ability passes a
// constant there (an empty item variant ID), which is then written to address 0 (Magnesium.dll+0x258E68 ->
// exe+0x1CD4783 -> exe+0x38EDB0E). With the guard, a
// Step from ATLAS's DLL without a place for the result gets a spare one: the value is thrown away, as ATLAS
// meant, the count is right and the throw goes on.
namespace NetGuard
{
    void Install();             // after MH_Initialize
    void InstallThrowGuard();   // once this process is the match server (ATLAS's DLL is loaded then)
}
