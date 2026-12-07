#!/usr/bin/env python3
"""kextsym.py KEXT_BINARY OLD=NEW [OLD=NEW ...]

Renames undefined symbols in an x86_64 kext so they bind to the names a newer kernel exports.

Used for GeForce.kext from macOS 11 on macOS 26. Its vtables name four parent methods that macOS 26's
IOAcceleratorFamily2 no longer exports under those names, though every one of those vtable slots still exists:
  - three were reserved padding slots in macOS 11 that later releases filled with real methods;
  - one kept its slot but its parameter type was renamed (IOAccelLegacySurface became IOAccelSurface).
Each NEW name is the function macOS 26 holds at the same index of the same parent vtable. That is what the
kernel linker would inherit for an unchanged slot, so only names change: no code, no slot order.

Each OLD name must be an undefined symbol of the file, appearing exactly once. The new names are appended to the
string table. The code signature is dropped, because the string table grows into it; sign the kext again afterwards.
"""
import os
import struct
import sys

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_CODE_SIGNATURE = 0x1D
MH_MAGIC_64 = 0xFEEDFACF
N_TYPE, N_UNDF, N_STAB = 0x0E, 0x0, 0xE0


def die(msg):
    sys.exit(f"kextsym: {msg}")


def main():
    if len(sys.argv) < 3:
        die(__doc__.strip().splitlines()[0])
    path = sys.argv[1]
    pairs = []
    for a in sys.argv[2:]:
        old, sep, new = a.partition("=")
        if not sep or not old or not new:
            die(f"bad pair {a!r} (want OLD=NEW)")
        pairs.append((old.encode(), new.encode()))
    d = bytearray(open(path, "rb").read())
    magic, cpu, _, _, ncmds, sizeofcmds = struct.unpack_from("<IiiIII", d, 0)
    if magic != MH_MAGIC_64 or cpu != 0x01000007:
        die("not a thin x86_64 Mach-O")

    off, symtab, linkedit, cs = 32, None, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == LC_SYMTAB:
            symtab = off
        elif cmd == LC_SEGMENT_64 and d[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":
            linkedit = off
        elif cmd == LC_CODE_SIGNATURE:
            cs = (off, size)
        off += size
    if symtab is None or linkedit is None:
        die("no symbol table or __LINKEDIT")
    symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", d, symtab + 8)
    le_vm, le_vmsize, le_off, le_size = struct.unpack_from("<QQQQ", d, linkedit + 24)

    # The string table must be the last piece of __LINKEDIT (the code signature may follow it); otherwise
    # appending would overwrite something.
    end = stroff + strsize
    if cs is not None:
        cs_off, cs_size = struct.unpack_from("<II", d, cs[0] + 8)
        if cs_off < end:
            die("code signature lies before the end of the string table")
        if cs_off + cs_size != le_off + le_size:
            die("code signature is not the last thing in __LINKEDIT")
        if cs[0] + cs[1] != 32 + sizeofcmds:
            die("LC_CODE_SIGNATURE is not the last load command")
    elif end != le_off + le_size:
        die("string table is not the last thing in __LINKEDIT")

    def name(i):
        strx = struct.unpack_from("<I", d, symoff + 16 * i)[0]
        return bytes(d[stroff + strx:d.index(b"\0", stroff + strx)])

    hits = {old: [] for old, _ in pairs}
    for i in range(nsyms):
        n_type = d[symoff + 16 * i + 4]
        if n_type & N_STAB:
            continue
        nm = name(i)
        if nm in hits:
            if n_type & N_TYPE != N_UNDF:
                die(f"{nm.decode()} is defined in this file, not imported")
            hits[nm].append(i)
    for old, idx in hits.items():
        if len(idx) != 1:
            die(f"{old.decode()}: found {len(idx)} times, want exactly 1")

    # Drop the signature (load command and bytes), then append the new names to the string table.
    if cs is not None:
        cs_off = struct.unpack_from("<I", d, cs[0] + 8)[0]
        del d[cs[0]:cs[0] + cs[1]]
        d[32 + sizeofcmds - cs[1]:32 + sizeofcmds - cs[1]] = b"\0" * cs[1]
        ncmds -= 1
        sizeofcmds -= cs[1]
        struct.pack_into("<II", d, 16, ncmds, sizeofcmds)
        del d[cs_off:]
    del d[end:]
    for old, new in pairs:
        strx = len(d) - stroff
        d += new + b"\0"
        struct.pack_into("<I", d, symoff + 16 * hits[old][0], strx)
    while len(d) % 8:
        d += b"\0"
    strsize = len(d) - stroff
    struct.pack_into("<I", d, symtab + 20, strsize)
    le_size = len(d) - le_off
    le_vmsize = (le_size + 0xFFF) & ~0xFFF
    struct.pack_into("<QQQQ", d, linkedit + 24, le_vm, le_vmsize, le_off, le_size)

    for old, new in pairs:
        if name(hits[old][0]) != new:
            die(f"rename of {old.decode()} did not read back")
    tmp = path + ".kextsym"
    with open(tmp, "wb") as f:
        f.write(d)
    os.chmod(tmp, os.stat(path).st_mode & 0o7777)
    os.replace(tmp, path)
    print(f"   renamed {len(pairs)} imports in {os.path.basename(path)}")


if __name__ == "__main__":
    main()
