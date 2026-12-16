#pragma once

#include "Common.h"

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

// The base body's whole pose in its component space, made from the bones the skater poses: every other
// bone hangs off its parent as in the reference pose, except the skeleton's helper bones (Build).
// Only arithmetic, no game calls: tested offline (test\outfit_test.cpp).
namespace BodyPose
{
    using SDK::FQuat;
    using SDK::FTransform;
    using SDK::FVector;

    inline FTransform Identity()
    {
        FTransform T{};
        T.Rotation.W = 1;
        T.Scale3D = FVector{ 1, 1, 1 };
        return T;
    }

    // Turns by B first, then by A (Unreal's order).
    inline FQuat Mul(const FQuat& A, const FQuat& B)
    {
        FQuat R{};
        R.X = A.W * B.X + A.X * B.W + A.Y * B.Z - A.Z * B.Y;
        R.Y = A.W * B.Y - A.X * B.Z + A.Y * B.W + A.Z * B.X;
        R.Z = A.W * B.Z + A.X * B.Y - A.Y * B.X + A.Z * B.W;
        R.W = A.W * B.W - A.X * B.X - A.Y * B.Y - A.Z * B.Z;
        return R;
    }

    inline FQuat Inverse(const FQuat& Q)
    {
        FQuat R{};
        R.X = -Q.X; R.Y = -Q.Y; R.Z = -Q.Z; R.W = Q.W;
        return R;
    }

    inline FQuat Normal(const FQuat& Q)
    {
        const double L = std::sqrt(Q.X * Q.X + Q.Y * Q.Y + Q.Z * Q.Z + Q.W * Q.W);
        FQuat R{};
        if (L < 1e-9) { R.W = 1; return R; }
        R.X = Q.X / L; R.Y = Q.Y / L; R.Z = Q.Z / L; R.W = Q.W / L;
        return R;
    }

    inline FVector Rotate(const FQuat& Q, const FVector& V)
    {
        const double Tx = 2 * (Q.Y * V.Z - Q.Z * V.Y), Ty = 2 * (Q.Z * V.X - Q.X * V.Z), Tz = 2 * (Q.X * V.Y - Q.Y * V.X);
        return FVector{ V.X + Q.W * Tx + (Q.Y * Tz - Q.Z * Ty),
                        V.Y + Q.W * Ty + (Q.Z * Tx - Q.X * Tz),
                        V.Z + Q.W * Tz + (Q.X * Ty - Q.Y * Tx) };
    }

    // A transform given relative to Parent, in Parent's own space (Unreal's Child * Parent).
    inline FTransform Compose(const FTransform& Child, const FTransform& Parent)
    {
        FTransform R{};
        R.Rotation = Normal(Mul(Parent.Rotation, Child.Rotation));
        const FVector At = Rotate(Parent.Rotation, FVector{ Child.Translation.X * Parent.Scale3D.X,
            Child.Translation.Y * Parent.Scale3D.Y, Child.Translation.Z * Parent.Scale3D.Z });
        R.Translation = FVector{ At.X + Parent.Translation.X, At.Y + Parent.Translation.Y, At.Z + Parent.Translation.Z };
        R.Scale3D = FVector{ Child.Scale3D.X * Parent.Scale3D.X, Child.Scale3D.Y * Parent.Scale3D.Y, Child.Scale3D.Z * Parent.Scale3D.Z };
        return R;
    }

    // T relative to Base, both in the same space (Unreal's GetRelativeTransform).
    inline FTransform RelativeTo(const FTransform& T, const FTransform& Base)
    {
        auto Over = [](double A, double B) { return std::fabs(B) > 1e-8 ? A / B : 0.0; };
        const FQuat Back = Inverse(Base.Rotation);
        FTransform R{};
        R.Rotation = Normal(Mul(Back, T.Rotation));
        const FVector Off = Rotate(Back, FVector{ T.Translation.X - Base.Translation.X, T.Translation.Y - Base.Translation.Y,
            T.Translation.Z - Base.Translation.Z });
        R.Translation = FVector{ Over(Off.X, Base.Scale3D.X), Over(Off.Y, Base.Scale3D.Y), Over(Off.Z, Base.Scale3D.Z) };
        R.Scale3D = FVector{ Over(T.Scale3D.X, Base.Scale3D.X), Over(T.Scale3D.Y, Base.Scale3D.Y), Over(T.Scale3D.Z, Base.Scale3D.Z) };
        return R;
    }

    inline double Distance(const FTransform& A, const FTransform& B)
    {
        const double X = A.Translation.X - B.Translation.X, Y = A.Translation.Y - B.Translation.Y, Z = A.Translation.Z - B.Translation.Z;
        return std::sqrt(X * X + Y * Y + Z * Z);
    }

    struct Skeleton
    {
        struct Bone
        {
            int Parent = -1;
            FTransform Ref;        // reference pose, relative to the parent
            int Posed = -1;        // which of the skater's bones this is (-1: none)
            int Goes = -1;         // a helper bone: the bone it goes with (-1: not a helper)
            FTransform GoesRef;    // its place on that bone
            bool bUnderHelper = false;
        };
        std::vector<Bone> Bones;

        // Names, parents and reference pose (relative to the parent) in bone order, parents first. Posed[i] is
        // the bone of the skater's i-th transform (-1 = not in this skeleton).
        void Build(const std::vector<std::string>& Names, const std::vector<int>& Parents, const std::vector<FTransform>& Ref,
                   const std::vector<int>& Posed)
        {
            const int Count = int(Names.size());
            Bones.assign(size_t(Count), Bone{});
            std::vector<FTransform> At(size_t(Count), Identity());   // reference pose in component space
            for (int i = 0; i < Count; i++)
            {
                Bone& B = Bones[size_t(i)];
                B.Parent = Parents[size_t(i)] >= 0 && Parents[size_t(i)] < i ? Parents[size_t(i)] : -1;
                B.Ref = Ref[size_t(i)];
                At[size_t(i)] = B.Parent >= 0 ? Compose(B.Ref, At[size_t(B.Parent)]) : B.Ref;
            }
            for (size_t p = 0; p < Posed.size(); p++)
                if (Posed[p] >= 0 && Posed[p] < Count) Bones[size_t(Posed[p])].Posed = int(p);

            auto Find = [&](const char* Name)
            {
                for (int i = 0; i < Count; i++)
                    if (_stricmp(Names[size_t(i)].c_str(), Name) == 0) return i;
                return -1;
            };
            // Unreal's IK helper bones hang off the root but go where the hands and feet go, and its virtual bones
            // ("VB <parent>_<bone>") are the named bone seen from their parent. An outfit's own animation may use either.
            static constexpr const char* Ik[][2] = { { "ik_foot_l", "foot_l" }, { "ik_foot_r", "foot_r" }, { "ik_hand_gun", "hand_r" },
                                                     { "ik_hand_l", "hand_l" }, { "ik_hand_r", "hand_r" } };
            for (auto& [Helper, Goes] : Ik)
            {
                const int H = Find(Helper), G = Find(Goes);
                if (H < 0 || G < 0 || Bones[size_t(H)].Posed >= 0) continue;
                Bones[size_t(H)].Goes = G;
                Bones[size_t(H)].GoesRef = RelativeTo(At[size_t(H)], At[size_t(G)]);
            }
            for (int i = 0; i < Count; i++)
            {
                Bone& B = Bones[size_t(i)];
                if (B.Parent < 0 || B.Posed >= 0 || _strnicmp(Names[size_t(i)].c_str(), "VB ", 3) != 0) continue;
                const std::string From = "VB " + Names[size_t(B.Parent)] + "_";
                if (_strnicmp(Names[size_t(i)].c_str(), From.c_str(), From.size()) != 0) continue;
                const int G = Find(Names[size_t(i)].c_str() + From.size());
                if (G < 0 || G == i) continue;
                B.Goes = G;
                B.GoesRef = Identity();
            }
            for (int i = 0; i < Count; i++)
            {
                Bone& B = Bones[size_t(i)];
                if (B.Posed < 0 && B.Goes < 0 && B.Parent >= 0)
                    B.bUnderHelper = Bones[size_t(B.Parent)].Goes >= 0 || Bones[size_t(B.Parent)].bUnderHelper;
            }
        }

        // World: the skater's N bones as world transforms (Build's Posed order); Component: the body mesh's
        // own world transform. Out: every bone in the mesh's component space.
        void Fill(const FTransform* World, size_t N, const FTransform& Component, std::vector<FTransform>& Out) const
        {
            Out.resize(Bones.size());
            for (size_t i = 0; i < Bones.size(); i++)
            {
                const Bone& B = Bones[i];
                if (B.Posed >= 0 && size_t(B.Posed) < N) Out[i] = RelativeTo(World[B.Posed], Component);
                else Out[i] = B.Parent >= 0 ? Compose(B.Ref, Out[size_t(B.Parent)]) : B.Ref;
            }
            for (size_t i = 0; i < Bones.size(); i++)
            {
                const Bone& B = Bones[i];
                if (B.Goes >= 0) Out[i] = Compose(B.GoesRef, Out[size_t(B.Goes)]);
                else if (B.bUnderHelper) Out[i] = Compose(B.Ref, Out[size_t(B.Parent)]);
            }
        }
    };
}
