// Unpacks the LZX stream inside an Xbox 360 program (default.xex, "normal" compression), for the setup
// (setup/lib/xex.py). LZX as in Microsoft's cabinet files: blocks of Huffman codes over a sliding window, the bits
// in 16-bit little-endian words, the bit stream aligned to a word after every 32 KB of output.
#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
    constexpr int Frame = 32768, MaxCode = 16;

    struct Bits
    {
        const uint8_t* P; const uint8_t* End;
        uint32_t Buf = 0; int Left = 0; bool bOver = false;
        void Need(int N)
        {
            while (Left < N)
            {
                uint32_t W = 0;
                if (End - P >= 2) W = uint32_t(P[0] | P[1] << 8); else if (P > End) bOver = true;
                P += 2; Buf |= W << (16 - Left); Left += 16;
            }
        }
        uint32_t Peek(int N) { Need(N); return Buf >> (32 - N); }
        void Skip(int N) { Buf = N < 32 ? Buf << N : 0; Left -= N; }
        uint32_t Get(int N) { if (!N) return 0; if (N > 16) { const uint32_t H = Get(N - 16); return H << 16 | Get(16); } const uint32_t V = Peek(N); Skip(N); return V; }
    };

    // Canonical Huffman code, decoded by the next 16 bits.
    struct Tree
    {
        std::vector<uint8_t> Len; std::vector<uint16_t> Sym; std::vector<uint8_t> Used; bool bEmpty = true;
        explicit Tree(int N) : Len(size_t(N), 0) {}
        bool Build()
        {
            Sym.assign(65536, 0); Used.assign(65536, 0);
            uint32_t At = 0;
            for (int L = 1; L <= MaxCode; L++)
                for (size_t s = 0; s < Len.size(); s++)
                    if (Len[s] == L)
                    {
                        const uint32_t n = 1u << (16 - L);
                        if (At + n > 65536) return false;
                        for (uint32_t k = 0; k < n; k++) { Sym[At + k] = uint16_t(s); Used[At + k] = uint8_t(L); }
                        At += n;
                    }
            bEmpty = At == 0;
            return bEmpty || At == 65536;
        }
        int Next(Bits& B) const { const uint32_t v = B.Peek(16); if (!Used[v]) return -1; B.Skip(Used[v]); return Sym[v]; }
    };

    // The code lengths [From, To) of a tree, written as differences to the lengths of the block before.
    bool ReadLengths(Bits& B, Tree& T, int From, int To)
    {
        Tree Pre(20);
        for (uint8_t& L : Pre.Len) L = uint8_t(B.Get(4));
        if (!Pre.Build()) return false;
        for (int i = From; i < To;)
        {
            const int z = Pre.Next(B);
            if (z < 0) return false;
            int n = 1, v = 0;
            if (z == 17) n = int(B.Get(4)) + 4;
            else if (z == 18) n = int(B.Get(5)) + 20;
            else
            {
                int d = z;
                if (z == 19) { n = int(B.Get(1)) + 4; d = Pre.Next(B); if (d < 0 || d > 16) return false; }
                v = T.Len[size_t(i)] - d; if (v < 0) v += 17;
            }
            while (n-- > 0 && i < To) T.Len[size_t(i++)] = uint8_t(v);
        }
        return true;
    }
}

// Returns the number of bytes unpacked; less than OutSize: the stream is broken.
extern "C" __declspec(dllexport) uint32_t lzx_unpack(const uint8_t* In, uint32_t InSize, int WindowBits, uint8_t* Out, uint32_t OutSize)
{
    static const int SlotsOf[] = { 30, 32, 34, 36, 38, 42, 50 };          // for windows of 2^15 ... 2^21 bytes
    if (WindowBits < 15 || WindowBits > 21) return 0;
    const int Slots = SlotsOf[WindowBits - 15];
    int Extra[50]; uint32_t First[50];
    for (int i = 0, n = 0; i < 50; i++) { Extra[i] = i < 4 ? 0 : n < 17 ? n = i / 2 - 1 : 17; if (Extra[i] > 17) Extra[i] = 17; }
    First[0] = 0; for (int i = 1; i < 50; i++) First[i] = First[i - 1] + (1u << Extra[i - 1]);

    Bits B{ In, In + InSize };
    Tree Main(256 + Slots * 8), Length(249), Aligned(8);
    uint32_t R0 = 1, R1 = 1, R2 = 1, At = 0, Left = 0, NextFrame = Frame;
    int Type = 0; bool bOddBlock = false;
    if (B.Get(1)) return 0;                                               // x86 call translation: never used for PowerPC programs
    while (At < OutSize && !B.bOver)
    {
        if (!Left)
        {
            if (Type == 3 && bOddBlock) B.P++;                            // an uncompressed block is padded to a word
            Type = int(B.Get(3)); Left = B.Get(16) << 8; Left |= B.Get(8); bOddBlock = Left & 1;
            if (Type == 1 || Type == 2)
            {
                if (Type == 2) { for (uint8_t& L : Aligned.Len) L = uint8_t(B.Get(3)); if (!Aligned.Build()) return At; }
                if (!ReadLengths(B, Main, 0, 256) || !ReadLengths(B, Main, 256, int(Main.Len.size())) || !Main.Build()) return At;
                if (!ReadLengths(B, Length, 0, 249) || !Length.Build()) return At;
            }
            else if (Type == 3)
            {
                if (!B.Left) B.Need(16);                                  // 1 to 16 bits are skipped, up to the next word
                B.Buf = 0; B.Left = 0;
                if (B.End - B.P < 12) return At;
                memcpy(&R0, B.P, 4); memcpy(&R1, B.P + 4, 4); memcpy(&R2, B.P + 8, 4); B.P += 12;
            }
            else return At;
        }
        if (Type == 3)
        {
            uint32_t n = Left; if (n > OutSize - At) n = OutSize - At; if (n > NextFrame - At) n = NextFrame - At;
            if (uint32_t(B.End - B.P) < n) return At;
            memcpy(Out + At, B.P, n); B.P += n; At += n; Left -= n;
            if (At == NextFrame) NextFrame += Frame;
            continue;
        }
        const int m = Main.Next(B);
        if (m < 0) return At;
        if (m < 256) { Out[At++] = uint8_t(m); Left--; }
        else
        {
            int n = (m - 256) & 7; const int Slot = (m - 256) >> 3;
            if (n == 7) { const int l = Length.bEmpty ? -1 : Length.Next(B); if (l < 0) return At; n += l; }
            n += 2;
            uint32_t d;
            if (Slot == 0) d = R0;
            else if (Slot == 1) { d = R1; R1 = R0; R0 = d; }
            else if (Slot == 2) { d = R2; R2 = R0; R0 = d; }
            else
            {
                const int x = Extra[Slot];
                d = First[Slot] - 2;
                if (Type == 2 && x >= 3) { d += B.Get(x - 3) << 3; const int a = Aligned.Next(B); if (a < 0) return At; d += uint32_t(a); }
                else d += B.Get(x);
                R2 = R1; R1 = R0; R0 = d;
            }
            if (d > At || uint32_t(n) > Left || uint32_t(n) > OutSize - At) return At;
            for (int i = 0; i < n; i++, At++) Out[At] = Out[At - d];      // (may overlap itself)
            Left -= uint32_t(n);
        }
        if (At >= NextFrame) { NextFrame += Frame; if (B.Left & 15) B.Skip(B.Left & 15); }
    }
    return At;
}
