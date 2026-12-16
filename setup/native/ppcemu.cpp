// Runs functions of the original Skate 3 program (Xbox 360: PowerPC with the VMX128 vector unit): a plain interpreter
// over a 4 GB address space of its own. It holds nothing of the game. The setup uses it once: it starts the sound
// program of the player's own Skate 3 and saves it in that state (setup/lib/sound_program.py); in the game the mod's
// own, much faster machine goes on from there (SkateMod/src/sound).
// The C functions at the end of each part are what Python calls.
#include <Windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cfloat>
#include <climits>
#include <algorithm>
#include <unordered_map>
#include <vector>
#include <intrin.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

union Vec { u32 w[4]; float f[4]; s32 s[4]; };      // element 0 = first in guest memory
struct Cpu
{
    u64 r[32];
    double f[32];
    Vec v[128];
    u64 lr, ctr;
    u32 cr, xer, vscr, fpscr;
    u64 tb;
    u32 pc, fault, badop, stop;
    u64 count, limit;
};
typedef int (*HookFn)(int Id, Cpu* C);
static u8* Base;
static std::vector<u8> HookBit;                       // one byte per code word of 0x82000000..0x84000000
static std::unordered_map<u32, int> HookId;
static HookFn Callback;
#define API extern "C" __declspec(dllexport)
API u8* ppc_init()
{
    if (!Base) { Base = (u8*)VirtualAlloc(nullptr, 0x100000000ull + 0x10000, MEM_RESERVE, PAGE_NOACCESS); HookBit.assign(0x2000000 / 4, 0); }
    return Base;
}
API int ppc_map(u32 A, u32 N) { return VirtualAlloc(Base + A, N, MEM_COMMIT, PAGE_READWRITE) != nullptr; }
API void ppc_callback(HookFn F) { Callback = F; }
API void ppc_hook(u32 A, int Id)
{
    const u32 k = (A - 0x82000000) / 4;
    if (Id < 0) { HookId.erase(A); HookBit[k] = 0; }
    else { HookId[A] = Id; HookBit[k] = 1; }
}
static inline u32 R32(u32 a) { return _byteswap_ulong(*(u32*)(Base + a)); }
static inline u64 R64(u32 a) { return _byteswap_uint64(*(u64*)(Base + a)); }
static inline u16 R16(u32 a) { return _byteswap_ushort(*(u16*)(Base + a)); }
static inline void W32(u32 a, u32 x) { *(u32*)(Base + a) = _byteswap_ulong(x); }
static inline void W64(u32 a, u64 x) { *(u64*)(Base + a) = _byteswap_uint64(x); }
static inline void W16(u32 a, u16 x) { *(u16*)(Base + a) = _byteswap_ushort(x); }
static inline float AsF(u32 x) { float f; memcpy(&f, &x, 4); return f; }
static inline u32 AsU(float f) { u32 x; memcpy(&x, &f, 4); return x; }
static inline double AsD(u64 x) { double f; memcpy(&f, &x, 8); return f; }
static inline u64 AsQ(double f) { u64 x; memcpy(&x, &f, 8); return x; }
static inline Vec LoadV(u32 a) { Vec v; a &= ~15u; for (int i = 0; i < 4; i++) v.w[i] = R32(a + 4 * i); return v; }
static inline void StoreV(u32 a, const Vec& v) { a &= ~15u; for (int i = 0; i < 4; i++) W32(a + 4 * i, v.w[i]); }
static inline u8 GB(const Vec& v, int i) { return u8(v.w[i >> 2] >> (24 - 8 * (i & 3))); }
static inline void SB(Vec& v, int i, u8 x) { const int s = 24 - 8 * (i & 3); v.w[i >> 2] = (v.w[i >> 2] & ~(0xffu << s)) | (u32(x) << s); }
static inline u16 GH(const Vec& v, int i) { return u16(v.w[i >> 1] >> (16 - 16 * (i & 1))); }
static inline void SH(Vec& v, int i, u16 x) { const int s = 16 - 16 * (i & 1); v.w[i >> 1] = (v.w[i >> 1] & ~(0xffffu << s)) | (u32(x) << s); }
static inline u64 Mask64(int mb, int me) { const u64 a = ~0ull >> mb, b = me == 63 ? ~0ull : ~(~0ull >> (me + 1)); return mb <= me ? (a & b) : (a | b); }
static inline u32 Mask32(int mb, int me) { const u32 a = ~0u >> mb, b = me == 31 ? ~0u : ~(~0u >> (me + 1)); return mb <= me ? (a & b) : (a | b); }
static inline void SetCrF(Cpu& C, int f, u32 v) { const int s = 28 - 4 * f; C.cr = (C.cr & ~(15u << s)) | (v << s); }
static inline void Cr0(Cpu& C, u64 x) { const s64 s = s64(x); SetCrF(C, 0, (s < 0 ? 8 : s > 0 ? 4 : 2) | (C.xer >> 31)); }
static inline void SetCa(Cpu& C, bool c) { C.xer = (C.xer & ~0x20000000u) | (c ? 0x20000000u : 0); }
static inline bool Ca(const Cpu& C) { return (C.xer & 0x20000000u) != 0; }
static inline void FCmp(Cpu& C, int f, double a, double b) { SetCrF(C, f, (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2); }
static inline u64 ToInt32(double x, bool trunc)
{
    if (x != x) return 0xffffffff80000000ull;
    if (x >= 2147483647.0) return 0x7fffffff;
    if (x <= -2147483648.0) return 0xffffffff80000000ull;
    return u64(s64(trunc ? std::trunc(x) : std::nearbyint(x)));
}
static inline u64 ToInt64(double x, bool trunc)
{
    if (x != x) return 0x8000000000000000ull;
    if (x >= 9223372036854775807.0) return 0x7fffffffffffffffull;
    if (x <= -9223372036854775808.0) return 0x8000000000000000ull;
    return u64(s64(trunc ? std::trunc(x) : std::nearbyint(x)));
}
static inline float Fz(float x) { return (AsU(x) & 0x7f800000) ? x : AsF(AsU(x) & 0x80000000); }   // VMX treats denormals as 0

// ---- the sound decoder chip ----
#include "../../SkateMod/src/sound/XmaContexts.h"
static XmaContexts Xma;
static std::unordered_map<u32, int> XmaFn;             // function address -> number of XmaContexts::Call
static int XmaCreated;
API void xma_setup(u32 Block) { Xma.Reset(Base, Block, 0); XmaCreated = 0; }
API void xma_hook(u32 A, int Fn) { XmaFn[A] = Fn; HookBit[(A - 0x82000000) / 4] = 2; }
API int xma_created() { return XmaCreated; }
API int xma_running() { return Xma.Running(); }

// ---- the processor ----
// true = go on at C.pc, false = a hook asked to stop.
static bool BranchTo(Cpu& C, u32 Target)
{
    C.pc = Target;
    const u32 k = Target - 0x82000000;
    if (k >= 0x2000000 || !HookBit[k / 4]) return true;
    if (HookBit[k / 4] == 2)
    {
        const int Fn = XmaFn[Target];
        const u32 R = Xma.Call(Fn, u32(C.r[3]), u32(C.r[4]), u32(C.r[5]));
        if (Fn == 0 && R == 0) XmaCreated++;
        C.r[3] = R; C.pc = u32(C.lr); return true;
    }
    const int R = Callback ? Callback(HookId[Target], &C) : 1;
    if (R == 0) C.pc = u32(C.lr);            // handled outside: back to the caller
    if (R == 2) { C.stop = 1; return false; }
    return true;
}
static bool Vmx(Cpu& C, u32 w);
static bool Op31(Cpu& C, u32 w);
static bool Fp(Cpu& C, u32 w, bool bSingle);

static int Loop(Cpu& C)
{
    const u32 Magic = 0xFFFF0000;
    while (C.pc != Magic)
    {
        if (++C.count > C.limit) return 4;
        const u32 pc = C.pc, w = R32(pc);
        C.tb += 1;
        const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31;
        const s64 si = s16(w & 0xffff);
        const u64 ui = w & 0xffff;
        const u32 ea = u32((ra ? C.r[ra] : 0) + si);
        const u32 next = pc + 4;
        switch (w >> 26)
        {
        case 2: case 3: break;                                                    // trap immediate: never taken
        case 4: case 5: case 6: if (!Vmx(C, w)) { C.badop = w; return 2; } break;
        case 7: C.r[rt] = u64(s64(C.r[ra]) * si); break;
        case 8: { const u64 a = C.r[ra]; C.r[rt] = u64(si) - a; SetCa(C, u64(si) >= a); break; }
        case 10:
        {
            u64 a = C.r[ra]; if (!(rt & 1)) a = u32(a);
            SetCrF(C, rt >> 2, (a < ui ? 8 : a > ui ? 4 : 2) | (C.xer >> 31));
            break;
        }
        case 11:
        {
            s64 a = s64(C.r[ra]); if (!(rt & 1)) a = s32(a);
            SetCrF(C, rt >> 2, (a < si ? 8 : a > si ? 4 : 2) | (C.xer >> 31));
            break;
        }
        case 12: case 13: { const u64 a = C.r[ra], x = a + u64(si); C.r[rt] = x; SetCa(C, x < a); if ((w >> 26) == 13) Cr0(C, x); break; }
        case 14: C.r[rt] = (ra ? C.r[ra] : 0) + u64(si); break;
        case 15: C.r[rt] = (ra ? C.r[ra] : 0) + u64(si * 65536); break;
        case 16:
        {
            const int bo = rt, bi = ra;
            bool ok = true;
            if (!(bo & 4)) { C.ctr--; ok = (u32(C.ctr) != 0) != ((bo & 2) != 0); }
            if (!(bo & 16)) ok = ok && (((C.cr >> (31 - bi)) & 1) == u32((bo >> 3) & 1));
            const u32 t = u32((w & 2 ? 0 : pc) + s32(s16(w & 0xfffc)));
            if (w & 1) C.lr = next;
            if (ok) { if (!BranchTo(C, t)) return 1; continue; }
            break;
        }
        case 17: C.badop = w; return 5;
        case 18:
        {
            s32 li = s32(w & 0x03fffffc);
            if (li & 0x02000000) li -= 0x04000000;
            const u32 t = u32((w & 2 ? 0 : pc) + li);
            if (w & 1) C.lr = next;
            if (!BranchTo(C, t)) return 1;
            continue;
        }
        case 19:
        {
            const int xo = (w >> 1) & 0x3ff;
            if (xo == 16 || xo == 528)
            {
                const int bo = rt, bi = ra;
                bool ok = true;
                if (xo == 16 && !(bo & 4)) { C.ctr--; ok = (u32(C.ctr) != 0) != ((bo & 2) != 0); }
                if (!(bo & 16)) ok = ok && (((C.cr >> (31 - bi)) & 1) == u32((bo >> 3) & 1));
                const u32 t = u32(xo == 16 ? C.lr : C.ctr) & ~3u;
                if (w & 1) C.lr = next;
                if (ok)
                {
                    if (xo == 16 && !(w & 1)) { C.pc = t; continue; }
                    if (!BranchTo(C, t)) return 1;
                    continue;
                }
                break;
            }
            if (xo == 0) { SetCrF(C, rt >> 2, (C.cr >> (28 - 4 * (ra >> 2))) & 15); break; }
            if (xo == 150) break;
            const u32 a = (C.cr >> (31 - ra)) & 1, b = (C.cr >> (31 - rb)) & 1;
            u32 x;
            switch (xo)
            {
            case 33: x = !(a | b); break; case 129: x = a & !b; break; case 193: x = a ^ b; break; case 225: x = !(a & b); break;
            case 257: x = a & b; break; case 289: x = !(a ^ b); break; case 417: x = a | !b; break; case 449: x = a | b; break;
            default: C.badop = w; return 2;
            }
            C.cr = (C.cr & ~(1u << (31 - rt))) | ((x & 1) << (31 - rt));
            break;
        }
        case 20:
        {
            const int mb = (w >> 6) & 31, me = (w >> 1) & 31;
            const u32 m = Mask32(mb, me), x = _rotl(u32(C.r[rt]), rb);
            const bool wrap = mb > me;
            const u64 X = wrap ? (u64(x) << 32 | x) : x, MM = wrap ? (0xffffffff00000000ull | m) : m;
            C.r[ra] = (X & MM) | (C.r[ra] & ~MM);
            if (w & 1) Cr0(C, u64(s64(s32(C.r[ra]))));
            break;
        }
        case 21: case 23:
        {
            const int sh = (w >> 26) == 21 ? rb : int(C.r[rb] & 31), mb = (w >> 6) & 31, me = (w >> 1) & 31;
            const u32 x = _rotl(u32(C.r[rt]), sh), m = Mask32(mb, me);
            C.r[ra] = mb <= me ? u64(x & m) : ((u64(x) << 32 | x) & (0xffffffff00000000ull | m));
            if (w & 1) Cr0(C, u64(s64(s32(C.r[ra]))));
            break;
        }
        case 24: C.r[ra] = C.r[rt] | ui; break;
        case 25: C.r[ra] = C.r[rt] | (ui << 16); break;
        case 26: C.r[ra] = C.r[rt] ^ ui; break;
        case 27: C.r[ra] = C.r[rt] ^ (ui << 16); break;
        case 28: C.r[ra] = C.r[rt] & ui; Cr0(C, C.r[ra]); break;
        case 29: C.r[ra] = C.r[rt] & (ui << 16); Cr0(C, u64(s64(s32(C.r[ra])))); break;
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
            else
            {
                x = _rotl64(C.r[rt], int(C.r[rb] & 63));
                x &= ((w >> 1) & 15) == 8 ? Mask64(mb, 63) : Mask64(0, mb);
            }
            C.r[ra] = x;
            if (w & 1) Cr0(C, x);
            break;
        }
        case 31: if (!Op31(C, w)) { C.badop = w; return 2; } break;
        case 32: C.r[rt] = R32(ea); break;
        case 33: C.r[rt] = R32(ea); C.r[ra] = ea; break;
        case 34: C.r[rt] = Base[ea]; break;
        case 35: C.r[rt] = Base[ea]; C.r[ra] = ea; break;
        case 36: W32(ea, u32(C.r[rt])); break;
        case 37: W32(ea, u32(C.r[rt])); C.r[ra] = ea; break;
        case 38: Base[ea] = u8(C.r[rt]); break;
        case 39: Base[ea] = u8(C.r[rt]); C.r[ra] = ea; break;
        case 40: C.r[rt] = R16(ea); break;
        case 41: C.r[rt] = R16(ea); C.r[ra] = ea; break;
        case 42: C.r[rt] = u64(s64(s16(R16(ea)))); break;
        case 43: C.r[rt] = u64(s64(s16(R16(ea)))); C.r[ra] = ea; break;
        case 44: W16(ea, u16(C.r[rt])); break;
        case 45: W16(ea, u16(C.r[rt])); C.r[ra] = ea; break;
        case 46: { u32 a = ea; for (int i = rt; i < 32; i++, a += 4) C.r[i] = R32(a); break; }
        case 47: { u32 a = ea; for (int i = rt; i < 32; i++, a += 4) W32(a, u32(C.r[i])); break; }
        case 48: C.f[rt] = AsF(R32(ea)); break;
        case 49: C.f[rt] = AsF(R32(ea)); C.r[ra] = ea; break;
        case 50: C.f[rt] = AsD(R64(ea)); break;
        case 51: C.f[rt] = AsD(R64(ea)); C.r[ra] = ea; break;
        case 52: W32(ea, AsU(float(C.f[rt]))); break;
        case 53: W32(ea, AsU(float(C.f[rt]))); C.r[ra] = ea; break;
        case 54: W64(ea, AsQ(C.f[rt])); break;
        case 55: W64(ea, AsQ(C.f[rt])); C.r[ra] = ea; break;
        case 58:
        {
            const u32 a = u32((ra ? C.r[ra] : 0) + s64(s16(w & 0xfffc)));
            if ((w & 3) == 2) C.r[rt] = u64(s64(s32(R32(a))));
            else { C.r[rt] = R64(a); if ((w & 3) == 1) C.r[ra] = a; }
            break;
        }
        case 59: if (!Fp(C, w, true)) { C.badop = w; return 2; } break;
        case 62: { const u32 a = u32((ra ? C.r[ra] : 0) + s64(s16(w & 0xfffc))); W64(a, C.r[rt]); if ((w & 3) == 1) C.r[ra] = a; break; }
        case 63: if (!Fp(C, w, false)) { C.badop = w; return 2; } break;
        default: C.badop = w; return 2;
        }
        C.pc = next;
    }
    return 0;
}

static bool Op31(Cpu& C, u32 w)
{
    const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, xo = (w >> 1) & 0x3ff;
    const bool rc = w & 1;
    const u64 A = C.r[ra], B = C.r[rb], S = C.r[rt];
    const u32 ea = u32((ra ? A : 0) + B);
    auto Put = [&](u64 x) { C.r[rt] = x; if (rc) Cr0(C, x); return true; };
    auto Log = [&](u64 x) { C.r[ra] = x; if (rc) Cr0(C, x); return true; };
    switch (xo)
    {
    case 0: { const bool L = rt & 1; const s64 a = L ? s64(A) : s64(s32(A)), b = L ? s64(B) : s64(s32(B)); SetCrF(C, rt >> 2, (a < b ? 8 : a > b ? 4 : 2) | (C.xer >> 31)); return true; }
    case 32: { const bool L = rt & 1; const u64 a = L ? A : u32(A), b = L ? B : u32(B); SetCrF(C, rt >> 2, (a < b ? 8 : a > b ? 4 : 2) | (C.xer >> 31)); return true; }
    case 4: case 68: return true;
    case 6: case 38: { Vec v; const int sh = ea & 15; for (int i = 0; i < 16; i++) SB(v, i, u8(xo == 6 ? sh + i : 16 - sh + i)); C.v[rt] = v; return true; }
    case 7: { Vec v{}; SB(v, ea & 15, Base[ea]); C.v[rt] = v; return true; }
    case 39: { Vec v{}; SH(v, (ea & 15) >> 1, R16(ea & ~1u)); C.v[rt] = v; return true; }
    case 71: { Vec v{}; v.w[(ea & 15) >> 2] = R32(ea & ~3u); C.v[rt] = v; return true; }
    case 103: case 359: C.v[rt] = LoadV(ea); return true;
    case 231: case 487: StoreV(ea, C.v[rt]); return true;
    case 135: Base[ea] = GB(C.v[rt], ea & 15); return true;
    case 167: W16(ea & ~1u, GH(C.v[rt], (ea & 15) >> 1)); return true;
    case 199: W32(ea & ~3u, C.v[rt].w[(ea & 15) >> 2]); return true;
    case 519: case 775: { Vec v{}; const int n = ea & 15; for (int i = 0; i < 16 - n; i++) SB(v, i, Base[ea + i]); C.v[rt] = v; return true; }
    case 551: case 807: { Vec v{}; const int n = ea & 15; for (int i = 0; i < n; i++) SB(v, 16 - n + i, Base[(ea & ~15u) + i]); C.v[rt] = v; return true; }
    case 647: case 903: { const int n = ea & 15; for (int i = 0; i < 16 - n; i++) Base[ea + i] = GB(C.v[rt], i); return true; }
    case 679: case 935: { const int n = ea & 15; for (int i = 0; i < n; i++) Base[(ea & ~15u) + i] = GB(C.v[rt], 16 - n + i); return true; }
    case 8: case 520: SetCa(C, B >= A); return Put(B - A);
    case 40: case 552: return Put(B - A);
    case 10: case 522: { const u64 x = A + B; SetCa(C, x < A); return Put(x); }
    case 266: case 778: return Put(A + B);
    case 136: case 648: { const u64 c = Ca(C), x = ~A + B + c; SetCa(C, x < B || (x == B && c)); return Put(x); }
    case 138: case 650: { const u64 c = Ca(C), x = A + B + c; SetCa(C, x < A || (x == A && c)); return Put(x); }
    case 200: case 712: { const u64 c = Ca(C), x = ~A + c; SetCa(C, x < c); return Put(x); }
    case 202: case 714: { const u64 c = Ca(C), x = A + c; SetCa(C, x < A); return Put(x); }
    case 232: case 744: { const u64 c = Ca(C), x = ~A + c - 1; SetCa(C, ~A != 0 || c); return Put(x); }
    case 234: case 746: { const u64 c = Ca(C), x = A + c - 1; SetCa(C, A != 0 || c); return Put(x); }
    case 104: case 616: return Put(u64(0) - A);
    case 9: { u64 h; _umul128(A, B, &h); return Put(h); }
    case 73: { s64 h; _mul128(s64(A), s64(B), &h); return Put(u64(h)); }
    case 11: return Put(u64(u32(A)) * u32(B) >> 32);
    case 75: return Put(u64(s64(s32(A)) * s32(B) >> 32));
    case 233: case 745: return Put(u64(s64(A) * s64(B)));
    case 235: case 747: return Put(u64(s64(s32(A)) * s32(B)));
    case 457: case 969: return Put(B ? A / B : 0);
    case 459: case 971: return Put(u32(B) ? u32(A) / u32(B) : 0);
    case 489: case 1001: return Put(B && !(A == 0x8000000000000000ull && s64(B) == -1) ? u64(s64(A) / s64(B)) : 0);
    case 491: case 1003: return Put(u32(B) && !(u32(A) == 0x80000000 && s32(B) == -1) ? u64(s64(s32(A) / s32(B))) : 0);
    case 19: C.r[rt] = C.cr; return true;
    case 20: C.r[rt] = R32(ea); return true;
    case 84: C.r[rt] = R64(ea); return true;
    case 150: W32(ea, u32(S)); SetCrF(C, 0, 2 | (C.xer >> 31)); return true;
    case 214: W64(ea, S); SetCrF(C, 0, 2 | (C.xer >> 31)); return true;
    case 21: C.r[rt] = R64(ea); return true;
    case 53: C.r[rt] = R64(ea); C.r[ra] = ea; return true;
    case 23: C.r[rt] = R32(ea); return true;
    case 55: C.r[rt] = R32(ea); C.r[ra] = ea; return true;
    case 87: C.r[rt] = Base[ea]; return true;
    case 119: C.r[rt] = Base[ea]; C.r[ra] = ea; return true;
    case 279: C.r[rt] = R16(ea); return true;
    case 311: C.r[rt] = R16(ea); C.r[ra] = ea; return true;
    case 343: C.r[rt] = u64(s64(s16(R16(ea)))); return true;
    case 375: C.r[rt] = u64(s64(s16(R16(ea)))); C.r[ra] = ea; return true;
    case 341: C.r[rt] = u64(s64(s32(R32(ea)))); return true;
    case 373: C.r[rt] = u64(s64(s32(R32(ea)))); C.r[ra] = ea; return true;
    case 149: W64(ea, S); return true;
    case 181: W64(ea, S); C.r[ra] = ea; return true;
    case 151: W32(ea, u32(S)); return true;
    case 183: W32(ea, u32(S)); C.r[ra] = ea; return true;
    case 215: Base[ea] = u8(S); return true;
    case 247: Base[ea] = u8(S); C.r[ra] = ea; return true;
    case 407: W16(ea, u16(S)); return true;
    case 439: W16(ea, u16(S)); C.r[ra] = ea; return true;
    case 534: C.r[rt] = *(u32*)(Base + ea); return true;
    case 790: C.r[rt] = *(u16*)(Base + ea); return true;
    case 662: *(u32*)(Base + ea) = u32(S); return true;
    case 918: *(u16*)(Base + ea) = u16(S); return true;
    case 535: C.f[rt] = AsF(R32(ea)); return true;
    case 567: C.f[rt] = AsF(R32(ea)); C.r[ra] = ea; return true;
    case 599: C.f[rt] = AsD(R64(ea)); return true;
    case 631: C.f[rt] = AsD(R64(ea)); C.r[ra] = ea; return true;
    case 663: W32(ea, AsU(float(C.f[rt]))); return true;
    case 695: W32(ea, AsU(float(C.f[rt]))); C.r[ra] = ea; return true;
    case 727: W64(ea, AsQ(C.f[rt])); return true;
    case 759: W64(ea, AsQ(C.f[rt])); C.r[ra] = ea; return true;
    case 983: W32(ea, u32(AsQ(C.f[rt]))); return true;
    case 24: { const int n = int(B & 63); return Log(n > 31 ? 0 : u64(u32(u32(S) << n))); }
    case 536: { const int n = int(B & 63); return Log(n > 31 ? 0 : u64(u32(S) >> n)); }
    case 27: { const int n = int(B & 127); return Log(n > 63 ? 0 : S << n); }
    case 539: { const int n = int(B & 127); return Log(n > 63 ? 0 : S >> n); }
    case 792: { const int n = int(B & 63); const s32 s = s32(S); SetCa(C, s < 0 && (n > 31 || (u32(s) & ((1ull << n) - 1)))); return Log(u64(s64(n > 31 ? s >> 31 : s >> n))); }
    case 824: { const s32 s = s32(S); SetCa(C, s < 0 && (u32(s) & ((1u << rb) - 1))); return Log(u64(s64(s >> rb))); }
    case 794: { const int n = int(B & 127); const s64 s = s64(S); SetCa(C, s < 0 && (n > 63 || (u64(s) & ((1ull << n) - 1)))); return Log(u64(n > 63 ? s >> 63 : s >> n)); }
    case 826: case 827: { const int n = rb | ((w & 2) << 4); const s64 s = s64(S); SetCa(C, s < 0 && n && (u64(s) & ((1ull << n) - 1))); return Log(u64(s >> n)); }
    case 26: { unsigned long i; return Log(_BitScanReverse(&i, u32(S)) ? 31 - i : 32); }
    case 58: { unsigned long i; return Log(_BitScanReverse64(&i, S) ? 63 - i : 64); }
    case 28: return Log(S & B);
    case 60: return Log(S & ~B);
    case 124: return Log(~(S | B));
    case 284: return Log(~(S ^ B));
    case 316: return Log(S ^ B);
    case 412: return Log(S | ~B);
    case 444: return Log(S | B);
    case 476: return Log(~(S & B));
    case 922: return Log(u64(s64(s16(S))));
    case 954: return Log(u64(s64(s8(S))));
    case 986: return Log(u64(s64(s32(S))));
    case 54: case 86: case 246: case 278: case 342: case 374: case 470: case 598: case 822: case 854: case 982: return true;
    case 1014: { const bool b128 = (w >> 21) & 1; const u32 a = ea & (b128 ? ~127u : ~31u); memset(Base + a, 0, b128 ? 128 : 32); return true; }
    case 83: C.r[rt] = 0x8000; return true;
    case 146: case 178: return true;
    case 144: { u32 m = 0; for (int i = 0; i < 8; i++) if ((w >> (12 + i)) & 1) m |= 15u << (4 * i); C.cr = (C.cr & ~m) | (u32(S) & m); return true; }
    case 339: case 371:
    {
        const int n = ra | (rb << 5);
        switch (n)
        {
        case 1: C.r[rt] = C.xer; break;
        case 8: C.r[rt] = C.lr; break;
        case 9: C.r[rt] = C.ctr; break;
        case 268: C.r[rt] = C.tb; break;
        case 269: C.r[rt] = C.tb >> 32; break;
        case 256: C.r[rt] = 0xffffffff; break;
        default: C.r[rt] = 0;
        }
        return true;
    }
    case 467: { const int n = ra | (rb << 5); if (n == 1) C.xer = u32(S); else if (n == 8) C.lr = S; else if (n == 9) C.ctr = S; return true; }
    }
    return false;
}

static bool Fp(Cpu& C, u32 w, bool bSingle)
{
    const int rt = (w >> 21) & 31, ra = (w >> 16) & 31, rb = (w >> 11) & 31, rc = (w >> 6) & 31;
    const double A = C.f[ra], B = C.f[rb], D = C.f[rc];
    auto Put = [&](double x) { C.f[rt] = bSingle ? double(float(x)) : x; return true; };
    switch ((w >> 1) & 31)
    {
    case 18: return Put(A / B);
    case 20: return Put(A - B);
    case 21: return Put(A + B);
    case 22: return Put(std::sqrt(B));
    case 23: if (bSingle) return false; return Put(A >= 0.0 ? D : B);
    case 24: return Put(1.0 / B);
    case 25: return Put(A * D);
    case 26: return Put(1.0 / std::sqrt(B));
    case 28: return Put(std::fma(A, D, -B));
    case 29: return Put(std::fma(A, D, B));
    case 30: return Put(-std::fma(A, D, -B));
    case 31: return Put(-std::fma(A, D, B));
    }
    const int xo = (w >> 1) & 0x3ff;
    if (bSingle) { if (xo == 846) return Put(double(s64(AsQ(B)))); return false; }
    switch (xo)
    {
    case 0: case 32: FCmp(C, rt >> 2, A, B); return true;
    case 12: C.f[rt] = double(float(B)); return true;
    case 14: C.f[rt] = AsD(ToInt32(B, false)); return true;
    case 15: C.f[rt] = AsD(ToInt32(B, true)); return true;
    case 814: C.f[rt] = AsD(ToInt64(B, false)); return true;
    case 815: C.f[rt] = AsD(ToInt64(B, true)); return true;
    case 846: C.f[rt] = double(s64(AsQ(B))); return true;
    case 40: C.f[rt] = AsD(AsQ(B) ^ 0x8000000000000000ull); return true;
    case 72: C.f[rt] = B; return true;
    case 136: C.f[rt] = AsD(AsQ(B) | 0x8000000000000000ull); return true;
    case 264: C.f[rt] = AsD(AsQ(B) & 0x7fffffffffffffffull); return true;
    case 583: C.f[rt] = AsD(C.fpscr); return true;
    case 711: C.fpscr = u32(AsQ(B)); return true;
    case 38: case 70: case 134: case 64: return true;
    }
    return false;
}

static inline s32 Sat(s64 x, s64 lo, s64 hi) { return s32(x < lo ? lo : x > hi ? hi : x); }
static Vec CmpRes(Cpu& C, const bool* r, bool rec)
{
    Vec v; bool all = true, any = false;
    for (int i = 0; i < 4; i++) { v.w[i] = r[i] ? ~0u : 0; all &= r[i]; any |= r[i]; }
    if (rec) SetCrF(C, 6, (all ? 8 : 0) | (any ? 0 : 2));
    return v;
}
static u32 CtSxs(float x, int sh) { const double d = double(x) * double(1ull << sh); if (x != x) return 0; return d >= 2147483647.0 ? 0x7fffffffu : d <= -2147483648.0 ? 0x80000000u : u32(s32(d)); }
static u32 CtUxs(float x, int sh) { const double d = double(x) * double(1ull << sh); if (x != x || d <= 0) return 0; return d >= 4294967295.0 ? 0xffffffffu : u32(d); }
enum VOp { VADDFP, VSUBFP, VMULFP, VMSUM3, VMSUM4, VPKSHSS, VAND, VPKSHUS, VANDC, VPKSWSS, VNOR, VPKSWUS, VOR, VPKUHUM, VXOR, VPKUHUS, VPKUWUM, VSLO, VPKUWUS, VSRO,
           VRLW, VSLW, VSRAW, VSRW, VMAXFP, VMINFP, VMRGHW, VMRGLW };
static Vec Bin(VOp o, const Vec& a, const Vec& b)
{
    Vec d{};
    auto F = [&](auto f) { for (int i = 0; i < 4; i++) d.f[i] = Fz(f(Fz(a.f[i]), Fz(b.f[i]))); };
    auto W = [&](auto f) { for (int i = 0; i < 4; i++) d.w[i] = u32(f(a.w[i], b.w[i])); };
    auto PackH = [&](auto f) { for (int i = 0; i < 8; i++) { SB(d, i, f(GH(a, i))); SB(d, 8 + i, f(GH(b, i))); } };
    auto PackW = [&](auto f) { for (int i = 0; i < 4; i++) { SH(d, i, f(a.w[i])); SH(d, 4 + i, f(b.w[i])); } };
    switch (o)
    {
    case VADDFP: F([](float x, float y) { return x + y; }); break;
    case VSUBFP: F([](float x, float y) { return x - y; }); break;
    case VMULFP: F([](float x, float y) { return x * y; }); break;
    case VMAXFP: F([](float x, float y) { return x > y ? x : y; }); break;
    case VMINFP: F([](float x, float y) { return x < y ? x : y; }); break;
    case VMSUM3: { const float s = float(double(a.f[0]) * b.f[0] + double(a.f[1]) * b.f[1] + double(a.f[2]) * b.f[2]); for (int i = 0; i < 4; i++) d.f[i] = s; break; }
    case VMSUM4: { const float s = float(double(a.f[0]) * b.f[0] + double(a.f[1]) * b.f[1] + double(a.f[2]) * b.f[2] + double(a.f[3]) * b.f[3]); for (int i = 0; i < 4; i++) d.f[i] = s; break; }
    case VAND: W([](u32 x, u32 y) { return x & y; }); break;
    case VANDC: W([](u32 x, u32 y) { return x & ~y; }); break;
    case VNOR: W([](u32 x, u32 y) { return ~(x | y); }); break;
    case VOR: W([](u32 x, u32 y) { return x | y; }); break;
    case VXOR: W([](u32 x, u32 y) { return x ^ y; }); break;
    case VRLW: W([](u32 x, u32 y) { return _rotl(x, int(y & 31)); }); break;
    case VSLW: W([](u32 x, u32 y) { return x << (y & 31); }); break;
    case VSRAW: W([](u32 x, u32 y) { return u32(s32(x) >> (y & 31)); }); break;
    case VSRW: W([](u32 x, u32 y) { return x >> (y & 31); }); break;
    case VPKSHSS: PackH([](u16 x) { return u8(Sat(s16(x), -128, 127)); }); break;
    case VPKSHUS: PackH([](u16 x) { return u8(Sat(s16(x), 0, 255)); }); break;
    case VPKUHUM: PackH([](u16 x) { return u8(x); }); break;
    case VPKUHUS: PackH([](u16 x) { return u8(Sat(x, 0, 255)); }); break;
    case VPKSWSS: PackW([](u32 x) { return u16(Sat(s32(x), -32768, 32767)); }); break;
    case VPKSWUS: PackW([](u32 x) { return u16(Sat(s32(x), 0, 65535)); }); break;
    case VPKUWUM: PackW([](u32 x) { return u16(x); }); break;
    case VPKUWUS: PackW([](u32 x) { return u16(Sat(x, 0, 65535)); }); break;
    case VSLO: { const int n = (b.w[3] >> 3) & 15; for (int i = 0; i < 16; i++) SB(d, i, i + n < 16 ? GB(a, i + n) : 0); break; }
    case VSRO: { const int n = (b.w[3] >> 3) & 15; for (int i = 0; i < 16; i++) SB(d, i, i - n >= 0 ? GB(a, i - n) : 0); break; }
    case VMRGHW: d.w[0] = a.w[0]; d.w[1] = b.w[0]; d.w[2] = a.w[1]; d.w[3] = b.w[1]; break;
    case VMRGLW: d.w[0] = a.w[2]; d.w[1] = b.w[2]; d.w[2] = a.w[3]; d.w[3] = b.w[3]; break;
    }
    return d;
}
static Vec Perm(const Vec& a, const Vec& b, const Vec& c) { Vec d{}; for (int i = 0; i < 16; i++) { const int k = GB(c, i) & 31; SB(d, i, k < 16 ? GB(a, k) : GB(b, k - 16)); } return d; }
static Vec Sldoi(const Vec& a, const Vec& b, int sh) { Vec d{}; for (int i = 0; i < 16; i++) { const int k = i + sh; SB(d, i, k < 16 ? GB(a, k) : GB(b, k - 16)); } return d; }
static Vec Madd(const Vec& a, const Vec& c, const Vec& b) { Vec d; for (int i = 0; i < 4; i++) d.f[i] = Fz(std::fma(Fz(a.f[i]), Fz(c.f[i]), Fz(b.f[i]))); return d; }
static Vec Nmsub(const Vec& a, const Vec& c, const Vec& b) { Vec d; for (int i = 0; i < 4; i++) d.f[i] = Fz(-std::fma(Fz(a.f[i]), Fz(c.f[i]), -Fz(b.f[i]))); return d; }
template <typename T> static Vec Each(const Vec& b, T f) { Vec d; for (int i = 0; i < 4; i++) d.f[i] = f(Fz(b.f[i])); return d; }
static Vec FpCmp(Cpu& C, int kind, const Vec& a, const Vec& b, bool rec)
{
    if (kind == 3)
    {
        Vec v; bool in = true;
        for (int i = 0; i < 4; i++) { const bool le = a.f[i] <= b.f[i], ge = a.f[i] >= -b.f[i]; v.w[i] = (le ? 0 : 0x80000000u) | (ge ? 0 : 0x40000000u); in &= le && ge; }
        if (rec) SetCrF(C, 6, in ? 2 : 0);
        return v;
    }
    bool r[4];
    for (int i = 0; i < 4; i++) r[i] = kind == 0 ? a.f[i] == b.f[i] : kind == 1 ? a.f[i] >= b.f[i] : a.f[i] > b.f[i];
    return CmpRes(C, r, rec);
}

static bool Vmx128(Cpu& C, u32 w)
{
    const int vd = ((w >> 21) & 31) | ((w & 12) << 3), va = ((w >> 16) & 31) | (w & 0x20) | ((w >> 4) & 0x40), vb = ((w >> 11) & 31) | ((w & 3) << 5);
    const int ra = (w >> 16) & 31, rb = (w >> 11) & 31, op = w >> 26, imm = (w >> 16) & 31;
    const u32 ea = u32((ra ? C.r[ra] : 0) + C.r[rb]);
    Vec& D = C.v[vd];
    const Vec A = C.v[va], B = C.v[vb], D0 = D;
    if (op == 4)
    {
        if (w & 0x10) { D = Sldoi(A, B, (w >> 6) & 15); return true; }
        switch (w & 0x7f3)
        {
        case 0x003: { const int sh = ea & 15; for (int i = 0; i < 16; i++) SB(D, i, u8(sh + i)); return true; }
        case 0x043: { const int sh = ea & 15; for (int i = 0; i < 16; i++) SB(D, i, u8(16 - sh + i)); return true; }
        case 0x083: { Vec v{}; v.w[(ea & 15) >> 2] = R32(ea & ~3u); D = v; return true; }
        case 0x0c3: case 0x2c3: D = LoadV(ea); return true;
        case 0x183: W32(ea & ~3u, D.w[(ea & 15) >> 2]); return true;
        case 0x1c3: case 0x3c3: StoreV(ea, D); return true;
        case 0x403: case 0x603: { Vec v{}; const int n = ea & 15; for (int i = 0; i < 16 - n; i++) SB(v, i, Base[ea + i]); D = v; return true; }
        case 0x443: case 0x643: { Vec v{}; const int n = ea & 15; for (int i = 0; i < n; i++) SB(v, 16 - n + i, Base[(ea & ~15u) + i]); D = v; return true; }
        case 0x503: case 0x703: { const int n = ea & 15; for (int i = 0; i < 16 - n; i++) Base[ea + i] = GB(D0, i); return true; }
        case 0x543: case 0x743: { const int n = ea & 15; for (int i = 0; i < n; i++) Base[(ea & ~15u) + i] = GB(D0, 16 - n + i); return true; }
        }
        return false;
    }
    if (op == 5)
    {
        if ((w & 0x210) == 0) { D = Perm(A, B, C.v[(w >> 6) & 7]); return true; }
        switch (w & 0x3d0)
        {
        case 0x010: D = Bin(VADDFP, A, B); return true;
        case 0x050: D = Bin(VSUBFP, A, B); return true;
        case 0x090: D = Bin(VMULFP, A, B); return true;
        case 0x0d0: D = Madd(A, B, D0); return true;
        case 0x110: D = Madd(A, D0, B); return true;
        case 0x150: D = Nmsub(A, B, D0); return true;
        case 0x190: D = Bin(VMSUM3, A, B); return true;
        case 0x1d0: D = Bin(VMSUM4, A, B); return true;
        case 0x200: D = Bin(VPKSHSS, A, B); return true;
        case 0x210: D = Bin(VAND, A, B); return true;
        case 0x240: D = Bin(VPKSHUS, A, B); return true;
        case 0x250: D = Bin(VANDC, A, B); return true;
        case 0x280: D = Bin(VPKSWSS, A, B); return true;
        case 0x290: D = Bin(VNOR, A, B); return true;
        case 0x2c0: D = Bin(VPKSWUS, A, B); return true;
        case 0x2d0: D = Bin(VOR, A, B); return true;
        case 0x300: D = Bin(VPKUHUM, A, B); return true;
        case 0x310: D = Bin(VXOR, A, B); return true;
        case 0x340: D = Bin(VPKUHUS, A, B); return true;
        case 0x350: for (int i = 0; i < 4; i++) D.w[i] = (A.w[i] & ~D0.w[i]) | (B.w[i] & D0.w[i]); return true;
        case 0x380: D = Bin(VPKUWUM, A, B); return true;
        case 0x390: D = Bin(VSLO, A, B); return true;
        case 0x3c0: D = Bin(VPKUWUS, A, B); return true;
        case 0x3d0: D = Bin(VSRO, A, B); return true;
        }
        return false;
    }
    // op 6
    if ((w & 0x630) == 0x210)
    {
        const int p = imm | (((w >> 6) & 7) << 5);
        D.w[0] = B.w[(p >> 6) & 3]; D.w[1] = B.w[(p >> 4) & 3]; D.w[2] = B.w[(p >> 2) & 3]; D.w[3] = B.w[p & 3];
        return true;
    }
    switch (w & 0x7f0)
    {
    case 0x230: for (int i = 0; i < 4; i++) D.w[i] = CtSxs(B.f[i], imm); return true;
    case 0x270: for (int i = 0; i < 4; i++) D.w[i] = CtUxs(B.f[i], imm); return true;
    case 0x2b0: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.s[i]) / double(1ull << imm)); return true;
    case 0x2f0: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.w[i]) / double(1ull << imm)); return true;
    case 0x330: D = Each(B, [](float x) { return std::floor(x); }); return true;
    case 0x370: D = Each(B, [](float x) { return std::nearbyint(x); }); return true;
    case 0x3b0: D = Each(B, [](float x) { return std::ceil(x); }); return true;
    case 0x3f0: D = Each(B, [](float x) { return std::trunc(x); }); return true;
    case 0x630: D = Each(B, [](float x) { return 1.f / x; }); return true;
    case 0x670: D = Each(B, [](float x) { return 1.f / std::sqrt(x); }); return true;
    case 0x6b0: D = Each(B, [](float x) { return std::exp2(x); }); return true;
    case 0x6f0: D = Each(B, [](float x) { return std::log2(x); }); return true;
    case 0x730: { const u32 x = B.w[imm & 3]; for (int i = 0; i < 4; i++) D.w[i] = x; return true; }
    case 0x770: { const s32 x = imm & 16 ? imm - 32 : imm; for (int i = 0; i < 4; i++) D.s[i] = x; return true; }
    case 0x7f0:
        if ((imm >> 2) == 0) { const u32 x = B.w[3]; D.w[0] = 0x3f800000u | (x >> 16 & 0xff); D.w[1] = 0x3f800000u | (x >> 8 & 0xff); D.w[2] = 0x3f800000u | (x & 0xff); D.w[3] = 0x3f800000u | (x >> 24); return true; }   // colour: 1.0 + byte (used as a quick 1.0)
        if ((imm >> 2) == 1) { D.w[0] = u32(0x40400000 + s32(s16(B.w[3] >> 16))); D.w[1] = u32(0x40400000 + s32(s16(B.w[3]))); D.f[2] = 0.f; D.f[3] = 1.f; return true; }
        if ((imm >> 2) == 4)
        {
            D.w[0] = u32(0x40400000 + s32(s16(B.w[2] >> 16))); D.w[1] = u32(0x40400000 + s32(s16(B.w[2])));
            D.w[2] = u32(0x40400000 + s32(s16(B.w[3] >> 16))); D.w[3] = u32(0x40400000 + s32(s16(B.w[3])));
            return true;
        }
        return false;
    }
    if ((w & 0x730) == 0x710) { const int z = (w >> 6) & 3; for (int i = 0; i < 4; i++) if (imm & (8 >> i)) D.w[i] = B.w[(i + z) & 3]; return true; }
    switch (w & 0x390)
    {
    case 0x000: D = FpCmp(C, 0, A, B, w & 0x40); return true;
    case 0x080: D = FpCmp(C, 1, A, B, w & 0x40); return true;
    case 0x100: D = FpCmp(C, 2, A, B, w & 0x40); return true;
    case 0x180: D = FpCmp(C, 3, A, B, w & 0x40); return true;
    case 0x200: { bool r[4]; for (int i = 0; i < 4; i++) r[i] = A.w[i] == B.w[i]; D = CmpRes(C, r, w & 0x40); return true; }
    }
    switch (w & 0x3d0)
    {
    case 0x050: D = Bin(VRLW, A, B); return true;
    case 0x0d0: D = Bin(VSLW, A, B); return true;
    case 0x150: D = Bin(VSRAW, A, B); return true;
    case 0x1d0: D = Bin(VSRW, A, B); return true;
    case 0x280: D = Bin(VMAXFP, A, B); return true;
    case 0x2c0: D = Bin(VMINFP, A, B); return true;
    case 0x300: D = Bin(VMRGHW, A, B); return true;
    case 0x340: D = Bin(VMRGLW, A, B); return true;
    case 0x380: { Vec d{}; if (va == 0x60) for (int i = 0; i < 4; i++) d.s[i] = s16(GH(B, i)); else for (int i = 0; i < 8; i++) SH(d, i, u16(s16(s8(GB(B, i))))); D = d; return true; }
    case 0x3c0: { Vec d{}; if (va == 0x60) for (int i = 0; i < 4; i++) d.s[i] = s16(GH(B, 4 + i)); else for (int i = 0; i < 8; i++) SH(d, i, u16(s16(s8(GB(B, 8 + i))))); D = d; return true; }
    }
    return false;
}

static bool Vmx(Cpu& C, u32 w)
{
    if ((w >> 26) != 4 || (w & 0x10) || (w & 0x33) == 3) return Vmx128(C, w);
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
        case 42: for (int i = 0; i < 4; i++) D.w[i] = (A.w[i] & ~K.w[i]) | (B.w[i] & K.w[i]); return true;
        case 43: D = Perm(A, B, K); return true;
        case 44: D = Sldoi(A, B, c & 15); return true;
        case 46: D = Madd(A, K, B); return true;
        case 47: D = Nmsub(A, K, B); return true;
        }
        return false;
    }
    auto EB = [&](auto f) { for (int i = 0; i < 16; i++) SB(o, i, u8(f(GB(A, i), GB(B, i)))); D = o; return true; };
    auto EH = [&](auto f) { for (int i = 0; i < 8; i++) SH(o, i, u16(f(GH(A, i), GH(B, i)))); D = o; return true; };
    auto EW = [&](auto f) { for (int i = 0; i < 4; i++) o.w[i] = u32(f(A.w[i], B.w[i])); D = o; return true; };
    if ((w & 7) == 6)                                       // compares
    {
        const bool rec = (w & 0x400) != 0;
        bool all = true, any = false;
        auto T = [&](bool x) { all &= x; any |= x; return x ? ~0u : 0u; };
        auto End = [&] { if (rec) SetCrF(C, 6, (all ? 8 : 0) | (any ? 0 : 2)); return true; };
        switch (w & 0x3ff)
        {
        case 6: EB([&](u8 x, u8 y) { return T(x == y); }); return End();
        case 70: EH([&](u16 x, u16 y) { return T(x == y); }); return End();
        case 134: EW([&](u32 x, u32 y) { return T(x == y); }); return End();
        case 518: EB([&](u8 x, u8 y) { return T(x > y); }); return End();
        case 582: EH([&](u16 x, u16 y) { return T(x > y); }); return End();
        case 646: EW([&](u32 x, u32 y) { return T(x > y); }); return End();
        case 774: EB([&](u8 x, u8 y) { return T(s8(x) > s8(y)); }); return End();
        case 838: EH([&](u16 x, u16 y) { return T(s16(x) > s16(y)); }); return End();
        case 902: EW([&](u32 x, u32 y) { return T(s32(x) > s32(y)); }); return End();
        case 198: D = FpCmp(C, 0, A, B, rec); return true;
        case 454: D = FpCmp(C, 1, A, B, rec); return true;
        case 710: D = FpCmp(C, 2, A, B, rec); return true;
        case 966: D = FpCmp(C, 3, A, B, rec); return true;
        }
        return false;
    }
    switch (w & 0x7ff)
    {
    case 0: return EB([](u8 x, u8 y) { return x + y; });
    case 64: return EH([](u16 x, u16 y) { return x + y; });
    case 128: return EW([](u32 x, u32 y) { return x + y; });
    case 512: return EB([](u8 x, u8 y) { return Sat(x + y, 0, 255); });
    case 576: return EH([](u16 x, u16 y) { return Sat(x + y, 0, 65535); });
    case 640: return EW([](u32 x, u32 y) { const u64 z = u64(x) + y; return z > 0xffffffffull ? 0xffffffffu : u32(z); });
    case 768: return EB([](u8 x, u8 y) { return Sat(s8(x) + s8(y), -128, 127); });
    case 832: return EH([](u16 x, u16 y) { return Sat(s16(x) + s16(y), -32768, 32767); });
    case 896: return EW([](u32 x, u32 y) { return Sat(s64(s32(x)) + s32(y), INT_MIN, INT_MAX); });
    case 1024: return EB([](u8 x, u8 y) { return x - y; });
    case 1088: return EH([](u16 x, u16 y) { return x - y; });
    case 1152: return EW([](u32 x, u32 y) { return x - y; });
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
    case 388: return EW([](u32 x, u32 y) { return x << (y & 31); });
    case 516: return EB([](u8 x, u8 y) { return x >> (y & 7); });
    case 580: return EH([](u16 x, u16 y) { return x >> (y & 15); });
    case 644: return EW([](u32 x, u32 y) { return x >> (y & 31); });
    case 772: return EB([](u8 x, u8 y) { return s8(x) >> (y & 7); });
    case 836: return EH([](u16 x, u16 y) { return s16(x) >> (y & 15); });
    case 900: return EW([](u32 x, u32 y) { return s32(x) >> (y & 31); });
    case 452: { const int n = B.w[3] & 7; if (n) for (int i = 0; i < 4; i++) o.w[i] = (A.w[i] << n) | (i < 3 ? A.w[i + 1] >> (32 - n) : 0); else o = A; D = o; return true; }
    case 708: { const int n = B.w[3] & 7; if (n) for (int i = 0; i < 4; i++) o.w[i] = (A.w[i] >> n) | (i ? A.w[i - 1] << (32 - n) : 0); else o = A; D = o; return true; }
    case 1028: D = Bin(VAND, A, B); return true;
    case 1092: D = Bin(VANDC, A, B); return true;
    case 1156: D = Bin(VOR, A, B); return true;
    case 1220: D = Bin(VXOR, A, B); return true;
    case 1284: D = Bin(VNOR, A, B); return true;
    case 1540: o.w[3] = C.vscr; D = o; return true;
    case 1604: C.vscr = B.w[3]; return true;
    case 8: for (int i = 0; i < 8; i++) SH(o, i, u16(GB(A, 2 * i + 1) * GB(B, 2 * i + 1))); D = o; return true;
    case 520: for (int i = 0; i < 8; i++) SH(o, i, u16(GB(A, 2 * i) * GB(B, 2 * i))); D = o; return true;
    case 72: for (int i = 0; i < 4; i++) o.w[i] = u32(GH(A, 2 * i + 1)) * GH(B, 2 * i + 1); D = o; return true;
    case 584: for (int i = 0; i < 4; i++) o.w[i] = u32(GH(A, 2 * i)) * GH(B, 2 * i); D = o; return true;
    case 328: for (int i = 0; i < 4; i++) o.s[i] = s32(s16(GH(A, 2 * i + 1))) * s16(GH(B, 2 * i + 1)); D = o; return true;
    case 840: for (int i = 0; i < 4; i++) o.s[i] = s32(s16(GH(A, 2 * i))) * s16(GH(B, 2 * i)); D = o; return true;
    case 1036: D = Bin(VSLO, A, B); return true;
    case 1100: D = Bin(VSRO, A, B); return true;
    case 10: D = Bin(VADDFP, A, B); return true;
    case 74: D = Bin(VSUBFP, A, B); return true;
    case 266: D = Each(B, [](float x) { return 1.f / x; }); return true;
    case 330: D = Each(B, [](float x) { return 1.f / std::sqrt(x); }); return true;
    case 394: D = Each(B, [](float x) { return std::exp2(x); }); return true;
    case 458: D = Each(B, [](float x) { return std::log2(x); }); return true;
    case 522: D = Each(B, [](float x) { return std::nearbyint(x); }); return true;
    case 586: D = Each(B, [](float x) { return std::trunc(x); }); return true;
    case 650: D = Each(B, [](float x) { return std::ceil(x); }); return true;
    case 714: D = Each(B, [](float x) { return std::floor(x); }); return true;
    case 778: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.w[i]) / double(1ull << a)); return true;
    case 842: for (int i = 0; i < 4; i++) D.f[i] = float(double(B.s[i]) / double(1ull << a)); return true;
    case 906: for (int i = 0; i < 4; i++) D.w[i] = CtUxs(B.f[i], a); return true;
    case 970: for (int i = 0; i < 4; i++) D.w[i] = CtSxs(B.f[i], a); return true;
    case 1034: D = Bin(VMAXFP, A, B); return true;
    case 1098: D = Bin(VMINFP, A, B); return true;
    case 12: for (int i = 0; i < 8; i++) { SB(o, 2 * i, GB(A, i)); SB(o, 2 * i + 1, GB(B, i)); } D = o; return true;
    case 268: for (int i = 0; i < 8; i++) { SB(o, 2 * i, GB(A, 8 + i)); SB(o, 2 * i + 1, GB(B, 8 + i)); } D = o; return true;
    case 76: for (int i = 0; i < 4; i++) { SH(o, 2 * i, GH(A, i)); SH(o, 2 * i + 1, GH(B, i)); } D = o; return true;
    case 332: for (int i = 0; i < 4; i++) { SH(o, 2 * i, GH(A, 4 + i)); SH(o, 2 * i + 1, GH(B, 4 + i)); } D = o; return true;
    case 140: D = Bin(VMRGHW, A, B); return true;
    case 396: D = Bin(VMRGLW, A, B); return true;
    case 524: for (int i = 0; i < 16; i++) SB(o, i, GB(B, a & 15)); D = o; return true;
    case 588: for (int i = 0; i < 8; i++) SH(o, i, GH(B, a & 7)); D = o; return true;
    case 652: for (int i = 0; i < 4; i++) o.w[i] = B.w[a & 3]; D = o; return true;
    case 780: for (int i = 0; i < 16; i++) SB(o, i, u8(a & 16 ? a - 32 : a)); D = o; return true;
    case 844: for (int i = 0; i < 8; i++) SH(o, i, u16(a & 16 ? a - 32 : a)); D = o; return true;
    case 908: for (int i = 0; i < 4; i++) o.s[i] = a & 16 ? a - 32 : a; D = o; return true;
    case 14: D = Bin(VPKUHUM, A, B); return true;
    case 78: D = Bin(VPKUWUM, A, B); return true;
    case 142: D = Bin(VPKUHUS, A, B); return true;
    case 206: D = Bin(VPKUWUS, A, B); return true;
    case 270: D = Bin(VPKSHUS, A, B); return true;
    case 334: D = Bin(VPKSWUS, A, B); return true;
    case 398: D = Bin(VPKSHSS, A, B); return true;
    case 462: D = Bin(VPKSWSS, A, B); return true;
    case 526: for (int i = 0; i < 8; i++) SH(o, i, u16(s16(s8(GB(B, i))))); D = o; return true;
    case 654: for (int i = 0; i < 8; i++) SH(o, i, u16(s16(s8(GB(B, 8 + i))))); D = o; return true;
    case 590: for (int i = 0; i < 4; i++) o.s[i] = s16(GH(B, i)); D = o; return true;
    case 718: for (int i = 0; i < 4; i++) o.s[i] = s16(GH(B, 4 + i)); D = o; return true;
    }
    return false;
}

static int Guard(Cpu& C, EXCEPTION_POINTERS* E)
{
    if (E->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    C.fault = u32(E->ExceptionRecord->ExceptionInformation[1] - ULONG_PTR(Base));
    return EXCEPTION_EXECUTE_HANDLER;
}
// 0 = returned, 1 = a hook stopped it, 2 = unknown instruction, 3 = unmapped memory, 4 = instruction limit, 5 = system call
API int ppc_run(Cpu* C, u64 Limit)
{
    C->limit = C->count + Limit;
    C->fault = C->badop = C->stop = 0;
    __try { return Loop(*C); }
    __except (Guard(*C, GetExceptionInformation())) { return 3; }
}
API u32 ppc_cpusize() { return u32(sizeof(Cpu)); }
