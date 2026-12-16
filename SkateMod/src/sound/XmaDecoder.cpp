// See XmaDecoder.h (LGPL 2.1 or later; based on FFmpeg's wmaprodec.c).
#include "XmaDecoder.h"
#include "XmaTables.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

struct XmaVlc
{
    struct E { int32_t Sym; int32_t Len; };
    std::vector<E> Fast;                               // by the next 11 bits (Len 0: longer code)
    struct L { uint32_t Code; int Len, Sym; };
    std::vector<L> Long;
    template <typename LenF, typename SymF> void Build(int N, LenF Len, SymF Sym)
    {
        Fast.assign(2048, { 0, 0 });
        uint32_t Code = 0;
        for (int i = 0; i < N; i++)
        {
            const int l = Len(i);
            if (l <= 11) { const uint32_t a = Code >> 21, n = 1u << (11 - l); for (uint32_t k = 0; k < n; k++) Fast[a + k] = { Sym(i), l }; }
            else Long.push_back({ Code, l, Sym(i) });
            Code += 1u << (32 - l);
        }
    }
};

namespace
{
    constexpr float Pi = 3.14159265358979323846f;
    XmaVlc SfVlc, SfRlVlc, CoefVlc[2], Vec4Vlc, Vec2Vlc, Vec1Vlc;
    float Window[3][512];                              // sine windows of 512, 256, 128
    // DCT-IV through a complex FFT of half the size
    struct Dct
    {
        int N = 0; std::vector<float> Cr, Ci, Wr, Wi; std::vector<int> Rev;
        void Init(int n)
        {
            N = n; const int M = n / 2; Cr.resize(M); Ci.resize(M); Wr.resize(M); Wi.resize(M); Rev.resize(M);
            int lg = 0; while ((1 << lg) < M) lg++;
            for (int i = 0; i < M; i++)
            {
                const double a = -3.14159265358979323846 * (8 * i + 1) / (8.0 * n); Cr[i] = float(std::cos(a)); Ci[i] = float(std::sin(a));
                const double b = -2 * 3.14159265358979323846 * i / M; Wr[i] = float(std::cos(b)); Wi[i] = float(std::sin(b));
                int r = 0; for (int k = 0; k < lg; k++) if (i & (1 << k)) r |= 1 << (lg - 1 - k); Rev[i] = r;
            }
        }
        void Run(const float* X, float* Y) const       // Y[k] = sum X[j] cos(pi/N (j+1/2)(k+1/2))
        {
            const int M = N / 2; float Re[256], Im[256];
            for (int i = 0; i < M; i++)
            {
                const float a = X[2 * i], b = X[N - 1 - 2 * i]; const int r = Rev[i];
                Re[r] = a * Cr[i] - b * Ci[i]; Im[r] = a * Ci[i] + b * Cr[i];
            }
            for (int Len = 2; Len <= M; Len <<= 1)
            {
                const int H = Len / 2, S = M / Len;
                for (int i = 0; i < M; i += Len)
                    for (int k = 0; k < H; k++)
                    {
                        const float wr = Wr[k * S], wi = Wi[k * S], xr = Re[i + k + H] * wr - Im[i + k + H] * wi, xi = Re[i + k + H] * wi + Im[i + k + H] * wr;
                        Re[i + k + H] = Re[i + k] - xr; Im[i + k + H] = Im[i + k] - xi; Re[i + k] += xr; Im[i + k] += xi;
                    }
            }
            for (int i = 0; i < M; i++)
            {
                const float a = Re[i] * Cr[i] - Im[i] * Ci[i], b = Re[i] * Ci[i] + Im[i] * Cr[i];
                Y[2 * i] = a; Y[N - 1 - 2 * i] = -b;
            }
        }
    } Dcts[3];
    float Exp10Table[1024];                            // 10^((i - 700) / 20)
    struct Init
    {
        Init()
        {
            SfVlc.Build(HUFF_SCALE_SIZE, [](int i) { return int(scale_table[i][1]); }, [](int i) { return int(scale_table[i][0]) - 60; });
            SfRlVlc.Build(HUFF_SCALE_RL_SIZE, [](int i) { return int(scale_rl_table[i][1]); }, [](int i) { return int(scale_rl_table[i][0]); });
            CoefVlc[0].Build(HUFF_COEF0_SIZE, [](int i) { return int(coef0_lens[i]); }, [](int i) { return int(coef0_syms[i]); });
            CoefVlc[1].Build(HUFF_COEF1_SIZE, [](int i) { return int(coef1_table[i][1]); }, [](int i) { return int(coef1_table[i][0]); });
            Vec4Vlc.Build(HUFF_VEC4_SIZE, [](int i) { return int(vec4_lens[i]); }, [](int i) { return int(vec4_syms[i]) - 1; });
            Vec2Vlc.Build(HUFF_VEC2_SIZE, [](int i) { return int(vec2_table[i][1]); }, [](int i) { return int(vec2_table[i][0]) - 1; });
            Vec1Vlc.Build(HUFF_VEC1_SIZE, [](int i) { return int(vec1_table[i][1]); }, [](int i) { return int(vec1_table[i][0]); });
            for (int t = 0; t < 3; t++)
            {
                const int n = 512 >> t;
                for (int i = 0; i < n; i++) Window[t][i] = std::sin((i + 0.5f) * Pi / (2.f * n));
                Dcts[t].Init(n);
            }
            for (int i = 0; i < 1024; i++) Exp10Table[i] = float(std::pow(10.0, (i - 700) / 20.0));
        }
    };
    const Init& Ready() { static Init I; return I; }
    int Log2(unsigned x) { int n = 0; while (x >>= 1) n++; return n; }
}

uint32_t XmaDecoder::Bits::Peek(int N) const
{
    uint32_t x = 0; const int b = Pos >> 3;
    for (int i = 0; i < 4; i++) x = x << 8 | ((b + i) * 8 < End ? P[b + i] : 0);
    return (x << (Pos & 7)) >> (32 - N);
}
int XmaDecoder::Bits::Vlc(const XmaVlc& T)
{
    const XmaVlc::E& e = T.Fast[Peek(11)];
    if (e.Len) { Pos += e.Len; return e.Sym; }
    const uint32_t x = Peek(24) << 8;
    for (const XmaVlc::L& l : T.Long) if (((x ^ l.Code) >> (32 - l.Len)) == 0) { Pos += l.Len; return l.Sym; }
    Pos = End + 1;
    return 0;
}

void XmaDecoder::Reset(int Channels, int SampleRate)
{
    Ready();
    Ch = std::clamp(Channels, 1, 2); Rate = SampleRate;
    for (Chan& c : C) { c = Chan(); }
    const int R = SampleRate > 44100 ? 48000 : SampleRate > 32000 ? 44100 : SampleRate > 24000 ? 32000 : 24000;
    for (int i = 0; i < 3; i++)
    {
        const int Len = 512 >> i; int Band = 1; Sfb[i][0] = 0;
        for (int x = 0; x < 28 && Sfb[i][Band - 1] < Len; x++)
        {
            const int Off = ((Len * 2 * critical_freq[x]) / R + 2) & ~3;
            if (Off > Sfb[i][Band - 1]) Sfb[i][Band++] = Off;
            if (Off >= Len) break;
        }
        Sfb[i][Band - 1] = Len; NumSfb[i] = Band - 1;
    }
    for (int i = 0; i < 3; i++)
        for (int b = 0; b < NumSfb[i]; b++)
        {
            const int Off = ((Sfb[i][b] + Sfb[i][b + 1] - 1) << i) >> 1;
            for (int x = 0; x < 3; x++) { int v = 0; while (Sfb[x][v + 1] << x < Off) v++; SfMap[i][x][b] = v; }
        }
}

bool XmaDecoder::TileHeader()
{
    int Num[2] = {}, Min = 0, ForSub = Ch; bool Has[2];
    for (int c = 0; c < Ch; c++) C[c].NumSub = 0;
    const bool bFixed = Gb.Get(1);
    do
    {
        for (int c = 0; c < Ch; c++) Has[c] = Num[c] == Min ? (bFixed || ForSub == 1 || Min == 512 - 128 ? true : Gb.Get(1) != 0) : false;
        int Len = 128;
        if (Min != 512 - 128) { int s = 0; if (Gb.Get(1)) s = 1 + int(Gb.Get(1)); Len = 512 >> s; }
        Min += Len;
        for (int c = 0; c < Ch; c++)
        {
            if (Has[c])
            {
                if (C[c].NumSub >= 32) return false;
                C[c].SubLen[C[c].NumSub++] = Len; Num[c] += Len;
                if (Num[c] > 512) return false;
            }
            else if (Num[c] <= Min) { if (Num[c] < Min) { ForSub = 0; Min = Num[c]; } ++ForSub; }
        }
    } while (Min < 512);
    return Gb.Pos <= Gb.End;
}

static uint32_t LargeVal(uint32_t (*Get)(void*, int), void* G) { int n = 8; if (Get(G, 1)) { n += 8; if (Get(G, 1)) { n += 8; if (Get(G, 1)) n += 7; } } return Get(G, n); }

bool XmaDecoder::Coefs(int c)
{
    auto Get = [](void* g, int n) { return static_cast<Bits*>(g)->Get(n); };
    Chan& X = C[c]; float* Co = X.Coef;
    const int T = int(Gb.Get(1)); const XmaVlc& V = CoefVlc[T];
    const uint16_t* Run = T ? coef1_run : coef0_run; const float* Level = T ? coef1_level : coef0_level;
    bool bRl = false; int k = 0, Zeros = 0;
    while ((NumVecSent || !bRl) && k + 3 < X.NumVec)
    {
        float v[4];
        int Idx = Gb.Vlc(Vec4Vlc);
        if (Idx < 0)
            for (int i = 0; i < 4; i += 2)
            {
                Idx = Gb.Vlc(Vec2Vlc);
                if (Idx < 0)
                {
                    uint32_t a = uint32_t(Gb.Vlc(Vec1Vlc)); if (a == HUFF_VEC1_SIZE - 1) a += LargeVal(Get, &Gb);
                    uint32_t b = uint32_t(Gb.Vlc(Vec1Vlc)); if (b == HUFF_VEC1_SIZE - 1) b += LargeVal(Get, &Gb);
                    v[i] = float(a); v[i + 1] = float(b);
                }
                else { v[i] = float(Idx >> 4); v[i + 1] = float(Idx & 15); }
            }
        else { v[0] = float(Idx >> 12); v[1] = float((Idx >> 8) & 15); v[2] = float((Idx >> 4) & 15); v[3] = float(Idx & 15); }
        for (int i = 0; i < 4; i++)
        {
            if (v[i] != 0.f) { Co[k] = Gb.Get(1) ? v[i] : -v[i]; Zeros = 0; }
            else { Co[k] = 0.f; bRl |= ++Zeros > SubLen >> 8; }
            k++;
        }
        if (Gb.Pos > Gb.End) return false;
    }
    if (k < SubLen)
    {
        memset(Co + k, 0, sizeof(float) * size_t(SubLen - k));
        for (; k < SubLen; k++)
        {
            const int Code = Gb.Vlc(V);
            if (Code > 1) { k += Run[Code]; const bool p = Gb.Get(1) != 0; Co[k & (SubLen - 1)] = p ? Level[Code] : -Level[Code]; }
            else if (Code == 1) break;
            else
            {
                const int L = int(LargeVal(Get, &Gb));
                if (Gb.Get(1)) { if (Gb.Get(1)) { if (Gb.Get(1)) return false; k += int(Gb.Get(EscLen)) + 4; } else k += int(Gb.Get(2)) + 1; }
                Co[k & (SubLen - 1)] = float(Gb.Get(1) ? L : -L);
            }
            if (Gb.Pos > Gb.End) return false;
        }
    }
    return true;
}

bool XmaDecoder::ScaleFactors()
{
    for (int i = 0; i < NumCur; i++)
    {
        Chan& X = C[Cur[i]];
        X.Sf = X.Saved[!X.SfIdx];
        if (X.ReuseSf) for (int b = 0; b < Bands; b++) X.Sf[b] = X.Saved[X.SfIdx][SfMap[Tab][X.Table][b]];
        if (!X.Sub || Gb.Get(1))
        {
            if (!X.ReuseSf)
            {
                X.SfStep = int(Gb.Get(2)) + 1; int v = 45 / X.SfStep;
                for (int b = 0; b < Bands; b++) { v += Gb.Vlc(SfVlc); X.Sf[b] = v; }
            }
            else
                for (int b = 0; b < Bands; b++)
                {
                    const int Idx = Gb.Vlc(SfRlVlc); int Skip, v; bool p;
                    if (!Idx) { const uint32_t code = Gb.Get(14); v = int(code >> 6); p = code & 1; Skip = int(code & 0x3f) >> 1; }
                    else if (Idx == 1) break;
                    else { Skip = scale_rl_run[Idx]; v = scale_rl_level[Idx]; p = Gb.Get(1) != 0; }
                    b += Skip; if (b >= Bands) return false;
                    X.Sf[b] += p ? v : -v;
                }
            X.SfIdx = !X.SfIdx; X.Table = Tab; X.ReuseSf = true;
        }
        X.MaxSf = *std::max_element(X.Sf, X.Sf + Bands);
        if (Gb.Pos > Gb.End) return false;
    }
    return true;
}

bool XmaDecoder::Subframe(bool& bLast)
{
    int Off = 512, Len = 512, Total = 512 * Ch;
    for (int c = 0; c < Ch; c++) { C[c].Grouped = false; if (Off > C[c].Done) { Off = C[c].Done; Len = C[c].SubLen[C[c].Sub]; } }
    NumCur = 0;
    for (int c = 0; c < Ch; c++)
    {
        Total -= C[c].Done;
        if (Off == C[c].Done && Len == C[c].SubLen[C[c].Sub]) { Total -= Len; C[c].Done += Len; Cur[NumCur++] = c; }
    }
    bLast = Total == 0;
    Tab = Log2(unsigned(512 / Len)); Bands = NumSfb[Tab]; SubLen = Len; EscLen = Log2(unsigned(Len - 1)) + 1;
    for (int i = 0; i < NumCur; i++) C[Cur[i]].Coef = C[Cur[i]].Out + Off + 256;
    if (Gb.Get(1))
    {
        int Fill = int(Gb.Get(2));
        if (!Fill) { const int l = int(Gb.Get(4)); Fill = int(Gb.Get(l)) + 1; }
        if (Gb.Pos + Fill > Gb.End) return false;
        Gb.Pos += Fill;
    }
    if (Gb.Get(1)) return false;                       // reserved
    // channel transform
    Groups = 0; Transform = false; int GroupCh = 0;
    if (Ch > 1)
    {
        if (Gb.Get(1)) return false;
        Groups = 1; GroupCh = NumCur;
        if (GroupCh == 2) { if (Gb.Get(1)) { if (Gb.Get(1)) return false; } else Transform = true; }
        if (Transform) { if (!Gb.Get(1)) for (int b = 0; b < Bands; b++) TransBand[b] = Gb.Get(1) != 0; else for (int b = 0; b < Bands; b++) TransBand[b] = true; }
    }
    bool bAny = false;
    for (int i = 0; i < NumCur; i++) if ((C[Cur[i]].Transmit = Gb.Get(1) != 0)) bAny = true;
    if (bAny)
    {
        NumVecSent = Gb.Get(1) != 0;
        if (NumVecSent) { const int n = Log2(unsigned((Len + 3) / 4)) + 1; for (int i = 0; i < NumCur; i++) { const int v = int(Gb.Get(n)) << 2; if (v > Len) return false; C[Cur[i]].NumVec = v; } }
        else for (int i = 0; i < NumCur; i++) C[Cur[i]].NumVec = Len;
        int Step = int(Gb.Get(6)); if (Step & 32) Step -= 64;
        int Quant = 90 + Step;
        if (Step == -32 || Step == 31)
        {
            const bool bNeg = Step != 31; int q = 0, s = 0;
            while (Gb.Pos + 5 < Gb.End && (s = int(Gb.Get(5))) == 31) q += 31;
            Quant += bNeg ? -(q + s) : q + s;
        }
        if (NumCur == 1) C[Cur[0]].Quant = Quant;
        else
        {
            const int m = int(Gb.Get(3));
            for (int i = 0; i < NumCur; i++) { Chan& X = C[Cur[i]]; X.Quant = Quant; if (Gb.Get(1)) X.Quant += m ? int(Gb.Get(m)) + 1 : 1; }
        }
        if (!ScaleFactors()) return false;
    }
    for (int i = 0; i < NumCur; i++)
    {
        const int c = Cur[i];
        if (C[c].Transmit && Gb.Pos < Gb.End) { if (!Coefs(c)) return false; }
        else memset(C[c].Coef, 0, sizeof(float) * size_t(Len));
    }
    if (bAny)
    {
        if (Transform)
            for (int b = 0; b < Bands; b++)
            {
                float *L = C[Cur[0]].Coef, *R = C[Cur[1]].Coef; const int e = std::min(Sfb[Tab][b + 1], Len);
                if (TransBand[b]) for (int y = Sfb[Tab][b]; y < e; y++) { const float l = L[y], r = R[y]; L[y] = l - r; R[y] = l + r; }
                else for (int y = Sfb[Tab][b]; y < e; y++) { L[y] *= 181.f / 128.f; R[y] *= 181.f / 128.f; }
            }
        for (int i = 0; i < NumCur; i++)
        {
            Chan& X = C[Cur[i]]; float Tmp[512], Y[512];
            for (int b = 0; b < Bands; b++)
            {
                const int e = std::min(Sfb[Tab][b + 1], Len), Exp = X.Quant - (X.MaxSf - X.Sf[b]) * X.SfStep;
                const float q = Exp10Table[std::clamp(Exp + 700, 0, 1023)];
                for (int y = Sfb[Tab][b]; y < e; y++) Tmp[y] = X.Coef[y] * q;
            }
            Dcts[Tab].Run(Tmp, Y);
            const float s = 2.f / float(Len);          // +-32768 range
            for (int y = 0; y < Len; y++) X.Coef[y] = Y[Len - 1 - y] * s;
        }
    }
    // sine window over the border with the previous block
    for (int i = 0; i < NumCur; i++)
    {
        Chan& X = C[Cur[i]]; int w = X.PrevLen; float* S = X.Coef - (w >> 1);
        if (Len < w) { S += (w - Len) >> 1; w = Len; }
        const float* Win = Window[Log2(unsigned(512 / w))]; const int H = w >> 1;
        for (int a = 0, z = w - 1; a < H; a++, z--)
        {
            const float s0 = S[a], s1 = S[z], wi = Win[a], wj = Win[z];
            S[a] = s0 * wj - s1 * wi; S[z] = s0 * wi + s1 * wj;
        }
        X.PrevLen = Len; ++X.Sub;
    }
    return Gb.Pos <= Gb.End;
}

int XmaDecoder::Frame(const uint8_t* P, int BitOffset, int BitCount, float* Out[2])
{
    Gb.P = P; Gb.Pos = BitOffset; Gb.End = BitOffset + BitCount;
    const int Len = int(Gb.Get(15));
    bool bOk = TileHeader();
    if (bOk)
    {
        if (Ch > 1 && Gb.Get(1)) if (Gb.Get(1)) Gb.Pos += 4 * Ch * Ch;
        Gb.Get(8);                                     // dynamic range value (unused)
        if (Gb.Get(1)) { if (Gb.Get(1)) Gb.Get(10); if (Gb.Get(1)) Gb.Get(10); }
        for (int c = 0; c < Ch; c++) { C[c].Done = 0; C[c].Sub = 0; C[c].ReuseSf = false; }
        for (bool bLast = false; !bLast && bOk; ) bOk = Subframe(bLast);
    }
    for (int c = 0; c < Ch; c++)
    {
        if (bOk) memcpy(Out[c], C[c].Out, sizeof(float) * 512); else memset(Out[c], 0, sizeof(float) * 512);
        memmove(C[c].Out, C[c].Out + 512, sizeof(float) * 256);
    }
    if (!bOk) return -1;
    Gb.Pos = BitOffset + Len - 1;
    return int(Gb.Get(1));
}
