#!/usr/bin/env python3
"""Adds LC_LOAD_WEAK_DYLIB DYLIB to every slice of a universal Mach-O binary.
usage: add_dylib.py IN OUT DYLIB
Uses the free space between the load commands and the first section; fails if a slice
lacks room. A slice that already loads DYLIB is left as is. Re-sign OUT afterwards."""
import struct, sys

LC_LOAD_WEAK_DYLIB = 0x80000018
LC_SEGMENT_64 = 0x19
LC_DYLIB_KINDS = {0xC, 0x80000018, 0x8000001F, 0x80000023}  # load, weak, reexport, upward


def die(msg):
    sys.exit(f"add_dylib.py: {msg}")


def patch_slice(b, off, path):
    magic, cpu, _, _, ncmds, sizeofcmds = struct.unpack_from("<IiiIII", b, off)
    if magic != 0xFEEDFACF:
        die(f"slice at 0x{off:x}: not a 64-bit Mach-O")
    p, first = off + 32, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", b, p)
        if cmd in LC_DYLIB_KINDS:
            name_off = struct.unpack_from("<I", b, p + 8)[0]
            if b[p + name_off:p + size].split(b"\0")[0] == path:
                print(f"cpu 0x{cpu:x}: already loads {path.decode()}")
                return
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", b, p + 64)[0]
            for s in range(nsects):
                soff = struct.unpack_from("<I", b, p + 72 + s * 80 + 48)[0]
                if soff and (first is None or soff < first):
                    first = soff
        p += size
    if first is None:
        die(f"cpu 0x{cpu:x}: no sections")
    cmdsize = (24 + len(path) + 1 + 7) & ~7
    end = 32 + sizeofcmds
    if end + cmdsize > first:
        die(f"cpu 0x{cpu:x}: {first - end} bytes free, {cmdsize} needed")
    if any(b[off + end:off + end + cmdsize]):
        die(f"cpu 0x{cpu:x}: header padding is not zero")
    lc = struct.pack("<IIIIII", LC_LOAD_WEAK_DYLIB, cmdsize, 24, 2, 0x10000, 0x10000)
    lc += path + b"\0" * (cmdsize - 24 - len(path))
    b[off + end:off + end + cmdsize] = lc
    struct.pack_into("<II", b, off + 16, ncmds + 1, sizeofcmds + cmdsize)
    print(f"cpu 0x{cpu:x}: added ({first - end - cmdsize} bytes left)")


def main():
    if len(sys.argv) != 4:
        die("usage: add_dylib.py IN OUT DYLIB")
    b = bytearray(open(sys.argv[1], "rb").read())
    path = sys.argv[3].encode()
    if struct.unpack_from(">I", b, 0)[0] == 0xCAFEBABE:
        n = struct.unpack_from(">I", b, 4)[0]
        for i in range(n):
            patch_slice(b, struct.unpack_from(">IiII", b, 8 + i * 20)[2], path)
    else:
        patch_slice(b, 0, path)
    open(sys.argv[2], "wb").write(b)


main()
