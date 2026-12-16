"""Makes skate-data\\sounds\\engine\\skate_sound.bin: Skate 3's own sound program, started and ready to play.

In the game the mod runs the original sound program (SkateMod/src/sound). That program is part of Skate 3, so it is
not part of the mod: this step takes it from the player's own default.xex, starts it once with the player's own sound
files the way Skate 3 does when it boots, and saves its memory in that state. ppcemu.dll (setup/native) runs the
program's functions; this module stands in for the console's system functions and for the rest of the game.

    python sound_program.py <Skate 3 folder> <output file>
"""
import ctypes as C
import hashlib
import os
import struct
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bigfile  # noqa: E402
import refpack  # noqa: E402
import xex  # noqa: E402

# The program all addresses below belong to: Skate 3 for Xbox 360 (USA, Europe), as on the disc.
PROGRAM_SHA256 = 'ce1e3ae512ee08bb716529be671ee112c664414ce9541f14b84f5e5791f13f42'

BLR, BCTR = 0x4e800020, 0x4e800420      # the instructions "return" and "jump to the count register"
RETURN = 0xFFFF0000         # return address of a call from here

# The console's system functions that are answered here, by library (0 xam, 1 xboxkrnl) and number. The others return 0.
SYSTEM = {
    0: {971: 'XGetAVPack', 972: 'XGetGameRegion', 973: 'XGetLanguage'},
    1: {13: 'ExCreateThread', 77: 'KeAcquireSpinLockAtRaisedIrql', 95: 'KeEnterCriticalRegion',
        102: 'KeGetCurrentProcessType', 125: 'KeLeaveCriticalRegion', 131: 'KeQueryPerformanceFrequency',
        132: 'KeQuerySystemTime', 137: 'KeReleaseSpinLockFromRaisedIrql', 143: 'KeResetEvent', 157: 'KeSetEvent',
        176: 'KeWaitForSingleObject', 177: 'KfAcquireSpinLock', 180: 'KfReleaseSpinLock',
        186: 'MmAllocatePhysicalMemoryEx', 189: 'MmFreePhysicalMemory', 190: 'MmGetPhysicalAddress',
        198: 'MmQueryStatistics', 204: 'NtAllocateVirtualMemory', 209: 'NtCreateEvent', 212: 'NtCreateMutant',
        213: 'NtCreateSemaphore', 215: 'NtCreateTimer', 242: 'NtReleaseMutant', 253: 'NtWaitForSingleObjectEx',
        272: 'ObReferenceObjectByHandle', 293: 'RtlEnterCriticalSection', 300: 'RtlInitAnsiString',
        304: 'RtlLeaveCriticalSection', 321: 'RtlTryEnterCriticalSection', 338: 'KeTlsAlloc', 339: 'KeTlsFree',
        340: 'KeTlsGetValue', 341: 'KeTlsSetValue', 405: 'XexGetModuleHandle', 511: 'XAudioGetSpeakerConfig',
        548: 'XMACreateContext', 549: 'XMAInitializeContext', 550: 'XMAReleaseContext', 551: 'XMAEnableContext',
        552: 'XMADisableContext', 553: 'XMAGetOutputBufferWriteOffset', 554: 'XMASetOutputBufferReadOffset',
        555: 'XMAGetOutputBufferReadOffset', 556: 'XMASetOutputBufferValid', 557: 'XMAIsOutputBufferValid',
        558: 'XMASetInputBuffer0Valid', 559: 'XMAIsInputBuffer0Valid', 560: 'XMASetInputBuffer1Valid',
        561: 'XMAIsInputBuffer1Valid', 562: 'XMASetInputBuffer0', 563: 'XMASetInputBuffer1',
        567: 'XMASetInputBufferReadOffset'}}
# One thread runs the program: its locks need not do anything.
LOCKS = ('RtlEnterCriticalSection', 'RtlLeaveCriticalSection', 'KeEnterCriticalRegion', 'KeLeaveCriticalRegion',
         'KfReleaseSpinLock', 'KeReleaseSpinLockFromRaisedIrql', 'KeAcquireSpinLockAtRaisedIrql')
# The sound decoder chip, in the order of XmaContexts::Call.
DECODER = ('XMACreateContext', 'XMAReleaseContext', 'XMAInitializeContext', 'XMAEnableContext', 'XMADisableContext',
           'XMASetInputBuffer0', 'XMASetInputBuffer1', 'XMASetInputBuffer0Valid', 'XMASetInputBuffer1Valid',
           'XMAIsInputBuffer0Valid', 'XMAIsInputBuffer1Valid', 'XMASetInputBufferReadOffset', 'XMASetOutputBufferValid',
           'XMAIsOutputBufferValid', 'XMASetOutputBufferReadOffset', 'XMAGetOutputBufferReadOffset',
           'XMAGetOutputBufferWriteOffset')


class SoundError(Exception):
    pass


def attrib_hash(text):
    """The hash the game's settings database uses for names (lookup8)."""
    m = (1 << 64) - 1

    def mix(a, b, c):
        for x, y, z in ((43, 9, 8), (38, 23, 5), (35, 49, 11), (12, 18, 22)):
            a = ((a - b - c) & m) ^ (c >> x)
            b = ((b - c - a) & m) ^ ((a << y) & m)
            c = ((c - a - b) & m) ^ (b >> z)
        return a, b, c

    d = text.encode()
    a = b = 0xABCDEF0011223344
    c = 0x9E3779B97F4A7C13
    n = len(d) // 24 * 24
    for k in range(0, n, 24):
        x, y, z = (int.from_bytes(d[k + i:k + i + 8], 'little') for i in (0, 8, 16))
        a, b, c = mix((a + x) & m, (b + y) & m, (c + z) & m)
    c = (c + len(d)) & m
    for i, v in enumerate(d[n:]):
        if i < 8:
            a = (a + (v << (i * 8))) & m
        elif i < 16:
            b = (b + (v << ((i - 8) * 8))) & m
        else:
            c = (c + (v << ((i - 15) * 8))) & m
    return mix(a, b, c)[2]


class Cpu(C.Structure):     # as in ppcemu.cpp
    _fields_ = [('r', C.c_uint64 * 32), ('f', C.c_double * 32), ('v', (C.c_uint32 * 4) * 128), ('lr', C.c_uint64),
                ('ctr', C.c_uint64), ('cr', C.c_uint32), ('xer', C.c_uint32), ('vscr', C.c_uint32), ('fpscr', C.c_uint32),
                ('tb', C.c_uint64), ('pc', C.c_uint32), ('fault', C.c_uint32), ('badop', C.c_uint32), ('stop', C.c_uint32),
                ('count', C.c_uint64), ('limit', C.c_uint64)]


class Machine:
    """The program in a 4 GB address space of its own, callable function by function."""
    IMAGE, HEAP, STACK, PCR, PHYSICAL = 0x82000000, 0x40000000, 0x70000000, 0x7F000000, 0xA0000000
    HEAP_SIZE = 0x18000000
    KEEP = object()         # a stand-in returns this to let the original function run

    def __init__(self, image):
        d = self.dll = C.CDLL(os.path.join(HERE, 'ppcemu.dll'))
        d.ppc_init.restype = C.c_void_p
        d.ppc_map.argtypes = [C.c_uint32, C.c_uint32]
        d.ppc_hook.argtypes = [C.c_uint32, C.c_int]
        d.ppc_run.argtypes = [C.POINTER(Cpu), C.c_uint64]
        d.xma_setup.argtypes = [C.c_uint32]
        d.xma_hook.argtypes = [C.c_uint32, C.c_int]
        if d.ppc_cpusize() != C.sizeof(Cpu):
            raise SoundError('ppcemu.dll does not fit this script')
        self.base, self.cpu, self.depth, self.error = d.ppc_init(), Cpu(), 0, None
        self.standins, self.numbers = {}, {}
        self.callback = C.CFUNCTYPE(C.c_int, C.c_int, C.POINTER(Cpu))(self._standin)
        d.ppc_callback(self.callback)
        self.image = image
        self.map(self.IMAGE, (len(image) + 0xFFFF) & ~0xFFFF)
        self.write(self.IMAGE, image)
        self.map(self.STACK, 0x100000)
        self.map(self.PCR, 0x10000)
        self.map(self.HEAP, self.HEAP_SIZE)
        self.heap = self.HEAP + 0x100
        self.w32(self.PCR, self.PCR + 0x1000)             # thread-local area
        self.w32(self.PCR + 0x100, self.PCR + 0x2000)     # current thread

    # ---- memory (the machine's byte order is the other way round)
    def map(self, a, n):
        if not self.dll.ppc_map(a, n):
            raise SoundError('not enough memory')

    def read(self, a, n):
        return C.string_at(self.base + (a & 0xFFFFFFFF), n)

    def write(self, a, data):
        C.memmove(self.base + (a & 0xFFFFFFFF), bytes(data), len(data))

    def u32(self, a):
        return struct.unpack('>I', self.read(a, 4))[0]

    def w8(self, a, x):
        self.write(a, bytes([x & 255]))

    def w16(self, a, x):
        self.write(a, struct.pack('>H', x & 0xFFFF))

    def w32(self, a, *values):
        self.write(a, struct.pack('>%dI' % len(values), *[x & 0xFFFFFFFF for x in values]))

    def w64(self, a, x):
        self.write(a, struct.pack('>Q', x & 0xFFFFFFFFFFFFFFFF))

    def wf(self, a, *values):
        self.write(a, struct.pack('>%df' % len(values), *values))

    def text(self, a, n=256):
        return self.read(a, n).split(b'\0')[0].decode('latin1')

    def alloc(self, n, align=16):
        a = (self.heap + align - 1) & ~(align - 1)
        self.heap = a + n
        if self.heap > self.HEAP + self.HEAP_SIZE:
            raise SoundError('the program needs more memory than expected')
        self.write(a, b'\0' * n)
        return a

    def arg(self, i):       # the i-th argument of the function a stand-in replaces
        return int(self.cpu.r[3 + i]) & 0xFFFFFFFF

    # ---- functions
    def replace(self, address, function):
        """function() runs instead of the original one: its result, None (no result) or KEEP."""
        number = self.numbers.setdefault(address, len(self.numbers) + 1)
        self.standins[number] = function
        self.dll.ppc_hook(address, number)

    def _standin(self, number, _):
        try:
            x = self.standins[number]()
            if x is self.KEEP:
                return 1
            if x is not None:
                self.cpu.r[3] = int(x) & 0xFFFFFFFFFFFFFFFF
            return 0
        except Exception as e:
            self.error = e
            return 2

    def call(self, address, *args, limit=50_000_000):
        """Calls a function of the program; works inside a stand-in too (the registers are kept apart)."""
        saved, nested, c = Cpu(), self.depth, self.cpu
        C.memmove(C.byref(saved), C.byref(c), C.sizeof(Cpu))
        self.depth += 1
        c.r[1] = (c.r[1] - 0x400) & ~0xF if nested else self.STACK + 0xF0000
        c.r[13], c.lr, c.pc = self.PCR, RETURN, address
        for i, x in enumerate(args):
            if i < 8:
                c.r[3 + i] = int(x) & 0xFFFFFFFFFFFFFFFF
            else:
                self.w32(c.r[1] + 0x54 + 8 * (i - 8), int(x))
        try:
            e = self.dll.ppc_run(C.byref(c), limit)
            if self.error:
                x, self.error = self.error, None
                raise x
            if e:
                raise SoundError('the sound program stopped (%d) at %08x, called from %08x' % (e, c.pc, c.lr))
            return c.r[3] & 0xFFFFFFFF
        finally:
            self.depth = nested
            if nested:
                count = c.count
                C.memmove(C.byref(c), C.byref(saved), C.sizeof(Cpu))
                c.count = count


class Console(Machine):
    """The machine with the console's system functions."""

    def __init__(self, image):
        super().__init__(image)
        self.slots, self.threads, self.handle, self.ticks = {}, 0, 0x1000, 0
        self.physical, self.blocks = self.PHYSICAL, {}
        # The program's jumps to system functions: two words (library, number), then "mtctr r11, bctr".
        w = np.frombuffer(image[:len(image) & ~3], '>u4').astype(np.uint32)
        at = np.nonzero((w[:-3] >> 24 == 1) & (w[1:-2] >> 24 == 2) & (w[2:-1] == 0x7d6903a6) & (w[3:] == BCTR))[0]
        self.jumps = [self.IMAGE + 4 * int(k) for k in at]
        self.system = {}
        for k, a in zip(at, self.jumps):
            name = SYSTEM.get(int(w[k]) >> 16 & 0xff, {}).get(int(w[k]) & 0xffff)
            if name:
                self.system[name] = a
            if name not in DECODER:
                self.replace(a, getattr(self, name) if name and hasattr(self, name) else lambda: 0)
        for n in LOCKS:
            self.dll.ppc_hook(self.system[n], -1)
            self.w32(self.system[n], BLR)
        self.decoder = self.alloc(320 * 64, 256)
        self.dll.xma_setup(self.decoder)
        for i, n in enumerate(DECODER):
            self.dll.xma_hook(self.system[n], i)
        self.replace(0x82eb5678, self.clock)
        # The process heap, as a plain list of freed blocks by size.
        self.free, self.size = {}, {}
        self.replace(0x82eb9a50, lambda: self.heap_alloc(self.arg(2)))
        self.replace(0x82eba318, lambda: self.heap_free(self.arg(2)))
        self.replace(0x82eb8cc8, lambda: self.size.get(self.arg(2), 0))
        self.replace(0x82eba610, lambda: self.heap_realloc(self.arg(2), self.arg(3)))
        self.replace(0x82f22c20, lambda: None)             # atexit

    def clock(self):        # milliseconds since the start: one per question
        self.ticks += 1
        return self.ticks

    def heap_alloc(self, n):
        n = max(16, (n + 15) & ~15)
        freed = self.free.get(n)
        if freed:
            a = freed.pop()
            self.write(a, b'\0' * n)
        else:
            a = self.alloc(n)
        self.size[a] = n
        return a

    def heap_free(self, a):
        n = self.size.pop(a, None)
        if n:
            self.free.setdefault(n, []).append(a)
        return 1

    def heap_realloc(self, a, n):
        b = self.heap_alloc(n)
        if a:
            self.write(b, self.read(a, min(self.size.get(a, 0), n)))
            self.heap_free(a)
        return b

    # ---- system functions, by name
    def RtlTryEnterCriticalSection(self): return 1
    def KeTlsFree(self): return 1
    def KeTlsGetValue(self): return self.slots.get(self.arg(0), 0)
    def KeGetCurrentProcessType(self): return 1
    def KeQueryPerformanceFrequency(self): return 50000000
    def MmGetPhysicalAddress(self): return self.cpu.r[3] & 0x1FFFFFFF
    def XexGetModuleHandle(self): return 0xC0000225
    def XGetLanguage(self): return 1
    def XGetGameRegion(self): return 0xFF
    def XGetAVPack(self): return 6

    def KeTlsAlloc(self):
        self.slots[len(self.slots) + 1] = 0
        return len(self.slots)

    def KeTlsSetValue(self):
        self.slots[self.arg(0)] = self.arg(1)
        return 1

    def KeQuerySystemTime(self):
        self.w64(self.cpu.r[3], 0x01CB000000000000 + self.cpu.tb)
        return 0

    def ObReferenceObjectByHandle(self):
        self.w32(self.cpu.r[5], self.cpu.r[3])
        return 0

    def new_handle(self):
        self.handle += 4
        if self.arg(0):
            self.w32(self.arg(0), self.handle)
        return 0

    NtCreateEvent = NtCreateMutant = NtCreateSemaphore = NtCreateTimer = new_handle

    def ExCreateThread(self):      # never run: the mod calls what they would do
        self.threads += 1
        self.new_handle()
        if self.arg(2):
            self.w32(self.arg(2), self.threads + 0x100)
        return 0

    def NtAllocateVirtualMemory(self):
        base, size = self.u32(self.cpu.r[3]), (self.u32(self.cpu.r[4]) + 0xFFFF) & ~0xFFFF
        if not base:
            self.w32(self.cpu.r[3], self.alloc(size, 0x10000))
        self.w32(self.cpu.r[4], size)
        return 0

    def MmAllocatePhysicalMemoryEx(self):
        n, align = int(self.cpu.r[4] + 0xFFFF) & 0xFFFF0000, max(self.arg(5), 0x10000)
        a = (self.physical + align - 1) & ~(align - 1)
        self.physical = a + n
        if n:
            self.map(a, n)
            self.blocks[a] = n
        return a

    def MmFreePhysicalMemory(self):
        a = self.arg(1)
        n = self.blocks.pop(a, 0)
        if n and a + n == self.physical:
            self.physical = a
        return 0

    def MmQueryStatistics(self):
        self.w32(self.cpu.r[3] + 4, 0x20000, 0x300, 0x1F000 - (self.physical - self.PHYSICAL) // 4096, 0x2FFE0000, 0x160000,
                 0x1000, 0x10, *[0x100] * 6, *[0] * 11, 0x1FFFF)
        return 0

    def XAudioGetSpeakerConfig(self):
        self.w32(self.cpu.r[3], 0x00010001)
        return 0

    def RtlInitAnsiString(self):
        d, p = self.cpu.r[3], self.cpu.r[4]
        n = len(self.text(p, 1024)) if p else 0
        self.w16(d, n)
        self.w16(d + 2, n + 1 if p else 0)
        self.w32(d + 4, p)
        return 0


class Files:
    """The sound files of data\\audio: loose ones and those inside the archives, by name."""

    def __init__(self, folder):
        self.folder, self.where = folder, {}
        for b in ('audiofiles', 'grains', 'wheels', 'ambienceresident', 'ambience'):
            path = os.path.join(folder, b + '.big')
            for name, at, size in bigfile.entries(path)[1]:
                self.where.setdefault(name.lower().replace('\\', '/').split('/')[-1], (path, at, size))
        for n in os.listdir(folder):
            path = os.path.join(folder, n)
            if os.path.isfile(path):
                self.where.setdefault(n.lower(), (path, 0, os.path.getsize(path)))

    def get(self, path):
        e = self.where.get(path.lower().replace('\\', '/').split('|')[-1].split('/')[-1])
        if not e:
            return None
        with open(e[0], 'rb') as f:
            f.seek(e[1])
            return f.read(e[2])


class SoundProgram(Console):
    """Skate 3's sound system: what the game does at its start, with stand-ins for the parts of the game around it."""
    # fixed places of the program
    CORE, AUDIO, GAME_HEAP, ATTRIBUTES, EAR = 0x830734dc, 0x830734e4, 0x82fda50c, 0x83028778, 0x830734f4
    NAME = 0x821887fc                                      # a text the program uses for such memory blocks

    def __init__(self, game):
        image = xex.unpack(os.path.join(game, 'default.xex'))
        if hashlib.sha256(image).hexdigest() != PROGRAM_SHA256:
            raise SoundError('default.xex is another version of Skate 3 than the mod was made for (USA, Europe; no title update inside)')
        super().__init__(image)
        self.game, self.constants = game, []
        self.start_runtime()
        self.start_core()
        self.mount_settings()
        self.start_events()
        self.open_files()
        self.start_system()
        self.make_game_object()
        self.load_sounds()
        self.make_skater()

    def new(self, size, name=NAME, align=16):              # memory from the heap the game keeps its singletons in
        return self.call(0x82883930, size, self.u32(self.GAME_HEAP), name, 0x101, align)

    def put(self, data):
        a = self.new((len(data) + 127) & ~127, align=128)
        self.write(a, data)
        return a

    def constant(self, value):                             # a function that returns the value, in the program's own code
        a = self.alloc(12)
        self.w32(a, 0x3c600000 | (value >> 16 & 0xffff), 0x60630000 | (value & 0xffff), BLR)
        self.constants.append((a, value & 0xffffffff))
        return a

    def start_runtime(self):
        """The C runtime's start: its tables of initialisers. Some need parts of the console that are not here; they
        belong to other parts of the game."""
        first = [0x82f2d190, 0x82ebc9d0]
        tables = [(0x82f86f48, 0x82f86f54), (0x82f80010, 0x82f86f44)]
        for a in first + [x for lo, hi in tables for x in range(lo, hi, 4)]:
            f = a if a in first else self.u32(a)
            if f and f != 0xffffffff:
                try:
                    self.call(f, limit=20_000_000)
                except SoundError:
                    pass

    def start_core(self):                                  # 826b6498
        c = self.new(0xa8)
        self.w32(self.CORE, c)
        self.call(0x828b5ac0, c)
        self.w32(0x830734d8, self.call(0x82a174b0))
        self.w32(c + 4, 0x82fd32a8)
        # system, plug-ins, master voice, output, effects master, music master, speech master
        for f in (0x828b5c90, 0x828b5e60, 0x828b60f0, 0x828b6290, 0x828b6678, 0x828b6358, 0x828b64e8):
            self.call(f, c)
        g = self.call(0x828837b0, 0x1098, self.u32(0x82fda420), 0x82172b0c, 1)
        self.call(0x8294d138, g)                           # the rolling sounds' player
        self.w32(c + 0x54, g)

    def mount_settings(self):
        """The game's settings database (data\\big\\db.big): the skater's schema and collections."""
        self.w32(0x83027d38, self.u32(self.CORE) + 0x84)
        table = self.alloc(0x40)
        self.nothing = self.alloc(16)                      # an object whose functions do nothing
        self.w32(self.nothing, table)
        self.w32(table, *[0x823f7550] * 16)
        path = os.path.join(self.game, 'data', 'big', 'db.big')
        entries = {n.lower(): (at, size) for n, at, size in bigfile.entries(path)[1]}

        def entry(name):
            if name not in entries:
                raise SoundError(f'{name} is missing from data\\big\\db.big')
            with open(path, 'rb') as f:
                f.seek(entries[name][0])
                return refpack.decompress(f.read(entries[name][1]))
        for name in ('skaterschema', 'skatercollections'):
            vlt, data = entry(name + '.vlt'), entry(name + '.bin')
            at_vlt, at_data = self.put(vlt), self.put(data)
            manager = self.call(0x82b42f80)
            vault = self.new(0x70)
            self.call(0x82b47e68, vault, manager, attrib_hash(name), at_vlt, len(vlt), self.nothing)
            functions = self.u32(vault)
            self.call(self.u32(functions), vault, 0, at_data, len(data), 1)
            self.call(self.u32(functions + 8), vault)

    def start_events(self):                                # 826b57d0: what every object of the game subscribes to
        memory = self.u32(self.u32(0x8307360c) + 4)
        self.w32(0x830285a8, self.u32(memory + 0xc1b4) + self.u32(self.GAME_HEAP) * 0x6c + 0xc)
        p = self.alloc(0x20)
        self.w32(p, self.call(0x826be5f8))
        self.w32(p + 4, 0, 0x4b000, 0x100, 0, 0x01000000)
        self.call(0x82b69e38, p)

    # ---- files: read at once, whatever the program asks for
    def open_files(self):
        self.files, self.waiting, self.done = Files(os.path.join(self.game, 'data', 'audio')), [], {}
        self.replace(0x829671e8, self.load_now)
        self.replace(0x82967890, self.load_later)
        self.replace(0x82967e70, self.load_result)
        self.replace(0x82967a10, self.load_into)
        self.replace(0x82eb7870, self.sleep)
        self.replace(0x82474e20, self.load_header)
        self.replace(0x82967d90, self.load_state)

    def load_header(self):                                 # the start of audiofiles.big
        with open(os.path.join(self.files.folder, 'audiofiles.big'), 'rb') as f:
            self.write(self.arg(0), f.read(self.u32(self.cpu.r[4])))
        return 0

    def memory_of(self, allocator, size, name, align):
        return self.call(self.u32(self.u32(allocator) + 4), allocator, size + 0x10, name, 1, max(align, 16), 0)

    def load_now(self):
        name, allocator, size_to, align = self.arg(0), self.arg(1), self.arg(2), self.arg(4)
        data = self.files.get(self.text(name))
        if data is None:
            return 0
        a = self.memory_of(allocator or self.call(0x82883b10), len(data), name, align)
        self.write(a, data)
        if size_to:
            self.w32(size_to, len(data))
        return a

    def load_later(self):
        path, align, listener, allocator = self.text(self.cpu.r[4]), self.arg(3), self.arg(4), self.arg(5)
        request = self.heap_alloc(0x160)
        self.waiting.append((request, path, align, listener, allocator))
        return request

    def load_into(self):
        path, buffer, size = self.text(self.cpu.r[4]), self.arg(2), self.arg(3)
        request, data = self.heap_alloc(0x160), self.files.get(path)
        if data is None:
            self.done[request] = (0, 0)
        else:
            self.write(buffer, data[:size])
            self.done[request] = (buffer, min(len(data), size))
        return request

    def sleep(self):                                       # the program waits: what it asked for arrives
        while self.waiting:
            request, path, align, listener, allocator = self.waiting.pop(0)
            data = self.files.get(path)
            if data is None:
                self.done[request] = (0, 0)
            else:
                name = self.alloc(len(path) + 1)
                self.write(name, path.encode() + b'\0')
                a = self.memory_of(allocator or self.call(0x82883b10), len(data), name, align)
                self.write(a, data)
                self.done[request] = (a, len(data))
            if listener:
                self.call(self.u32(self.u32(listener) + 4), listener, request)
        return 0

    def load_state(self):                                  # 2 = loaded, 1 = failed, 0 = still loading
        request = self.arg(0)
        return 0 if request not in self.done else 2 if self.done[request][0] else 1

    def load_result(self):
        a, n = self.done.pop(self.arg(0), (0, 0))
        if self.cpu.r[4]:
            self.w32(self.cpu.r[4], a)
        if self.cpu.r[5]:
            self.w32(self.cpu.r[5], n)
        return 0

    # ---- the sound system itself
    def start_system(self):
        core = self.u32(self.CORE)
        self.call(0x8294d290, self.u32(core + 0x54))
        self.w32(0x82fb35f8, self.u32(core + 4))
        self.w32(0x82fb35f4, self.u32(0x820d4744))
        self.w32(0x8301b7a8, self.u32(0x82163b30))
        self.call(0x826bebf0)                              # global effects
        a = self.new(0x1c1b8, 0x82188878, 8)               # speech
        self.call(0x82491ac0, a)
        self.w32(0x830734fc, a)
        a = self.new(0x30418, 0x82188834, 4)               # the sound banks' manager
        self.call(0x828b44a8, a)
        self.w32(0x830734ec, a)
        self.w32(a, self.u32(0x83073604), core + 0x70, self.u32(core + 0x54))
        a = self.new(0x880, 0x82188818, 16)                # the game's sounds
        self.call(0x824724e8, a)
        self.w32(self.AUDIO, a)
        self.call(0x8249b218)                              # the listener

    def make_game_object(self):
        """The game object: the sounds ask it for the state of the game, and it keeps the record of each skater."""
        g = self.gameobject = self.alloc(0x2c000, 0x100)
        self.w32(0x83027da0, g)
        state = self.alloc(16)
        self.w32(state, 0x00010000)
        o1, v1, o2, v2 = self.alloc(0x40), self.alloc(0x80), self.alloc(0x40), self.alloc(0x80)
        zero = self.constant(0)
        self.w32(v1, *[zero] * 32)
        self.w32(v2, *[zero] * 32)
        self.w32(o1, v1)
        self.w32(o2, v2)
        self.w32(v1 + 0x10, self.constant(o2))
        self.w32(v2 + 4, self.constant(state))
        self.w32(g + 0x64, o1)

    def load_sounds(self):
        w = self.new(0x207a0)                              # the world (only its view position is read)
        self.write(w, bytes(0x207a0))
        self.w32(0x830722a4, w)
        self.w32(self.u32(self.AUDIO) + 0x1d8, 0)          # no sounds of the city
        session, channel = self.new(0x1000), 0
        self.write(session, bytes(0x1000))
        channel = self.new(0x200)
        self.write(channel, bytes(0x200))
        self.w32(session + 0xdc, channel)
        self.w32(channel + 0x34, channel + 0x30)
        self.w32(0x830734b4, session)
        t = self.new(0x19c, 0x821887a0, 4)                 # the tuning records
        self.call(0x82875de8, t)
        self.w32(0x830734c4, t)
        district = self.alloc(0x400)
        self.w32(0x8300b264, district)
        self.w64(district + 0x90, 0xd7edbd362d7d2152)
        self.wf(district + 0x80, 1.0, 1.0, 1.0)
        music = self.alloc(0x1000)                         # no game music: a player without songs
        self.w32(music, self.u32(self.nothing))
        self.w32(0x83073504, music)
        # Not loaded, they belong to parts of the game that do not exist here: ambience, announcer, camera man,
        # speech, the player's and the pedestrians' voices, the slow motion's bloom.
        without = {0x82fd13c0, 0x82fd1370, 0x82fd1380, 0x82fd14c0, 0x82fd1440, 0x82fd1430, 0x82fd1550}
        self.replace(0x828b7020, lambda: 0 if self.arg(0) in without else self.KEEP)
        for a in (0x82c36458, 0x82492320, 0x82c35fa0):     # spoken lines
            self.replace(a, lambda: 0)
        self.call(0x82472da8, self.u32(self.AUDIO))

    BLOCKS, BLOCK_SIZE = 19, 0x4000                        # the skater's physics results, as the program reads them

    def make_skater(self):
        self.table = t = self.gameobject + 0x29070
        self.record = t + 0xf0
        self.bundles = self.alloc(self.BLOCKS * self.BLOCK_SIZE, 0x100)
        pointers = self.alloc(4 * 32)
        self.w32(pointers, *[self.bundles + self.BLOCK_SIZE * i for i in range(self.BLOCKS)])
        self.filler = self.alloc(0x320)
        self.w32(self.filler, 0x8230b0e4, pointers)
        self.call(0x8274f2b0, self.filler)
        self.wf(t, 1.0)
        self.call(0x82779788, t + 0x10)
        self.call(0x8249d030, t + 0x20)
        zero = self.constant(0)
        v1, v2 = self.alloc(0x100), 0
        self.w32(v1, *[zero] * 64)
        v2 = self.alloc(0x100)
        self.w32(v2, *[zero] * 64)
        self.w32(v2 + 0x5c, self.constant(pointers))
        physics = self.alloc(0x40)
        self.w32(physics, v2)
        self.player = self.alloc(0x1000)
        self.w32(self.player, v1)
        self.w32(self.player + 0x710, physics)
        self.w32(t + 8, self.record, 1)
        self.w32(0x8300b2b0, 5)
        self.w32(self.gameobject + 0x29cb4, self.alloc(0x100))
        self.w8(self.gameobject + 0x29d20 + 0xf52, 1)
        self.camera = self.gameobject + 0x29d20 + 0xf60
        self.w32(self.bundles + 15 * self.BLOCK_SIZE + 0x98, -1)      # no trick
        self.w32(self.u32(self.AUDIO) + 0x220, 1)

    # ---- the file (read by SkateMod/src/sound/SkateSound.cpp)
    # Numbers of the stand-ins the mod has for the functions replaced here (SkateSound.cpp, enum Native).
    QUIET, TLS_GET, TLS_SET, CLOCK, LOAD, LOADED, RESULT, OTHER = 100, 101, 102, 103, 104, 105, 106, 200
    # Inner loops the mod has native versions of, in the order of PpcFast.cpp.
    FAST = [0x82b1b388, 0x82b1b848, 0x82b1c3b0, 0x82b137c8, 0x82b13988, 0x82b1c5a8, 0x82eb4828, 0x82ebb238]
    # Sound files the program asks for while it runs.
    LATE = ['Sk8_Air_Flip_Tricks.abk', 'Treatments.abk', 'HOM_Set_2.bnk']
    # Memory that is empty in this state and used while playing: made ready at once.
    USED = [(0x43470000, 0x43480000), (0x49530000, 0x49540000), (0x49560000, 0x49570000), (0x49a20000, 0x49ac0000),
            (0x4a190000, 0x4a1c0000), (0x4b100000, 0x4b120000), (0x4b130000, 0x4b180000), (0x4b2a0000, 0x4b2c0000),
            (0x4b360000, 0x4b390000), (0xbcc00000, 0xbcd00000), (0xbcd20000, 0xbcea0000)]

    def natives(self):
        out = {a: self.OTHER for a in self.jumps if self.u32(a) != BLR}
        out.update({self.system[n]: i for i, n in enumerate(DECODER)})
        for n in ('NtWaitForSingleObjectEx', 'NtReleaseMutant', 'KeWaitForSingleObject', 'KeSetEvent', 'KeResetEvent', 'KfAcquireSpinLock'):
            out[self.system[n]] = self.QUIET
        out[self.system['KeTlsGetValue']], out[self.system['KeTlsSetValue']] = self.TLS_GET, self.TLS_SET
        out.update({0x82eb5678: self.CLOCK, 0x82967a10: self.LOAD, 0x82967d90: self.LOADED, 0x82967e70: self.RESULT,
                    0x82c36458: self.QUIET, 0x82492320: self.QUIET, 0x82c35fa0: self.QUIET})
        out.update({a: 300 + i for i, a in enumerate(self.FAST)})
        return sorted(out.items())

    def save(self, path):
        if self.dll.xma_running():
            raise SoundError('the sound program is not at rest')
        ranges = [(self.IMAGE, (len(self.image) + 0xFFFF) & ~0xFFFF), (self.HEAP, (self.heap - self.HEAP + 0xFFFFF) & ~0xFFFF),
                  (self.PHYSICAL, self.physical - self.PHYSICAL), (self.STACK, 0x100000), (self.PCR, 0x10000)]
        pages = []                                         # only those with something in them
        for a, n in ranges:
            block = np.frombuffer(self.read(a, n), np.uint8).reshape(-1, 4096)
            pages += [(a + 4096 * int(i), block[i].tobytes()) for i in np.nonzero(block.any(1))[0]]
        system = self.u32(self.u32(self.CORE) + 8)
        output = self.u32(self.u32(self.u32(self.CORE) + 0x14) + 8)
        words = [self.decoder, self.dll.xma_created(), self.STACK + 0xF0000, self.PCR, self.heap, self.physical, self.cpu.fpscr,
                 self.cpu.vscr, self.ticks, self.bundles, self.BLOCK_SIZE, self.BLOCKS, self.filler, self.table, self.player,
                 self.record, self.camera, self.u32(self.AUDIO), system, output,
                 0x8274f410, 0x8277e688, 0x82473060, 0x82b1fdc0, 0x82af9378,      # audio filler, record filler, update, mixer
                 self.EAR]
        natives, slots = self.natives(), sorted(self.slots.items())
        ranges += [(a, b - a | 1) for a, b in self.USED]
        files = [(n, self.files.get(n)) for n in self.LATE]
        if not all(d for _, d in files):
            raise SoundError('sound files are missing from data\\audio')
        b = struct.pack('<4sI7I', b'SKSS', 1, len(words), len(natives), len(ranges), len(self.constants), len(slots), len(pages), len(files))
        b += struct.pack('<%dI' % len(words), *words)
        for table in (natives, ranges, self.constants, slots):
            b += b''.join(struct.pack('<II', x & 0xffffffff, y & 0xffffffff) for x, y in table)
        b += b''.join(struct.pack('<60sI', n.lower().encode(), len(d)) for n, d in files)
        b += struct.pack('<%dI' % len(pages), *[a for a, _ in pages])
        b += b'\0' * (-len(b) % 4096)
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(b)
            f.write(b''.join(p for _, p in pages))
            f.write(b''.join(d for _, d in files))


if __name__ == '__main__':
    try:
        SoundProgram(sys.argv[1]).save(sys.argv[2])
    except (SoundError, xex.XexError) as e:
        sys.exit(str(e))
