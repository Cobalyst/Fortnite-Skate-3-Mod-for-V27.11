#pragma once

// Client -> server link through shared memory. The ATLAS server and the client run on the
// same PC, so while skating the client publishes the skater here and the server moves its copy
// of the character to match. Fortnite's own movement networking is paused meanwhile (it kept
// pulling the skater back to stale positions).
#include <Windows.h>
#include <cstdint>

struct SkateShare
{
    volatile LONG Sequence;   // odd while the client is writing
    uint32_t Skating;         // 1 while skate mode is on
    double   X, Y, Z;         // character (capsule centre) location, cm
    float    Yaw;
    float    VelX, VelY, VelZ;  // board velocity, cm/s (exit momentum)
    uint64_t TimeMs;          // GetTickCount64() of the last write
    uint32_t SeenTeleports;   // the last of the server's teleports (LauncherShare) the skater has followed
    volatile LONG EmoteStops; // goes up with every request to end the emotes (read on its own, outside Sequence)
};

// Both processes map the same named block (Local\ = this Windows session only).
inline SkateShare* OpenSkateShare()
{
    static SkateShare* Share = nullptr;
    if (!Share)
    {
        HANDLE Mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(SkateShare), L"Local\\FortniteSkateModShare");
        if (Mapping)
            Share = static_cast<SkateShare*>(MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SkateShare)));
    }
    return Share;
}

// Client: end this player's emotes on the server as well. Server: how often that was asked so far.
inline void AskEmoteStop() { if (SkateShare* S = OpenSkateShare()) InterlockedIncrement(&S->EmoteStops); }
inline LONG EmoteStopsAsked() { const SkateShare* S = OpenSkateShare(); return S ? S->EmoteStops : 0; }

inline void WriteSkateShare(bool bSkating, double X, double Y, double Z, float Yaw, const float* Vel, uint32_t SeenTeleports)
{
    SkateShare* S = OpenSkateShare();
    if (!S) return;
    InterlockedIncrement(&S->Sequence);
    S->Skating = bSkating ? 1 : 0;
    S->X = X; S->Y = Y; S->Z = Z;
    S->Yaw = Yaw;
    S->VelX = Vel[0]; S->VelY = Vel[1]; S->VelZ = Vel[2];
    S->TimeMs = GetTickCount64();
    S->SeenTeleports = SeenTeleports;
    InterlockedIncrement(&S->Sequence);
}

// Consistent copy (retries while the writer is mid-update). False if nothing was published.
inline bool ReadSkateShare(SkateShare& Out)
{
    SkateShare* S = OpenSkateShare();
    if (!S) return false;
    for (int Try = 0; Try < 8; Try++)
    {
        const LONG Before = S->Sequence;
        if (Before & 1) continue;
        Out.Skating = S->Skating;
        Out.X = S->X; Out.Y = S->Y; Out.Z = S->Z;
        Out.Yaw = S->Yaw;
        Out.VelX = S->VelX; Out.VelY = S->VelY; Out.VelZ = S->VelZ;
        Out.TimeMs = S->TimeMs;
        Out.SeenTeleports = S->SeenTeleports;
        if (S->Sequence == Before)
            return Before != 0;
    }
    return false;
}

// Server -> client: launch pads, bouncers and rifts that got hold of the player's pawn on the server while the
// client's skater is elsewhere in charge (Launchers.h). The counters only go up; the client acts on the newest.
struct LauncherShare
{
    volatile LONG Sequence;     // odd while the server is writing
    uint32_t Launches;
    double   LaunchX, LaunchY, LaunchZ;   // cm/s
    uint32_t LaunchReplace;     // bit 0: replaces the horizontal speed, bit 1: the vertical one (else added)
    uint32_t Teleports;
    double   ToX, ToY, ToZ;     // where the pawn was teleported to (capsule centre), cm
    uint64_t LaunchMs, TeleportMs;        // GetTickCount64()
};

inline LauncherShare* OpenLauncherShare()
{
    static LauncherShare* Share = nullptr;
    if (!Share)
    {
        HANDLE Mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LauncherShare), L"Local\\FortniteSkateModLaunchers");
        if (Mapping)
            Share = static_cast<LauncherShare*>(MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LauncherShare)));
    }
    return Share;
}

// Consistent copy. False if nothing was published yet (or the server is in the middle of it: ask again).
inline bool ReadLauncherShare(LauncherShare& Out)
{
    const LauncherShare* S = OpenLauncherShare();
    if (!S) return false;
    for (int Try = 0; Try < 8; Try++)
    {
        const LONG Before = S->Sequence;
        if (Before & 1) continue;
        Out.Launches = S->Launches;
        Out.LaunchX = S->LaunchX; Out.LaunchY = S->LaunchY; Out.LaunchZ = S->LaunchZ;
        Out.LaunchReplace = S->LaunchReplace;
        Out.Teleports = S->Teleports;
        Out.ToX = S->ToX; Out.ToY = S->ToY; Out.ToZ = S->ToZ;
        Out.LaunchMs = S->LaunchMs; Out.TeleportMs = S->TeleportMs;
        if (S->Sequence == Before)
            return Before != 0;
    }
    return false;
}

// Client -> server: the object dropper's placed objects, so the server has the same solid
// objects as the client (Fortnite movement is decided by the server; without its own copy the
// character walked through them there). Rewritten whole whenever the client's objects change.
struct DropperShareEntry
{
    char Id[24];          // catalog model id ("0x2c70...")
    double X, Y, Z;       // Unreal world position, cm
    double Qx, Qy, Qz, Qw;  // rotation
};

struct DropperShareHeader
{
    volatile LONG Sequence;  // odd while the client is writing
    uint32_t Count;
    uint64_t Generation;     // the client's DropperWorld::Generation() when written
};

constexpr uint32_t DropperShareCapacity = 65536;  // no placement limit in practice (~5.8 MB)

inline DropperShareHeader* OpenDropperShare()
{
    static DropperShareHeader* Share = nullptr;
    if (!Share)
    {
        const DWORD Size = DWORD(sizeof(DropperShareHeader) + sizeof(DropperShareEntry) * DropperShareCapacity);
        HANDLE Mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, Size, L"Local\FortniteSkateModDropper");
        if (Mapping)
            Share = static_cast<DropperShareHeader*>(MapViewOfFile(Mapping, FILE_MAP_ALL_ACCESS, 0, 0, Size));
    }
    return Share;
}

inline DropperShareEntry* DropperShareEntries(DropperShareHeader* H) { return reinterpret_cast<DropperShareEntry*>(H + 1); }
