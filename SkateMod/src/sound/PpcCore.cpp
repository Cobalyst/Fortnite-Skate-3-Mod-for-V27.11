// See PpcCore.h. Compiled with /arch:AVX2 (checked by the caller before the machine is opened).
#include <Windows.h>
#include "PpcCore.h"
#include <cmath>
#include <climits>
#include <algorithm>
#include <iterator>

namespace Ppc
{
    namespace
    {
        constexpr u32 TextEnd = Machine::Text + Machine::TextSize, Count = Machine::TextSize / 4;
        constexpr u64 SpaceSize = 0x100000000ull + 0x10000;

        // ---- memory, in the machine's byte order ------------------------------------------------------------
        __forceinline u32 L32(const u8* M, u32 a) { return _byteswap_ulong(*reinterpret_cast<const u32*>(M + a)); }
        __forceinline u64 L64(const u8* M, u32 a) { return _byteswap_uint64(*reinterpret_cast<const u64*>(M + a)); }
        __forceinline u16 L16(const u8* M, u32 a) { return _byteswap_ushort(*reinterpret_cast<const u16*>(M + a)); }
        __forceinline void S32(u8* M, u32 a, u32 x) { *reinterpret_cast<u32*>(M + a) = _byteswap_ulong(x); }
        __forceinline void S64(u8* M, u32 a, u64 x) { *reinterpret_cast<u64*>(M + a) = _byteswap_uint64(x); }
        __forceinline void S16(u8* M, u32 a, u16 x) { *reinterpret_cast<u16*>(M + a) = _byteswap_ushort(x); }
        __forceinline float AsF(u32 x) { return _mm_cvtss_f32(_mm_castsi128_ps(_mm_cvtsi32_si128(int(x)))); }
        __forceinline u32 AsU(float f) { return u32(_mm_cvtsi128_si32(_mm_castps_si128(_mm_set_ss(f)))); }
        __forceinline double AsD(u64 x) { return _mm_cvtsd_f64(_mm_castsi128_pd(_mm_cvtsi64_si128(s64(x)))); }
        __forceinline u64 AsQ(double f) { return u64(_mm_cvtsi128_si64(_mm_castpd_si128(_mm_set_sd(f)))); }

        // Vectors are kept with each 32-bit element in this computer's byte order.
        __forceinline __m128i Swap32() { return _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12); }
        __forceinline __m128i LoadV(const u8* M, u32 a) { return _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(M + (a & ~15u))), Swap32()); }
        __forceinline void StoreV(u8* M, u32 a, __m128i v) { _mm_store_si128(reinterpret_cast<__m128i*>(M + (a & ~15u)), _mm_shuffle_epi8(v, Swap32())); }
        __forceinline u8 GB(const Vec& v, int i) { return u8(v.w[i >> 2] >> (24 - 8 * (i & 3))); }
        __forceinline void SB(Vec& v, int i, u8 x) { const int s = 24 - 8 * (i & 3); v.w[i >> 2] = (v.w[i >> 2] & ~(0xffu << s)) | (u32(x) << s); }
        __forceinline u16 GH(const Vec& v, int i) { return u16(v.w[i >> 1] >> (16 - 16 * (i & 1))); }
        __forceinline void SH(Vec& v, int i, u16 x) { const int s = 16 - 16 * (i & 1); v.w[i >> 1] = (v.w[i >> 1] & ~(0xffffu << s)) | (u32(x) << s); }

        // Byte shuffles used by the unaligned loads, shifts and permutes (byte i of the machine = byte i ^ 3 here).
        struct Tables
        {
            alignas(16) u8 Left[16][16], Right[16][16];         // lvlx / lvrx: from an aligned block, rest 0
            alignas(16) u8 PutLeft[16][16], PutRight[16][16];   // stvlx / stvrx: to an aligned block
            alignas(16) u8 PutLeftMask[16][16], PutRightMask[16][16];
            alignas(16) u8 ShiftA[16][16], ShiftB[16][16];      // vsldoi
            alignas(16) u8 Lvsl[16][16], Lvsr[16][16];
            alignas(16) u8 PermW[256][16];                      // vpermwi128
            alignas(16) u32 Insert[16][4];                      // vrlimi128
            Tables()
            {
                for (int n = 0; n < 16; n++)
                    for (int p = 0; p < 16; p++)
                    {
                        const int i = p ^ 3;                    // machine byte of this register byte
                        Left[n][p] = i + n < 16 ? u8(i + n) : 0x80;              // source: raw memory block
                        Right[n][p] = i - (16 - n) >= 0 && n ? u8(i - (16 - n)) : 0x80;
                        // block byte q receives machine byte q - n (left part), resp. q + 16 - n (right part)
                        PutLeft[n][p] = p >= n ? u8((p - n) ^ 3) : 0x80; PutLeftMask[n][p] = p >= n ? 0xff : 0;
                        PutRight[n][p] = p < n ? u8((p + 16 - n) ^ 3) : 0x80; PutRightMask[n][p] = p < n ? 0xff : 0;
                        const int k = i + n;
                        ShiftA[n][p] = k < 16 ? u8(k ^ 3) : 0x80; ShiftB[n][p] = k >= 16 ? u8((k - 16) ^ 3) : 0x80;
                        Lvsl[n][p] = u8(n + i); Lvsr[n][p] = u8(16 - n + i);
                    }
                for (int m = 0; m < 256; m++)
                    for (int e = 0; e < 4; e++)
                        for (int b = 0; b < 4; b++) PermW[m][4 * e + b] = u8(4 * ((m >> (6 - 2 * e)) & 3) + b);
                for (int m = 0; m < 16; m++)
                    for (int e = 0; e < 4; e++) Insert[m][e] = m & (8 >> e) ? ~0u : 0;
            }
        };
        const Tables T;
        __forceinline __m128i Tab(const u8 (&t)[16]) { return _mm_load_si128(reinterpret_cast<const __m128i*>(t)); }

        // ---- flow ---------------------------------------------------------------------------------------------
#define OP static void
#define ARGS const Op* O, Cpu* C, u8* M
#define TAIL [[msvc::musttail]] return
#define GO(X) do { const Op* t_ = (X); TAIL t_->F(t_, C, M); } while (0)
#define NEXT GO(O + 1)
        __forceinline u32 AddressOf(const Op* O, const Cpu* C) { return Machine::Text + u32((uintptr_t(O) - uintptr_t(C->Ops)) >> 2); }
        __forceinline void End(Cpu* C, Result R, u32 pc) { C->Stop = u32(R); C->pc = pc; }

        __declspec(noinline) void Leave(Cpu* C, u8* M, u32 A)       // the target lies outside the program's code
        {
            if (A == Machine::Return) { End(C, Result::Returned, A); return; }
            const Op* N = C->M->Outside(A);
            if (N) GO(N);
            End(C, Result::BadInstruction, A);
        }
        // Jumps to an address known only now (return, function pointer).
        __forceinline void Far(Cpu* C, u8* M, u32 A)
        {
            const u32 k = (A - Machine::Text) >> 2;
            if (k >= Count) return Leave(C, M, A);
            const Op* N = C->Ops + k;
            if (!N->F) [[unlikely]] const_cast<Op*>(N)->F = Machine::Decode;
            return N->F(N, C, M);
        }
        OP Out(ARGS) { End(C, Result::TooLong, AddressOf(O, C)); }

        OP Nop(ARGS) { NEXT; }
        OP B(ARGS) { GO(O + O->Imm); }
        OP BBack(ARGS) { if (--C->Budget < 0) return Out(O, C, M); GO(O + O->Imm); }
        OP Bl(ARGS) { C->lr = AddressOf(O, C) + 4; if (--C->Budget < 0) return Out(O, C, M); GO(O + O->Imm); }
        // d = condition field, a = bit of it
        template <bool Sense, bool Back> OP Bc(ARGS)
        {
            if (((C->cr[O->d] & O->a) != 0) != Sense) NEXT;
            if constexpr (Back) if (--C->Budget < 0) return Out(O, C, M);
            GO(O + O->Imm);
        }
        template <bool Zero> OP Bd(ARGS)        // count register, no condition
        {
            C->ctr--;
            if ((u32(C->ctr) == 0) != Zero) NEXT;
            if (--C->Budget < 0) return Out(O, C, M);
            GO(O + O->Imm);
        }
        OP Blr(ARGS) { return Far(C, M, u32(C->lr) & ~3u); }
        template <bool Sense> OP BcLr(ARGS) { if (((C->cr[O->d] & O->a) != 0) != Sense) NEXT; return Far(C, M, u32(C->lr) & ~3u); }
        OP BCtr(ARGS) { return Far(C, M, u32(C->ctr) & ~3u); }
        OP BCtrl(ARGS) { C->lr = AddressOf(O, C) + 4; if (--C->Budget < 0) return Out(O, C, M); return Far(C, M, u32(C->ctr) & ~3u); }
        // every other branch: d = BO, a = BI, b: 0 relative, 1 lr, 2 ctr; c = link
        OP BAny(ARGS)
        {
            bool ok = true; const int bo = O->d, bi = O->a;
            const u32 To = O->b == 1 ? u32(C->lr) & ~3u : u32(C->ctr) & ~3u;
            if (O->b != 2 && !(bo & 4)) { C->ctr--; ok = (u32(C->ctr) != 0) != ((bo & 2) != 0); }
            if (!(bo & 16)) ok = ok && ((C->cr[bi >> 2] >> (3 - (bi & 3))) & 1) == ((bo >> 3) & 1);
            if (O->c) C->lr = AddressOf(O, C) + 4;
            if (!ok) NEXT;
            if (--C->Budget < 0) return Out(O, C, M);
            if (O->b) return Far(C, M, To);
            GO(O + O->Imm);
        }

        // ---- integers -----------------------------------------------------------------------------------------
#define RD C->r[O->d]
#define RA C->r[O->a]
#define RB C->r[O->b]
        __forceinline void Cr0(Cpu* C, u64 x) { C->cr[0] = s64(x) < 0 ? 8 : s64(x) > 0 ? 4 : 2; }
        OP AddI(ARGS) { RD = RA + s64(O->Imm); NEXT; }
        OP MulI(ARGS) { RD = u64(s64(RA) * O->Imm); NEXT; }
        OP SubfIc(ARGS) { const u64 a = RA, i = u64(s64(O->Imm)); RD = i - a; C->ca = i >= a; NEXT; }
        template <bool Rc> OP AddIc(ARGS) { const u64 a = RA, x = a + u64(s64(O->Imm)); RD = x; C->ca = x < a; if constexpr (Rc) Cr0(C, x); NEXT; }
        // logic with an immediate: a = result, d = source
        OP OrI(ARGS) { RA = RD | O->U; NEXT; }
        OP XorI(ARGS) { RA = RD ^ O->U; NEXT; }
        OP AndI(ARGS) { const u64 x = RD & O->U; RA = x; C->cr[0] = s32(u32(x)) < 0 ? 8 : x ? 4 : 2; NEXT; }
        template <bool Rc> OP Rlwinm(ARGS) { const u32 x = _rotl(u32(RD), O->b) & O->U; RA = x; if constexpr (Rc) Cr0(C, u64(s64(s32(x)))); NEXT; }
        OP Rlwimi(ARGS) { const u64 m = O->U; RA = (_rotl(u32(RD), O->b) & O->U) | (RA & ~m); NEXT; }
        template <bool Rc> OP Rlwnm(ARGS) { const u32 x = _rotl(u32(RD), int(RB & 31)) & O->U; RA = x; if constexpr (Rc) Cr0(C, u64(s64(s32(x)))); NEXT; }
        template <bool Rc> OP Rldicl(ARGS) { const u64 x = _rotl64(RD, O->b) & (~0ull >> O->c); RA = x; if constexpr (Rc) Cr0(C, x); NEXT; }
        template <bool Rc> OP Rldicr(ARGS) { const u64 x = _rotl64(RD, O->b) & (~0ull << (63 - O->c)); RA = x; if constexpr (Rc) Cr0(C, x); NEXT; }
        OP Rldimi(ARGS) { const u64 m = (~0ull >> O->c) & (~0ull << O->b); RA = (_rotl64(RD, O->b) & m) | (RA & ~m); NEXT; }        // only mb <= 63 - sh
        OP Rldic(ARGS) { RA = _rotl64(RD, O->b) & (~0ull >> O->c) & (~0ull << O->b); NEXT; }

        template <int K, bool Rc> OP Xo(ARGS)      // d = a op b
        {
            const u64 a = RA, b = RB; u64 x;
            if constexpr (K == 0) x = a + b;
            else if constexpr (K == 1) x = b - a;
            else if constexpr (K == 2) x = u64(s64(s32(a)) * s32(b));
            else if constexpr (K == 3) x = 0 - a;
            else if constexpr (K == 4) x = u64(s64(a) * s64(b));
            else if constexpr (K == 5) x = u64(u32(a)) * u32(b) >> 32;
            else if constexpr (K == 6) x = u64(s64(s32(a)) * s32(b) >> 32);
            else if constexpr (K == 7) x = u32(b) ? u32(a) / u32(b) : 0;
            else if constexpr (K == 8) x = u32(b) && !(u32(a) == 0x80000000 && s32(b) == -1) ? u64(s64(s32(a) / s32(b))) : 0;
            else if constexpr (K == 9) { C->ca = b >= a; x = b - a; }
            else if constexpr (K == 10) { x = a + b; C->ca = x < a; }
            else if constexpr (K == 11) { const u64 c = C->ca; x = a + b + c; C->ca = x < a || (x == a && c); }
            else if constexpr (K == 12) { const u64 c = C->ca; x = a + c; C->ca = x < a; }
            else { const u64 c = C->ca; x = ~a + b + c; C->ca = x < b || (x == b && c); }
            RD = x; if constexpr (Rc) Cr0(C, x); NEXT;
        }
        template <int K, bool Rc> OP Lg(ARGS)      // a = d op b
        {
            const u64 s = RD, b = RB; u64 x;
            if constexpr (K == 0) x = s & b;
            else if constexpr (K == 1) x = s | b;
            else if constexpr (K == 2) x = s ^ b;
            else if constexpr (K == 3) x = s & ~b;
            else if constexpr (K == 4) x = ~(s | b);
            else if constexpr (K == 5) x = s | ~b;
            else if constexpr (K == 6) x = ~(s & b);
            else if constexpr (K == 7) x = ~(s ^ b);
            else if constexpr (K == 8) x = (b & 63) > 31 ? 0 : u64(u32(u32(s) << (b & 31)));
            else if constexpr (K == 9) x = (b & 63) > 31 ? 0 : u64(u32(s) >> (b & 31));
            else if constexpr (K == 10) x = (b & 127) > 63 ? 0 : s << (b & 63);
            else if constexpr (K == 11) x = (b & 127) > 63 ? 0 : s >> (b & 63);
            else if constexpr (K == 12) x = u64(s64(s8(s)));
            else if constexpr (K == 13) x = u64(s64(s16(s)));
            else if constexpr (K == 14) x = u64(s64(s32(s)));
            else if constexpr (K == 15) x = _lzcnt_u32(u32(s));
            else if constexpr (K == 16) x = _lzcnt_u64(s);
            else if constexpr (K == 17) { const int n = O->b; const s32 v = s32(s); C->ca = v < 0 && (u32(v) & ((1u << n) - 1)); x = u64(s64(v >> n)); }        // srawi: b = count
            else if constexpr (K == 18) { const int n = int(b & 63); const s32 v = s32(s); C->ca = v < 0 && (n > 31 || (u32(v) & ((1ull << n) - 1))); x = u64(s64(n > 31 ? v >> 31 : v >> n)); }
            else { const int n = O->b; const s64 v = s64(s); C->ca = v < 0 && n && (u64(v) & ((1ull << n) - 1)); x = u64(v >> n); }      // sradi
            RA = x; if constexpr (Rc) Cr0(C, x); NEXT;
        }
        // compares: 0 cmpwi 1 cmplwi 2 cmpdi 3 cmpldi 4 cmpw 5 cmplw 6 cmpd 7 cmpld; d = field
        template <class N> __forceinline u32 Order(N a, N b) { return a < b ? 8 : a > b ? 4 : 2; }
        template <int K> __forceinline u32 Compare(const Op* O, const Cpu* C)
        {
            if constexpr (K == 0) return Order(s32(u32(RA)), s32(O->Lo));
            else if constexpr (K == 1) return Order(u32(RA), u32(u16(O->Lo)));
            else if constexpr (K == 2) return Order(s64(RA), s64(O->Lo));
            else if constexpr (K == 3) return Order(u64(RA), u64(u16(O->Lo)));
            else if constexpr (K == 4) return Order(s32(u32(RA)), s32(u32(RB)));
            else if constexpr (K == 5) return Order(u32(RA), u32(RB));
            else if constexpr (K == 6) return Order(s64(RA), s64(RB));
            else return Order(u64(RA), u64(RB));
        }
        template <int K> OP Cmp(ARGS) { C->cr[O->d] = u8(Compare<K>(O, C)); NEXT; }
        // a compare and the conditional branch behind it in one step; Hi = jump distance
        template <int K, int Cond, bool Sense> OP CmpBr(ARGS)
        {
            const u32 x = Compare<K>(O, C);
            C->cr[O->d] = u8(x);
            if (((x & (8u >> Cond)) != 0) != Sense) GO(O + 2);
            if (O->Hi <= 0 && --C->Budget < 0) return Out(O, C, M);
            GO(O + O->Hi);
        }

        // ---- loads and stores: address = r[a] + Imm, or r[a] + r[b] -------------------------------------------
        template <bool X> __forceinline u32 Ea(const Op* O, const Cpu* C) { if constexpr (X) return u32(C->r[O->a]) + u32(C->r[O->b]); else return u32(C->r[O->a]) + u32(O->Imm); }
        enum Kind { LZ32, LZ8, LZ16, LS16, LS32, LD64, LF32, LF64, ST32, ST8, ST16, SD64, SF32, SF64 };
        template <Kind K, bool X, bool Update> OP Mem(ARGS)
        {
            const u32 ea = Ea<X>(O, C);
            if constexpr (K == LZ32) RD = L32(M, ea);
            else if constexpr (K == LZ8) RD = M[ea];
            else if constexpr (K == LZ16) RD = L16(M, ea);
            else if constexpr (K == LS16) RD = u64(s64(s16(L16(M, ea))));
            else if constexpr (K == LS32) RD = u64(s64(s32(L32(M, ea))));
            else if constexpr (K == LD64) RD = L64(M, ea);
            else if constexpr (K == LF32) C->f[O->d] = double(AsF(L32(M, ea)));
            else if constexpr (K == LF64) C->f[O->d] = AsD(L64(M, ea));
            else if constexpr (K == ST32) S32(M, ea, u32(RD));
            else if constexpr (K == ST8) M[ea] = u8(RD);
            else if constexpr (K == ST16) S16(M, ea, u16(RD));
            else if constexpr (K == SD64) S64(M, ea, RD);
            else if constexpr (K == SF32) S32(M, ea, AsU(float(C->f[O->d])));
            else S64(M, ea, AsQ(C->f[O->d]));
            if constexpr (Update) RA = ea;
            NEXT;
        }

        // neighbouring registers to / from neighbouring memory (functions save and restore them this way); c = how many
        template <int K> OP Many(ARGS)
        {
            const u32 ea = u32(C->r[O->a]) + u32(O->Imm); const int n = O->c;
            for (int i = 0; i < n; i++)
                if constexpr (K == 0) S64(M, ea + 8 * u32(i), C->r[O->d + i]);
                else if constexpr (K == 1) C->r[O->d + i] = L64(M, ea + 8 * u32(i));
                else if constexpr (K == 2) S64(M, ea + 8 * u32(i), AsQ(C->f[O->d + i]));
                else C->f[O->d + i] = AsD(L64(M, ea + 8 * u32(i)));
            GO(O + n);
        }
        OP Dcbz128(ARGS) { memset(M + (Ea<true>(O, C) & ~127u), 0, 128); NEXT; }
        OP MfTb(ARGS) { RD = C->Tb; NEXT; }

        // ---- scalar floating point: d = f(a, b, c) ------------------------------------------------------------
#define FA C->f[O->a]
#define FB C->f[O->b]
#define FC C->f[O->c]
        __forceinline double Fma(double a, double b, double c) { return _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
        __forceinline double Fms(double a, double b, double c) { return _mm_cvtsd_f64(_mm_fmsub_sd(_mm_set_sd(a), _mm_set_sd(b), _mm_set_sd(c))); }
        template <int K, bool Single> OP Fl(ARGS)
        {
            double x;
            if constexpr (K == 18) x = FA / FB;
            else if constexpr (K == 20) x = FA - FB;
            else if constexpr (K == 21) x = FA + FB;
            else if constexpr (K == 22) x = _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(FB)));
            else if constexpr (K == 23) x = FA >= 0.0 ? FC : FB;
            else if constexpr (K == 24) x = 1.0 / FB;
            else if constexpr (K == 25) x = FA * FC;
            else if constexpr (K == 26) x = 1.0 / _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(FB)));
            else if constexpr (K == 28) x = Fms(FA, FC, FB);
            else if constexpr (K == 29) x = Fma(FA, FC, FB);
            else if constexpr (K == 30) x = -Fms(FA, FC, FB);
            else x = -Fma(FA, FC, FB);
            C->f[O->d] = Single ? double(float(x)) : x; NEXT;
        }
        __forceinline u64 ToInt32(double x, bool Trunc)
        {
            if (x != x) return 0xffffffff80000000ull;
            if (x >= 2147483647.0) return 0x7fffffff;
            if (x <= -2147483648.0) return 0xffffffff80000000ull;
            return u64(s64(Trunc ? _mm_cvttsd_si32(_mm_set_sd(x)) : _mm_cvtsd_si32(_mm_set_sd(x))));
        }
        __forceinline u64 ToInt64(double x, bool Trunc)
        {
            if (x != x) return 0x8000000000000000ull;
            if (x >= 9223372036854775807.0) return 0x7fffffffffffffffull;
            if (x <= -9223372036854775808.0) return 0x8000000000000000ull;
            return u64(Trunc ? _mm_cvttsd_si64(_mm_set_sd(x)) : _mm_cvtsd_si64(_mm_set_sd(x)));
        }
        OP Frsp(ARGS) { C->f[O->d] = double(float(FB)); NEXT; }
        OP Fmr(ARGS) { C->f[O->d] = FB; NEXT; }
        OP Fneg(ARGS) { C->f[O->d] = AsD(AsQ(FB) ^ 0x8000000000000000ull); NEXT; }
        OP Fabs(ARGS) { C->f[O->d] = AsD(AsQ(FB) & 0x7fffffffffffffffull); NEXT; }
        OP Fnabs(ARGS) { C->f[O->d] = AsD(AsQ(FB) | 0x8000000000000000ull); NEXT; }
        template <bool Trunc> OP Fctiw(ARGS) { C->f[O->d] = AsD(ToInt32(FB, Trunc)); NEXT; }
        template <bool Trunc> OP Fctid(ARGS) { C->f[O->d] = AsD(ToInt64(FB, Trunc)); NEXT; }
        template <bool Single> OP Fcfid(ARGS) { const double x = double(s64(AsQ(FB))); C->f[O->d] = Single ? double(float(x)) : x; NEXT; }
        OP Fcmp(ARGS) { const double a = FA, b = FB; C->cr[O->d] = a < b ? 8 : a > b ? 4 : a == b ? 2 : 1; NEXT; }
        template <int Cond, bool Sense> OP FcmpBr(ARGS)
        {
            const double a = FA, b = FB;
            C->cr[O->d] = a < b ? 8 : a > b ? 4 : a == b ? 2 : 1;
            const bool x = Cond == 0 ? a < b : Cond == 1 ? a > b : a == b;
            if (x != Sense) GO(O + 2);
            if (O->Hi <= 0 && --C->Budget < 0) return Out(O, C, M);
            GO(O + O->Hi);
        }

        // ---- vectors ------------------------------------------------------------------------------------------
#define VD C->v[O->d]
#define VA C->v[O->a]
#define VB C->v[O->b]
#define VC C->v[O->c]
        template <bool X> OP Lvx(ARGS) { VD.i = LoadV(M, Ea<true>(O, C)); NEXT; }
        OP Stvx(ARGS) { StoreV(M, Ea<true>(O, C), VD.i); NEXT; }
        __forceinline __m128i Block(const u8* M, u32 a) { return _mm_load_si128(reinterpret_cast<const __m128i*>(M + (a & ~15u))); }
        OP Lvlx(ARGS) { const u32 a = Ea<true>(O, C); VD.i = _mm_shuffle_epi8(Block(M, a), Tab(T.Left[a & 15])); NEXT; }
        OP Lvrx(ARGS) { const u32 a = Ea<true>(O, C); if (a & 15) VD.i = _mm_shuffle_epi8(Block(M, a), Tab(T.Right[a & 15])); else VD.i = _mm_setzero_si128(); NEXT; }
        OP Stvlx(ARGS)
        {
            const u32 a = Ea<true>(O, C), n = a & 15; __m128i* const P = reinterpret_cast<__m128i*>(M + (a & ~15u));
            _mm_store_si128(P, _mm_blendv_epi8(_mm_load_si128(P), _mm_shuffle_epi8(VD.i, Tab(T.PutLeft[n])), Tab(T.PutLeftMask[n]))); NEXT;
        }
        OP Stvrx(ARGS)
        {
            const u32 a = Ea<true>(O, C), n = a & 15; __m128i* const P = reinterpret_cast<__m128i*>(M + (a & ~15u));
            if (n) _mm_store_si128(P, _mm_blendv_epi8(_mm_load_si128(P), _mm_shuffle_epi8(VD.i, Tab(T.PutRight[n])), Tab(T.PutRightMask[n])));
            NEXT;
        }
        OP Lvsl(ARGS) { VD.i = Tab(T.Lvsl[Ea<true>(O, C) & 15]); NEXT; }
        OP Lvsr(ARGS) { VD.i = Tab(T.Lvsr[Ea<true>(O, C) & 15]); NEXT; }
        OP Lvewx(ARGS) { const u32 a = Ea<true>(O, C); Vec v{}; v.w[(a & 15) >> 2] = L32(M, a & ~3u); VD = v; NEXT; }
        OP Stvewx(ARGS) { const u32 a = Ea<true>(O, C); S32(M, a & ~3u, VD.w[(a & 15) >> 2]); NEXT; }

        template <int K> OP Vf(ARGS)
        {
            const __m128 a = VA.m, b = VB.m;
            if constexpr (K == 0) VD.m = _mm_add_ps(a, b);
            else if constexpr (K == 1) VD.m = _mm_sub_ps(a, b);
            else if constexpr (K == 2) VD.m = _mm_mul_ps(a, b);
            else if constexpr (K == 3) VD.m = _mm_max_ps(a, b);
            else VD.m = _mm_min_ps(a, b);
            NEXT;
        }
        OP Vmadd(ARGS) { VD.m = _mm_fmadd_ps(VA.m, VC.m, VB.m); NEXT; }       // a * c + b
        OP Vnmsub(ARGS) { VD.m = _mm_xor_ps(_mm_fmsub_ps(VA.m, VC.m, VB.m), _mm_castsi128_ps(_mm_set1_epi32(int(0x80000000)))); NEXT; }
        template <int N> OP Vmsum(ARGS)
        {
            const Vec a = VA, b = VB;
            double s = double(a.f[0]) * b.f[0] + double(a.f[1]) * b.f[1] + double(a.f[2]) * b.f[2];
            if constexpr (N == 4) s += double(a.f[3]) * b.f[3];
            VD.m = _mm_set1_ps(float(s)); NEXT;
        }
        template <int K> OP Vi(ARGS)
        {
            const __m128i a = VA.i, b = VB.i; __m128i x;
            if constexpr (K == 0) x = _mm_and_si128(a, b);
            else if constexpr (K == 1) x = _mm_andnot_si128(b, a);
            else if constexpr (K == 2) x = _mm_or_si128(a, b);
            else if constexpr (K == 3) x = _mm_xor_si128(a, b);
            else if constexpr (K == 4) x = _mm_xor_si128(_mm_or_si128(a, b), _mm_set1_epi32(-1));
            else if constexpr (K == 5) x = _mm_sllv_epi32(a, _mm_and_si128(b, _mm_set1_epi32(31)));
            else if constexpr (K == 6) x = _mm_srlv_epi32(a, _mm_and_si128(b, _mm_set1_epi32(31)));
            else if constexpr (K == 7) x = _mm_srav_epi32(a, _mm_and_si128(b, _mm_set1_epi32(31)));
            else if constexpr (K == 8) x = _mm_add_epi32(a, b);
            else if constexpr (K == 9) x = _mm_sub_epi32(a, b);
            else if constexpr (K == 10) x = _mm_unpacklo_epi32(a, b);
            else x = _mm_unpackhi_epi32(a, b);
            VD.i = x; NEXT;
        }
        OP Vsel(ARGS) { VD.i = _mm_or_si128(_mm_andnot_si128(VC.i, VA.i), _mm_and_si128(VB.i, VC.i)); NEXT; }       // c = mask
        OP Vperm(ARGS)
        {
            const __m128i k = _mm_xor_si128(VC.i, _mm_set1_epi8(3));
            const __m128i x = _mm_shuffle_epi8(VA.i, _mm_and_si128(k, _mm_set1_epi8(15))), y = _mm_shuffle_epi8(VB.i, _mm_and_si128(k, _mm_set1_epi8(15)));
            VD.i = _mm_blendv_epi8(x, y, _mm_slli_epi16(k, 3)); NEXT;        // bit 4 of the index picks the second vector
        }
        OP Vsldoi(ARGS) { VD.i = _mm_or_si128(_mm_shuffle_epi8(VA.i, Tab(T.ShiftA[O->c])), _mm_shuffle_epi8(VB.i, Tab(T.ShiftB[O->c]))); NEXT; }
        template <int N> OP Vsplt(ARGS) { VD.i = _mm_shuffle_epi32(VB.i, N * 0x55); NEXT; }
        OP VspltI(ARGS) { VD.i = _mm_set1_epi32(O->Imm); NEXT; }
        OP Vpermwi(ARGS) { VD.i = _mm_shuffle_epi8(VB.i, Tab(T.PermW[O->U & 255])); NEXT; }
        OP Vrlimi(ARGS)        // U = rotation as a word permutation | mask << 8
        {
            const __m128i x = _mm_shuffle_epi8(VB.i, Tab(T.PermW[O->U & 255])), m = _mm_load_si128(reinterpret_cast<const __m128i*>(T.Insert[O->U >> 8]));
            VD.i = _mm_blendv_epi8(VD.i, x, m); NEXT;
        }
        template <int K, bool Rc> OP Vcmp(ARGS)
        {
            __m128 x;
            if constexpr (K == 0) x = _mm_cmpeq_ps(VA.m, VB.m);
            else if constexpr (K == 1) x = _mm_cmpge_ps(VA.m, VB.m);
            else if constexpr (K == 2) x = _mm_cmpgt_ps(VA.m, VB.m);
            else if constexpr (K == 3) x = _mm_castsi128_ps(_mm_cmpeq_epi32(VA.i, VB.i));
            else x = _mm_castsi128_ps(_mm_cmpgt_epi32(VA.i, VB.i));
            VD.m = x;
            if constexpr (Rc) { const int m = _mm_movemask_ps(x); C->cr[6] = u8((m == 15 ? 8 : 0) | (m ? 0 : 2)); }
            NEXT;
        }
        OP Vctsxs(ARGS)        // c = exponent
        {
            const __m128 x = _mm_mul_ps(VB.m, _mm_castsi128_ps(_mm_set1_epi32((127 + O->c) << 23)));
            const __m128i big = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.f))), num = _mm_castps_si128(_mm_cmpord_ps(x, x));
            VD.i = _mm_and_si128(_mm_xor_si128(_mm_cvttps_epi32(x), big), num); NEXT;
        }
        OP Vcfsx(ARGS) { VD.m = _mm_mul_ps(_mm_cvtepi32_ps(VB.i), _mm_castsi128_ps(_mm_set1_epi32((127 - O->c) << 23))); NEXT; }
        template <int K> OP Vround(ARGS)
        {
            if constexpr (K == 0) VD.m = _mm_round_ps(VB.m, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
            else if constexpr (K == 1) VD.m = _mm_round_ps(VB.m, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
            else if constexpr (K == 2) VD.m = _mm_round_ps(VB.m, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
            else if constexpr (K == 3) VD.m = _mm_round_ps(VB.m, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
            else if constexpr (K == 4) VD.m = _mm_div_ps(_mm_set1_ps(1.f), VB.m);
            else VD.m = _mm_div_ps(_mm_set1_ps(1.f), _mm_sqrt_ps(VB.m));
            NEXT;
        }

        // ---- everything rare: one instruction at a time, from its word ----------------------------------------
        u64 Mask64(int mb, int me) { const u64 a = ~0ull >> mb, b = me == 63 ? ~0ull : ~(~0ull >> (me + 1)); return mb <= me ? (a & b) : (a | b); }
        u32 Mask32(int mb, int me) { const u32 a = ~0u >> mb, b = me == 31 ? ~0u : ~(~0u >> (me + 1)); return mb <= me ? (a & b) : (a | b); }
        u32 GetCr(const Cpu& C) { u32 x = 0; for (int i = 0; i < 8; i++) x |= u32(C.cr[i]) << (28 - 4 * i); return x; }
        void SetCr(Cpu& C, u32 x) { for (int i = 0; i < 8; i++) C.cr[i] = u8((x >> (28 - 4 * i)) & 15); }
        s32 Sat(s64 x, s64 lo, s64 hi) { return s32(x < lo ? lo : x > hi ? hi : x); }

        bool Exec31(Cpu& C, u8* Base, u32 w)
        {
            const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, xo = (w >> 1) & 0x3ff;
            const bool rc = w & 1;
            const u64 A = C.r[ra], B = C.r[rb], S = C.r[rt];
            const u32 ea = u32((ra ? A : 0) + B);
            auto Put = [&](u64 x) { C.r[rt] = x; if (rc) Cr0(&C, x); return true; };
            auto Log = [&](u64 x) { C.r[ra] = x; if (rc) Cr0(&C, x); return true; };
            switch (xo)
            {
            case 4: case 68: return true;                                                 // traps: never taken
            case 7: { Vec v{}; SB(v, ea & 15, Base[ea]); C.v[rt] = v; return true; }
            case 39: { Vec v{}; SH(v, (ea & 15) >> 1, L16(Base, ea & ~1u)); C.v[rt] = v; return true; }
            case 135: Base[ea] = GB(C.v[rt], ea & 15); return true;
            case 167: S16(Base, ea & ~1u, GH(C.v[rt], (ea & 15) >> 1)); return true;
            case 200: case 712: { const u64 c = C.ca, x = ~A + c; C.ca = x < c; return Put(x); }
            case 232: case 744: { const u64 c = C.ca, x = ~A + c - 1; C.ca = ~A != 0 || c; return Put(x); }
            case 234: case 746: { const u64 c = C.ca, x = A + c - 1; C.ca = A != 0 || c; return Put(x); }
            case 9: { u64 h; _umul128(A, B, &h); return Put(h); }
            case 73: { s64 h; _mul128(s64(A), s64(B), &h); return Put(u64(h)); }
            case 457: case 969: return Put(B ? A / B : 0);
            case 489: case 1001: return Put(B && !(A == 0x8000000000000000ull && s64(B) == -1) ? u64(s64(A) / s64(B)) : 0);
            case 19: C.r[rt] = GetCr(C); return true;
            case 20: C.r[rt] = L32(Base, ea); return true;                                 // reservations always hold: one thread
            case 84: C.r[rt] = L64(Base, ea); return true;
            case 150: S32(Base, ea, u32(S)); C.cr[0] = 2; return true;
            case 214: S64(Base, ea, S); C.cr[0] = 2; return true;
            case 534: C.r[rt] = *reinterpret_cast<u32*>(Base + ea); return true;
            case 790: C.r[rt] = *reinterpret_cast<u16*>(Base + ea); return true;
            case 662: *reinterpret_cast<u32*>(Base + ea) = u32(S); return true;
            case 918: *reinterpret_cast<u16*>(Base + ea) = u16(S); return true;
            case 983: S32(Base, ea, u32(AsQ(C.f[rt]))); return true;
            case 794: { const int n = int(B & 127); const s64 s = s64(S); C.ca = s < 0 && (n > 63 || (u64(s) & ((1ull << n) - 1))); return Log(u64(n > 63 ? s >> 63 : s >> n)); }
            case 54: case 86: case 246: case 278: case 342: case 374: case 470: case 598: case 822: case 854: case 982: return true;      // cache hints, barriers
            case 1014: { const bool b128 = (w >> 21) & 1; const u32 a = ea & (b128 ? ~127u : ~31u); memset(Base + a, 0, b128 ? 128 : 32); return true; }
            case 83: C.r[rt] = 0x8000; return true;
            case 146: case 178: return true;
            case 144:
            {
                u32 m = 0; for (int i = 0; i < 8; i++) if ((w >> (12 + i)) & 1) m |= 15u << (4 * i);
                SetCr(C, (GetCr(C) & ~m) | (u32(S) & m)); return true;
            }
            case 339: case 371:
                switch (ra | (rb << 5))
                {
                case 1: C.r[rt] = C.ca ? 0x20000000 : 0; break;
                case 8: C.r[rt] = C.lr; break;
                case 9: C.r[rt] = C.ctr; break;
                case 268: C.r[rt] = C.Tb; break;
                case 269: C.r[rt] = C.Tb >> 32; break;
                case 256: C.r[rt] = 0xffffffff; break;
                default: C.r[rt] = 0;
                }
                return true;
            case 467: { const int n = ra | (rb << 5); if (n == 1) C.ca = (S >> 29) & 1; else if (n == 8) C.lr = S; else if (n == 9) C.ctr = S; return true; }
            }
            return false;
        }

        u32 CtUxs(float x, int sh) { const double d = double(x) * double(1ull << sh); if (x != x || d <= 0) return 0; return d >= 4294967295.0 ? 0xffffffffu : u32(d); }
        float Fz(float x) { return (AsU(x) & 0x7f800000) ? x : AsF(AsU(x) & 0x80000000); }
        enum PackKind { PKSHSS, PKSHUS, PKSWSS, PKSWUS, PKUHUM, PKUHUS, PKUWUM, PKUWUS };
        Vec Pack(PackKind k, const Vec& a, const Vec& b)
        {
            Vec d{};
            auto H = [&](auto f) { for (int i = 0; i < 8; i++) { SB(d, i, f(GH(a, i))); SB(d, 8 + i, f(GH(b, i))); } };
            auto W = [&](auto f) { for (int i = 0; i < 4; i++) { SH(d, i, f(a.w[i])); SH(d, 4 + i, f(b.w[i])); } };
            switch (k)
            {
            case PKSHSS: H([](u16 x) { return u8(Sat(s16(x), -128, 127)); }); break;
            case PKSHUS: H([](u16 x) { return u8(Sat(s16(x), 0, 255)); }); break;
            case PKUHUM: H([](u16 x) { return u8(x); }); break;
            case PKUHUS: H([](u16 x) { return u8(Sat(x, 0, 255)); }); break;
            case PKSWSS: W([](u32 x) { return u16(Sat(s32(x), -32768, 32767)); }); break;
            case PKSWUS: W([](u32 x) { return u16(Sat(s32(x), 0, 65535)); }); break;
            case PKUWUM: W([](u32 x) { return u16(x); }); break;
            case PKUWUS: W([](u32 x) { return u16(Sat(x, 0, 65535)); }); break;
            }
            return d;
        }
        Vec ShiftOctets(const Vec& a, const Vec& b, bool Left)
        {
            Vec d{}; const int n = (b.w[3] >> 3) & 15;
            for (int i = 0; i < 16; i++) { const int k = Left ? i + n : i - n; SB(d, i, k >= 0 && k < 16 ? GB(a, k) : 0); }
            return d;
        }
        template <typename F> Vec Each(const Vec& b, F f) { Vec d; for (int i = 0; i < 4; i++) d.f[i] = f(Fz(b.f[i])); return d; }
        Vec Bounds(Cpu& C, const Vec& a, const Vec& b, bool rec)
        {
            Vec v; bool in = true;
            for (int i = 0; i < 4; i++) { const bool le = a.f[i] <= b.f[i], ge = a.f[i] >= -b.f[i]; v.w[i] = (le ? 0 : 0x80000000u) | (ge ? 0 : 0x40000000u); in &= le && ge; }
            if (rec) C.cr[6] = in ? 2 : 0;
            return v;
        }

        bool ExecV128(Cpu& C, u8* Base, u32 w)
        {
            const int vd = ((w >> 21) & 31) | ((w & 12) << 3), va = ((w >> 16) & 31) | (w & 0x20) | ((w >> 4) & 0x40), vb = ((w >> 11) & 31) | ((w & 3) << 5);
            const int op = w >> 26, imm = (w >> 16) & 31;
            Vec& D = C.v[vd];
            const Vec A = C.v[va], B = C.v[vb];
            if (op == 5)
            {
                switch (w & 0x3d0)
                {
                case 0x200: D = Pack(PKSHSS, A, B); return true;
                case 0x240: D = Pack(PKSHUS, A, B); return true;
                case 0x280: D = Pack(PKSWSS, A, B); return true;
                case 0x2c0: D = Pack(PKSWUS, A, B); return true;
                case 0x300: D = Pack(PKUHUM, A, B); return true;
                case 0x340: D = Pack(PKUHUS, A, B); return true;
                case 0x380: D = Pack(PKUWUM, A, B); return true;
                case 0x3c0: D = Pack(PKUWUS, A, B); return true;
                case 0x390: D = ShiftOctets(A, B, true); return true;
                case 0x3d0: D = ShiftOctets(A, B, false); return true;
                }
                return false;
            }
            if (op != 6) return false;
            switch (w & 0x7f0)
            {
            case 0x270: for (int i = 0; i < 4; i++) D.w[i] = CtUxs(B.f[i], imm); return true;
            case 0x2f0: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.w[i]) / double(1ull << imm)); return true;
            case 0x6b0: D = Each(B, [](float x) { return std::exp2(x); }); return true;
            case 0x6f0: D = Each(B, [](float x) { return std::log2(x); }); return true;
            case 0x7f0:
                if ((imm >> 2) == 0) { const u32 x = B.w[3]; D.w[0] = 0x3f800000u | (x >> 16 & 0xff); D.w[1] = 0x3f800000u | (x >> 8 & 0xff); D.w[2] = 0x3f800000u | (x & 0xff); D.w[3] = 0x3f800000u | (x >> 24); return true; }
                if ((imm >> 2) == 1) { D.w[0] = u32(0x40400000 + s32(s16(B.w[3] >> 16))); D.w[1] = u32(0x40400000 + s32(s16(B.w[3]))); D.f[2] = 0.f; D.f[3] = 1.f; return true; }
                if ((imm >> 2) == 4)
                {
                    D.w[0] = u32(0x40400000 + s32(s16(B.w[2] >> 16))); D.w[1] = u32(0x40400000 + s32(s16(B.w[2])));
                    D.w[2] = u32(0x40400000 + s32(s16(B.w[3] >> 16))); D.w[3] = u32(0x40400000 + s32(s16(B.w[3])));
                    return true;
                }
                return false;
            }
            if ((w & 0x390) == 0x180) { D = Bounds(C, A, B, (w & 0x40) != 0); return true; }
            switch (w & 0x3d0)
            {
            case 0x050: for (int i = 0; i < 4; i++) D.w[i] = _rotl(A.w[i], int(B.w[i] & 31)); return true;
            case 0x380: { Vec d{}; if (va == 0x60) for (int i = 0; i < 4; i++) d.s[i] = s16(GH(B, i)); else for (int i = 0; i < 8; i++) SH(d, i, u16(s16(s8(GB(B, i))))); D = d; return true; }
            case 0x3c0: { Vec d{}; if (va == 0x60) for (int i = 0; i < 4; i++) d.s[i] = s16(GH(B, 4 + i)); else for (int i = 0; i < 8; i++) SH(d, i, u16(s16(s8(GB(B, 8 + i))))); D = d; return true; }
            }
            return false;
        }

        bool ExecV(Cpu& C, u32 w)       // the classic vector instructions
        {
            const int d = (w >> 21) & 31, a = (w >> 16) & 31, b = (w >> 11) & 31, c = (w >> 6) & 31;
            Vec& D = C.v[d];
            const Vec A = C.v[a], B = C.v[b], K = C.v[c];
            Vec o{};
            if (w & 0x20)
            {
                switch (w & 0x3f)
                {
                case 32: case 33: for (int i = 0; i < 8; i++) SH(o, i, u16(Sat(((s64(s16(GH(A, i))) * s16(GH(B, i)) + ((w & 1) ? 0x4000 : 0)) >> 15) + s16(GH(K, i)), -32768, 32767))); D = o; return true;
                case 34: for (int i = 0; i < 8; i++) SH(o, i, u16(GH(A, i) * GH(B, i) + GH(K, i))); D = o; return true;
                case 38: for (int i = 0; i < 4; i++) o.w[i] = u32(GH(A, 2 * i)) * GH(B, 2 * i) + u32(GH(A, 2 * i + 1)) * GH(B, 2 * i + 1) + K.w[i]; D = o; return true;
                case 40: case 41:
                    for (int i = 0; i < 4; i++)
                    {
                        const s64 x = s64(s16(GH(A, 2 * i))) * s16(GH(B, 2 * i)) + s64(s16(GH(A, 2 * i + 1))) * s16(GH(B, 2 * i + 1)) + K.s[i];
                        o.s[i] = (w & 1) ? Sat(x, INT_MIN, INT_MAX) : s32(x);
                    }
                    D = o; return true;
                }
                return false;
            }
            auto EB = [&](auto f) { for (int i = 0; i < 16; i++) SB(o, i, u8(f(GB(A, i), GB(B, i)))); D = o; return true; };
            auto EH = [&](auto f) { for (int i = 0; i < 8; i++) SH(o, i, u16(f(GH(A, i), GH(B, i)))); D = o; return true; };
            auto EW = [&](auto f) { for (int i = 0; i < 4; i++) o.w[i] = u32(f(A.w[i], B.w[i])); D = o; return true; };
            if ((w & 7) == 6)
            {
                const bool rec = (w & 0x400) != 0;
                bool all = true, any = false;
                auto Tt = [&](bool x) { all &= x; any |= x; return x ? ~0u : 0u; };
                auto Fin = [&] { if (rec) C.cr[6] = u8((all ? 8 : 0) | (any ? 0 : 2)); return true; };
                switch (w & 0x3ff)
                {
                case 6: EB([&](u8 x, u8 y) { return Tt(x == y); }); return Fin();
                case 70: EH([&](u16 x, u16 y) { return Tt(x == y); }); return Fin();
                case 518: EB([&](u8 x, u8 y) { return Tt(x > y); }); return Fin();
                case 582: EH([&](u16 x, u16 y) { return Tt(x > y); }); return Fin();
                case 646: EW([&](u32 x, u32 y) { return Tt(x > y); }); return Fin();
                case 774: EB([&](u8 x, u8 y) { return Tt(s8(x) > s8(y)); }); return Fin();
                case 838: EH([&](u16 x, u16 y) { return Tt(s16(x) > s16(y)); }); return Fin();
                case 966: D = Bounds(C, A, B, rec); return true;
                }
                return false;
            }
            switch (w & 0x7ff)
            {
            case 0: return EB([](u8 x, u8 y) { return x + y; });
            case 64: return EH([](u16 x, u16 y) { return x + y; });
            case 512: return EB([](u8 x, u8 y) { return Sat(x + y, 0, 255); });
            case 576: return EH([](u16 x, u16 y) { return Sat(x + y, 0, 65535); });
            case 640: return EW([](u32 x, u32 y) { const u64 z = u64(x) + y; return z > 0xffffffffull ? 0xffffffffu : u32(z); });
            case 768: return EB([](u8 x, u8 y) { return Sat(s8(x) + s8(y), -128, 127); });
            case 832: return EH([](u16 x, u16 y) { return Sat(s16(x) + s16(y), -32768, 32767); });
            case 896: return EW([](u32 x, u32 y) { return Sat(s64(s32(x)) + s32(y), INT_MIN, INT_MAX); });
            case 1024: return EB([](u8 x, u8 y) { return x - y; });
            case 1088: return EH([](u16 x, u16 y) { return x - y; });
            case 1536: return EB([](u8 x, u8 y) { return Sat(int(x) - y, 0, 255); });
            case 1600: return EH([](u16 x, u16 y) { return Sat(int(x) - y, 0, 65535); });
            case 1664: return EW([](u32 x, u32 y) { return x > y ? x - y : 0u; });
            case 1792: return EB([](u8 x, u8 y) { return Sat(s8(x) - s8(y), -128, 127); });
            case 1856: return EH([](u16 x, u16 y) { return Sat(s16(x) - s16(y), -32768, 32767); });
            case 1920: return EW([](u32 x, u32 y) { return Sat(s64(s32(x)) - s32(y), INT_MIN, INT_MAX); });
            case 2: return EB([](u8 x, u8 y) { return x > y ? x : y; });
            case 66: return EH([](u16 x, u16 y) { return x > y ? x : y; });
            case 130: return EW([](u32 x, u32 y) { return x > y ? x : y; });
            case 258: return EB([](u8 x, u8 y) { return s8(x) > s8(y) ? x : y; });
            case 322: return EH([](u16 x, u16 y) { return s16(x) > s16(y) ? x : y; });
            case 386: return EW([](u32 x, u32 y) { return s32(x) > s32(y) ? x : y; });
            case 514: return EB([](u8 x, u8 y) { return x < y ? x : y; });
            case 578: return EH([](u16 x, u16 y) { return x < y ? x : y; });
            case 642: return EW([](u32 x, u32 y) { return x < y ? x : y; });
            case 770: return EB([](u8 x, u8 y) { return s8(x) < s8(y) ? x : y; });
            case 834: return EH([](u16 x, u16 y) { return s16(x) < s16(y) ? x : y; });
            case 898: return EW([](u32 x, u32 y) { return s32(x) < s32(y) ? x : y; });
            case 1026: return EB([](u8 x, u8 y) { return (x + y + 1) >> 1; });
            case 1090: return EH([](u16 x, u16 y) { return (x + y + 1) >> 1; });
            case 4: return EB([](u8 x, u8 y) { return _rotl8(x, y & 7); });
            case 68: return EH([](u16 x, u16 y) { return _rotl16(x, y & 15); });
            case 132: return EW([](u32 x, u32 y) { return _rotl(x, int(y & 31)); });
            case 260: return EB([](u8 x, u8 y) { return x << (y & 7); });
            case 324: return EH([](u16 x, u16 y) { return x << (y & 15); });
            case 516: return EB([](u8 x, u8 y) { return x >> (y & 7); });
            case 580: return EH([](u16 x, u16 y) { return x >> (y & 15); });
            case 772: return EB([](u8 x, u8 y) { return s8(x) >> (y & 7); });
            case 836: return EH([](u16 x, u16 y) { return s16(x) >> (y & 15); });
            case 452: { const int n = B.w[3] & 7; if (n) for (int i = 0; i < 4; i++) o.w[i] = (A.w[i] << n) | (i < 3 ? A.w[i + 1] >> (32 - n) : 0); else o = A; D = o; return true; }
            case 708: { const int n = B.w[3] & 7; if (n) for (int i = 0; i < 4; i++) o.w[i] = (A.w[i] >> n) | (i ? A.w[i - 1] << (32 - n) : 0); else o = A; D = o; return true; }
            case 1540: o.w[3] = C.vscr; D = o; return true;
            case 1604: C.vscr = B.w[3]; return true;
            case 8: for (int i = 0; i < 8; i++) SH(o, i, u16(GB(A, 2 * i + 1) * GB(B, 2 * i + 1))); D = o; return true;
            case 520: for (int i = 0; i < 8; i++) SH(o, i, u16(GB(A, 2 * i) * GB(B, 2 * i))); D = o; return true;
            case 72: for (int i = 0; i < 4; i++) o.w[i] = u32(GH(A, 2 * i + 1)) * GH(B, 2 * i + 1); D = o; return true;
            case 584: for (int i = 0; i < 4; i++) o.w[i] = u32(GH(A, 2 * i)) * GH(B, 2 * i); D = o; return true;
            case 328: for (int i = 0; i < 4; i++) o.s[i] = s32(s16(GH(A, 2 * i + 1))) * s16(GH(B, 2 * i + 1)); D = o; return true;
            case 840: for (int i = 0; i < 4; i++) o.s[i] = s32(s16(GH(A, 2 * i))) * s16(GH(B, 2 * i)); D = o; return true;
            case 1036: D = ShiftOctets(A, B, true); return true;
            case 1100: D = ShiftOctets(A, B, false); return true;
            case 394: D = Each(B, [](float x) { return std::exp2(x); }); return true;
            case 458: D = Each(B, [](float x) { return std::log2(x); }); return true;
            case 778: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.w[i]) / double(1ull << a)); return true;
            case 906: for (int i = 0; i < 4; i++) D.w[i] = CtUxs(B.f[i], a); return true;
            case 12: for (int i = 0; i < 8; i++) { SB(o, 2 * i, GB(A, i)); SB(o, 2 * i + 1, GB(B, i)); } D = o; return true;
            case 268: for (int i = 0; i < 8; i++) { SB(o, 2 * i, GB(A, 8 + i)); SB(o, 2 * i + 1, GB(B, 8 + i)); } D = o; return true;
            case 76: for (int i = 0; i < 4; i++) { SH(o, 2 * i, GH(A, i)); SH(o, 2 * i + 1, GH(B, i)); } D = o; return true;
            case 332: for (int i = 0; i < 4; i++) { SH(o, 2 * i, GH(A, 4 + i)); SH(o, 2 * i + 1, GH(B, 4 + i)); } D = o; return true;
            case 524: for (int i = 0; i < 16; i++) SB(o, i, GB(B, a & 15)); D = o; return true;
            case 588: for (int i = 0; i < 8; i++) SH(o, i, GH(B, a & 7)); D = o; return true;
            case 780: for (int i = 0; i < 16; i++) SB(o, i, u8(a & 16 ? a - 32 : a)); D = o; return true;
            case 844: for (int i = 0; i < 8; i++) SH(o, i, u16(a & 16 ? a - 32 : a)); D = o; return true;
            case 14: D = Pack(PKUHUM, A, B); return true;
            case 78: D = Pack(PKUWUM, A, B); return true;
            case 142: D = Pack(PKUHUS, A, B); return true;
            case 206: D = Pack(PKUWUS, A, B); return true;
            case 270: D = Pack(PKSHUS, A, B); return true;
            case 334: D = Pack(PKSWUS, A, B); return true;
            case 398: D = Pack(PKSHSS, A, B); return true;
            case 462: D = Pack(PKSWSS, A, B); return true;
            case 526: for (int i = 0; i < 8; i++) SH(o, i, u16(s16(s8(GB(B, i))))); D = o; return true;
            case 654: for (int i = 0; i < 8; i++) SH(o, i, u16(s16(s8(GB(B, 8 + i))))); D = o; return true;
            case 590: for (int i = 0; i < 4; i++) o.s[i] = s16(GH(B, i)); D = o; return true;
            case 718: for (int i = 0; i < 4; i++) o.s[i] = s16(GH(B, 4 + i)); D = o; return true;
            }
            return false;
        }

        bool Exec(Cpu& C, u8* Base, u32 w)
        {
            const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
            const u32 ea = u32((ra ? C.r[ra] : 0) + s64(s16(w & 0xffff)));
            switch (w >> 26)
            {
            case 2: case 3: return true;
            case 4: if (!(w & 0x10) && (w & 0x33) != 3) return ExecV(C, w); return ExecV128(C, Base, w);
            case 5: case 6: return ExecV128(C, Base, w);
            case 19:
            {
                const int xo = (w >> 1) & 0x3ff;
                if (xo == 0) { C.cr[rt >> 2] = C.cr[ra >> 2]; return true; }
                if (xo == 150) return true;
                const u32 a = (C.cr[ra >> 2] >> (3 - (ra & 3))) & 1, b = (C.cr[rb >> 2] >> (3 - (rb & 3))) & 1;
                u32 x;
                switch (xo)
                {
                case 33: x = !(a | b); break; case 129: x = a & !b; break; case 193: x = a ^ b; break; case 225: x = !(a & b); break;
                case 257: x = a & b; break; case 289: x = !(a ^ b); break; case 417: x = a | !b; break; case 449: x = a | b; break;
                default: return false;
                }
                const u8 m = u8(8 >> (rt & 3)); C.cr[rt >> 2] = u8((C.cr[rt >> 2] & ~m) | ((x & 1) ? m : 0));
                return true;
            }
            case 20:
            {
                const int mb = (w >> 6) & 31, me = (w >> 1) & 31;
                const u32 m = Mask32(mb, me), x = _rotl(u32(C.r[rt]), rb);
                const bool wrap = mb > me;
                const u64 X = wrap ? (u64(x) << 32 | x) : x, MM = wrap ? (0xffffffff00000000ull | m) : m;
                C.r[ra] = (X & MM) | (C.r[ra] & ~MM);
                if (w & 1) Cr0(&C, u64(s64(s32(C.r[ra]))));
                return true;
            }
            case 21: case 23:
            {
                const int sh = (w >> 26) == 21 ? rb : int(C.r[rb] & 31), mb = (w >> 6) & 31, me = (w >> 1) & 31;
                const u32 x = _rotl(u32(C.r[rt]), sh), m = Mask32(mb, me);
                C.r[ra] = mb <= me ? u64(x & m) : ((u64(x) << 32 | x) & (0xffffffff00000000ull | m));
                if (w & 1) Cr0(&C, u64(s64(s32(C.r[ra]))));
                return true;
            }
            case 30:
            {
                const int xo = (w >> 2) & 7, sh = rb | ((w & 2) << 4), mb = ((w >> 6) & 31) | (w & 0x20);
                u64 x;
                if (xo < 4)
                {
                    x = _rotl64(C.r[rt], sh);
                    if (xo == 0) x &= Mask64(mb, 63);
                    else if (xo == 1) x &= Mask64(0, mb);
                    else if (xo == 2) x &= Mask64(mb, 63 - sh);
                    else { const u64 m = Mask64(mb, 63 - sh); x = (x & m) | (C.r[ra] & ~m); }
                }
                else { x = _rotl64(C.r[rt], int(C.r[rb] & 63)); x &= ((w >> 1) & 15) == 8 ? Mask64(mb, 63) : Mask64(0, mb); }
                C.r[ra] = x;
                if (w & 1) Cr0(&C, x);
                return true;
            }
            case 31: return Exec31(C, Base, w);
            case 46: { u32 a = ea; for (int i = rt; i < 32; i++, a += 4) C.r[i] = L32(Base, a); return true; }
            case 47: { u32 a = ea; for (int i = rt; i < 32; i++, a += 4) S32(Base, a, u32(C.r[i])); return true; }
            case 63:
                switch ((w >> 1) & 0x3ff)
                {
                case 583: C.f[rt] = AsD(C.fpscr); return true;
                case 711: C.fpscr = u32(AsQ(C.f[rb])); return true;
                case 38: case 70: case 134: case 64: return true;
                }
                return false;
            }
            return false;
        }
        OP Slow(ARGS)
        {
            const u32 pc = AddressOf(O, C), w = L32(M, pc);
            if (!Exec(*C, M, w)) { C->BadOp = w; return End(C, Result::BadInstruction, pc); }
            NEXT;
        }
    }

    // ---- translation --------------------------------------------------------------------------------------------
    struct Translator
    {
        Machine& Mc; Op& O; const u32 pc, w;
        const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        const bool rc = (w & 1) != 0;

        void Set(Fn F, int d, int a, int b = 0, int c = 0) { O.F = F; O.d = u8(d); O.a = u8(a); O.b = u8(b); O.c = u8(c); }
        static int Z(int r) { return r ? r : 32; }                                     // "0 = no register" of addresses
        void Ready(u32 A) { const u32 k = (A - Machine::Text) >> 2; if (k < Count && !Mc.Ops[k].F) Mc.Ops[k].F = Machine::Decode; }
        bool Inside(u32 A) const { return A - Machine::Text < Machine::TextSize; }

        // a conditional branch on the field a compare has just set: cond 0..2, sense, distance; false: none follows
        bool Follow(int Field, int& Cond, bool& Sense, int& Dist)
        {
            if (!Inside(pc + 8)) return false;
            const u32 n = Mc.R32(pc + 4);
            if (n >> 26 != 16 || (n & 3) || !((n >> 23) & 1) || ((n >> 25) & 1)) return false;     // BO: no count register, condition used
            const int bi = (n >> 16) & 31;
            if (bi >> 2 != Field || (bi & 3) == 3) return false;
            const u32 To = pc + 4 + u32(s32(s16(n & 0xfffc)));
            if (!Inside(To)) return false;
            Cond = bi & 3; Sense = (n >> 24) & 1; Dist = (s32(s16(n & 0xfffc)) >> 2) + 1;
            Ready(To); Ready(pc + 8); return true;
        }
        template <int K, int Cond, bool Sense> static constexpr Fn Cb() { return CmpBr<K, Cond, Sense>; }
        template <int K> static Fn PickCb(int Cond, bool Sense)
        {
            static const Fn Tb[3][2] = { { CmpBr<K, 0, false>, CmpBr<K, 0, true> }, { CmpBr<K, 1, false>, CmpBr<K, 1, true> }, { CmpBr<K, 2, false>, CmpBr<K, 2, true> } };
            return Tb[Cond][Sense];
        }
        template <int K> void Compares(int Field, int a, int b, s16 Immediate)
        {
            int Cond, Dist; bool Sense;
            if (Follow(Field, Cond, Sense, Dist)) { Set(PickCb<K>(Cond, Sense), Field, a, b); O.Hi = s16(Dist); }
            else Set(Cmp<K>, Field, a, b);
            O.Lo = Immediate;
        }
        template <Kind K, bool Update> void D(s32 Disp) { Set(Mem<K, false, Update>, rt, Update ? ra : Z(ra)); O.Imm = Disp; }
        template <Kind K, bool Update> void X() { Set(Mem<K, true, Update>, rt, Update ? ra : Z(ra), rb); }
        template <int K> void XoForm() { Set(rc ? Xo<K, true> : Xo<K, false>, rt, ra, rb); }
        template <int K> void LgForm(int b) { Set(rc ? Lg<K, true> : Lg<K, false>, rt, ra, b); }
        // a run of std / ld / stfd / lfd with rising registers and addresses becomes one step
        template <int K> bool Runs()
        {
            int n = 1;
            while (rt + n < 32 && n < 18 && s16(w & 0xfffc) + 8 * n < 32768 && Inside(pc + 4 * u32(n)) && Mc.R32(pc + 4 * u32(n)) == w + 0x00200008u * u32(n)) n++;
            if (n < 2 || !ra || (K == 1 && ra >= rt && ra < rt + n)) return false;
            Set(Many<K>, rt, ra, 0, n); O.Imm = s16(w & 0xfffc); Ready(pc + 4 * u32(n)); return true;
        }
        void Branch(u32 To, bool Link)
        {
            if (!Inside(To)) { O.F = Slow; return; }
            Ready(To); O.Imm = s32(To - pc) >> 2;
            O.F = Link ? Bl : O.Imm <= 0 ? BBack : B;
        }

        void Go()
        {
            const s32 si = s16(w & 0xffff); const u32 ui = w & 0xffff;
            O.F = Slow; O.d = O.a = O.b = O.c = 0; O.Imm = 0;
            Ready(pc + 4);
            switch (w >> 26)
            {
            case 4: case 5: case 6: Vector(); break;
            case 7: Set(MulI, rt, ra); O.Imm = si; break;
            case 8: Set(SubfIc, rt, ra); O.Imm = si; break;
            case 10: if (rt & 1) Compares<3>(rt >> 2, ra, 0, s16(ui)); else Compares<1>(rt >> 2, ra, 0, s16(ui)); break;
            case 11: if (rt & 1) Compares<2>(rt >> 2, ra, 0, s16(ui)); else Compares<0>(rt >> 2, ra, 0, s16(ui)); break;
            case 12: Set(AddIc<false>, rt, ra); O.Imm = si; break;
            case 13: Set(AddIc<true>, rt, ra); O.Imm = si; break;
            case 14: Set(AddI, rt, Z(ra)); O.Imm = si; break;
            case 15: Set(AddI, rt, Z(ra)); O.Imm = s32(ui << 16); break;
            case 16:
            {
                const u32 To = u32((w & 2 ? 0 : pc) + s32(s16(w & 0xfffc)));
                if (!Inside(To)) break;
                Ready(To);
                if (!rc && (rt & 20) == 4) { const bool Sense = (rt >> 3) & 1, Back = To <= pc; Set(Sense ? (Back ? Bc<true, true> : Bc<true, false>) : (Back ? Bc<false, true> : Bc<false, false>), ra >> 2, 8 >> (ra & 3)); }
                else if (!rc && (rt & 20) == 16) Set(rt & 2 ? Bd<true> : Bd<false>, 0, 0);
                else if (!rc && (rt & 20) == 20) { Branch(To, false); break; }
                else Set(BAny, rt, ra, 0, rc);
                O.Imm = s32(To - pc) >> 2;
                break;
            }
            case 18: { s32 li = s32(w & 0x03fffffc); if (li & 0x02000000) li -= 0x04000000; Branch(u32((w & 2 ? 0 : pc) + li), rc); break; }
            case 19:
            {
                const int xo = (w >> 1) & 0x3ff;
                if (xo == 16)
                {
                    if (!rc && (rt & 20) == 20) O.F = Blr;
                    else if (!rc && (rt & 20) == 4) Set((rt >> 3) & 1 ? BcLr<true> : BcLr<false>, ra >> 2, 8 >> (ra & 3));
                    else Set(BAny, rt, ra, 1, rc);
                }
                else if (xo == 528) { if ((rt & 16) && !rc) O.F = BCtr; else if (rt & 16) O.F = BCtrl; else Set(BAny, rt, ra, 2, rc); }
                break;
            }
            case 20: { const int mb = (w >> 6) & 31, me = (w >> 1) & 31; if (mb <= me && !rc) { Set(Rlwimi, rt, ra, rb); O.U = Mask32(mb, me); } break; }
            case 21: { const int mb = (w >> 6) & 31, me = (w >> 1) & 31; if (mb <= me) { Set(rc ? Rlwinm<true> : Rlwinm<false>, rt, ra, rb); O.U = Mask32(mb, me); } break; }
            case 23: { const int mb = (w >> 6) & 31, me = (w >> 1) & 31; if (mb <= me) { Set(rc ? Rlwnm<true> : Rlwnm<false>, rt, ra, rb); O.U = Mask32(mb, me); } break; }
            case 24: if (rt == ra && !ui) O.F = Nop; else { Set(OrI, rt, ra); O.U = ui; } break;
            case 25: Set(OrI, rt, ra); O.U = ui << 16; break;
            case 26: Set(XorI, rt, ra); O.U = ui; break;
            case 27: Set(XorI, rt, ra); O.U = ui << 16; break;
            case 28: Set(AndI, rt, ra); O.U = ui; break;
            case 29: Set(AndI, rt, ra); O.U = ui << 16; break;
            case 30:
            {
                const int xo = (w >> 2) & 7, sh = rb | ((w & 2) << 4), mb = ((w >> 6) & 31) | (w & 0x20);
                if (xo == 0) Set(rc ? Rldicl<true> : Rldicl<false>, rt, ra, sh, mb);
                else if (xo == 1) Set(rc ? Rldicr<true> : Rldicr<false>, rt, ra, sh, mb);
                else if (xo == 2 && !rc && mb <= 63 - sh) Set(Rldic, rt, ra, sh, mb);
                else if (xo == 3 && !rc && mb <= 63 - sh) Set(Rldimi, rt, ra, sh, mb);
                break;
            }
            case 31: Extended(); break;
            case 32: D<LZ32, false>(si); break; case 33: D<LZ32, true>(si); break;
            case 34: D<LZ8, false>(si); break; case 35: D<LZ8, true>(si); break;
            case 36: D<ST32, false>(si); break; case 37: D<ST32, true>(si); break;
            case 38: D<ST8, false>(si); break; case 39: D<ST8, true>(si); break;
            case 40: D<LZ16, false>(si); break; case 41: D<LZ16, true>(si); break;
            case 42: D<LS16, false>(si); break; case 43: D<LS16, true>(si); break;
            case 44: D<ST16, false>(si); break; case 45: D<ST16, true>(si); break;
            case 48: D<LF32, false>(si); break; case 49: D<LF32, true>(si); break;
            case 50: if (!Runs<3>()) D<LF64, false>(si); break; case 51: D<LF64, true>(si); break;
            case 52: D<SF32, false>(si); break; case 53: D<SF32, true>(si); break;
            case 54: if (!Runs<2>()) D<SF64, false>(si); break; case 55: D<SF64, true>(si); break;
            case 58:
                if ((w & 3) == 2) D<LS32, false>(s16(w & 0xfffc)); else if ((w & 3) == 1) D<LD64, true>(s16(w & 0xfffc)); else if (!Runs<1>()) D<LD64, false>(s16(w & 0xfffc));
                break;
            case 62: if ((w & 3) == 1) D<SD64, true>(s16(w & 0xfffc)); else if (!Runs<0>()) D<SD64, false>(s16(w & 0xfffc)); break;
            case 59: Float(true); break;
            case 63: Float(false); break;
            }
        }

        void Extended()
        {
            switch ((w >> 1) & 0x3ff)
            {
            case 0: if (rt & 1) Compares<6>(rt >> 2, ra, rb, 0); else Compares<4>(rt >> 2, ra, rb, 0); break;
            case 32: if (rt & 1) Compares<7>(rt >> 2, ra, rb, 0); else Compares<5>(rt >> 2, ra, rb, 0); break;
            case 266: case 778: XoForm<0>(); break;
            case 40: case 552: XoForm<1>(); break;
            case 235: case 747: XoForm<2>(); break;
            case 104: case 616: XoForm<3>(); break;
            case 233: case 745: XoForm<4>(); break;
            case 11: XoForm<5>(); break;
            case 75: XoForm<6>(); break;
            case 459: case 971: XoForm<7>(); break;
            case 491: case 1003: XoForm<8>(); break;
            case 8: case 520: XoForm<9>(); break;
            case 10: case 522: XoForm<10>(); break;
            case 138: case 650: XoForm<11>(); break;
            case 202: case 714: XoForm<12>(); break;
            case 136: case 648: XoForm<13>(); break;
            case 28: LgForm<0>(rb); break;
            case 444: LgForm<1>(rb); break;
            case 316: LgForm<2>(rb); break;
            case 60: LgForm<3>(rb); break;
            case 124: LgForm<4>(rb); break;
            case 412: LgForm<5>(rb); break;
            case 476: LgForm<6>(rb); break;
            case 284: LgForm<7>(rb); break;
            case 24: LgForm<8>(rb); break;
            case 536: LgForm<9>(rb); break;
            case 27: LgForm<10>(rb); break;
            case 539: LgForm<11>(rb); break;
            case 954: LgForm<12>(0); break;
            case 922: LgForm<13>(0); break;
            case 986: LgForm<14>(0); break;
            case 26: LgForm<15>(0); break;
            case 58: LgForm<16>(0); break;
            case 824: LgForm<17>(rb); break;
            case 792: LgForm<18>(rb); break;
            case 826: case 827: LgForm<19>(rb | int((w & 2) << 4)); break;
            case 23: X<LZ32, false>(); break; case 55: X<LZ32, true>(); break;
            case 87: X<LZ8, false>(); break; case 119: X<LZ8, true>(); break;
            case 279: X<LZ16, false>(); break; case 311: X<LZ16, true>(); break;
            case 343: X<LS16, false>(); break; case 375: X<LS16, true>(); break;
            case 341: X<LS32, false>(); break; case 373: X<LS32, true>(); break;
            case 21: X<LD64, false>(); break; case 53: X<LD64, true>(); break;
            case 151: X<ST32, false>(); break; case 183: X<ST32, true>(); break;
            case 215: X<ST8, false>(); break; case 247: X<ST8, true>(); break;
            case 407: X<ST16, false>(); break; case 439: X<ST16, true>(); break;
            case 149: X<SD64, false>(); break; case 181: X<SD64, true>(); break;
            case 535: X<LF32, false>(); break; case 567: X<LF32, true>(); break;
            case 599: X<LF64, false>(); break; case 631: X<LF64, true>(); break;
            case 663: X<SF32, false>(); break; case 695: X<SF32, true>(); break;
            case 727: X<SF64, false>(); break; case 759: X<SF64, true>(); break;
            case 6: Set(Lvsl, rt, Z(ra), rb); break;
            case 38: Set(Lvsr, rt, Z(ra), rb); break;
            case 71: Set(Lvewx, rt, Z(ra), rb); break;
            case 199: Set(Stvewx, rt, Z(ra), rb); break;
            case 103: case 359: Set(Lvx<true>, rt, Z(ra), rb); break;
            case 231: case 487: Set(Stvx, rt, Z(ra), rb); break;
            case 519: case 775: Set(Lvlx, rt, Z(ra), rb); break;
            case 551: case 807: Set(Lvrx, rt, Z(ra), rb); break;
            case 647: case 903: Set(Stvlx, rt, Z(ra), rb); break;
            case 679: case 935: Set(Stvrx, rt, Z(ra), rb); break;
            case 54: case 86: case 246: case 278: case 342: case 374: case 470: case 598: case 822: case 854: case 982: O.F = Nop; break;
            case 1014: if (rt & 1) Set(Dcbz128, 0, Z(ra), rb); break;
            case 339: case 371: { const int n = ra | (rb << 5); if (n == 268) O.F = MfTb, O.d = u8(rt); if (n == 8) O.F = MfLr, O.d = u8(rt); else if (n == 9) O.F = MfCtr, O.d = u8(rt); break; }
            case 467: { const int n = ra | (rb << 5); if (n == 8) O.F = MtLr, O.d = u8(rt); else if (n == 9) O.F = MtCtr, O.d = u8(rt); break; }
            }
        }
        static void MfLr(ARGS) { RD = C->lr; NEXT; }
        static void MfCtr(ARGS) { RD = C->ctr; NEXT; }
        static void MtLr(ARGS) { C->lr = RD; NEXT; }
        static void MtCtr(ARGS) { C->ctr = RD; NEXT; }

        void Float(bool Single)
        {
            const int c = (w >> 6) & 31;
            auto F = [&]<int K>() { Set(Single ? Fl<K, true> : Fl<K, false>, rt, ra, rb, c); };
            switch ((w >> 1) & 31)
            {
            case 18: F.template operator()<18>(); return;
            case 20: F.template operator()<20>(); return;
            case 21: F.template operator()<21>(); return;
            case 22: F.template operator()<22>(); return;
            case 23: if (!Single) F.template operator()<23>(); return;
            case 24: F.template operator()<24>(); return;
            case 25: F.template operator()<25>(); return;
            case 26: F.template operator()<26>(); return;
            case 28: F.template operator()<28>(); return;
            case 29: F.template operator()<29>(); return;
            case 30: F.template operator()<30>(); return;
            case 31: F.template operator()<31>(); return;
            }
            const int xo = (w >> 1) & 0x3ff;
            if (Single) { if (xo == 846) Set(Fcfid<true>, rt, ra, rb); return; }
            switch (xo)
            {
            case 0: case 32:
            {
                static const Fn Tb[3][2] = { { FcmpBr<0, false>, FcmpBr<0, true> }, { FcmpBr<1, false>, FcmpBr<1, true> }, { FcmpBr<2, false>, FcmpBr<2, true> } };
                int Cond, Dist; bool Sense;
                if (Follow(rt >> 2, Cond, Sense, Dist)) { Set(Tb[Cond][Sense], rt >> 2, ra, rb); O.Hi = s16(Dist); }
                else Set(Fcmp, rt >> 2, ra, rb);
                break;
            }
            case 12: Set(Frsp, rt, ra, rb); break;
            case 14: Set(Fctiw<false>, rt, ra, rb); break;
            case 15: Set(Fctiw<true>, rt, ra, rb); break;
            case 814: Set(Fctid<false>, rt, ra, rb); break;
            case 815: Set(Fctid<true>, rt, ra, rb); break;
            case 846: Set(Fcfid<false>, rt, ra, rb); break;
            case 40: Set(Fneg, rt, ra, rb); break;
            case 72: Set(Fmr, rt, ra, rb); break;
            case 136: Set(Fnabs, rt, ra, rb); break;
            case 264: Set(Fabs, rt, ra, rb); break;
            }
        }

        void Splat(int d, int b, int e) { static const Fn Tb[4] = { Vsplt<0>, Vsplt<1>, Vsplt<2>, Vsplt<3> }; Set(Tb[e & 3], d, 0, b); }
        template <int K> void VCompare(int d, int a, int b, bool Rec) { Set(Rec ? Vcmp<K, true> : Vcmp<K, false>, d, a, b); }

        void Vector()
        {
            const int op = w >> 26;
            if (op == 4 && !(w & 0x10) && (w & 0x33) != 3) { Classic(); return; }
            const int vd = ((w >> 21) & 31) | int((w & 12) << 3), va = ((w >> 16) & 31) | int(w & 0x20) | int((w >> 4) & 0x40), vb = ((w >> 11) & 31) | int((w & 3) << 5);
            const int imm = (w >> 16) & 31;
            if (op == 4)
            {
                if (w & 0x10) { Set(Vsldoi, vd, va, vb, (w >> 6) & 15); return; }
                switch (w & 0x7f3)
                {
                case 0x003: Set(Lvsl, vd, Z(ra), rb); return;
                case 0x043: Set(Lvsr, vd, Z(ra), rb); return;
                case 0x083: Set(Lvewx, vd, Z(ra), rb); return;
                case 0x0c3: case 0x2c3: Set(Lvx<true>, vd, Z(ra), rb); return;
                case 0x183: Set(Stvewx, vd, Z(ra), rb); return;
                case 0x1c3: case 0x3c3: Set(Stvx, vd, Z(ra), rb); return;
                case 0x403: case 0x603: Set(Lvlx, vd, Z(ra), rb); return;
                case 0x443: case 0x643: Set(Lvrx, vd, Z(ra), rb); return;
                case 0x503: case 0x703: Set(Stvlx, vd, Z(ra), rb); return;
                case 0x543: case 0x743: Set(Stvrx, vd, Z(ra), rb); return;
                }
                return;
            }
            if (op == 5)
            {
                if ((w & 0x210) == 0) { Set(Vperm, vd, va, vb, (w >> 6) & 7); return; }
                switch (w & 0x3d0)
                {
                case 0x010: Set(Vf<0>, vd, va, vb); return;
                case 0x050: Set(Vf<1>, vd, va, vb); return;
                case 0x090: Set(Vf<2>, vd, va, vb); return;
                case 0x0d0: Set(Vmadd, vd, va, vd, vb); return;       // a * b + d
                case 0x110: Set(Vmadd, vd, va, vb, vd); return;       // a * d + b
                case 0x150: Set(Vnmsub, vd, va, vd, vb); return;      // -(a * b - d)
                case 0x190: Set(Vmsum<3>, vd, va, vb); return;
                case 0x1d0: Set(Vmsum<4>, vd, va, vb); return;
                case 0x210: Set(Vi<0>, vd, va, vb); return;
                case 0x250: Set(Vi<1>, vd, va, vb); return;
                case 0x290: Set(Vi<4>, vd, va, vb); return;
                case 0x2d0: Set(Vi<2>, vd, va, vb); return;
                case 0x310: Set(Vi<3>, vd, va, vb); return;
                case 0x350: Set(Vsel, vd, va, vb, vd); return;
                }
                return;
            }
            if ((w & 0x630) == 0x210) { Set(Vpermwi, vd, 0, vb); O.U = u32(imm | int(((w >> 6) & 7) << 5)); return; }
            switch (w & 0x7f0)
            {
            case 0x230: Set(Vctsxs, vd, 0, vb, imm); return;
            case 0x2b0: Set(Vcfsx, vd, 0, vb, imm); return;
            case 0x330: Set(Vround<3>, vd, 0, vb); return;
            case 0x370: Set(Vround<0>, vd, 0, vb); return;
            case 0x3b0: Set(Vround<2>, vd, 0, vb); return;
            case 0x3f0: Set(Vround<1>, vd, 0, vb); return;
            case 0x630: Set(Vround<4>, vd, 0, vb); return;
            case 0x670: Set(Vround<5>, vd, 0, vb); return;
            case 0x730: Splat(vd, vb, imm); return;
            case 0x770: Set(VspltI, vd, 0); O.Imm = imm & 16 ? imm - 32 : imm; return;
            }
            if ((w & 0x730) == 0x710)
            {
                const int z = (w >> 6) & 3; u32 p = 0;
                for (int i = 0; i < 4; i++) p |= u32((i + z) & 3) << (6 - 2 * i);
                Set(Vrlimi, vd, 0, vb); O.U = p | u32(imm & 15) << 8; return;
            }
            switch (w & 0x390)
            {
            case 0x000: VCompare<0>(vd, va, vb, (w & 0x40) != 0); return;
            case 0x080: VCompare<1>(vd, va, vb, (w & 0x40) != 0); return;
            case 0x100: VCompare<2>(vd, va, vb, (w & 0x40) != 0); return;
            case 0x200: VCompare<3>(vd, va, vb, (w & 0x40) != 0); return;
            }
            switch (w & 0x3d0)
            {
            case 0x0d0: Set(Vi<5>, vd, va, vb); return;
            case 0x150: Set(Vi<7>, vd, va, vb); return;
            case 0x1d0: Set(Vi<6>, vd, va, vb); return;
            case 0x280: Set(Vf<3>, vd, va, vb); return;
            case 0x2c0: Set(Vf<4>, vd, va, vb); return;
            case 0x300: Set(Vi<10>, vd, va, vb); return;
            case 0x340: Set(Vi<11>, vd, va, vb); return;
            }
        }
        void Classic()
        {
            const int c = (w >> 6) & 31;
            if (w & 0x20)
            {
                switch (w & 0x3f)
                {
                case 42: Set(Vsel, rt, ra, rb, c); return;
                case 43: Set(Vperm, rt, ra, rb, c); return;
                case 44: Set(Vsldoi, rt, ra, rb, c & 15); return;
                case 46: Set(Vmadd, rt, ra, rb, c); return;
                case 47: Set(Vnmsub, rt, ra, rb, c); return;
                }
                return;
            }
            if ((w & 7) == 6)
            {
                const bool Rec = (w & 0x400) != 0;
                switch (w & 0x3ff)
                {
                case 134: VCompare<3>(rt, ra, rb, Rec); return;
                case 902: VCompare<4>(rt, ra, rb, Rec); return;
                case 198: VCompare<0>(rt, ra, rb, Rec); return;
                case 454: VCompare<1>(rt, ra, rb, Rec); return;
                case 710: VCompare<2>(rt, ra, rb, Rec); return;
                }
                return;
            }
            switch (w & 0x7ff)
            {
            case 128: Set(Vi<8>, rt, ra, rb); return;
            case 1152: Set(Vi<9>, rt, ra, rb); return;
            case 388: Set(Vi<5>, rt, ra, rb); return;
            case 644: Set(Vi<6>, rt, ra, rb); return;
            case 900: Set(Vi<7>, rt, ra, rb); return;
            case 1028: Set(Vi<0>, rt, ra, rb); return;
            case 1092: Set(Vi<1>, rt, ra, rb); return;
            case 1156: Set(Vi<2>, rt, ra, rb); return;
            case 1220: Set(Vi<3>, rt, ra, rb); return;
            case 1284: Set(Vi<4>, rt, ra, rb); return;
            case 10: Set(Vf<0>, rt, ra, rb); return;
            case 74: Set(Vf<1>, rt, ra, rb); return;
            case 1034: Set(Vf<3>, rt, ra, rb); return;
            case 1098: Set(Vf<4>, rt, ra, rb); return;
            case 266: Set(Vround<4>, rt, 0, rb); return;
            case 330: Set(Vround<5>, rt, 0, rb); return;
            case 522: Set(Vround<0>, rt, 0, rb); return;
            case 586: Set(Vround<1>, rt, 0, rb); return;
            case 650: Set(Vround<2>, rt, 0, rb); return;
            case 714: Set(Vround<3>, rt, 0, rb); return;
            case 842: Set(Vcfsx, rt, 0, rb, ra); return;
            case 970: Set(Vctsxs, rt, 0, rb, ra); return;
            case 140: Set(Vi<10>, rt, ra, rb); return;
            case 396: Set(Vi<11>, rt, ra, rb); return;
            case 652: Splat(rt, rb, ra); return;
            case 908: Set(VspltI, rt, 0); O.Imm = ra & 16 ? ra - 32 : ra; return;
            }
        }
    };

    void Machine::Translate(Op& O, u32 Address)
    {
        for (int i = 0; i < HookCount; i++)
            if (Hooks[i].Address == Address)
            {
                O.U = u32(i);
                if (!Hooks[i].Fast) { O.F = HookOp; return; }
                // the first instruction moves to a record of its own, followed by a jump to the second
                Op* const S = Ops + Count + 4 + 2 * Hooks[i].Arg; const u32 Second = (Address - Text) / 4 + 1;
                Translator{ *this, S[0], Address, R32(Address) }.Go();
                S[1].F = B; S[1].Imm = s32(Second) - s32(&S[1] - Ops);
                O.F = FastOp; return;
            }
        Translator{ *this, O, Address, R32(Address) }.Go();
    }
    void Machine::Decode(const Op* O, Cpu* C, u8* M)
    {
        C->M->Translate(*const_cast<Op*>(O), AddressOf(O, C));
        GO(O);
    }
    void Machine::HookOp(const Op* O, Cpu* C, u8* M)
    {
        const HookEntry& H = C->M->Hooks[O->U];
        C->r[3] = H.F(*C, *C->M, H.Arg);
        if (C->Stop != u32(Result::Returned)) { C->pc = H.Address; return; }       // the function asked to stop
        return Far(C, M, u32(C->lr) & ~3u);
    }
    void Machine::FastOp(const Op* O, Cpu* C, u8* M)
    {
        const HookEntry& H = C->M->Hooks[O->U];
        if (H.Fast(*C, M)) return Far(C, M, u32(C->lr) & ~3u);
        GO(C->Ops + Count + 4 + 2 * H.Arg);
    }
    const Op* Machine::Find(u32 A)
    {
        const u32 k = (A - Text) >> 2;
        if (k >= Count) return nullptr;
        if (!Ops[k].F) Ops[k].F = Decode;
        return Ops + k;
    }
    const Op* Machine::Outside(u32 A)
    {
        for (int i = 0; i < StubCount; i++)
            if (Stubs[i].Address == A) { C.r[3] = Stubs[i].Value; return Find(u32(C.lr) & ~3u); }
        return nullptr;
    }

    bool Machine::Open()
    {
        Close();
        Base = static_cast<u8*>(VirtualAlloc(nullptr, SpaceSize, MEM_RESERVE, PAGE_NOACCESS));
        Ops = static_cast<Op*>(VirtualAlloc(nullptr, size_t(Count + 4 + 2 * MaxFast) * sizeof(Op), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));      // pages cost memory only once their code has run
        if (!Base || !Ops) { Close(); return false; }
        for (u32 i = Count; i < Count + 4; i++) Ops[i].F = Out;
        C = Cpu{}; C.Ops = Ops; C.M = this;
        return true;
    }
    void Machine::Close()
    {
        if (Base) VirtualFree(Base, 0, MEM_RELEASE);
        if (Ops) VirtualFree(Ops, 0, MEM_RELEASE);
        free(Hooks); free(Stubs);
        Base = nullptr; Ops = nullptr; Hooks = nullptr; Stubs = nullptr; HookCount = HookMax = StubCount = StubMax = RangeCount = 0; Touched = FastUsed = 0;
    }
    void Machine::Clear()
    {
        MEMORY_BASIC_INFORMATION I;
        for (u64 a = 0; a < SpaceSize && VirtualQuery(Base + a, &I, sizeof I); a += I.RegionSize)
            if (I.State == MEM_COMMIT) memset(Base + a, 0, I.RegionSize);
        C = Cpu{}; C.Ops = Ops; C.M = this;
    }
    bool Machine::Commit(u32 A, u32 N) { return VirtualAlloc(Base + A, N, MEM_COMMIT, PAGE_READWRITE) != nullptr; }
    void Machine::Allow(u32 A, u32 N) { if (RangeCount < int(std::size(Ranges))) Ranges[RangeCount++] = { A, N }; }
    bool Machine::Touch(u32 A)
    {
        for (int i = 0; i < RangeCount; i++)
            if (A - Ranges[i].Address < Ranges[i].Size) return Commit(A & ~0xffffu, 0x10000);
        return false;
    }
    void Machine::Hook(u32 A, Native F, u32 Arg)
    {
        if (HookCount == HookMax) { HookMax = HookMax ? 2 * HookMax : 64; Hooks = static_cast<HookEntry*>(realloc(Hooks, size_t(HookMax) * sizeof(HookEntry))); }
        Hooks[HookCount++] = { A, F, Arg, nullptr };
    }
    void Machine::Fast(u32 A, FastFn F) { if (FastUsed < MaxFast) { Hook(A, nullptr, FastUsed++); Hooks[HookCount - 1].Fast = F; } }
    void Machine::Stub(u32 A, u32 V)
    {
        if (StubCount == StubMax) { StubMax = StubMax ? 2 * StubMax : 16; Stubs = static_cast<StubEntry*>(realloc(Stubs, size_t(StubMax) * sizeof(StubEntry))); }
        Stubs[StubCount++] = { A, V };
    }

    static int BadAccess(Machine& M, const EXCEPTION_POINTERS* E)
    {
        if (E->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
        const ULONG_PTR A = E->ExceptionRecord->ExceptionInformation[1], B = ULONG_PTR(M.Base);
        if (A < B || A >= B + SpaceSize) return EXCEPTION_CONTINUE_SEARCH;         // not ours
        const u32 X = u32(A - B);
        if (X != M.C.Fault && M.Touch(X)) { M.C.Fault = X; M.Touched++; return EXCEPTION_CONTINUE_EXECUTION; }
        M.C.Fault = X;
        return EXCEPTION_EXECUTE_HANDLER;
    }
    Result Machine::Run(const Op* O)
    {
        __try { O->F(O, &C, Base); }
        __except (BadAccess(*this, GetExceptionInformation())) { C.Stop = u32(Result::BadMemory); }
        return Result(C.Stop);
    }
    Result Machine::Call(u32 A, std::initializer_list<u32> Args, double F1)
    {
        const Op* O = Find(A);
        if (!O) return Result::BadInstruction;
        int k = 3;
        for (u32 x : Args) C.r[k++] = x;
        C.f[1] = F1; C.r[1] = StackTop; C.r[13] = ThreadBlock; C.r[32] = 0; C.lr = Return;
        C.Stop = u32(Result::Returned); C.BadOp = C.Fault = 0; C.Budget = 400'000'000;
        // very small numbers count as zero, as in the console's vector unit (and they are slow here)
        const unsigned Old = _mm_getcsr(); _mm_setcsr((Old & ~0x7f80u) | 0x8040 | 0x1f80);
        const Result R = Run(O);
        _mm_setcsr(Old);
        return R;
    }
}
