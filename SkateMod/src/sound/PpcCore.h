// Runs Skate 3's own sound program (Xbox 360: PowerPC with the VMX128 vector unit) inside the mod. The mod holds
// none of that program: it is read from the user's own Skate 3 data (see SkateSound.cpp).
//
// The machine has a 4 GB address space of its own (Base + 32-bit address), so the program can never touch the
// game's memory. Instructions are translated once into small records with a direct pointer to their routine;
// Run() then jumps from record to record.
#pragma once
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <intrin.h>
#include <immintrin.h>
#include <stdlib.h>

namespace Ppc
{
    using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using u64 = uint64_t;
    using s8 = int8_t; using s16 = int16_t; using s32 = int32_t; using s64 = int64_t;

    union Vec { u32 w[4]; float f[4]; s32 s[4]; __m128 m; __m128i i; };     // element 0 = first in the machine's memory

    struct Op;
    struct Cpu;
    using Fn = void (*)(const Op*, Cpu*, u8*);
    // One instruction: registers, and an immediate or a jump distance (in records).
    struct Op
    {
        Fn F;
        u8 d, a, b, c;
        union { s32 Imm; u32 U; struct { s16 Lo, Hi; }; };
    };
    static_assert(sizeof(Op) == 16);

    struct alignas(16) Cpu
    {
        u64 r[34];          // r[32] is always 0: "no base register" of an address
        double f[32];
        Vec v[128];
        u64 lr, ctr;
        u8  cr[8];          // condition fields, 8 = less, 4 = greater, 2 = equal
        u32 ca;             // carry, 0 or 1
        u32 vscr, fpscr;
        u32 Stop;           // why Run() ended (see Result)
        u32 pc, BadOp, Fault;
        s64 Budget;         // calls and backward jumps left before Run() gives up
        u64 Tb;             // the machine's clock
        const Op* Ops;      // records of the program's code
        class Machine* M;
    };

    enum class Result : u32 { Returned, BadInstruction, BadMemory, TooLong, Stopped };

    // A system function of the console: reads its arguments from C.r[3..], returns r3.
    using Native = u64 (*)(Cpu& C, class Machine& M, u32 Arg);
    // A faster version of one of the program's functions; false: not for this case, run the original.
    using FastFn = bool (*)(Cpu& C, u8* Base);

    class Machine
    {
    public:
        static constexpr u32 Text = 0x82370000, TextSize = 0x00c034d4;     // the program's code
        static constexpr u32 Return = 0xFFFF0000;                         // return address of our own calls

        ~Machine() { Close(); }
        bool Open();                                 // reserves the address space
        void Close();
        bool Commit(u32 Address, u32 Size);          // makes a range usable (zeroed)
        void Allow(u32 Address, u32 Size);           // ... or lets it become usable when the program first touches it
        bool Touch(u32 Address);                     // makes the 64 KB around an allowed address usable
        void Clear();                                // all usable memory and the registers to zero, as after Open

        // Before the code at Address is first run:
        void Hook(u32 Address, Native F, u32 Arg = 0);          // replaces the function there
        void Fast(u32 Address, FastFn F);                       // runs F instead when it can (the function must start with a plain instruction)
        void Stub(u32 Address, u32 Value);                      // a function outside the code that returns Value

        // Calls a function with r3.. = Args and f1; the result is C.r[3]. Never throws; a fault ends the call.
        Result Call(u32 Address, std::initializer_list<u32> Args = {}, double F1 = 0.0);

        u8  R8(u32 A) const { return Base[A]; }
        u16 R16(u32 A) const { return _byteswap_ushort(*reinterpret_cast<const u16*>(Base + A)); }
        u32 R32(u32 A) const { return _byteswap_ulong(*reinterpret_cast<const u32*>(Base + A)); }
        float RF(u32 A) const { const u32 x = R32(A); float f; memcpy(&f, &x, 4); return f; }
        void W8(u32 A, u8 X) { Base[A] = X; }
        void W16(u32 A, u16 X) { *reinterpret_cast<u16*>(Base + A) = _byteswap_ushort(X); }
        void W32(u32 A, u32 X) { *reinterpret_cast<u32*>(Base + A) = _byteswap_ulong(X); }
        void WF(u32 A, float X) { u32 x; memcpy(&x, &X, 4); W32(A, x); }

        u8* Base = nullptr;
        Cpu C{};
        u32 StackTop = 0, ThreadBlock = 0;           // r1 and r13 of our calls
        void* Owner = nullptr;                       // for the Native functions
        u32 Touched = 0;                             // how often memory was first used while running

        // for the instruction routines
        const Op* Find(u32 Address);                 // the record of a code address; null: outside the code
        const Op* Outside(u32 Address);              // Stub: sets r3 and gives the record of the return address
        static void Decode(const Op* O, Cpu* C, u8* Base);

    private:
        struct HookEntry { u32 Address; Native F; u32 Arg; FastFn Fast; };
        static constexpr u32 MaxFast = 32; u32 FastUsed = 0;    // copies of the replaced first instructions, behind the code's records
        Op* Ops = nullptr;
        HookEntry* Hooks = nullptr; int HookCount = 0, HookMax = 0;
        struct StubEntry { u32 Address, Value; };
        StubEntry* Stubs = nullptr; int StubCount = 0, StubMax = 0;
        struct Range { u32 Address, Size; } Ranges[8] = {}; int RangeCount = 0;
        void Translate(Op& O, u32 Address);
        static void HookOp(const Op* O, Cpu* C, u8* Base);
        static void FastOp(const Op* O, Cpu* C, u8* Base);
        Result Run(const Op* O);
        friend struct Translator;
    };
}
