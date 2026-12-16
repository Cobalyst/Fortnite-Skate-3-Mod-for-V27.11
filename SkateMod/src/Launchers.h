#pragma once

#include "Common.h"
#include "Share.h"
#include "EngineApi.h"

// Launch pads, bouncers, rifts and whatever else throws or teleports the player, while skating.
//
// Fortnite throws a player through its movement component, which is switched off while the skate engine moves the
// skater, and teleports it on the server, where the pawn follows the skater and was put back at once. So pads did
// nothing, and a rift fired 15 times a second because the skater was put back into it every time.
// Every such object ends in one of two game functions, ACharacter::LaunchCharacter and the player pawn's
// TeleportTo. Both processes listen to them (the calls themselves go on as usual, with their sounds and effects):
//   - a launch goes to the skate engine, which flies the skater along the path Fortnite would have (sk_launch);
//   - a teleport on the server takes the skater along, and the pawn stays there until the skater has arrived.
// What the server sees reaches the client through Share.h. Installed only when the functions match this build.
namespace Launchers
{
    void Install();   // after MH_Initialize, in both processes

    // ---- client, game thread ----
    void Forget();    // what happened up to now does not count (skate mode starts, the object dropper is open)
    // Before each engine step: passes launches on and keeps an eye on the flight.
    void Ride(SDK::ACharacter* Character, const SkState& Sk, float Dt);
    // The server teleported the player: where to (capsule centre). Arrived() once the skater is there.
    bool TakeTeleport(SDK::FVector& To, uint32_t& Id);
    void Arrived(uint32_t Id);
    uint32_t LastArrived();                           // for the server (WriteSkateShare)
    void Mine(bool bOn);                              // around the mod's own LaunchCharacter call
    void Watch(SDK::ACharacter* Character, float Dt); // on foot: logs how high Fortnite itself throws the player

    // ---- server, game thread ----
    // Moves the player's pawn to the client's skater, except while the skater still has to follow a teleport.
    void Follow(SDK::ACharacter* Pawn, const SkateShare& Shared);
    void Unfollow();                                  // skating ended
}
