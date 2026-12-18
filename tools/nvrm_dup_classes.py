#!/usr/bin/env python3
"""Does a built NVRM.kext define any class that NVRMFB or NVRMAGDC defines?

NVRM must not carry NVRMFB's or NVRMAGDC's classes: two kexts defining one OSMetaClass name fail to link in the
kernel collection (the same failure as a duplicate class in NMXIrq). kexts/NVRM/fb and kexts/NVRM/agdc are old copies of
those two sources; a build that picked them up would put those classes into NVRM.

usage: nvrm_dup_classes.py [--root <driver tree>] <NVRM binary or NVRM.kext>
Exit 0: none defined. Exit 1: names listed. Exit 2: could not check (never reads as clean). Uses `nm -gU`."""
import re, subprocess, sys
from pathlib import Path

DEFINE = re.compile(r"OSDefineMetaClass(?:AndAbstract)?(?:AndStructors)?\(\s*(\w+)\s*,")

def class_names(root):
    """Every class NVRMFB and NVRMAGDC define, read from their current sources."""
    names = set()
    for sub in ("kexts/NVRMFB", "kexts/NVRMAGDC"):
        for f in sorted((Path(root) / sub).rglob("*.cpp")):
            names.update(DEFINE.findall(f.read_text(encoding="utf-8", errors="replace")))
    return names

def defined_in(nm_text, names):
    """The names among `names` that `nm -gU` output shows as defined symbols (an Itanium name carries <length><name>)."""
    hit = set()
    for line in nm_text.splitlines():
        parts = line.split()
        if len(parts) < 3 or parts[1] not in "TtDdSsBbSs":   # a defined symbol, not U
            continue
        sym = parts[2]
        for n in names:
            if ("_ZN%d%s" % (len(n), n)) in sym or ("_ZTV%d%s" % (len(n), n)) in sym:
                hit.add(n)
    return hit

def main(argv):
    root = Path(__file__).resolve().parents[1]
    args = argv[1:]
    if args[:1] == ["--root"]:
        root, args = Path(args[1]), args[2:]
    if len(args) != 1:
        print(__doc__); return 2
    p = Path(args[0])
    if p.is_dir():
        p = p / "Contents/MacOS/NVRM"
    if not p.is_file():
        print("cannot check: %s is not a file" % p); return 2
    names = class_names(root)
    if not names:
        print("cannot check: no class names found under %s/kexts/NVRMFB and NVRMAGDC" % root); return 2
    r = subprocess.run(["/usr/bin/nm", "-gU", str(p)], capture_output=True, text=True)
    if r.returncode or not r.stdout.strip():
        print("cannot check: nm failed or printed nothing for %s" % p); return 2
    hit = defined_in(r.stdout, names)
    if hit:
        print("FAIL: %s defines classes that NVRMFB or NVRMAGDC define: %s" % (p, ", ".join(sorted(hit)))); return 1
    print("ok: %s defines none of the %d NVRMFB/NVRMAGDC classes (%s)" % (p, len(names), ", ".join(sorted(names)))); return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv))
