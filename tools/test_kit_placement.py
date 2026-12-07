#!/usr/bin/env python3
"""The kit installers (package/{kepler,amdgcn,inteligpu,legacyrm,snb}/install-*.sh) place files so that a failure
part-way puts back everything the run replaced, and --uninstall puts back what was there before the kit, reports a
removal macOS refuses with a non-zero exit, and never removes a file it already put back. legacyrm keeps what it
replaced outside /Library/Extensions, readable by root only.

Each script's own step-4 and --uninstall sections run under /bin/bash (3.2 on a Mac) against a temp tree standing in
for /Library, with stand-ins for chown, kmutil, codesign, id, nvram, date, and a cp/rm that can be told to fail.
Nothing outside the temp folder is written.
Run: python3 tools/test_kit_placement.py [repo root]"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += 0 if ok else 1


# (script, step marker, next step marker, bash that sets what step 1 would, bash printing "SRC_IN_SET DEST" pairs)
KITS = {
    "kepler": ("kepler/install-kepler.sh", 'step "4. placing', 'step "5. kernel collection"', "",
               'for b in $BUNDLES; do echo "GPUBundles/$b.bundle $GBD/$b.bundle"; done\n'
               'echo "GPUBundles/GeForceKepler/libLLVM.dylib $GBD/GeForceKepler/libLLVM.dylib"\n'
               'for k in $KEXTS; do echo "Extensions/$k.kext $LE/$k.kext"; done'),
    "amdgcn": ("amdgcn/install-amdgcn.sh", 'step "4. placing', 'step "5. kernel collection"', "",
               'for b in $BUNDLES $LINKS; do echo "GPUBundles/$b.bundle $GBD/$b.bundle"; done\n'
               'for k in $KEXTS; do echo "Extensions/$k.kext $LE/$k.kext"; done'),
    "inteligpu": ("inteligpu/install-inteligpu.sh", 'step "4. placing', 'step "5. kernel collection"',
                  'gen=haswell; BUNDLES=$(gen_bundles "$gen"); KEXTS="$(gen_fb "$gen") $(gen_accel "$gen")"',
                  'for b in $BUNDLES; do echo "haswell/GPUBundles/$b.bundle $GBD/$b.bundle"; done\n'
                  'echo "common/GPUBundles/$COMPILER $GBD/$COMPILER"\n'
                  'for k in $KEXTS; do echo "haswell/Extensions/$k.kext $LE/$k.kext"; done'),
    "snb": ("snb/install-snb.sh", 'step "4. placing', 'step "5. kernel collection"', "",
            'for b in $BUNDLES; do echo "GPUBundles/$b $GBD/$b"; done\n'
            'for k in $KEXTS; do echo "Extensions/$k.kext $LE/$k.kext"; done'),
    "legacyrm": ("legacyrm/install-legacyrm.sh", 'step "5. placing', 'step "6. kernel collection"',
                 'STAGE=$SET/Extensions; MAJ=26',
                 'for k in $KEXTS; do echo "Extensions/$k.kext $LE/$k.kext"; done'),
}
STANDINS = {
    "chown": "exit 0", "kmutil": "exit 0", "id": "echo 0", "nvram": "exit 0",
    "codesign": 'exit "${CODESIGN_RC:-0}"',
    # every run gets a later stamp, as runs a second apart would
    "date": 'if [ "${1:-}" = "+%Y%m%d-%H%M%S" ]; then n=$(cat "$DATEFILE" 2>/dev/null || echo 0); n=$((n + 1)); '
            'echo $n > "$DATEFILE"; printf "20270101-%06d\\n" $n; else exec /bin/date "$@"; fi',
    # FAIL_CP=<path>: copying that source leaves a partial copy and fails, as a full disk would
    "cp": 'src=""; last=""; for a in "$@"; do src=$last; last=$a; done\n'
          'if [ -n "${FAIL_CP:-}" ] && [ "$src" = "$FAIL_CP" ]; then mkdir -p "$last"; echo partial > "$last/partial"; exit 1; fi\n'
          'exec /bin/cp "$@"',
    # FAIL_RM=all: every removal inside the stand-in /Library is refused, as System Integrity Protection refuses them;
    # FAIL_RM=<path>: only that one is
    "rm": 'if [ -n "${FAIL_RM:-}" ]; then for a in "$@"; do case $a in "$FAKEROOT"/*) [ "$FAIL_RM" = all ] || [ "$a" = "$FAIL_RM" ] && '
          '{ echo "rm: $a: Operation not permitted" >&2; exit 1; };; esac; done; fi\n'
          'exec /bin/rm "$@"',
}


def put(p, value, kind):
    p = pathlib.Path(p)
    p.parent.mkdir(parents=True, exist_ok=True)
    if kind == "link":
        os.symlink(value, p)
    elif kind == "file":
        p.write_text(value)
    else:
        p.mkdir()
        (p / "content").write_text(value)


def get(p):
    p = pathlib.Path(p)
    if p.is_symlink():
        return os.readlink(p)
    if p.is_dir():
        c = p / "content"
        return c.read_text() if c.exists() else "partial" if (p / "partial").exists() else "?"
    return p.read_text() if p.exists() else None


class Kit:
    def __init__(self, name, t, text=None):
        script, s4, s5, extras, pairs = KITS[name]
        self.name, self.t = name, pathlib.Path(t)
        src = text if text is not None else (root / "package" / script).read_text()
        self.src = src
        self.fake = self.t / "root"
        for d in ("Extensions", "GPUBundles"):   # both exist on every Mac
            (self.fake / "Library" / d).mkdir(parents=True)
        self.bin = self.t / "bin"
        self.bin.mkdir(parents=True)
        for n, body in STANDINS.items():
            (self.bin / n).write_text("#!/bin/bash\n" + body + "\n")
            (self.bin / n).chmod(0o755)
        u = src.index('if [ "$UNINSTALL" = 1 ]; then')
        header = src[:u].replace("/Library/", f"{self.fake}/Library/").replace(
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH", f"PATH={self.bin}:/usr/bin:/bin:/usr/sbin:/sbin; export PATH")
        self.header = header
        self.uninstall = src[u:src.index("\nfi\n", u) + 4]
        self.step = src[src.index(s4):src.index(s5)]
        self.extras = extras
        out = self.bash(header + extras + "\n" + pairs)[1]
        self.pairs = [l.split(" ", 1) for l in out.strip().split("\n")]
        self.keepbase = pathlib.Path(self.bash(header + 'echo "$KEEPBASE"')[1].strip())

    def bash(self, text, **env):
        sh = self.t / "run.sh"
        sh.write_text(text)
        e = dict(os.environ, PATH=f"{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin", FAKEROOT=str(self.fake),
                 DATEFILE=str(self.t / "date"), **env)
        r = subprocess.run(["/bin/bash", str(sh)], capture_output=True, text=True, env=e, timeout=60)
        return r.returncode, r.stdout + r.stderr

    def make_set(self, version):
        s = self.t / f"set-{version}"
        if s.exists():
            shutil.rmtree(s)
        for rel, dst in self.pairs:
            kind = "file" if rel.endswith((".dylib", ".txt")) else "dir"
            if self.name == "amdgcn" and rel.split("/")[-1] in ("AGM.bundle", "AGG.bundle"):
                put(s / rel, f"kit-{version}", "link")
            else:
                put(s / rel, f"kit-{version}", kind)
        return s

    def install(self, version, **env):
        s = self.make_set(version)
        return self.bash(self.header + f'SET="{s}"\n' + self.extras + "\n" + self.step + "echo PLACE_DONE\n", **env)

    def remove(self, **env):
        return self.bash(self.header + "UNINSTALL=1\n" + self.uninstall, **env)

    def originals(self):
        """Put an earlier file at the first bundle and the first kext path (what an OS or other driver left there)."""
        firsts = list(dict.fromkeys([self.pairs[0][1], next(d for r, d in self.pairs if d.endswith(".kext"))]))
        for d in firsts:
            put(d, "orig", "link" if os.path.basename(d) in ("AGM.bundle", "AGG.bundle") else
                "file" if d.endswith((".dylib", ".txt")) else "dir")
        return firsts

    def runs(self):
        return sorted(self.keepbase.glob("replaced-*")) if self.keepbase.exists() else []


def block(text):
    return text[text.index("# >>> placement"):text.index("# <<< placement")]


blocks = {n: block((root / "package" / KITS[n][0]).read_text()) for n in KITS}
arm("every kit installer carries the same placement block", len(set(blocks.values())) == 1)


def scenario(name, text=None, label=""):
    """Run the arms on one kit; return {arm key: passed} so a mutant can be judged."""
    res = {}
    pre = f"{label}{name}: "
    arm_ = arm if not label else (lambda *a, **k: None)   # a mutant's arms are judged below, not counted
    with tempfile.TemporaryDirectory() as t:
        k = Kit(name, t, text)
        firsts = k.originals()
        rc, out = k.install("v1")
        ok = rc == 0 and "PLACE_DONE" in out and all(get(d) == "kit-v1" for _, d in k.pairs) \
            and len(k.runs()) == 1 and all(get(k.runs()[0] / os.path.basename(d)) == "orig" for d in firsts)
        res["install"] = ok
        arm_(pre + "an install places every file and keeps the ones it replaced", ok, out[-300:])

    with tempfile.TemporaryDirectory() as t:
        k = Kit(name, t, text)
        firsts = k.originals()
        last_src = str(k.t / "set-v1" / k.pairs[-1][0])
        rc, out = k.install("v1", FAIL_CP=last_src)
        ok = rc != 0 and "PLACE_DONE" not in out and "nothing changed" in out \
            and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs) and not k.runs()
        res["undo"] = ok
        arm_(pre + "a copy failing on the last file puts every replaced file back and leaves no new one", ok,
            f"rc={rc} " + out[-300:] + str([(os.path.basename(d), get(d)) for _, d in k.pairs]))

    with tempfile.TemporaryDirectory() as t:
        k = Kit(name, t, text)
        firsts = k.originals()
        k.install("v1")
        k.install("v2")
        rc, out = k.remove()
        ok = rc == 0 and "_REMOVED" in out and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs) and not k.runs()
        res["restore"] = ok
        arm_(pre + "--uninstall after two installs puts back what was there before the kit, not the kit's first copy", ok,
            f"rc={rc} " + out[-300:] + str([(os.path.basename(d), get(d)) for _, d in k.pairs]))
        rc, out = k.remove()
        ok = rc == 0 and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs)
        res["again"] = ok
        arm_(pre + "--uninstall run again removes nothing it put back", ok, f"rc={rc} " + out[-200:])
        rc, out = k.install("v3")
        ok = rc == 0 and all(get(d) == "kit-v3" for _, d in k.pairs)
        rc, out = k.remove()
        ok = ok and rc == 0 and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs)
        res["cycle"] = ok
        arm_(pre + "an install after an uninstall is removed again the same way", ok, f"rc={rc} " + out[-200:])

    with tempfile.TemporaryDirectory() as t:
        k = Kit(name, t, text)
        firsts = k.originals()
        k.install("v1")
        rc, out = k.remove(FAIL_RM="all")
        ok = rc != 0 and "_REMOVED" not in out and "STOP" in out and all(get(d) == "kit-v1" for _, d in k.pairs)
        res["refused"] = ok
        arm_(pre + "an --uninstall macOS refuses says so, exits non-zero and prints no REMOVED line", ok, f"rc={rc} " + out[-300:])
        rc, out = k.remove()
        ok = rc == 0 and "_REMOVED" in out and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs)
        res["later"] = ok
        arm_(pre + "once removals work, --uninstall finishes and puts the originals back", ok, f"rc={rc} " + out[-300:])

    with tempfile.TemporaryDirectory() as t:
        k = Kit(name, t, text)
        firsts = k.originals()
        k.install("v1")
        rc1, out1 = k.remove(FAIL_RM=k.pairs[-1][1])
        rc, out = k.remove()
        ok = rc1 != 0 and rc == 0 and all(get(d) == ("orig" if d in firsts else None) for _, d in k.pairs)
        res["partial"] = ok
        arm_(pre + "an --uninstall refused part-way, run again, keeps every original it already put back", ok,
             f"rc={rc1},{rc} " + out1[-200:] + out[-200:] + str([(os.path.basename(d), get(d)) for _, d in k.pairs]))
    return res, k


for name in KITS:
    scenario(name)

# legacyrm: what it keeps lives outside /Library/Extensions, root-only; an earlier version's hidden folder is still read.
with tempfile.TemporaryDirectory() as t:
    k = Kit("legacyrm", t)
    k.originals()
    rc, out = k.install("v1")
    le = k.fake / "Library/Extensions"
    hidden = [p.name for p in le.iterdir() if not p.name.endswith(".kext")]
    arm("legacyrm: /Library/Extensions holds only kexts after an install", rc == 0 and hidden == [], str(hidden))
    arm("legacyrm: what it replaced is kept under /Library/NullMoth/legacyrm, readable by root only",
        str(k.keepbase).endswith("/Library/NullMoth/legacyrm") and (k.keepbase.stat().st_mode & 0o777) == 0o700
        and len(k.runs()) == 1 and (k.runs()[0].stat().st_mode & 0o777) == 0o700 and (k.keepbase / "installed").exists(),
        oct(k.keepbase.stat().st_mode))

with tempfile.TemporaryDirectory() as t:
    k = Kit("legacyrm", t)
    le = k.fake / "Library/Extensions"
    first_kext = k.pairs[0][1]
    put(le / ".legacyrm-replaced-20260101-000000" / os.path.basename(first_kext), "orig", "dir")
    for _, d in k.pairs:
        put(d, "kit-old", "dir")
    (le / ".legacyrm-installed").write_text("".join(d + "\n" for _, d in k.pairs))
    rc, out = k.remove()
    arm("legacyrm: --uninstall reads an earlier version's hidden folder and manifest, then removes them",
        rc == 0 and get(first_kext) == "orig" and all(get(d) is None for _, d in k.pairs[1:])
        and [p.name for p in le.iterdir() if not p.name.endswith(".kext")] == [], f"rc={rc} " + out[-300:])

# legacyrm --driver: a failure after the Metal parts were placed (signing the legacy NVK) puts every one of them back.
with tempfile.TemporaryDirectory() as t:
    k = Kit("legacyrm", t)
    drv = k.t / "drv"
    put(drv / "Library/NullMoth/kexts/26/NVAccel.kext", "kit-v1", "dir")
    for b in ("NVMTLDriver.bundle", "NVIDIAShared.bundle", "nvmtl"):
        put(drv / "Library/GPUBundles" / b, "kit-v1", "dir")
    put(k.t / "nvk.dylib", "nvk", "file")
    gb = k.fake / "Library/GPUBundles"
    put(gb / "NVMTLDriver.bundle", "orig", "dir")
    k.extras += f'\nDRV="{drv}"; NVK="{k.t}/nvk.dylib"'
    rc, out = k.install("v1", CODESIGN_RC="1")
    extra = [gb / "NVMTLDriver.bundle", gb / "NVIDIAShared.bundle", gb / "nvmtl", k.fake / "Library/Extensions/NVAccel.kext"]
    arm("legacyrm: a failed NVK signature puts back NVAccel, the plugin bundles and every kext",
        rc != 0 and "nothing changed" in out and get(extra[0]) == "orig" and all(get(p) is None for p in extra[1:])
        and all(get(d) is None for _, d in k.pairs), f"rc={rc} " + out[-300:])
    rc, out = k.install("v1")
    rc2, out2 = k.remove()
    arm("legacyrm: --uninstall removes what --driver placed and puts back the plugin that was there",
        rc == 0 and rc2 == 0 and get(extra[0]) == "orig" and all(get(p) is None for p in extra[1:]), out[-200:] + out2[-200:])

# Mutants: the behaviour as it was must fail the arms above.
kepler = (root / "package" / KITS["kepler"][0]).read_text()
MUTANTS = (
    ("undo", "a failed copy only stops (no undo)",
     'undo_place() {\n  local d n left=""\n', 'undo_place() { fail "$1"; }\nundo_place_unused() {\n  local d n left=""\n'),
    ("refused", "--uninstall ignores refused removals",
     '  if [ -n "$bad" ]; then\n', '  if false; then\n'),
    ("restore", "--uninstall restores from the newest run",
     '| sort | cut -d', '| sort -r | cut -d'),
    ("partial", "--uninstall forgets what it finished",
     '    grep -qxF "$p" "$KEEPBASE/UNINSTALLED" 2>/dev/null && continue\n', ''),
)
for key, what, old, new in MUTANTS:
    arm(f"mutant ({what}): the anchor exists once", kepler.count(old) == 1)
    res, _ = scenario("kepler", kepler.replace(old, new), label="  [mutant] ")
    arm(f"mutant ({what}): this test catches it", res.get(key) is False)
sys.exit(1 if fails else 0)
