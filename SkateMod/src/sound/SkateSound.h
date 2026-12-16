// Skate 3's own skateboard sound program, fed with the skate engine's numbers: which sample plays when, its volume,
// pitch, filters, surfaces, mixing groups - everything is decided by the original code, not by the mod.
//
// Per 60 Hz physics tick the program's audio filler reads the skater's physics output blocks; every second tick its
// record filler and its sound update run (the game's 30 frames per second); its mixer makes 256 samples at a time.
// All calls come from one thread.
#pragma once
#include "PpcCore.h"
#include "XmaContexts.h"
#include <string>
#include <vector>

struct SkSoundSlot;

namespace SkateSound
{
    constexpr int BlockSamples = 256, Channels = 6;        // left, right, centre, bass, rear left, rear right; 48 kHz
    constexpr int RecordSize = 0x220;                      // what the sound update reads of the skater

    class Player
    {
    public:
        Player() = default;
        Player(const Player&) = delete;
        ~Player() { Machine.Close(); }

        static bool CanRun();                              // the computer has AVX2
        bool Open(const wchar_t* File);                    // the saved start state; slow (disk). false: see Error()
        bool Restart();                                    // the start state again, from memory (about 10 ms)
        bool IsOpen() const { return bOpen; }
        const std::string& Error() const { return Why; }

        // One physics tick. Slots say where each value belongs (the skate engine's sk_sound_layout). true: the program
        // has also run its sound update, so 1/30 s of sound is ready to be mixed. A failure closes the player.
        bool Tick(const SkSoundSlot* Slots, const uint32_t* Values, uint32_t Count);
        const uint8_t* Made() const { return Last; }       // the record the last Tick handed to the sound update,
        bool Meat() const { return bMeat; }                // and whether that was in a Hall of Meat bail
        bool Frame(const uint8_t* Record, float Multiplier, bool bHallOfMeat);   // a sound update with a record kept from before, instead of two ticks
        bool Settle();                                     // joining in the middle: what the multiplier slowly changes is done
        // Where the sounds are heard from, in skate space; rows right, up, forward, position.
        void Listener(const float Rows[4][3]);
        bool Mix(float* Out);                              // BlockSamples x Channels, +-1

        const XmaContexts& Decoder() const { return Xma; }
        int UnknownCalls() const { return Unknown; }

        Ppc::Machine Machine;                              // public for the offline tests

    private:
        bool bOpen = false;
        std::string Why;
        std::vector<uint32_t> Pages;                       // the start state's memory: addresses of its 4 KB pages, and what they hold
        std::vector<uint8_t> Start;
        uint32_t StartTls[64] = {};
        XmaContexts Xma;
        struct
        {
            uint32_t XmaBlock, Contexts, StackTop, ThreadBlock, HeapTop, PhysTop, Fpscr, Vscr, Ticks,
                Bundles, BundleSize, BundleCount, Filler, Table, Player, Record, Camera, AudioSystem, System, Dac,
                FillAudio, FillRecord, Update, MixBegin, MixBlock, Ear;
        } W{};
        struct File { std::string Name; std::vector<uint8_t> Data; };
        std::vector<File> Files;                           // sound files the program asks for while running
        struct Request { uint32_t Handle, Address, Size; };
        std::vector<Request> Requests;
        uint32_t Tls[64] = {}, HeapTop = 0;
        uint64_t Samples = 0;
        uint32_t TickCount = 0, Latched = 0, PopStrength = 0, Updates = 0;
        int Unknown = 0;
        uint8_t Last[RecordSize] = {};
        bool bMeat = false;

        bool Run(uint32_t Function, std::initializer_list<uint32_t> Args, double F1 = 0.0);
        void Level(float Multiplier, bool bHallOfMeat);
        bool Update();
        bool Fail(const char* Text);
        static uint64_t System(Ppc::Cpu& C, Ppc::Machine& M, uint32_t Kind);
    };
}
