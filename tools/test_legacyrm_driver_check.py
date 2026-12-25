#!/usr/bin/env python3
"""install-legacyrm.sh --driver/--nvk place a kernel extension and the code every Metal app loads, as root, from paths
the caller gives. Neither is taken unchecked: the legacy NVK must match the pin in the script (empty in a shipped kit,
so --nvk is refused), and the driver package is copied into the run's private folder and must match its own
SHA256SUMS there, list every file it holds and hold no link that leaves it.

The script's own start (arguments, private copy, these checks) runs under /bin/bash against a temp tree, with
stand-ins for id, sw_vers and chown; /var/tmp is pointed into the temp folder. Nothing outside it is written.
Run: python3 tools/test_legacyrm_driver_check.py [repo root]"""
import hashlib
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


SRC = (root / "package/legacyrm/install-legacyrm.sh").read_text()
PIN_LINE = 'NVK_SHA256=""\n'
arm("the script holds an empty NVK pin (a shipped kit pins no legacy NVK)", SRC.count(PIN_LINE) == 1)
START = SRC[:SRC.index('step "1. this Mac"')]


def tree(t):
    """A set, a driver package with a complete SHA256SUMS, and a legacy NVK."""
    t = pathlib.Path(t)
    (t / "set").mkdir()
    (t / "set/SHA256SUMS").write_text("")
    drv = t / "drv"
    files = {"Library/NullMoth/kexts/26/NVAccel.kext/Contents/MacOS/NVAccel": b"accel",
             "Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver": b"plugin",
             "Library/GPUBundles/NVIDIAShared.bundle/Contents/Info.plist": b"shared",
             "Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib": b"nvk-turing"}
    for rel, data in files.items():
        (drv / rel).parent.mkdir(parents=True, exist_ok=True)
        (drv / rel).write_bytes(data)
    (drv / "SHA256SUMS").write_text("".join(f"{hashlib.sha256(d).hexdigest()}  ./{r}\n" for r, d in files.items()))
    (t / "nvk.dylib").write_bytes(b"legacy nvk NVRMLegacy")
    b = t / "bin"
    b.mkdir()
    for n, body in (("id", 'echo "${FAKE_UID:-0}"'), ("sw_vers", 'echo 26.7.1'), ("chown", "exit 0")):
        (b / n).write_text(f"#!/bin/bash\n{body}\n")
        (b / n).chmod(0o755)
    (t / "vt").mkdir()
    return t, drv


def run(t, text, args, **env):
    sh = t / "start.sh"
    sh.write_text(text.replace("/var/tmp/", f"{t}/vt/") + 'echo PRECHECK_OK\necho "DRV=$DRV"\necho "NVK=$NVK"\n')
    e = dict(os.environ, PATH=f"{t}/bin:/usr/bin:/bin:/usr/sbin:/sbin", **env)
    r = subprocess.run(["/bin/bash", str(sh), *args], capture_output=True, text=True, env=e, timeout=60)
    return r.returncode, r.stdout + r.stderr


def pinned(t, text):
    return text.replace(PIN_LINE, f'NVK_SHA256="{hashlib.sha256((t / "nvk.dylib").read_bytes()).hexdigest()}"\n')


def scenarios(text, report):
    res = {}
    with tempfile.TemporaryDirectory() as t:
        t, drv = tree(t)
        args = [str(t / "set"), "--driver", str(drv), "--nvk", str(t / "nvk.dylib")]
        rc, out = run(t, text, args)
        res["unpinned"] = ok = rc != 0 and "PRECHECK_OK" not in out and "pins no legacy NVK" in out
        report("a shipped kit (no pinned NVK) refuses --driver and --nvk", ok, out[-200:])
        p = pinned(t, text)
        rc, out = run(t, p, args)
        shared = drv / "Library/GPUBundles/NVIDIAShared.bundle"
        res["good"] = ok = rc == 0 and "PRECHECK_OK" in out and f"DRV={t}/vt/nullmoth-kitset." in out and f"NVK={t}/vt/nullmoth-kitset." in out
        report("with the pinned NVK and a complete package, both are taken from the run's private copy", ok, out[-300:])
        sums = (drv / "SHA256SUMS").read_text()
        shutil.move(str(shared), str(t / "shared.aside"))
        (drv / "SHA256SUMS").write_text("".join(l for l in sums.splitlines(True) if "NVIDIAShared" not in l))
        rc, out = run(t, p, args)
        report("a package without NVIDIAShared.bundle (current releases) is accepted", rc == 0 and "PRECHECK_OK" in out, out[-300:])
        shutil.move(str(t / "shared.aside"), str(shared))
        (drv / "SHA256SUMS").write_text(sums)
        rc, out = run(t, p, args[:3])
        report("--driver without --nvk is refused", rc != 0 and "go together" in out, out[-200:])
        rc, out = run(t, p, args, FAKE_UID="501")
        report("without sudo they are refused", rc != 0 and "need sudo" in out, out[-200:])
        (t / "other.dylib").write_bytes(b"something else NVRMLegacy")
        rc, out = run(t, p, args[:4] + [str(t / "other.dylib")])
        res["nvk"] = ok = rc != 0 and "PRECHECK_OK" not in out
        report("an NVK that is not the pinned build is refused", ok, out[-200:])
        plug = drv / "Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
        plug.write_bytes(b"swapped")
        rc, out = run(t, p, args)
        res["sums"] = ok = rc != 0 and "PRECHECK_OK" not in out
        report("a driver file that differs from SHA256SUMS is refused", ok, out[-200:])
        plug.write_bytes(b"plugin")
        extra = drv / "Library/GPUBundles/nvmtl/extra.dylib"
        extra.write_bytes(b"unlisted")
        rc, out = run(t, p, args)
        res["unlisted"] = ok = rc != 0 and "PRECHECK_OK" not in out and "does not list" in out
        report("a driver file SHA256SUMS does not list is refused", ok, out[-200:])
        extra.unlink()
        os.symlink("/etc/hosts", drv / "Library/GPUBundles/nvmtl/link.dylib")
        rc, out = run(t, p, args)
        res["link"] = ok = rc != 0 and "leaves the package" in out
        report("a driver link that leaves the package is refused", ok, out[-200:])
        (drv / "Library/GPUBundles/nvmtl/link.dylib").unlink()
        rc, out = run(t, p, args)
        report("control: the same package, put right, passes again", rc == 0 and "PRECHECK_OK" in out, out[-200:])
    return res


scenarios(START, arm)

# Mutants: each check taken out must fail the arm that covers it.
PIN_CHECK = '  [ -n "$NVK_SHA256" ] || fail "--nvk: this kit pins no legacy NVK build, so it installs none; nothing changed"\n'
NVK_CMP = '[ "$(shasum -a 256 "$SETP/nvk.dylib" | cut -d\' \' -f1)" = "$NVK_SHA256" ] ||'
MUTANTS = (
    ("unpinned", "any NVK taken, as before", ((PIN_CHECK, ""), (NVK_CMP, "true ||"))),
    ("nvk", "NVK hash not compared", ((NVK_CMP, "true ||"),)),
    ("sums", "driver not checked against SHA256SUMS", (('(cd "$DRV" && shasum -a 256 --strict -c SHA256SUMS --quiet) ||', "true ||"),)),
    ("unlisted", "unlisted files not looked for", (('[ -z "$(LC_ALL=C comm -13', '[ -n "$(LC_ALL=C comm -13'),)),
)
for key, what, subs in MUTANTS:
    text = START
    for old, new in subs:
        arm(f"mutant ({what}): the anchor exists once: {old[:30]}", text.count(old) == 1)
        text = text.replace(old, new)
    res = scenarios(text, lambda *a: None)
    arm(f"mutant ({what}): this test catches it", res.get(key) is False)
sys.exit(1 if fails else 0)
