#!/usr/bin/env python3
"""intel_paths.py FILE [FILE ...]

Moves Apple's Intel HD 4000 / HD 5000 / Broadwell user-space drivers (macOS 11 and 12) out of the sealed system
volume, the way amdgcn_paths.py moves the AMD ones, with one more prefix:

  /System/Library/Extensions/                                        -> /Library/GPUBundles/
  /System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3802/Libraries/
                                                                     -> /Library/GPUBundles/IntelLegacyGPUCompiler/

Why both:
  - macOS 26 still ships an AppleIntelGraphicsShared.bundle in /System/Library/Extensions, built for Kaby Lake and
    newer, holding libigc.dylib, libISAProfilerDyn.dylib and libMTLIGCCompilerPlugin.dylib under the same names. The
    old drivers name the /System copy first, so without this they would load macOS 26's compiler.
  - macOS 26 has no GPUCompiler 3802 (only 32023); the HD 4000 / HD 5000 compiler plug-in and libIGIL-Metal link it.
    The build places the macOS 12 copy in /Library/GPUBundles/IntelLegacyGPUCompiler.

For each FILE:
  - every load command naming an old path (its own id, linked and re-exported libraries) is rewritten by
    install_name_tool;
  - every C string in __TEXT,__cstring that starts with an old prefix is rewritten in place (the new prefixes are
    shorter, so the rest of the string moves left and the end is zero-filled);
  - afterwards no byte string naming any GPUCompiler version or /System/Library/Extensions/AppleIntelGraphicsShared may
    remain anywhere before __LINKEDIT (header, code, data), except in the file's own LC_ID_DYLIB and as part of a
    build-machine SDK header path ("....sdk/System/..."), or the tool stops.
The code signature is dropped by install_name_tool; sign the file again afterwards.
Exit 0 and "INTEL_PATHS_OK" when every file was rewritten; anything unexpected exits 1.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import macho_names  # noqa: E402  (package/macho_names.py: otool and install_name_tool are stubs without the Command Line Tools)

MAP = [
    (b"/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/3802/Libraries/",
     b"/Library/GPUBundles/IntelLegacyGPUCompiler/"),
    (b"/System/Library/Extensions/", b"/Library/GPUBundles/"),
]
# strings that must not survive anywhere in a rewritten file (they would load a macOS 26 file or a missing one).
# Any GPUCompiler version, not only 3802: macOS 11's IGC compiler plug-in links 3902, which macOS 26 lacks (measured).
FORBIDDEN = (b"/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/",
             b"/System/Library/Extensions/AppleIntelGraphicsShared.bundle")
LC_SEGMENT_64 = 0x19
LC_ID_DYLIB = 0xD
LOADS = ("cmd LC_LOAD_DYLIB", "cmd LC_ID_DYLIB", "cmd LC_LOAD_WEAK_DYLIB", "cmd LC_REEXPORT_DYLIB")


def die(msg):
    sys.exit(f"intel_paths: {msg}")


def moved(s):
    for old, new in MAP:
        if s.startswith(old):
            return new + s[len(old):]
        # the directory alone, no trailing slash (libGPUCompilerImplLazy builds its paths from it, measured)
        if s == old[:-1] and old != b"/System/Library/Extensions/":
            return new[:-1]
    return None


def linkedit_offset(d):
    """File offset of __LINKEDIT. Its strings are symbol and debug source-file names (the HD 5000 compiler plug-in
    keeps 60 GPUCompiler 3802 header paths there, measured), never opened at run time, so the check stops there."""
    ncmds = struct.unpack_from("<I", d, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == LC_SEGMENT_64 and d[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":
            return struct.unpack_from("<Q", d, off + 40)[0]
        off += size
    die("no __LINKEDIT segment")


def id_ranges(d):
    """File ranges of LC_ID_DYLIB load commands."""
    ncmds = struct.unpack_from("<I", d, 16)[0]
    off, out = 32, []
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, off)
        if cmd == LC_ID_DYLIB:
            out.append((off, off + size))
        off += size
    return out


def cstring_sections(d):
    if struct.unpack_from("<I", d, 0)[0] != 0xFEEDFACF:
        die("not a thin 64-bit Mach-O")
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
        new_id, changes, nlc = None, [], 0
        for kind, name in found:
            if "cmd " + kind not in LOADS:
                continue
            new = moved(name.encode())
            if new is None:
                continue
            nlc += 1
            if kind == "LC_ID_DYLIB":
                new_id = new.decode()
            else:
                changes.append((name, new.decode()))
        if nlc:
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
                new = moved(s)
                if new is not None:
                    d[i:j] = new + b"\0" * (len(s) - len(new))
                    n += 1
                i = j + 1
        le = linkedit_offset(d)
        # A library's own id is never a load target: libigc.dylib's is Apple's build-machine path
        # (/AppleInternal/.../Root/System/Library/Extensions/AppleIntelGraphicsShared.bundle/..., measured).
        # An SDK copy of the path (".../MacOSX11.7.Internal.sdk/System/Library/PrivateFrameworks/...PrivateHeaders/...",
        # the file name an assert message prints, measured in the HD 4000 compiler plug-in) is not opened either.
        ids = id_ranges(d)
        left = []
        for x in FORBIDDEN:
            at = d.find(x, 0, le)
            while at >= 0 and (any(a <= at < b for a, b in ids) or d[at - 4:at] == b".sdk"):
                at = d.find(x, at + 1, le)
            if at >= 0:
                left.append(x.decode())
        if left:
            die(f"{f}: still names {left} after the rewrite (a path this tool does not move)")
        tmp = f + ".tmp"
        with open(tmp, "wb") as h:
            h.write(d)
        os.replace(tmp, f)
        os.chmod(f, 0o755)
        print(f"   {os.path.basename(f)}: {nlc} load commands, {n} strings moved")
    print("INTEL_PATHS_OK")


if __name__ == "__main__":
    main()
