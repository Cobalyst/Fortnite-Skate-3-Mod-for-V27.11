// Native versions of the inner loops in which the sound program spends most of its time: filter, resampling, mixing,
// copying. Same results as the original instructions, to the last bit (checked against them).
// Each returns false when it does not cover the case; the original code then runs.
#include "PpcFast.h"

namespace Ppc
{
    namespace
    {
#define G(N) u32(C.r[N])
        __forceinline __m256i Swap8() { return _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12); }
        __forceinline __m256 Get8(const u8* P) { return _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(P)), Swap8())); }
        __forceinline void Put8(u8* P, __m256 X) { _mm256_storeu_si256(reinterpret_cast<__m256i*>(P), _mm256_shuffle_epi8(_mm256_castps_si256(X), Swap8())); }
        __forceinline u32 GetU(const u8* P) { u32 x; memcpy(&x, P, 4); return _byteswap_ulong(x); }
        __forceinline void PutU(u8* P, u32 x) { x = _byteswap_ulong(x); memcpy(P, &x, 4); }
        __forceinline float Get(const u8* P) { const u32 x = GetU(P); float f; memcpy(&f, &x, 4); return f; }
        __forceinline void Put(u8* P, float f) { u32 x; memcpy(&x, &f, 4); PutU(P, x); }
        __forceinline float Madd(float a, float b, float c) { return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c))); }        // a * b + c, rounded once
        bool Mixed(const u8* A, const u8* B, size_t N) { return A != B && A < B + N && B < A + N; }      // the ranges overlap, but not exactly

        // Two-pole two-zero filter. r3 = last two inputs and outputs, r4 = out, r5 = in, r6 = five coefficients, r7 = samples
        bool Filter(Cpu& C, u8* M)
        {
            const u32 n = G(7); u8* const S = M + G(3); u8* Out = M + G(4); const u8* In = M + G(5); const u8* const K = M + G(6);
            if (!n || (n & 7) || Mixed(Out, In, 4 * n)) return false;
            const float b0 = Get(K + 8), b1 = Get(K + 12), b2 = Get(K + 16), Bias = 1.000000045813705e-18f;       // the bias keeps the filter out of very small numbers
            float x1 = Get(S), x2 = Get(S + 4);
            const __m128 a1 = _mm_set_ss(Get(K)), a2 = _mm_set_ss(Get(K + 4)), Minus = _mm_set_ss(-0.f);
            __m128 y1 = _mm_set_ss(Get(S + 8)), y2 = _mm_set_ss(Get(S + 12));
            const __m256 B0 = _mm256_set1_ps(b0), B1 = _mm256_set1_ps(b1), B2 = _mm256_set1_ps(b2), E = _mm256_set1_ps(Bias);
            alignas(32) float U[8], Y[8];
            __m256 Old = _mm256_setr_ps(0, 0, 0, 0, 0, 0, x2, x1);
            for (u32 i = 0; i < n; i += 8, In += 32, Out += 32)
            {
                const __m256 X = Get8(In);
                const __m256i Mid = _mm256_castps_si256(_mm256_permute2f128_ps(Old, X, 0x21));
                const __m256 X1 = _mm256_castsi256_ps(_mm256_alignr_epi8(_mm256_castps_si256(X), Mid, 12)), X2 = _mm256_castsi256_ps(_mm256_alignr_epi8(_mm256_castps_si256(X), Mid, 8));
                _mm256_store_ps(U, _mm256_add_ps(_mm256_fmadd_ps(X, B0, _mm256_fmadd_ps(X2, B2, _mm256_mul_ps(X1, B1))), E));
                // the original adds up the first two of every eight samples in another order
                const float i0 = Get(In), i1 = Get(In + 4);
                U[0] = Madd(x1, b1, Madd(x2, b2, i0 * b0)) + Bias; U[1] = Madd(x1, b2, Madd(i0, b1, i1 * b0)) + Bias;
                for (int k = 0; k < 8; k++)
                {
                    const __m128 v = _mm_xor_ps(_mm_fmsub_ss(y1, a1, _mm_load_ss(U + k)), Minus), y = _mm_xor_ps(_mm_fmsub_ss(y2, a2, v), Minus);
                    _mm_store_ss(Y + k, y); y2 = y1; y1 = y;
                }
                x2 = Get(In + 24); x1 = Get(In + 28); Old = X;
                Put8(Out, _mm256_load_ps(Y));
            }
            Put(S, x1); Put(S + 4, x2); Put(S + 8, _mm_cvtss_f32(y1)); Put(S + 12, _mm_cvtss_f32(y2));
            return true;
        }

        // Linear interpolation. r3 = samples, r4 = in, r5 = out, r6 = whole position, r7 = fraction (16 bits), r8 = step (16.16)
        bool Resample(Cpu& C, u8* M)
        {
            const u32 n = G(3), Step = G(8); const u8* const In = M + G(4); u8* Out = M + G(5); u8* const P = M + G(6); u8* const F = M + G(7);
            u32 Pos = GetU(P), Frac = GetU(F) >> 16, i = 0;
            if (n > 0xffff || Step > 0x100000) return false;
            const u8* const From = In + 4ull * Pos; const u8* const To = From + 4 * (((u64(Step) * n + Frac) >> 16) + 2);
            if (From < Out + 4 * n && Out < To) return false;
            const float Scale = 1.5257999621098861e-05f; const __m256 K = _mm256_set1_ps(Scale);
            const __m256i Steps = _mm256_mullo_epi32(_mm256_set1_epi32(int(Step)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7)), Low = _mm256_set1_epi32(0xffff), Sw = Swap8();
            for (; i + 8 <= n; i += 8, Out += 32)
            {
                const __m256i A = _mm256_add_epi32(_mm256_set1_epi32(int(Frac)), Steps), At = _mm256_add_epi32(_mm256_set1_epi32(int(Pos)), _mm256_srli_epi32(A, 16));
                const __m256 t = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(A, Low)), K);
                const __m256 a = _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_i32gather_epi32(reinterpret_cast<const int*>(In), At, 4), Sw));
                const __m256 b = _mm256_castsi256_ps(_mm256_shuffle_epi8(_mm256_i32gather_epi32(reinterpret_cast<const int*>(In + 4), At, 4), Sw));
                Put8(Out, _mm256_fmadd_ps(_mm256_sub_ps(b, a), t, a));
                const u32 Next = Frac + 8 * Step; Pos += Next >> 16; Frac = Next & 0xffff;
            }
            for (; i < n; i++, Out += 4)
            {
                const float a = Get(In + 4ull * Pos), b = Get(In + 4ull * Pos + 4);
                Put(Out, Madd(b - a, float(int(Frac)) * Scale, a));
                const u32 Next = Frac + Step; Pos += Next >> 16; Frac = Next & 0xffff;
            }
            PutU(P, Pos); PutU(F, Frac << 16);
            return true;
        }

        // r3 = out, r4 = in, f1 = gain, r6 = samples; out = in * gain, or out += in * gain
        template <bool Add> bool Gain(Cpu& C, u8* M)
        {
            u32 n = G(6); u8* D = M + G(3); const u8* S = M + G(4); const float g = float(C.f[1]); const __m256 K = _mm256_set1_ps(g);
            if (n > 0xffff || Mixed(D, S, 4 * n)) return false;
            for (; n >= 8; n -= 8, D += 32, S += 32) { if constexpr (Add) Put8(D, _mm256_fmadd_ps(K, Get8(S), Get8(D))); else Put8(D, _mm256_mul_ps(K, Get8(S))); }
            for (; n; n--, D += 4, S += 4) { if constexpr (Add) Put(D, Madd(Get(S), g, Get(D))); else Put(D, Get(S) * g); }
            return true;
        }

        // The same for 256 samples with a gain that moves over the first 64. r3 = out, r4 = in, f1 = first gain, f2 = change per sample
        template <bool Add> bool Ramp(Cpu& C, u8* M)
        {
            u8* D = M + G(3); const u8* S = M + G(4); const float g = float(C.f[1]), d = float(C.f[2]);
            if (((G(3) | G(4)) & 15) || Mixed(D, S, 1024)) return false;
            const __m128 Four = _mm_setr_ps(g, g + d, Madd(d, 2.f, g), Madd(d, 3.f, g));
            __m256 v = _mm256_set_m128(Four, Four); const __m256 Step = _mm256_set1_ps(d * 4.f), End = _mm256_set1_ps(Madd(d, 64.f, g));
            auto One = [&](__m256 K) { if constexpr (Add) Put8(D, _mm256_fmadd_ps(K, Get8(S), Get8(D))); else Put8(D, _mm256_mul_ps(K, Get8(S))); D += 32; S += 32; };
            for (int i = 0; i < 2; i++)
            {
                // lanes 0-3 of the first pair use the start value itself, not start + 0 * step (same number)
                const __m256 n0 = _mm256_fmadd_ps(_mm256_setr_ps(0, 0, 0, 0, 1, 1, 1, 1), Step, v), n1 = _mm256_fmadd_ps(_mm256_setr_ps(2, 2, 2, 2, 3, 3, 3, 3), Step, v);
                const __m256 n2 = _mm256_fmadd_ps(_mm256_setr_ps(4, 4, 4, 4, 5, 5, 5, 5), Step, v), n3 = _mm256_fmadd_ps(_mm256_setr_ps(6, 6, 6, 6, 7, 7, 7, 7), Step, v);
                One(n0); One(n1); One(n2); One(n3);
                v = _mm256_fmadd_ps(_mm256_set1_ps(8.f), Step, v);
            }
            for (int i = 0; i < 24; i++) One(End);
            return true;
        }

        bool Copy(Cpu& C, u8* M) { memmove(M + G(3), M + G(4), G(5)); return true; }         // r3 = to, r4 = from, r5 = bytes
        bool Fill(Cpu& C, u8* M) { memset(M + G(3), int(C.r[4] & 255), G(5)); return true; }   // r3 = to, r4 = value, r5 = bytes
#undef G
    }
    const FastFn FastFunctions[FastCount] = { Filter, Resample, Gain<true>, Gain<false>, Ramp<false>, Ramp<true>, Copy, Fill };
}
