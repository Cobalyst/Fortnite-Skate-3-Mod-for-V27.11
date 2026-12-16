"""Unpacks an Xbox 360 program (default.xex) into the plain program image as it is in the console's memory.
Decryption comes from Windows itself (bcrypt.dll), decompression from ppcemu.dll (setup/native/lzx.cpp)."""
import ctypes as C
import os
import struct

BASE = 0x82000000
RETAIL_KEY = bytes.fromhex('20B185A59D28FDC340583FBB0896BF91')


class XexError(Exception):
    pass


def aes_decrypt(key, data, chained):
    """AES-128: each block on its own (chained False), or CBC with an empty start block."""
    b = C.WinDLL('bcrypt')
    alg, k = C.c_void_p(), C.c_void_p()
    mode = C.create_unicode_buffer('ChainingModeCBC' if chained else 'ChainingModeECB')
    out, n = C.create_string_buffer(len(data)), C.c_ulong()
    iv = C.create_string_buffer(16) if chained else None
    if (b.BCryptOpenAlgorithmProvider(C.byref(alg), C.c_wchar_p('AES'), None, 0) or
            b.BCryptSetProperty(alg, C.c_wchar_p('ChainingMode'), mode, C.sizeof(mode), 0) or
            b.BCryptGenerateSymmetricKey(alg, C.byref(k), None, 0, key, len(key), 0) or
            b.BCryptDecrypt(k, data, len(data), None, iv, 16 if chained else 0, out, len(data), C.byref(n), 0)):
        raise XexError('Windows could not decrypt the program')
    b.BCryptDestroyKey(k)
    b.BCryptCloseAlgorithmProvider(alg, 0)
    return out.raw


def unpack(path):
    """The program image of a retail default.xex."""
    d = open(path, 'rb').read()
    u32 = lambda o: struct.unpack_from('>I', d, o)[0]
    u16 = lambda o: struct.unpack_from('>H', d, o)[0]
    if d[:4] != b'XEX2':
        raise XexError('not an Xbox 360 program')
    start, security = u32(0x08), u32(0x10)
    headers = {u32(0x18 + 8 * i): u32(0x1C + 8 * i) for i in range(u32(0x14))}
    fmt = headers[0x3FF]
    encryption, compression = u16(fmt + 4), u16(fmt + 6)
    size = u32(security + 4)
    payload = d[start:]
    if encryption:
        key = aes_decrypt(RETAIL_KEY, d[security + 0x150:security + 0x160], False)
        payload = aes_decrypt(key, payload[:len(payload) // 16 * 16], True)
    if compression == 0:
        return payload[:size].ljust(size, b'\0')
    if compression == 1:                               # runs of data, each followed by a run of zeros
        out, p = bytearray(), 0
        for i in range((u32(fmt) - 8) // 8):
            n, zeros = u32(fmt + 8 + 8 * i), u32(fmt + 12 + 8 * i)
            out += payload[p:p + n] + bytes(zeros)
            p += n
        return bytes(out[:size]).ljust(size, b'\0')
    if compression != 2:
        raise XexError('unknown compression')
    window, block = u32(fmt + 8), u32(fmt + 12)
    stream, p = bytearray(), 0
    while block:                                       # blocks: size of the next, a hash, then chunks of the LZX stream
        following = struct.unpack_from('>I', payload, p)[0]
        q = p + 24
        while True:
            n = struct.unpack_from('>H', payload, q)[0]
            q += 2
            if not n:
                break
            stream += payload[q:q + n]
            q += n
        p, block = p + block, following
    dll = C.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'ppcemu.dll'))
    dll.lzx_unpack.restype = C.c_uint32
    out = C.create_string_buffer(size)
    got = dll.lzx_unpack(bytes(stream), len(stream), window.bit_length() - 1, out, size)
    if got != size:
        raise XexError('the program could not be unpacked')
    return out.raw


if __name__ == '__main__':
    import hashlib
    import sys
    import time
    t = time.time()
    image = unpack(sys.argv[1])
    print(len(image), 'bytes', hashlib.sha256(image).hexdigest(), '%.1f s' % (time.time() - t))
    if len(sys.argv) > 2:
        open(sys.argv[2], 'wb').write(image)
