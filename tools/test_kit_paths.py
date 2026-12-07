#!/usr/bin/env python3
"""The kits' path rewriters (package/amdgcn/amdgcn_paths.py, package/inteligpu/intel_paths.py) on small built files:
library names under /System/Library/Extensions move to /Library/GPUBundles, with Apple's developer tools absent from
PATH (a user's Mac has none: otool and install_name_tool are stubs there). Needs cc to build the samples.
Run: python3 tools/test_kit_paths.py"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(HERE, "package"))
import macho_names  # noqa: E402

fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += 0 if ok else 1


if not shutil.which("cc"):
    print("note: no compiler here; nothing run")
    sys.exit(0)
OLDLIB = "/System/Library/Extensions/AMDRadeonX4000GLDriver.bundle/Contents/MacOS/libTest.dylib"
with tempfile.TemporaryDirectory() as t:
    open(os.path.join(t, "l.c"), "w").write('const char *where(void){return "/System/Library/Extensions/AMDRadeonX4000GLDriver.bundle";}\n')
    open(os.path.join(t, "m.c"), "w").write("const char *where(void); int main(void){return !where();}\n")
    lib, exe = os.path.join(t, "libTest.dylib"), os.path.join(t, "prog")
    subprocess.run(["cc", "-arch", "x86_64", "-dynamiclib", os.path.join(t, "l.c"), "-install_name", OLDLIB, "-o", lib], check=True, capture_output=True)
    subprocess.run(["cc", "-arch", "x86_64", os.path.join(t, "m.c"), lib, "-o", exe], check=True, capture_output=True)
    # a PATH and /usr/bin stand-in with no developer tools: any call to them would fail the run
    env = dict(os.environ, PATH="/nonexistent")
    for script in ("amdgcn/amdgcn_paths.py", "inteligpu/intel_paths.py"):
        a, b = os.path.join(t, "a.dylib"), os.path.join(t, "a.prog")
        shutil.copy(lib, a)
        shutil.copy(exe, b)
        src = open(os.path.join(HERE, "package", script)).read()
        arm(f"{script}: calls no developer tool", "otool" not in src.replace("otool and install_name_tool are stubs", "") and "subprocess" not in src)
        r = subprocess.run([sys.executable, os.path.join(HERE, "package", script), a, b], capture_output=True, text=True, env=env)
        na, nb = macho_names.names(open(a, "rb").read()), macho_names.names(open(b, "rb").read())
        moved = True
        want = OLDLIB.replace("/System/Library/Extensions/", "/Library/GPUBundles/")
        arm(f"{script}: runs without them and moves the name",
            r.returncode == 0 and ("LC_ID_DYLIB", want) in na and ("LC_LOAD_DYLIB", want) in nb, r.stdout + r.stderr + str(na) + str(nb))
        if moved and shutil.which("codesign"):
            subprocess.run(["codesign", "-f", "-s", "-", a], capture_output=True)
            arm(f"{script}: the rewritten library signs and verifies", subprocess.run(["codesign", "-v", a], capture_output=True).returncode == 0)
sys.exit(1 if fails else 0)
