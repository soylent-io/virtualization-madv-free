#!/usr/bin/python3
"""Patch the Virtualization.framework VM service so balloon inflate uses MADV_FREE.

Finds, in every slice (x86_64, arm64e), the one madvise call with advice 7
(MADV_FREE_REUSABLE) and changes the advice to 5 (MADV_FREE). Writes OUT; never
modifies IN. Needs otool (Xcode Command Line Tools).

usage: patch.py IN OUT
"""
import re
import struct
import subprocess
import sys

MADV_FREE_REUSABLE = 7
MADV_FREE = 5

CPU_X86_64 = 0x01000007
CPU_ARM64 = 0x0100000C
LC_SEGMENT_64 = 0x19

# arch name -> (otool regex for "advice = 7", old bytes, new bytes)
ARCHES = {
    CPU_X86_64: ("x86_64", re.compile(r"^([0-9a-f]+)\s+movl\s+\$0x7, %edx$"),
                 bytes.fromhex("ba07000000"), bytes.fromhex("ba05000000")),
    # mov w2, #0x7 = movz w2, #7 = 0x528000e2; #5 = 0x528000a2
    CPU_ARM64: ("arm64e", re.compile(r"^([0-9a-f]+)\s+mov\s+w2, #0x7$"),
                bytes.fromhex("e2008052"), bytes.fromhex("a2008052")),
}


def slices(data):
    """Yields (cputype, slice offset, slice size)."""
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic == 0xCAFEBABE:
        (n,) = struct.unpack_from(">I", data, 4)
        for i in range(n):
            cpu, _, off, size, _ = struct.unpack_from(">iiIII", data, 8 + 20 * i)
            yield cpu & 0xFFFFFFFF, off, size
    elif struct.unpack_from("<I", data, 0)[0] == 0xFEEDFACF:
        yield struct.unpack_from("<I", data, 4)[0], 0, len(data)
    else:
        sys.exit("not a Mach-O file")


def vm_to_file(data, base, vmaddr):
    """Maps a vm address to a file offset using the slice's LC_SEGMENT_64s."""
    ncmds = struct.unpack_from("<I", data, base + 16)[0]
    p = base + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, p)
        if cmd == LC_SEGMENT_64:
            vmaddr0, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, p + 24)
            if vmaddr0 <= vmaddr < vmaddr0 + min(vmsize, filesize):
                return base + fileoff + (vmaddr - vmaddr0)
        p += size
    sys.exit(f"0x{vmaddr:x} is in no segment")


def find_site(path, arch, pattern):
    """Returns the vm address of the advice=7 instruction before the madvise call."""
    out = subprocess.run(["otool", "-arch", arch, "-tV", path], check=True,
                         capture_output=True, text=True).stdout.splitlines()
    sites = []
    for i, line in enumerate(out):
        if line.endswith("symbol stub for: _madvise"):
            # The advice (3rd argument) is set within the few instructions before the call.
            for prev in out[max(0, i - 8):i]:
                m = pattern.match(prev.strip())
                if m:
                    sites.append(int(m.group(1), 16))
    if len(sites) != 1:
        sys.exit(f"{arch}: expected 1 madvise(…, MADV_FREE_REUSABLE) call, found {len(sites)}; "
                 "unsupported build or already patched")
    return sites[0]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip().splitlines()[-1])
    src, dst = sys.argv[1], sys.argv[2]
    data = bytearray(open(src, "rb").read())
    patched = 0
    for cpu, off, _ in slices(bytes(data)):
        if cpu not in ARCHES:
            continue
        arch, pattern, old, new = ARCHES[cpu]
        vm = find_site(src, arch, pattern)
        fo = vm_to_file(data, off, vm)
        if data[fo:fo + len(old)] != old:
            sys.exit(f"{arch}: unexpected bytes at 0x{vm:x}: {data[fo:fo + len(old)].hex()}")
        data[fo:fo + len(new)] = new
        print(f"{arch}: 0x{vm:x} (file offset 0x{fo:x}) advice "
              f"{MADV_FREE_REUSABLE} -> {MADV_FREE}")
        patched += 1
    if not patched:
        sys.exit("no x86_64 or arm64e slice")
    open(dst, "wb").write(data)


if __name__ == "__main__":
    main()
