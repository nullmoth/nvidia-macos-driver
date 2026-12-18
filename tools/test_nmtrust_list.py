#!/usr/bin/env python3
"""install.sh's code-signing allow-list step, run on its own in a temporary tree.

The step (between "The code-signing allow-list for NMTrust" and the live collection build) hashes every program file the
driver installs and writes them into NMTrustList.kext. Arms:
  - every library and bundle in the plugin's folders is listed, with the cdhash codesign reports
  - programs (started, not loaded), files outside those folders, the shader caches and non-Mach-O files are not listed
  - an unsigned program file is left out with a note and the install goes on (macOS checks that file as usual)
  - an unsigned plugin stops the install (with code signing on the driver could not load)
  - no program files at all stops the install
  - mutant: a step that does not require the plugin passes an unsigned plugin (the arm above must catch it)
Needs codesign and cc (Xcode command line tools). Run: python3 tools/test_nmtrust_list.py
"""
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = open(os.path.join(HERE, "package", "install.sh")).read()
START = SRC.index("# The code-signing allow-list for NMTrust")
END = SRC.index('NEWKC="$KC.nullmoth-install-new"; rm -f "$NEWKC"\nkmutil create', START)
STEP = SRC[START:END]
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += 0 if ok else 1


def dylib(path, sign=True):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    c = path + ".c"
    open(c, "w").write("int f(void){return %d;}\n" % (len(path) % 97))
    subprocess.run(["cc", "-arch", "x86_64", "-dynamiclib", c, "-o", path], check=True, capture_output=True)
    os.unlink(c)
    if sign:
        subprocess.run(["codesign", "-fs", "-", path], check=True, capture_output=True)


def cdhash(path):
    out = subprocess.run(["codesign", "-dvvv", "--arch", "x86_64", path], capture_output=True, text=True).stderr
    return re.search(r"^CDHash=([0-9a-f]{40})", out, re.M).group(1)


def run(step, tree):
    shim = os.path.join(tree, "shim")
    os.makedirs(shim, exist_ok=True)
    for tool in ("chown",):                      # the real step runs as root; a test user cannot chown to root
        p = os.path.join(shim, tool)
        open(p, "w").write("#!/bin/sh\nexit 0\n")
        os.chmod(p, 0o755)
    script = (f'set -u\nGB="{tree}/GB"; HERE="{tree}/pkg"; T="{tree}/T"; EXT="{tree}/EXT"; BK="{tree}/BK"; KEXTS="NVRM"\n'
              'die() { echo "DIE: $*"; exit 7; }\nok() { echo "OK $*"; }\n' + step + '\necho "KEXTS=$KEXTS"\n')
    env = dict(os.environ, PATH=shim + ":" + os.environ["PATH"])
    return subprocess.run(["/bin/bash", "-c", script], capture_output=True, text=True, env=env)


def tree_with(files_signed, files_unsigned=(), extra=()):
    t = tempfile.mkdtemp()
    for d in ("T", "EXT", "BK", "pkg/Library/NullMoth"):
        os.makedirs(os.path.join(t, d), exist_ok=True)
    shutil.copy(os.path.join(HERE, "kexts", "NMTrustList", "Info.plist.in"), os.path.join(t, "pkg/Library/NullMoth/NMTrustList.plist"))
    for f in files_signed:
        dylib(os.path.join(t, f))
    for f in files_unsigned:
        dylib(os.path.join(t, f), sign=False)
    for f in extra:
        os.makedirs(os.path.dirname(os.path.join(t, f)), exist_ok=True)
        open(os.path.join(t, f), "w").write("not a program\n")
    return t


def listed(t):
    p = plistlib.load(open(os.path.join(t, "EXT/NMTrustList.kext/Contents/Info.plist"), "rb"))
    return [h.hex() for h in p["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]]


programs = ["GB/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver", "GB/nvmtl/libvulkan_nouveau.dylib",
            "GB/NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib"]
ignored = ["pkg/Library/NullMoth/kexts/NMTrust.kext/Contents/MacOS/NMTrust", "GB/nvmtl/aircache/x.dylib",
           "pkg/Library/NullMoth/vulkan/libvulkan.1.dylib"]
t = tree_with(programs + ignored, extra=["GB/nvmtl/nvrm610.conf", "GB/NVMTLDriver.bundle/Contents/Info.plist"])
r = run(STEP, t)
arm("the step completes on a tree of signed program files", r.returncode == 0 and "KEXTS=NVRM NMTrustList" in r.stdout, r.stdout + r.stderr)
if r.returncode == 0:
    got = listed(t)
    want = sorted(cdhash(os.path.join(t, f)) for f in programs)
    arm("every program file is listed with the cdhash codesign reports", sorted(got) == want, f"{got} vs {want}")
    arm("files outside the plugin's folders, shader caches and non-program files are not listed",
        not ({cdhash(os.path.join(t, f)) for f in ignored} & set(got)))
shutil.rmtree(t)

t = tree_with(programs, files_unsigned=["GB/nvmtl/libunsigned.dylib"])
r = run(STEP, t)
arm("an unsigned program file is left out with a note and the install goes on",
    r.returncode == 0 and "not on the code-signing list" in r.stdout and "libunsigned.dylib" in r.stdout
    and sorted(listed(t)) == sorted(cdhash(os.path.join(t, f)) for f in programs), r.stdout + r.stderr)
shutil.rmtree(t)

t = tree_with(programs[1:], files_unsigned=[programs[0]])
r = run(STEP, t)
arm("an unsigned plugin stops the install", r.returncode == 7 and "plugin's code signature could not be read" in r.stdout, r.stdout)
mutant = STEP.replace('[ "$plug" = 1 ] || die', '[ "$plug" = 1 ] || true || die')
r2 = run(mutant, t)
arm("mutant: without the plugin requirement the unsigned plugin passes (the arm above catches it)", r2.returncode == 0, r2.stdout)
shutil.rmtree(t)

# The list kext has no code, so its personality must name the kext that holds its class (IOKit's) as its bundle; the
# kernel then records the list kext under IOPersonalityPublisher on the registry entry, and that is the name NMTrust
# has to compare. Comparing the entry's CFBundleIdentifier instead finds Apple's name and an empty list (measured).
tpl = plistlib.load(open(os.path.join(HERE, "kexts", "NMTrustList", "Info.plist.in"), "rb"))
pers = tpl["IOKitPersonalities"]["NMTrustList"]
kext_src = open(os.path.join(HERE, "kexts", "NMTrust", "nmtrust.cpp")).read()
arm("the list kext is named com.nullmoth.NMTrustList and its personality's bundle is IOKit's, not its own",
    tpl["CFBundleIdentifier"] == "com.nullmoth.NMTrustList" and pers["CFBundleIdentifier"] == "com.apple.kpi.iokit"
    and pers["IOClass"] == "IOService" and pers["NMTrustList"] is True, str(pers.get("CFBundleIdentifier")))
arm("NMTrust takes the list's owner from IOPersonalityPublisher and compares it with the list kext's name",
    'getProperty("IOPersonalityPublisher")' in kext_src and 'isEqualTo("com.nullmoth.NMTrustList")' in kext_src)

t = tree_with([])
r = run(STEP, t)
arm("no program files at all stops the install", r.returncode == 7 and "plugin's code signature could not be read" in r.stdout, r.stdout)
shutil.rmtree(t)
sys.exit(1 if fails else 0)
