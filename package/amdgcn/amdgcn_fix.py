#!/usr/bin/env python3
"""amdgcn_fix.py EXTENSIONS_DIR AMDSUPPORT_VERSION

Adapts Apple's macOS 12 AMD GCN 1-3 kexts (copied into EXTENSIONS_DIR) to load beside macOS 26's own AMD drivers.
Every change below was measured against macOS 26.7.1 (see docs/AMD-GCN.md):

  AMD7000/8000/9000Controller.kext
    - depend on the AMDSupport.kext macOS 26 ships (AMDSUPPORT_VERSION, read from the running system by the
      caller). Its 25 base classes the controllers subclass have the same vtable sizes in macOS 12 and macOS 26.
  AMDRadeonX4000.kext, AMDRadeonX4000HWServices.kext (+ its HWLibs plug-ins)
    - new bundle identifiers (com.nullmoth.legacy.*): macOS 26 ships kexts with Apple's identifiers for Polaris;
    - Polaris personalities removed: Polaris stays with macOS 26's own driver, this set serves GCN 1-3 only;
    - the Metal and OpenGL bundle names the accelerator publishes (fixed 32-byte slots in __TEXT,__const) point
      into /Library/GPUBundles as AGM (Metal) and AGG (OpenGL), links the build makes to the real bundles, so the
      sealed system volume is never written;
    - the video decode bundle names in the personalities point there too (plain names, no length limit there).

Exit 0 and "AMDGCN_FIX_OK" when every change applied exactly once; anything unexpected stops with exit 1.
"""
import os
import plistlib
import subprocess
import sys

PREFIX_OLD = "com.apple.kext."
PREFIX_NEW = "com.nullmoth.legacy."
POLARIS = ("Baffin", "Ellesmere", "Polaris", "Lexa")
# name in the kext -> relative name Metal / OpenGL resolve from /System/Library/Extensions (31 characters max)
SLOTS = {
    b"AMDMTLBronzeDriver": b"../../../Library/GPUBundles/AGM",
    b"AMDRadeonX4000GLDriver": b"../../../Library/GPUBundles/AGG",
}
VA = {v: "../../../Library/GPUBundles/" + v for v in ("AMDRadeonVADriver", "AMDRadeonVADriver2")}


def die(msg):
    sys.exit(f"amdgcn_fix: {msg}")


def load(p):
    with open(p, "rb") as f:
        return plistlib.load(f)


def save(p, d):
    tmp = p + ".tmp"
    with open(tmp, "wb") as f:
        plistlib.dump(d, f)
    os.replace(tmp, p)


def rename_kmod(kext, old, new):
    """The executable's kmod_info names its bundle in a 64-byte field; it must match the plist."""
    exe = load(f"{kext}/Contents/Info.plist").get("CFBundleExecutable")
    b = f"{kext}/Contents/MacOS/{exe}"
    # Apple's signature names the bundle too; it is replaced by the ad-hoc signature at the end of the build
    r = subprocess.run(["/usr/bin/codesign", "--remove-signature", b], capture_output=True, text=True)
    if r.returncode != 0 and "not signed" not in r.stderr:
        die(f"{b}: could not remove the signature: {r.stderr.strip()}")
    with open(b, "rb") as f:
        data = bytearray(f.read())
    key = old.encode() + b"\0"
    at = data.find(key)
    if at < 0:
        return 0
    if data.find(key, at + 1) >= 0 or len(new) > 63 or any(data[at + len(key):at + 64]):
        die(f"{b}: kmod name {old!r} is not one zero-padded 64-byte field")
    data[at:at + 64] = new.encode() + b"\0" * (64 - len(new))
    tmp = b + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, b)
    return 1


def rename_ids(d, kext):
    bid = d.get("CFBundleIdentifier", "")
    if not bid.startswith(PREFIX_OLD):
        die(f"unexpected bundle identifier {bid!r}")
    d["CFBundleIdentifier"] = PREFIX_NEW + bid[len(PREFIX_OLD):]
    rename_kmod(kext, bid, d["CFBundleIdentifier"])
    for per in d.get("IOKitPersonalities", {}).values():
        if per.get("CFBundleIdentifier") == bid:
            per["CFBundleIdentifier"] = d["CFBundleIdentifier"]


def drop_polaris(d, where):
    pers = d.get("IOKitPersonalities", {})
    gone = [k for k, v in pers.items() if any(p in k or p in str(v.get("IOClass", "")) for p in POLARIS)]
    for k in gone:
        del pers[k]
    if not pers:
        die(f"{where}: no personality left")
    return len(gone)


def main():
    if len(sys.argv) != 3:
        die(__doc__.strip().splitlines()[0])
    ex, sup = sys.argv[1], sys.argv[2]
    if not sup or not sup[0].isdigit():
        die(f"bad AMDSupport version {sup!r}")

    for k in ("AMD7000Controller", "AMD8000Controller", "AMD9000Controller"):
        p = f"{ex}/{k}.kext/Contents/Info.plist"
        d = load(p)
        libs = d.get("OSBundleLibraries", {})
        if "com.apple.kext.AMDSupport" not in libs:
            die(f"{k}: no AMDSupport dependency")
        libs["com.apple.kext.AMDSupport"] = sup
        save(p, d)
        print(f"   {k}: AMDSupport dependency -> {sup}")

    p = f"{ex}/AMDRadeonX4000.kext/Contents/Info.plist"
    d = load(p)
    rename_ids(d, f"{ex}/AMDRadeonX4000.kext")
    n = drop_polaris(d, "AMDRadeonX4000")
    nva = 0
    for per in d["IOKitPersonalities"].values():
        v = per.get("IODVDBundleName")
        if v in VA:
            per["IODVDBundleName"] = VA[v]
            nva += 1
    if nva == 0:
        die("AMDRadeonX4000: no video bundle name found")
    save(p, d)
    print(f"   AMDRadeonX4000: {d['CFBundleIdentifier']}, {n} Polaris personalities removed, {nva} video names moved")

    b = f"{ex}/AMDRadeonX4000.kext/Contents/MacOS/AMDRadeonX4000"
    with open(b, "rb") as f:
        data = bytearray(f.read())
    for old, new in SLOTS.items():
        if len(new) > 31:
            die(f"{new!r} longer than its 32-byte slot")
        key = old + b"\0"
        locs, at = [], data.find(key)
        while at >= 0:
            locs.append(at)
            at = data.find(key, at + 1)
        if not locs:
            die(f"{old!r} not found")
        # one table per chip family (SI, CI, VI) names the bundles, each name in a zero-padded 32-byte slot
        for at in locs:
            if any(data[at + len(old):at + 32]):
                die(f"{old!r} at {at:#x} is not a 32-byte zero-padded slot")
        for at in locs:
            data[at:at + 32] = new + b"\0" * (32 - len(new))
        print(f"   AMDRadeonX4000: {old.decode()} -> {new.decode()} ({len(locs)} slots)")
    tmp = b + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, b)

    hw = f"{ex}/AMDRadeonX4000HWServices.kext"
    p = f"{hw}/Contents/Info.plist"
    d = load(p)
    rename_ids(d, hw)
    n = drop_polaris(d, "AMDRadeonX4000HWServices")
    save(p, d)
    print(f"   AMDRadeonX4000HWServices: {d['CFBundleIdentifier']}, {n} Polaris personalities removed")
    plug = f"{hw}/Contents/PlugIns"
    for k in sorted(os.listdir(plug)):
        p = f"{plug}/{k}/Contents/Info.plist"
        d = load(p)
        rename_ids(d, f"{plug}/{k}")
        save(p, d)
    print(f"   HWLibs plug-ins renamed: {len(os.listdir(plug))}")
    print("AMDGCN_FIX_OK")


if __name__ == "__main__":
    main()
