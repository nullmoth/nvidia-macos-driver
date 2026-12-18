#!/usr/bin/env python3
"""amdgcn_paths.py FILE [FILE ...]

Moves Apple's macOS 12 AMD user-space drivers from /System/Library/Extensions to /Library/GPUBundles.

macOS 26 still ships its own AMDShared.bundle (and other AMD bundles) in /System/Library/Extensions, built for
Polaris and newer; the macOS 12 drivers must load the macOS 12 copies the kit places in /Library/GPUBundles.
Apple's own binaries already name /Library/GPUBundles as a fallback for some of them, so the drivers work there.

For each FILE:
  - every load command naming a /System/Library/Extensions path (its own id and the libraries it links) is
    rewritten by install_name_tool;
  - every C string in __TEXT,__cstring that starts with /System/Library/Extensions/ is rewritten in place to
    start with /Library/GPUBundles/ (shorter, so the rest of the string moves left and the end is zero-filled).
The code signature is dropped by install_name_tool; sign the file again afterwards.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import macho_names  # noqa: E402  (package/macho_names.py: otool and install_name_tool are stubs without the Command Line Tools)

OLD = b"/System/Library/Extensions/"
NEW = b"/Library/GPUBundles/"
LC_SEGMENT_64 = 0x19


def die(msg):
    sys.exit(f"amdgcn_paths: {msg}")


def cstring_sections(d):
    if struct.unpack_from("<I", d, 0)[0] != 0xFEEDFACF:
        die("not a 64-bit Mach-O")
    ncmds = struct.unpack_from("<I", d, 16)[0]
    off, out = 32, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", d, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + 80 * i
                sect, seg = d[s:s + 16].rstrip(b"\0"), d[s + 16:s + 32].rstrip(b"\0")
                sz = struct.unpack_from("<Q", d, s + 40)[0]
                fo = struct.unpack_from("<I", d, s + 48)[0]
                if sect == b"__cstring" and seg == b"__TEXT":
                    out.append((fo, sz))
        off += size
    return out


def main():
    files = sys.argv[1:]
    if not files:
        die(__doc__.strip().splitlines()[0])
    for f in files:
        try:
            with open(f, "rb") as h:
                raw = h.read()
            found = macho_names.names(raw)
        except (macho_names.Refused, OSError) as e:
            die(f"{f}: cannot read its library names: {e}")
        new_id, changes = None, []
        for kind, name in found:
            if not name.encode().startswith(OLD):
                continue
            new = NEW.decode() + name[len(OLD):]
            if kind == "LC_ID_DYLIB":
                new_id = new
            elif kind in ("LC_LOAD_DYLIB", "LC_LOAD_WEAK_DYLIB", "LC_REEXPORT_DYLIB"):
                changes.append((name, new))
        if new_id is not None or changes:
            try:
                out, _ = macho_names.change(raw, new_id, changes)
            except macho_names.Refused as e:
                die(f"{f}: renaming its libraries: {e}")
            macho_names.write_atomic(f, out)
        with open(f, "rb") as h:
            d = bytearray(h.read())
        n = 0
        for fo, sz in cstring_sections(d):
            i = fo
            while i < fo + sz:
                j = d.index(b"\0", i)
                s = bytes(d[i:j])
                if s.startswith(OLD):
                    new = NEW + s[len(OLD):]
                    d[i:j] = new + b"\0" * (len(s) - len(new))
                    n += 1
                i = j + 1
        tmp = f + ".tmp"
        with open(tmp, "wb") as h:
            h.write(d)
        os.replace(tmp, f)
        os.chmod(f, 0o755)
        print(f"   {os.path.basename(f)}: {len(changes) + (new_id is not None)} load commands, {n} strings -> /Library/GPUBundles")
    print("AMDGCN_PATHS_OK")


if __name__ == "__main__":
    main()
