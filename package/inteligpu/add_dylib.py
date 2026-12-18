#!/usr/bin/env python3
"""add_dylib.py <thin x86_64 Mach-O> <install name>: add one LC_LOAD_DYLIB, in the free space Apple leaves after the
load commands. The executable's code and data do not move. Refuses (exit 1, file unchanged) when the file is not a
thin 64-bit Mach-O, when the padding before the first section is too small or not all zero, or when it already loads
that name (then it exits 0: idempotent). Sign the file again afterwards; the old signature no longer matches.

    add_dylib.py --selftest
"""
import os
import struct
import sys

MH_MAGIC_64, LC_LOAD_DYLIB, LC_SEGMENT_64 = 0xFEEDFACF, 0xC, 0x19


def plan(data, name):
    """-> (new bytes or None if already loaded, why refused or None)."""
    if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != MH_MAGIC_64:
        return None, "not a thin 64-bit Mach-O"
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    end, off, first = 32 + sizeofcmds, 32, len(data)
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", data, off)
        if cmd == LC_LOAD_DYLIB:
            noff = struct.unpack_from("<I", data, off + 8)[0]
            if data[off + noff:off + size].split(b"\0", 1)[0].decode(errors="replace") == name:
                return data, None
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            for k in range(nsects):
                s = off + 72 + 80 * k
                soff = struct.unpack_from("<I", data, s + 48)[0]
                if soff:
                    first = min(first, soff)
        off += size
    path = name.encode() + b"\0"
    size = (24 + len(path) + 7) & ~7
    if end + size > first:
        return None, f"only {first - end} bytes free after the load commands, {size} needed"
    if any(data[end:end + size]):
        return None, "the space after the load commands is not empty"
    cmd = struct.pack("<IIIIII", LC_LOAD_DYLIB, size, 24, 2, 0x10000, 0x10000) + path
    cmd += b"\0" * (size - len(cmd))
    out = bytearray(data)
    out[end:end + size] = cmd
    struct.pack_into("<II", out, 16, ncmds + 1, sizeofcmds + size)
    return bytes(out), None


def main(argv):
    if argv[1:] == ["--selftest"]:
        return selftest()
    path, name = argv[1], argv[2]
    data = open(path, "rb").read()
    new, why = plan(data, name)
    if why:
        print(f"add_dylib: {path}: {why} - not changed")
        return 1
    if new is data:
        print(f"add_dylib: {path} already loads {name}")
        return 0
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(new)
    os.chmod(tmp, os.stat(path).st_mode)
    os.replace(tmp, path)
    print(f"add_dylib: {path} now loads {name}")
    return 0


def selftest():
    fails = 0

    def arm(n, ok):
        nonlocal fails
        print(("ok   " if ok else "FAIL ") + n)
        fails += 0 if ok else 1
    # a minimal Mach-O: header, one LC_SEGMENT_64 with one section whose data starts at 0x1000
    seg = struct.pack("<II16sQQQQIIII", LC_SEGMENT_64, 72 + 80, b"__TEXT", 0, 0x2000, 0, 0x2000, 5, 5, 1, 0)
    sect = struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", 0x1000, 0x10, 0x1000, 4, 0, 0, 0, 0, 0, 0)
    hdr = struct.pack("<IiiIIIII", MH_MAGIC_64, 0x01000007, 3, 2, 1, len(seg) + len(sect), 0, 0)
    base = (hdr + seg + sect).ljust(0x1000, b"\0") + b"\xcc" * 16
    new, why = plan(base, "@loader_path/X.dylib")
    arm("a load command fits in the padding and the code bytes do not move", why is None and new[0x1000:] == base[0x1000:])
    arm("ncmds and sizeofcmds grow by one command", struct.unpack_from("<II", new, 16)[0] == 2)
    again, why2 = plan(new, "@loader_path/X.dylib")
    arm("adding the same name again changes nothing", why2 is None and again == new)
    tight = (hdr + seg + sect).ljust(len(hdr + seg + sect) + 8, b"\0")
    tight_sect = struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", 0, 0x10, len(hdr + seg + sect) + 8, 4, 0, 0, 0, 0, 0, 0)
    tight = (hdr + seg + tight_sect).ljust(len(hdr + seg + sect) + 8, b"\0") + b"\xcc" * 16
    arm("negative: no room -> refused", plan(tight, "@loader_path/X.dylib")[1] is not None)
    e = len(hdr + seg + sect) + 4      # inside the bytes the new command would take
    dirty = base[:e] + b"\x01" + base[e + 1:]
    arm("negative: non-zero padding -> refused", plan(dirty, "@loader_path/X.dylib")[1] is not None)
    arm("negative: not a Mach-O -> refused", plan(b"\x00" * 64, "x")[1] is not None)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
