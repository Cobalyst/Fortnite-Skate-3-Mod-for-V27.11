// The console's sound decoder chip as the sound program sees it: 64-byte context blocks, driven by the system
// functions XMACreateContext ... XMAGetOutputBufferWriteOffset. A context decodes as soon as it is switched on and has
// input and room in its output ring.
#pragma once
#include "XmaDecoder.h"
#include <cmath>
#include <cstring>
#include <stdlib.h>
#include <vector>

class XmaContexts
{
public:
    uint8_t* Mem = nullptr;                            // the machine's memory
    uint32_t Block = 0;                                // address of the context blocks

    void Reset(uint8_t* Memory, uint32_t BlockAddress, uint32_t Created)
    {
        Mem = Memory; Block = BlockAddress; C.clear(); C.reserve(Max); C.resize(Created < Max ? Created : Max);
    }
    uint64_t Broken() const { uint64_t n = 0; for (const Ctx& X : C) n += X.Broken; return n; }
    int Running() const { int n = 0; for (const Ctx& X : C) n += X.bOn; return n; }

    // Fn: 0 create, 1 release, 2 initialize, 3 enable, 4 disable, 5/6 set input buffer 0/1, 7/8 input buffer 0/1 valid,
    // 9/10 is input buffer 0/1 valid, 11 set read offset, 12 output buffer valid, 13 is it, 14/15 set/get output read offset,
    // 16 get output write offset. A, B, N = r3..r5; returns r3.
    uint32_t Call(int Fn, uint32_t A, uint32_t B, uint32_t N)
    {
        if (Fn == 0)
        {
            if (C.size() >= Max) return 0x80070008;
            C.emplace_back(); const uint32_t v = _byteswap_ulong(Block + uint32_t(C.size() - 1) * 64); memcpy(Mem + A, &v, 4); return 0;
        }
        const uint32_t i = (A - Block) / 64;
        if (A < Block || i >= C.size()) return 0;
        Ctx& X = C[i];
        switch (Fn)
        {
        case 1: X.bOn = false; return 0;
        case 2: Init(X, B); return 0;
        case 3: X.bOn = true; while (X.bOn && One(X)) {} return 0;
        case 4: X.bOn = false; return 0;
        case 5: case 6: X.In[Fn - 5] = B; X.Packets[Fn - 5] = N; return 0;
        case 7: case 8: X.bIn[Fn - 7] = true; return 0;
        case 9: case 10: return X.bIn[Fn - 9];
        case 11: X.Read = B; return 0;
        case 12: X.bOut = true; return 0;
        case 13: return X.bOut;
        case 14: X.R = B; return 0;
        case 15: return X.R;
        case 16: return X.W;
        }
        return 0;
    }

private:
    static constexpr size_t Max = 320;
    struct Ctx
    {
        bool bOn = false, bIn[2] = {}, bOut = false;
        uint32_t In[2] = {}, Packets[2] = {}, Read = 32, Out = 0, Blocks = 0, W = 0, R = 0;     // Read in bits, W/R in 256-byte blocks
        int Cur = 0, Ch = 1;
        uint64_t Broken = 0;
        XmaDecoder D;
    };
    std::vector<Ctx> C;
    struct Pos { int Cur; uint32_t Bit; };

    uint32_t U32(uint32_t A) const { uint32_t x; memcpy(&x, Mem + A, 4); return _byteswap_ulong(x); }

    void Init(Ctx& X, uint32_t P)                      // XMA_CONTEXT_INIT
    {
        static const int Rates[4] = { 24000, 32000, 44100, 48000 };
        auto V = [&](int i) { return U32(P + 4u * uint32_t(i)); };
        X.In[0] = V(0); X.Packets[0] = V(1); X.In[1] = V(2); X.Packets[1] = V(3); X.Read = V(4) ? V(4) : 32; X.Out = V(5); X.Blocks = V(6);
        X.Ch = V(9) >= 1 ? 2 : 1;
        X.bIn[0] = X.bIn[1] = false; X.Cur = 0; X.W = X.R = 0; X.bOut = false;
        X.D.Reset(X.Ch, Rates[V(10) & 3]);
    }
    bool Packet(const Ctx& X, Pos& P) const            // moves on to a valid packet when P is at a packet's end; false: no input there
    {
        while (true)
        {
            if (!X.bIn[P.Cur]) return false;
            if (P.Bit < X.Packets[P.Cur] * 16384u) return true;
            P.Bit -= X.Packets[P.Cur] * 16384u; P.Cur ^= 1;
            if (P.Cur == X.Cur) return false;          // both buffers used up
        }
    }
    // Copies N bits from P on (packet headers left out) to Dst.
    bool Gather(const Ctx& X, Pos& P, uint8_t* Dst, int N) const
    {
        int D = 0;
        while (N > 0)
        {
            if (!(P.Bit & 16383)) { if (!Packet(X, P)) return false; if (!(P.Bit & 16383)) P.Bit += 32; }
            if (!Packet(X, P)) return false;
            const int Left = 16384 - int(P.Bit & 16383), n = N < Left ? N : Left;
            const uint8_t* S = Mem + X.In[P.Cur];
            for (int i = 0; i < n; )
            {
                const int so = int(P.Bit & 7), dof = D & 7; int k = 8 - (so > dof ? so : dof); if (k > n - i) k = n - i;
                const uint8_t v = uint8_t((S[P.Bit >> 3] >> (8 - so - k)) & ((1 << k) - 1));
                if (!dof) Dst[D >> 3] = 0;
                Dst[D >> 3] |= uint8_t(v << (8 - dof - k));
                P.Bit += uint32_t(k); D += k; i += k;
            }
            N -= n;
        }
        return true;
    }
    void Drop(Ctx& X, const Pos& P)                    // the input before P is used up
    {
        while (X.Cur != P.Cur) { X.bIn[X.Cur] = false; X.Cur ^= 1; }
        X.Read = P.Bit;
    }
    bool One(Ctx& X)                                   // one frame; false: no input or no room
    {
        const uint32_t Need = uint32_t(4 * X.Ch);
        if (!X.bOut || X.Blocks < Need) return false;
        const uint32_t Free = X.W == X.R ? X.Blocks : (X.R + X.Blocks - X.W) % X.Blocks;
        if (Free < Need) return false;
        Pos P{ X.Cur, X.Read };
        for (int Guard = 0; ; Guard++)                 // past the rest of a packet behind its last frame, and packets in which no frame starts
        {
            if (!Packet(X, P)) { if (P.Cur != X.Cur || !X.bIn[X.Cur]) Drop(X, P); return false; }
            if ((P.Bit & 16383) == 0)
            {
                const uint32_t H = U32(X.In[P.Cur] + (P.Bit >> 3)), Off = (H >> 11) & 0x7fff;
                if (Off >= 16352 || Guard > 64) { P.Bit += 16384; continue; }
                P.Bit += 32 + Off;
            }
            break;
        }
        uint8_t Buf[4200];
        Pos Q = P; if (!Gather(X, Q, Buf, 15)) return false;
        const int Len = (Buf[0] << 8 | Buf[1]) >> 1;
        if (Len < 16) { P.Bit = (P.Bit & ~16383u) + 16384; Drop(X, P); return true; }       // no frame here: next packet
        Q = P; if (!Gather(X, Q, Buf, Len)) return false;
        float F[2][512]; float* O[2] = { F[0], F[1] };
        const int More = X.D.Frame(Buf, 0, Len, O);
        if (More < 0) X.Broken++;
        uint32_t a = X.W * 256; const uint32_t End = X.Blocks * 256;
        for (int i = 0; i < 512; i++)
            for (int c = 0; c < X.Ch; c++)
            {
                const float f = F[c][i]; const int v = f >= 32767.f ? 32767 : f <= -32768.f ? -32768 : int(std::lrintf(f));
                if (a >= End) a -= End;
                Mem[X.Out + a] = uint8_t(v >> 8); Mem[X.Out + a + 1] = uint8_t(v); a += 2;
            }
        X.W = (X.W + Need) % X.Blocks;
        if (X.W == X.R) X.bOut = false;                // full
        if (Q.Cur != P.Cur || (Q.Bit - 1) >> 14 != P.Bit >> 14)
        {                                              // ended in another packet: that one's header says where the next frame starts (or that none does)
            const uint32_t At = (Q.Bit - 1) & ~16383u, Off = (U32(X.In[Q.Cur] + (At >> 3)) >> 11) & 0x7fff;
            Q.Bit = Off >= 16352 ? At + 16384 : At + 32 + Off;
        }
        else if (More <= 0) Q.Bit = (P.Bit & ~16383u) + 16384;      // last frame that starts in this packet: the rest is empty
        Drop(X, Q);
        return true;
    }
};
