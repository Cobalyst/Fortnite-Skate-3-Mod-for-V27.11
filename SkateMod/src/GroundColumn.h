#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

// The ground under one column of the patch, for a skater who stands on the map under the open sky
// (trees are no roof). Everywhere else (under roofs, bridges, the map itself) WorldSampler::Step
// keeps its own, older rules; superdude depends on those.
//
// What it does better (the spots without collision at the foot of hills and at trees):
//  - Ground found BELOW the terrain is never the ground: the look down started under the hill's
//    surface and landed on whatever lies beneath the map. The column is built up from the terrain.
//  - A tree is looked past by leaving that tree out of the trace. (Stepping 1 cm further down
//    ended inside the same thick crown, and a tree on top of a hill kept the hill from being
//    solid.) Leaves and crowns themselves never become ground: trees stay rideable underneath.
//  - Pieces stacked on the ground with less than MinClear between them are solid, not bridges.
//
// World supplies the traces of one column, so the same code runs against the map's files in
// SkateMod\test\ground_test.cpp:
//   Id                          what a trace hit
//   Hit { float Z; bool bInside; Id What; }   Z = NaN: nothing; bInside: the trace started in it
//   Hit Down(Top, Bottom, bPawn), Up(Bottom, Top, bPawn)
//   bool IsTree, IsPlant, IsStair, IsVolume, IsLand (Id)
//   bool LeaveOut(Id)           its whole actor is missing from all later traces of this column
//   bool AnyLeftOut()
//   float Terrain()             the terrain's surface in this column, however deep it is buried
//   float TopOf(Id, Top, Bottom)   the top of that one object
//   void Wall(Id)               (log) this object stands as a wall
namespace GroundColumn
{
    constexpr float Miss = std::numeric_limits<float>::quiet_NaN();

    // Low trace starts here above the feet: under most ceilings, above curbs and small steps.
    constexpr float LowStart = 150.f;
    // High trace starts here above the feet: catches tall ledges, boxes and quarter pipes.
    constexpr float HighStart = 500.f;
    // Open-air patches trace this far down: after a big launch the ground can be tens of metres
    // below the skater, and a patch that finds nothing leaves the old one (far behind) in place.
    constexpr float OpenAirDepth = 20000.f;
    // A gap smaller than this between the high and low hit is solid, not headroom.
    constexpr float MinHeadroom = 220.f;
    // Tall trace (solid walls) starts here above the feet: taller than Fortnite's rocks and cliffs.
    constexpr float TallStart = 4000.f;
    // A surface found only from high above is used up to this far above the feet (a 12 m patch edge on
    // a 60-degree slope); anything higher is a structure overhead, not ground.
    constexpr float MaxRise = 2200.f;
    // Less room than this between the ground and something above it: nobody rides under there.
    constexpr float MinClear = 120.f;

    enum class EWhy { Plain, Terrain, Stacked };   // what had to be repaired (log)

    namespace Detail
    {
        // Which hits a trace carries on past.
        enum ESee { Trees = 1, Plants = 2, Volumes = 4 };

        template <class W> bool SeeThrough(W& World, typename W::Id What, int See)
        {
            if (World.IsLand(What)) return false;
            return World.IsTree(What) || World.IsStair(What) || ((See & Plants) && World.IsPlant(What)) ||
                   ((See & Volumes) && World.IsVolume(What));
        }

        template <class W> typename W::Hit Down(W& World, float Top, float Bottom, int See, bool bPawn = false)
        {
            for (int Try = 0; Try < 8; Try++)
            {
                const typename W::Hit H = World.Down(Top, Bottom, bPawn);
                if (std::isnan(H.Z) || !SeeThrough(World, H.What, See)) return H;
                if (!World.LeaveOut(H.What)) break;
            }
            return { Miss, false, {} };
        }

        template <class W> typename W::Hit Up(W& World, float Bottom, float Top, int See, bool bPawn = false)
        {
            for (int Try = 0; Try < 8; Try++)
            {
                const typename W::Hit H = World.Up(Bottom, Top, bPawn);
                if (std::isnan(H.Z) || !SeeThrough(World, H.What, See)) return H;
                if (!World.LeaveOut(H.What)) break;
            }
            return { Miss, false, {} };
        }

        // From a surface up through everything that lies on it without room in between.
        template <class W> float Climb(W& World, float Height, float FeetZ)
        {
            for (int k = 0; k < 8 && Height < FeetZ + TallStart; k++)
            {
                const typename W::Hit U = Up(World, Height + 2.f, Height + MinClear, Plants);
                if (std::isnan(U.Z) || World.IsLand(U.What)) break;
                const float Top = World.TopOf(U.What, FeetZ + TallStart, Height);
                if (std::isnan(Top) || Top <= Height + 2.f) break;
                Height = Top;
            }
            return Height;
        }
    }

    // bTerrain: the skater stands on or above the terrain (below it nothing is built up from it).
    template <class W> float Height(W& World, float FeetZ, bool bTerrain, EWhy& Why)
    {
        using namespace Detail;
        using Hit = typename W::Hit;
        Why = EWhy::Plain;
        const float Deep = FeetZ - OpenAirDepth;

        const Hit LowHit = Down(World, FeetZ + LowStart, Deep, Trees);
        const Hit HighHit = Down(World, FeetZ + HighStart, Deep, Trees);
        const bool bLowInside = !std::isnan(LowHit.Z) && LowHit.bInside, bHighInside = !std::isnan(HighHit.Z) && HighHit.bInside;
        // A trace that starts inside something "hits" at its own start point: no surface.
        const float Low = bLowInside ? Miss : LowHit.Z, High = bHighInside ? Miss : HighHit.Z;
        float Ground = Low;
        if (std::isnan(Low)) Ground = High;
        else if (!std::isnan(High) && High > Low + 1.f && High - Low < MinHeadroom) Ground = High;

        // The first thing from high above that is no plant.
        const Hit Tall = Down(World, FeetZ + TallStart, std::isnan(Ground) ? Deep : Ground + 1.f, Plants);
        bool bDone = false;
        if (bTerrain && (std::isnan(Ground) || !std::isnan(Tall.Z) || World.AnyLeftOut()))
        {
            float T = World.Terrain();
            if (std::isnan(T) && !std::isnan(Tall.Z) && World.IsLand(Tall.What)) T = Tall.Z;
            if (!std::isnan(T) && T > FeetZ + LowStart && (std::isnan(Ground) || T > Ground + 30.f))
            {
                // A room under the terrain, level with the skater (a tunnel), stays open.
                bool bRoom = false;
                if (!std::isnan(Ground) && Ground > FeetZ - 300.f)
                {
                    const Hit U = Up(World, Ground + 30.f, T + 1.f, Plants);
                    bRoom = !std::isnan(U.Z) && !U.bInside && !World.IsLand(U.What) && U.Z >= Ground + MinHeadroom;
                }
                if (bRoom) bDone = true;
                else
                {
                    const float Top = Climb(World, std::min(T, FeetZ + TallStart), FeetZ);
                    // (Inside something solid at 1.5 m and at 5 m: the rock-face rule below knows better.)
                    if (!(std::isnan(Ground) && bLowInside && bHighInside && Top < FeetZ + HighStart))
                    {
                        Ground = Top;
                        Why = EWhy::Terrain;
                        bDone = true;
                    }
                }
            }
        }
        if (!bDone)
        {
            if (std::isnan(Ground))
            {
                if (!std::isnan(Tall.Z) && Tall.Z < FeetZ + MaxRise) Ground = Tall.Z;
                else if (bLowInside && bHighInside) Ground = std::isnan(Tall.Z) ? FeetZ + HighStart : Tall.Z;   // a rock face
            }
            else if (!std::isnan(Tall.Z) && Tall.Z > Ground + MinHeadroom)
            {
                // Open space above the ground (bridge, roof) has an underside; inside a rock there is
                // none. 1 cm past the top: slabs can be thinner than 5 cm. A hit at the top itself
                // is that surface seen from below.
                const Hit U = Up(World, Ground + 30.f, Tall.Z + 1.f, Plants);
                if (std::isnan(U.Z) || U.bInside || U.Z >= Tall.Z - 0.5f)
                {
                    Ground = Tall.Z;
                    World.Wall(Tall.What);
                }
                else if (U.Z < Ground + MinClear && !World.IsLand(U.What))
                {
                    const float Top = Climb(World, Ground, FeetZ);
                    if (Top > Ground) { Ground = Top; Why = EWhy::Stacked; }
                }
            }
        }

        // The ground Fortnite's character stands on, when it is above what the Visibility traces
        // found and solid below: slopes whose upper part only blocks pawns.
        const Hit Pawn = Down(World, FeetZ + TallStart, Deep, Plants | Volumes, true);
        if (!std::isnan(Pawn.Z) && !Pawn.bInside && Pawn.What && Pawn.Z < FeetZ + MaxRise && (std::isnan(Ground) || Pawn.Z > Ground + 1.f))
        {
            bool bSolid = std::isnan(Ground) || Pawn.Z - Ground < 30.f;
            if (!bSolid)
            {
                const Hit U = Up(World, Ground + 30.f, Pawn.Z + 1.f, Plants | Volumes, true);
                bSolid = std::isnan(U.Z) || U.bInside || U.Z >= Pawn.Z - 0.5f;
            }
            if (bSolid) Ground = Pawn.Z;
        }
        return Ground;
    }
}
