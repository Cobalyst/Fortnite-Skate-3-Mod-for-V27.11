// XMA frame decoder (the console's sound decoder chip, in software).
// Based on FFmpeg's wmaprodec.c / wma.c / wmaprodata.h
//   Copyright (c) 2007 Baptiste Coudurier, Benjamin Larsson, Ulion
//   Copyright (c) 2008 - 2009 Sascha Sommer, Copyright (c) 2002-2007 The FFmpeg Project
// This file is free software under the GNU Lesser General Public License, version 2.1 or later
// (see https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html).
#pragma once
#include <cstdint>

class XmaDecoder
{
public:
    void Reset(int Channels, int SampleRate);          // new stream / new position: no history
    // Decodes one frame: Bits = the frame's bits (starting with its 15-bit length), BitCount of them.
    // Writes 512 samples per channel (+-32768 range, not clamped). Returns -1 on a broken frame,
    // else the frame's last bit (1: another frame follows in this packet).
    int Frame(const uint8_t* Bits, int BitOffset, int BitCount, float* Out[2]);
    int Channels() const { return Ch; }

private:
    struct Chan
    {
        int PrevLen = 512, NumSub = 0, Sub = 0, Done = 0;
        int SubLen[32] = {};
        bool Grouped = false, Transmit = false, ReuseSf = false;
        int Quant = 0, SfStep = 0, MaxSf = 0, SfIdx = 0, Table = 0, NumVec = 0;
        int Saved[2][29] = {};
        int* Sf = nullptr;
        float* Coef = nullptr;
        alignas(32) float Out[512 + 256 + 64] = {};
    };
    struct Bits
    {
        const uint8_t* P = nullptr; int Pos = 0, End = 0;
        uint32_t Peek(int N) const;                    // up to 25 bits, zero beyond the end
        uint32_t Get(int N) { if (!N) return 0; if (N > 24) { const uint32_t H = Get(N - 16); return H << 16 | Get(16); } const uint32_t X = Peek(N); Pos += N; return X; }
        int Vlc(const struct XmaVlc& T);
    } Gb;
    int Ch = 1, Rate = 48000, NumSfb[3] = {}, Sfb[3][30] = {}, SfMap[3][3][29] = {};
    Chan C[2];
    int SubLen = 0, NumCur = 0, Cur[2] = {}, Bands = 0, Tab = 0, EscLen = 0;
    bool NumVecSent = false, Transform = false, TransBand[29] = {};
    int Groups = 0;
    bool TileHeader();
    bool Subframe(bool& bLast);
    bool Coefs(int c);
    bool ScaleFactors();
};
