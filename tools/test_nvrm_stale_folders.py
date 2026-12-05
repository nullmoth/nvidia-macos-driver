#!/usr/bin/env python3
"""kexts/NVRM/agdc and kexts/NVRM/fb are old copies of NVRMAGDC and NVRMFB (same bundle ids, same class names).
No build script may compile, copy or glob them, and NVRM must not define their classes. Host test, no nm or compiler needed:
the nm check is proven on text, with a planted class as its positive control."""
import re, sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tools"))
import nvrm_dup_classes as dup

failures = []
def arm(name, ok):
    print(("ok   " if ok else "FAIL ") + name)
    if not ok: failures.append(name)

# a script line that names either stale folder, or walks the whole NVRM tree recursively
BAD = [
    re.compile(r"kexts/NVRM/(agdc|fb)\b"),
    re.compile(r"""\$\{?SRC\}?"?/(agdc|fb)\b"""),
    re.compile(r"""\bNVRM/\*\*"""),
    re.compile(r"""find\s+["']?\$\{?SRC\}?["']?\s+(?!.*-maxdepth)"""),
]
def offences(text):
    out = []
    for n, line in enumerate(text.splitlines(), 1):
        if line.lstrip().startswith("#"): continue
        if any(b.search(line) for b in BAD): out.append((n, line.strip()[:120]))
    return out

# 1. the scanner finds each shape (positive controls first)
arm("control: a copy from kexts/NVRM/fb is flagged", bool(offences("cp kexts/NVRM/fb/nvrm-fb.cpp x")))
arm("control: a compile of $SRC/agdc is flagged", bool(offences('clang -c "$SRC/agdc/nvrm-agdc.cpp"')))
arm("control: a recursive find over $SRC is flagged", bool(offences('find "$SRC" -name "*.cpp"')))
arm("control: a depth-limited find is not flagged", not offences('find "$SRC" -maxdepth 1 -name "*.cpp"'))
arm("control: a compile of the agdc headers' folder is still flagged", bool(offences("clang -c kexts/NVRM/agdc/nvrm-agdc.cpp")))
arm("control: the real NVRMFB path is not flagged", not offences('bash fb_build.sh "$HERE/kexts" out  # kexts/NVRMFB'))

# 2. no build or package script names them
scripts = [p for d in ("build", "package") for p in (root / d).rglob("*")
           if p.is_file() and p.suffix in (".sh", ".py", ".mk", "") and "build-out" not in p.parts]
arm("the scan reads the build scripts (not an empty set)", len(scripts) > 20)
bad = {}
for p in scripts:
    try: t = p.read_text(encoding="utf-8")
    except (UnicodeDecodeError, OSError): continue
    o = offences(t)
    # Fork: NMIntelFB includes the two AGDC protocol headers from kexts/NVRM/agdc (its nvrm-agdc-k5.h differs from
    # NVRMAGDC's), and package_zink.py hashes exactly those headers into the Intel panel's source identity. Hashing a
    # header neither compiles nor copies a stale class, so those lines are allowed; anything else still fails.
    o = [x for x in o if not (p.name == "package_zink.py" and re.fullmatch(
        r"(ROOT/'kexts/NVRM/[\w./-]+\.h',\s*)*ROOT/'kexts/NVRM/agdc/(AppleGraphicsDeviceControl_re|nvrm-agdc-k5)\.h',.*", x[1]))]
    if o: bad[str(p.relative_to(root))] = o[:3]
arm("no build or package script references kexts/NVRM/agdc or kexts/NVRM/fb: %s" % (bad or "none"), not bad)

# 3. build_nvrm.sh compiles only top-level sources of the NVRM folder, from an explicit list
b = (root / "build/build_nvrm.sh").read_text(encoding="utf-8")
arm("build_nvrm.sh lists its sources (CXX_SOURCES) and refuses an unlisted top-level .cpp", "CXX_SOURCES" in b and 'for f in "$SRC"/*.cpp' in b)
arm("build_nvrm.sh never recurses into the NVRM folder", "**" not in b and not re.search(r"\bfind\b", b))

# 4. the nm check
names = dup.class_names(root)
arm("the class names come from the current NVRMFB and NVRMAGDC sources", {"NVRMNVDAFramebuffer", "NVRMFBClaim", "NVDADeviceControl", "NVDAGDCLoader"} <= names)
arm("the stale copies define the same names (that is the hazard)",
    {"NVRMNVDAFramebuffer", "NVDADeviceControl"} <= set(dup.DEFINE.findall((root / "kexts/NVRM/fb/nvrm-fb.cpp").read_text(errors="replace")) +
                                                          dup.DEFINE.findall((root / "kexts/NVRM/agdc/nvrm-agdc.cpp").read_text(errors="replace"))))
clean = "\n".join("0000000000001000 T __ZN%d%s9MetaClassE" % (len(n), n) for n in ("NVRM", "NVRMDisplay", "NVRMUserClient", "IOAccelNVRMBridge"))
arm("control: the shipped NVRM class set reads clean", not dup.defined_in(clean, names))
planted = clean + "\n0000000000002000 D __ZN19NVRMNVDAFramebuffer10gMetaClassE"
arm("control: a planted NVRMNVDAFramebuffer symbol is found", dup.defined_in(planted, names) == {"NVRMNVDAFramebuffer"})
arm("an undefined (U) reference to a framebuffer class is not a definition", not dup.defined_in("                 U __ZN19NVRMNVDAFramebuffer10gMetaClassE", names))
arm("NVRM is not mistaken for NVRMFBClaim (name length is part of the symbol)", not dup.defined_in(clean, {"NVRMFBClaim"}))
arm("NVDA does not match NVDADeviceControl", not dup.defined_in("0000000000001000 T __ZN16NVDADeviceControl9MetaClassE", {"NVDA"}))

print("%d failure(s)" % len(failures))
sys.exit(1 if failures else 0)
