#include "Launchers.h"
#include "MinHook.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace SDK;

namespace
{
    constexpr uintptr_t LaunchOffset = 0x2D6C5E8;     // ACharacter::LaunchCharacter(Velocity, bXYOverride, bZOverride)
    constexpr uintptr_t TeleportOffset = 0x1EB1D88;   // AFortPlayerPawnAthena::TeleportTo(Dest, Rotation, bIsATest, bNoCheck)
    const unsigned char LaunchStart[] = { 0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x08, 0xF8, 0xFF, 0xFF };
    const unsigned char TeleportStart[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x8A, 0x44, 0x24, 0x60, 0x41, 0x8A, 0xF9, 0x88, 0x44, 0x24, 0x20 };
    using LaunchFn = void(__fastcall*)(ACharacter*, const FVector*, bool, bool);
    using TeleportFn = bool(__fastcall*)(AActor*, const FVector*, const FRotator*, bool, bool);
    LaunchFn OriginalLaunch = nullptr;
    TeleportFn OriginalTeleport = nullptr;

    constexpr double TeleportLeast = 300.0;       // cm: less is Fortnite nudging the pawn out of something
    constexpr float LaunchLeast = 100.f;          // cm/s: less only stops a player
    constexpr ULONGLONG EchoMs = 600;             // the other side's copy of the same launch arrives within this
    constexpr ULONGLONG ArriveMs = 1500;          // how long the server waits for the skater to follow a teleport

    double Distance(const FVector& A, const FVector& B)
    {
        const double X = A.X - B.X, Y = A.Y - B.Y, Z = A.Z - B.Z;
        return std::sqrt(X * X + Y * Y + Z * Z);
    }

    // cm/s2, what pulls the player down in Fortnite right now (a bouncer lowers it for a while).
    float Gravity(ACharacter* Character)
    {
        UCharacterMovementComponent* Move = Character ? Character->CharacterMovement : nullptr;
        return Move ? std::fabs(Move->GetGravityZ()) : 0.f;
    }

    struct Launch
    {
        bool bSet = false;
        FVector Velocity{};       // cm/s
        uint32_t Replace = 0;     // bit 0: replaces the horizontal speed, bit 1: the vertical one (else added)
    };

    // A flight after a launch, for the log: the same pad on foot and on the board should reach the same height.
    struct Flight
    {
        bool bOn = false;
        FVector Velocity{};
        float Gravity = 0, GravityNow = 0;
        double StartZ = 0, Top = 0;
        float Seconds = 0, TopAt = 0;

        void Start(const Launch& L, double Z, float G) { *this = { true, L.Velocity, G, G, Z, 0.0, 0.f, 0.f }; }
        void Follow(double Z, float Dt)
        {
            Seconds += Dt;
            if (Z - StartZ > Top) { Top = Z - StartZ; TopAt = Seconds; }
        }
    };

    // ---- client ----
    ACharacter* Walker = nullptr;   // the local player's character while it is not skating
    bool bMine = false;
    Launch Pending;                 // the skater's newest launch, not passed on yet
    Flight OnFoot, Riding;
    uint32_t SeenLaunches = 0;      // the server's, handled
    uint32_t TakenTeleport = 0, ArrivedTeleport = 0;
    ULONGLONG LastLaunchMs = 0;
    bool bLastFromServer = false;

    // ---- server ----
    ACharacter* Followed = nullptr;  // the pawn that follows the client's skater

    void TellTeleport(const FVector& To, double Far, const char* How)
    {
        LauncherShare* S = OpenLauncherShare();
        if (!S) return;
        const LONG Writing = S->Sequence | 1;
        InterlockedExchange(&S->Sequence, Writing);
        S->Teleports++;
        S->ToX = To.X; S->ToY = To.Y; S->ToZ = To.Z;
        S->TeleportMs = GetTickCount64();
        InterlockedExchange(&S->Sequence, Writing + 1);
        Log("[launch] server: the player was teleported %.0f m to (%.0f, %.0f, %.0f) (%s): the skater follows", Far / 100.0, To.X, To.Y, To.Z, How);
    }

    void TellLaunch(const Launch& L)
    {
        LauncherShare* S = OpenLauncherShare();
        if (!S) return;
        const LONG Writing = S->Sequence | 1;
        InterlockedExchange(&S->Sequence, Writing);
        S->Launches++;
        S->LaunchX = L.Velocity.X; S->LaunchY = L.Velocity.Y; S->LaunchZ = L.Velocity.Z;
        S->LaunchReplace = L.Replace;
        S->LaunchMs = GetTickCount64();
        InterlockedExchange(&S->Sequence, Writing + 1);
        static int Logged = 0;
        if (Logged++ < 200) Log("[launch] server: the player was launched at (%.0f, %.0f, %.0f) cm/s", L.Velocity.X, L.Velocity.Y, L.Velocity.Z);
    }

    // ---- the two game functions ----
    void __fastcall OnLaunch(ACharacter* Self, const FVector* Velocity, bool bXYOverride, bool bZOverride)
    {
        const Launch L{ true, *Velocity, (bXYOverride ? 1u : 0u) | (bZOverride ? 2u : 0u) };
        OriginalLaunch(Self, Velocity, bXYOverride, bZOverride);
        if (bMine || !Self) return;
        ACharacter* Skater = nullptr;
        FVector At{};
        if (Self == Followed) TellLaunch(L);   // the server
        else if (Client::GetPin(&Skater, &At))
        {
            if (Self == Skater) Pending = L;   // two in one frame: the last one counts, as in Fortnite
        }
        else if (Self == Walker && Self->RootComponent) OnFoot.Start(L, Self->RootComponent->RelativeLocation.Z, 0.f);
    }

    bool __fastcall OnTeleport(AActor* Self, const FVector* To, const FRotator* Rotation, bool bIsATest, bool bNoCheck)
    {
        const bool bWatched = Self && Self == Followed && !bIsATest && Self->RootComponent;
        const FVector Was = bWatched ? Self->RootComponent->RelativeLocation : FVector{};
        const bool bMoved = OriginalTeleport(Self, To, Rotation, bIsATest, bNoCheck);
        if (bWatched && bMoved)
        {
            const FVector Is = Self->RootComponent->RelativeLocation;   // a pawn's root: relative is the world's
            const double Far = Distance(Is, Was);
            if (Far > TeleportLeast) TellTeleport(Is, Far, "TeleportTo");
        }
        return bMoved;
    }

    template <size_t N>
    bool Hook(const char* Name, uintptr_t Offset, const unsigned char (&Start)[N], void* Mine, void** Original)
    {
        void* Target = reinterpret_cast<void*>(InSDKUtils::GetImageBase() + Offset);
        if (std::memcmp(Target, Start, N) != 0)
        {
            Log("[launch] %s is already hooked or does not match this build: not listening to it", Name);
            return false;
        }
        const bool bOk = MH_CreateHook(Target, Mine, Original) == MH_OK && MH_EnableHook(Target) == MH_OK;
        if (!bOk) Log("[launch] %s could not be hooked", Name);
        return bOk;
    }

    void PassOn(ACharacter* Character, const SkState& Sk, const Launch& L, bool bServer)
    {
        const float V[3] = { float(L.Velocity.X), float(L.Velocity.Y), float(L.Velocity.Z) };
        const float G = Gravity(Character);
        const float Speed = std::sqrt(V[0] * V[0] + V[1] * V[1] + V[2] * V[2]);
        const char* From = bServer ? "the server" : "this side";
        if (Speed < LaunchLeast)
        {
            Log("[launch] left out, it only stops the player: %.0f cm/s (from %s)", Speed, From);
            return;
        }
        if (!Api.Launch)
        {
            static bool bSaid = false;
            if (!bSaid) Log("[launch] this skate_engine.dll has no sk_launch (rebuild it): pads do not throw the skater");
            bSaid = true;
            return;
        }
        if (!Api.Launch(Engine, V, L.Replace, G)) { Log("[launch] the engine did not take it: %s", Api.LastError()); return; }
        Riding.Start(L, Sk.position[2], G);
        static int Logged = 0;
        if (Logged++ < 400)
            Log("[launch] skater launched (from %s): (%.0f, %.0f, %.0f) cm/s, %s the horizontal and %s the vertical speed, Fortnite's gravity %.0f: %.0f cm high there | was %s at %.0f cm/s",
                From, V[0], V[1], V[2], (L.Replace & 1) ? "replaces" : "adds to", (L.Replace & 2) ? "replaces" : "adds to", G,
                G > 1.f && V[2] > 0.f ? V[2] * V[2] / (2.f * G) : 0.f, Sk.state, std::hypot(Sk.velocity[0], Sk.velocity[1]));
    }
}

void Launchers::Install()
{
    const bool bLaunch = Hook("LaunchCharacter", LaunchOffset, LaunchStart, reinterpret_cast<void*>(&OnLaunch), reinterpret_cast<void**>(&OriginalLaunch));
    const bool bTeleport = Hook("TeleportTo", TeleportOffset, TeleportStart, reinterpret_cast<void*>(&OnTeleport), reinterpret_cast<void**>(&OriginalTeleport));
    Log("[launch] listening for launch pads and bouncers: %s, rifts: %s", bLaunch ? "yes" : "NO", bTeleport ? "yes" : "NO");
}

void Launchers::Forget()
{
    LauncherShare S{};
    ReadLauncherShare(S);   // nothing written yet: all zero
    SeenLaunches = S.Launches;
    TakenTeleport = ArrivedTeleport = S.Teleports;
    Pending = {};
    OnFoot.bOn = Riding.bOn = false;
    LastLaunchMs = 0;
}

void Launchers::Ride(ACharacter* Character, const SkState& Sk, float Dt)
{
    const ULONGLONG Now = GetTickCount64();
    Launch L = Pending;
    Pending = {};
    bool bServer = false;
    LauncherShare S{};
    if (ReadLauncherShare(S) && S.Launches != SeenLaunches)
    {
        SeenLaunches = S.Launches;
        if (!L.bSet && Now - S.LaunchMs < 1000)
        {
            L = { true, FVector{ S.LaunchX, S.LaunchY, S.LaunchZ }, S.LaunchReplace };
            bServer = true;
        }
    }
    // Most objects launch the player on both sides, a moment apart: that is one launch.
    if (L.bSet && !(bServer != bLastFromServer && Now - LastLaunchMs < EchoMs))
    {
        LastLaunchMs = Now;
        bLastFromServer = bServer;
        PassOn(Character, Sk, L, bServer);
    }

    if (!Riding.bOn) return;
    Riding.Follow(Sk.position[2], Dt);
    // A bouncer lowers the player's gravity for the flight, and that can arrive a moment after the launch. The
    // engine was given the speed for the old gravity: add what is missing for the new one.
    if (Riding.Seconds < 0.8f && Sk.position[2] - Riding.StartZ > 20.0)
    {
        const float G = Gravity(Character);
        if (G > 1.f && Riding.GravityNow > 1.f && std::fabs(G / Riding.GravityNow - 1.f) > 0.05f)
        {
            const double More = 1.0 - std::sqrt(double(G) / Riding.GravityNow);
            const float V[3] = { float(Riding.Velocity.X * More), float(Riding.Velocity.Y * More), float(Riding.Velocity.Z * More) };
            Api.Launch(Engine, V, 0, G);
            Log("[launch] Fortnite's gravity went from %.0f to %.0f after %.2f s: the skater's speed follows", Riding.GravityNow, G, Riding.Seconds);
            Riding.GravityNow = G;
        }
    }
    const bool bDown = Riding.Seconds > 0.3f && !std::strstr(Sk.state, "Air") && Sk.velocity[2] < 100.f;
    if (bDown || Riding.Seconds > 20.f)
    {
        Log("[launch] the skater went up %.0f cm in %.2f s, %s after %.2f s (Fortnite's gravity now %.0f)", Riding.Top, Riding.TopAt, Sk.state, Riding.Seconds, Gravity(Character));
        Riding.bOn = false;
    }
}

bool Launchers::TakeTeleport(FVector& To, uint32_t& Id)
{
    LauncherShare S{};
    if (!ReadLauncherShare(S) || S.Teleports == TakenTeleport) return false;
    TakenTeleport = S.Teleports;
    if (GetTickCount64() - S.TeleportMs > ArriveMs)   // the server no longer waits for this one
    {
        ArrivedTeleport = TakenTeleport;
        return false;
    }
    To = FVector{ S.ToX, S.ToY, S.ToZ };
    Id = S.Teleports;
    return true;
}

void Launchers::Arrived(uint32_t Id) { ArrivedTeleport = Id; Riding.bOn = false; }
uint32_t Launchers::LastArrived() { return ArrivedTeleport; }
void Launchers::Mine(bool bOn) { bMine = bOn; }

void Launchers::Watch(ACharacter* Character, float Dt)
{
    Walker = Character;
    if (!OnFoot.bOn) return;
    if (!Character || !Character->RootComponent || !Character->CharacterMovement) { OnFoot.bOn = false; return; }
    if (OnFoot.Seconds == 0.f) OnFoot.Gravity = Gravity(Character);
    OnFoot.Follow(Character->RootComponent->RelativeLocation.Z, Dt);
    if (OnFoot.TopAt == OnFoot.Seconds) OnFoot.GravityNow = Gravity(Character);   // at the top, in the end
    const bool bDown = OnFoot.Seconds > 0.3f && Character->CharacterMovement->MovementMode != EMovementMode::MOVE_Falling;
    if (!bDown && OnFoot.Seconds < 15.f) return;
    static int Logged = 0;
    if (Logged++ < 60)
        Log("[launch] on foot, Fortnite itself: (%.0f, %.0f, %.0f) cm/s, gravity %.0f at first and %.0f near the top: went up %.0f cm in %.2f s, down after %.2f s",
            OnFoot.Velocity.X, OnFoot.Velocity.Y, OnFoot.Velocity.Z, OnFoot.Gravity, OnFoot.GravityNow, OnFoot.Top, OnFoot.TopAt, OnFoot.Seconds);
    OnFoot.bOn = false;
}

// ---- server ----

namespace
{
    FVector LeftAt{};       // where Follow left the pawn
    bool bLeftAt = false;
}

void Launchers::Follow(ACharacter* Pawn, const SkateShare& Shared)
{
    if (Pawn != Followed) bLeftAt = false;
    Followed = Pawn;
    LauncherShare* S = OpenLauncherShare();
    const FVector Was = Pawn->K2_GetActorLocation();
    // Something other than TeleportTo took the pawn away since the last time (nothing else can: its own movement
    // is off): that counts too. A teleport the listener told the client about is known already.
    auto Waiting = [&] { return S && S->Teleports != Shared.SeenTeleports && GetTickCount64() - S->TeleportMs < ArriveMs; };
    if (S && bLeftAt && !Waiting() && Distance(Was, LeftAt) > TeleportLeast)
        TellTeleport(Was, Distance(Was, LeftAt), "something else");
    if (Waiting())
    {
        LeftAt = Was;
        return;
    }
    const uint32_t Before = S ? S->Teleports : 0;
    const FVector To{ Shared.X, Shared.Y, Shared.Z };
    Pawn->K2_SetActorLocationAndRotation(To, FRotator{ 0.0, Shared.Yaw, 0.0 }, false, nullptr, true);
    // Touching a rift there can take the pawn away inside this very call.
    const FVector Is = Pawn->K2_GetActorLocation();
    if (S && S->Teleports == Before && Distance(Is, To) > TeleportLeast && Distance(Is, Was) > TeleportLeast)
        TellTeleport(Is, Distance(Is, To), "something it touched");
    LeftAt = Is;
    bLeftAt = true;
}

void Launchers::Unfollow()
{
    Followed = nullptr;
    bLeftAt = false;
}
