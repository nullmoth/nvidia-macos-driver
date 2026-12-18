#!/usr/bin/env python3
# NullMoth driver for macOS
# Copyright (c) 2026 NullMoth Systems.
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""macho_names.py: read and change the library names a Mach-O file carries, without Apple's developer tools.

    macho_names.py list FILE                          one line per name: <command> <name>
    macho_names.py change FILE [-id NEW] [-change OLD NEW]...   rewrite in place (the file needs signing again after)
    macho_names.py archs FILE                         the architectures in the file, space separated
    macho_names.py --selftest

The kits rename the libraries Apple's drivers load (they move from /System/Library/Extensions to /Library/GPUBundles).
otool, install_name_tool and lipo are stubs on a Mac without the Command Line Tools (measured on such a Mac: "No
developer tools were found"), so the kits use this instead. A longer name grows its load command into the padding
between the load commands and the first section; when there is not enough padding the file is left untouched and the
change is refused, as install_name_tool does. Thin and universal files, 32- and 64-bit, little-endian (x86, arm).
"""
import os
import struct
import sys

LC_REQ_DYLD = 0x80000000
LC_SEGMENT, LC_SEGMENT_64 = 0x1, 0x19
NAMES = {0xd: "LC_ID_DYLIB", 0xc: "LC_LOAD_DYLIB", 0x18 | LC_REQ_DYLD: "LC_LOAD_WEAK_DYLIB",
         0x1f | LC_REQ_DYLD: "LC_REEXPORT_DYLIB", 0x20: "LC_LAZY_LOAD_DYLIB", 0x23 | LC_REQ_DYLD: "LC_LOAD_UPWARD_DYLIB"}
ZEROFILL = (0x1, 0xc, 0x12)
CPU = {7: "i386", 0x01000007: "x86_64", 12: "arm", 0x0100000c: "arm64", 18: "ppc", 0x01000012: "ppc64"}


class Refused(Exception):
    pass


def slices(data):
    """[(offset, size)] of each Mach-O in the file (one for a thin file)."""
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic in (0xcafebabe, 0xcafebabf):
        n = struct.unpack_from(">I", data, 4)[0]
        if n > 64:
            raise Refused("not a universal Mach-O file (too many architectures)")
        out = []
        for i in range(n):
            if magic == 0xcafebabe:
                off, size = struct.unpack_from(">II", data, 8 + 20 * i + 8)
            else:
                off, size = struct.unpack_from(">QQ", data, 8 + 32 * i + 8)
            if off + size > len(data):
                raise Refused("a universal slice runs past the end of the file")
            out.append((off, size))
        return out
    return [(0, len(data))]


def header(data, base):
    """(is64, ncmds, sizeofcmds, header size, cputype) of the Mach-O at base."""
    magic = struct.unpack_from("<I", data, base)[0]
    if magic == 0xfeedfacf:
        is64, hsize = True, 32
    elif magic == 0xfeedface:
        is64, hsize = False, 28
    else:
        raise Refused("not a little-endian Mach-O file")
    cputype, _, _, ncmds, sizeofcmds = struct.unpack_from("<iiIII", data, base + 4)
    return is64, ncmds, sizeofcmds, hsize, cputype & 0xffffffff


def commands(data, base):
    """[(offset in file, cmd, cmdsize)] of the load commands of the Mach-O at base."""
    is64, ncmds, sizeofcmds, hsize, _ = header(data, base)
    out, off, end = [], base + hsize, base + hsize + sizeofcmds
    for _ in range(ncmds):
        if off + 8 > end:
            raise Refused("load commands run past their stated size")
        cmd, size = struct.unpack_from("<II", data, off)
        if size < 8 or off + size > end:
            raise Refused("a load command has a bad size")
        out.append((off, cmd, size))
        off += size
    return out


def name_of(data, off, size):
    noff = struct.unpack_from("<I", data, off + 8)[0]
    if noff < 24 or noff >= size:
        raise Refused("a library command has a bad name offset")
    raw = bytes(data[off + noff:off + size])
    return raw.split(b"\0", 1)[0].decode("utf-8", "surrogateescape")


def names(data):
    """[(command name, library name)] over every slice, in file order."""
    out = []
    for base, _ in slices(data):
        for off, cmd, size in commands(data, base):
            if cmd in NAMES:
                out.append((NAMES[cmd], name_of(data, off, size)))
    return out


def room(data, base):
    """The file offset (within the slice) where the first section's contents start: load commands may grow up to it."""
    is64, _, _, hsize, _ = header(data, base)
    limit = None
    for off, cmd, size in commands(data, base):
        if cmd == (LC_SEGMENT_64 if is64 else LC_SEGMENT):
            nsects = struct.unpack_from("<I", data, off + (64 if is64 else 48))[0]
            sect, ssize = off + (72 if is64 else 56), (80 if is64 else 68)
            for i in range(nsects):
                s = sect + i * ssize
                if s + ssize > off + size:
                    raise Refused("a segment's sections run past its command")
                foff = struct.unpack_from("<I", data, s + (48 if is64 else 40))[0]
                flags = struct.unpack_from("<I", data, s + (64 if is64 else 56))[0]
                secsize = struct.unpack_from("<Q" if is64 else "<I", data, s + (40 if is64 else 36))[0]
                if foff and secsize and (flags & 0xff) not in ZEROFILL:
                    limit = foff if limit is None else min(limit, foff)
            fileoff = struct.unpack_from("<Q" if is64 else "<I", data, off + (40 if is64 else 32))[0]
            fsize = struct.unpack_from("<Q" if is64 else "<I", data, off + (48 if is64 else 36))[0]
            if nsects == 0 and fileoff and fsize:
                limit = fileoff if limit is None else min(limit, fileoff)
    if limit is None:
        raise Refused("no section contents found to bound the load commands")
    return limit


def change(data, new_id=None, changes=()):
    """A new bytearray with the names changed in every slice, and how many commands changed. Raises Refused."""
    data = bytearray(data)
    wanted = dict(changes)
    total = 0
    for base, _ in slices(data):
        is64, ncmds, sizeofcmds, hsize, _ = header(data, base)
        align = 8 if is64 else 4
        out, changed = bytearray(), 0
        for off, cmd, size in commands(data, base):
            blob = bytes(data[off:off + size])
            if cmd in NAMES:
                old = name_of(data, off, size)
                new = new_id if (cmd == 0xd and new_id is not None) else wanted.get(old) if cmd != 0xd else None
                if new is not None and new != old:
                    raw = new.encode("utf-8", "surrogateescape") + b"\0"
                    nsize = (24 + len(raw) + align - 1) // align * align
                    blob = struct.pack("<II", cmd, nsize) + struct.pack("<I", 24) + blob[12:24] + raw.ljust(nsize - 24, b"\0")
                    changed += 1
            out += blob
        if not changed:
            continue
        limit = room(data, base)
        if hsize + len(out) > limit:
            raise Refused(f"not enough room in the file's header for the longer name(s) "
                          f"(need {hsize + len(out)} bytes, {limit} available)")
        start = base + hsize
        end_old = start + sizeofcmds
        data[start:start + len(out)] = out
        if len(out) < sizeofcmds:
            data[start + len(out):end_old] = bytes(sizeofcmds - len(out))
        struct.pack_into("<I", data, base + 20, len(out))
        total += changed
    return data, total


def archs(data):
    return [CPU.get(header(data, base)[4], hex(header(data, base)[4])) for base, _ in slices(data)]


def write_atomic(path, data):
    st = os.stat(path)
    tmp = path + ".nullmoth-names"
    with open(tmp, "wb") as fh:
        fh.write(data)
    os.chmod(tmp, st.st_mode & 0o7777)
    os.replace(tmp, path)


def main(argv):
    if "--selftest" in argv:
        return selftest()
    if len(argv) < 3 or argv[1] not in ("list", "change", "archs"):
        print(__doc__.strip().split("\n\n")[1], file=sys.stderr)
        return 2
    path = argv[2]
    try:
        with open(path, "rb") as fh:
            data = fh.read()
        if argv[1] == "list":
            for kind, name in names(data):
                print(kind, name)
            return 0
        if argv[1] == "archs":
            print(" ".join(archs(data)))
            return 0
        new_id, changes, rest = None, [], argv[3:]
        while rest:
            if rest[0] == "-id" and len(rest) >= 2:
                new_id, rest = rest[1], rest[2:]
            elif rest[0] == "-change" and len(rest) >= 3:
                changes.append((rest[1], rest[2]))
                rest = rest[3:]
            else:
                print(f"macho_names: unknown argument {rest[0]}", file=sys.stderr)
                return 2
        out, n = change(data, new_id, changes)
        if n:
            write_atomic(path, out)
        print(f"macho_names: {n} name(s) changed in {path}")
        return 0
    except (Refused, OSError, struct.error) as e:
        print(f"macho_names: {path}: {e}", file=sys.stderr)
        return 1


def selftest():
    """Builds a small library and a program with the local compiler when there is one, and compares every answer with
    otool / install_name_tool / lipo. Without a compiler only the refusal arms run."""
    import shutil
    import subprocess
    import tempfile
    fails = 0

    def arm(name, ok, detail=""):
        nonlocal fails
        print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
        fails += 0 if ok else 1

    try:
        change(b"not a mach-o file at all....", "x")
        arm("negative: a file that is not Mach-O is refused", False)
    except Refused:
        arm("negative: a file that is not Mach-O is refused", True)
    tools = all(shutil.which(t) for t in ("cc", "otool", "install_name_tool", "lipo"))
    probe = subprocess.run(["otool", "--version"], capture_output=True) if tools else None
    if not tools or probe.returncode != 0:
        print("note: no compiler and Apple tools here: the comparison arms are skipped")
        return 1 if fails else 0
    with tempfile.TemporaryDirectory() as t:
        src = os.path.join(t, "l.c")
        open(src, "w").write("int f(void){return 7;}\n")
        main_c = os.path.join(t, "m.c")
        open(main_c, "w").write("int f(void); int main(void){return f();}\n")

        def build(tag, flags):
            lib, exe = os.path.join(t, f"lib{tag}.dylib"), os.path.join(t, f"m{tag}")
            subprocess.run(["cc"] + flags + ["-dynamiclib", src, "-install_name", "/old/place/libl.dylib", "-o", lib], check=True, capture_output=True)
            subprocess.run(["cc"] + flags + [main_c, lib, "-o", exe], check=True, capture_output=True)
            return lib, exe

        def otool_names(f):
            out = subprocess.run(["otool", "-l", f], capture_output=True, text=True).stdout.splitlines()
            return [(l.split()[1], out[i + 2].split()[1]) for i, l in enumerate(out) if l.strip().startswith("cmd LC_") and l.split()[1] in NAMES.values()]

        for tag, flags in (("x", ["-arch", "x86_64"]), ("u", ["-arch", "x86_64", "-arch", "arm64"]), ("pad", ["-arch", "x86_64", "-Wl,-headerpad,0x40"])):
            try:
                lib, exe = build(tag, flags)
            except subprocess.CalledProcessError:
                print(f"note: cannot build the {tag} case here; skipped")
                continue
            arm(f"{tag}: list equals otool -l", names(open(exe, "rb").read()) == otool_names(exe) and names(open(lib, "rb").read()) == otool_names(lib))
            want = subprocess.run(["lipo", "-archs", exe], capture_output=True, text=True).stdout.split()
            arm(f"{tag}: archs equals lipo -archs", archs(open(exe, "rb").read()) == want, f"{archs(open(exe, 'rb').read())} vs {want}")
            for label, new in (("longer", "/Library/GPUBundles/Somewhere/Much/Longer/Than/Before/libl.dylib"), ("shorter", "/a/l.dylib")):
                ours, theirs = os.path.join(t, "ours"), os.path.join(t, "theirs")
                for f in (lib, exe):
                    shutil.copy(f, ours)
                    shutil.copy(f, theirs)
                    args = ["-id", new] if f == lib else ["-change", "/old/place/libl.dylib", new]
                    r = subprocess.run(["install_name_tool"] + args + [theirs], capture_output=True, text=True)
                    rc = main(["x", "change", ours] + args)
                    if r.returncode != 0:
                        arm(f"{tag} {label}: refused where install_name_tool refuses, file untouched",
                            rc == 1 and open(ours, "rb").read() == open(f, "rb").read())
                        continue
                    same = names(open(ours, "rb").read()) == otool_names(theirs) and otool_names(ours) == otool_names(theirs)
                    arm(f"{tag} {label} ({os.path.basename(f)}): the result reads the same as install_name_tool's", rc == 0 and same,
                        f"{otool_names(ours)} vs {otool_names(theirs)}")
                    if f == exe and rc == 0:
                        libcopy = os.path.join(t, "libcopy.dylib")
                        shutil.copy(lib, libcopy)
                        subprocess.run(["codesign", "-f", "-s", "-", ours], capture_output=True)
                        ok = subprocess.run(["codesign", "-v", ours], capture_output=True).returncode == 0
                        arm(f"{tag} {label}: the changed program signs and verifies", ok)
        # a name too long for the padding is refused and the file is left as it was
        lib, exe = build("tight", ["-arch", "x86_64", "-Wl,-headerpad,0"])
        before = open(exe, "rb").read()
        rc = main(["x", "change", exe, "-change", "/old/place/libl.dylib", "/" + "x" * 6000])
        arm("negative: a name that does not fit is refused and the file is untouched", rc == 1 and open(exe, "rb").read() == before)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
