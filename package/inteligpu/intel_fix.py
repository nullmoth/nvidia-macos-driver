#!/usr/bin/env python3
"""intel_fix.py SETDIR ACCELERATOR FRAMEBUFFER

Adapts one generation's Apple Intel graphics kexts (copied into SETDIR/Extensions) for macOS 26:

  ACCELERATOR.kext (AppleIntelHD4000Graphics, AppleIntelHD5000Graphics, AppleIntelBDWGraphics)
    - the Metal, OpenGL and video bundle names its personalities publish (MetalPluginName, IOGLBundleName,
      IODVDBundleName, IOVABundleName) become ../../../Library/GPUBundles/<name>: Metal, OpenGL and video resolve
      these names from /System/Library/Extensions, so a relative name reaches the copies the kit places in
      /Library/GPUBundles and the sealed system volume is never written. The kext binaries do not carry these
      names themselves (measured: only the key string MetalPluginName appears in them).
  FRAMEBUFFER.kext is not changed: its imports, dependencies and parent classes all match macOS 26 as shipped.

Bundle identifiers stay Apple's: macOS 26.7.1's kernel collections hold none of these six identifiers (measured), so
nothing clashes. The installer reads SETDIR/DEVICES, written here from the kexts' own match lists:
    accel <PCI device ids the accelerator matches>
    fb <PCI device ids the framebuffer matches>
(4-digit lowercase hex, Intel vendor 8086 implied).

Exit 0 and "INTEL_FIX_OK" when every change applied; anything unexpected exits 1.
"""
import os
import plistlib
import sys

KEYS = ("MetalPluginName", "IOGLBundleName", "IODVDBundleName", "IOVABundleName")
REL = "../../../Library/GPUBundles/"


def die(msg):
    sys.exit(f"intel_fix: {msg}")


def load(p):
    with open(p, "rb") as f:
        return plistlib.load(f)


def save(p, d):
    tmp = p + ".tmp"
    with open(tmp, "wb") as f:
        plistlib.dump(d, f)
    os.replace(tmp, p)


def ids(pers):
    """Device ids of every display-class personality: 'IOPCIPrimaryMatch' / 'IOPCIMatch' entries are 0xDDDDVVVV.
    Personalities without a display class match (the management-engine driver beside Capri, 8086:1e3a) are skipped."""
    out = set()
    for per in pers.values():
        if not str(per.get("IOPCIClassMatch", "")).lower().startswith("0x0300"):
            continue
        for key in ("IOPCIPrimaryMatch", "IOPCIMatch"):
            for w in str(per.get(key, "")).split():
                w = w.lower().split("&")[0]
                if not w.startswith("0x") or len(w) != 10:
                    die(f"unexpected match entry {w!r}")
                if w[6:] != "8086":
                    die(f"match entry {w!r} is not an Intel device")
                out.add(w[2:6])
    return out


def main():
    if len(sys.argv) != 4:
        die(__doc__.strip().splitlines()[0])
    setdir, accel, fb = sys.argv[1:]
    ex = f"{setdir}/Extensions"

    p = f"{ex}/{accel}.kext/Contents/Info.plist"
    d = load(p)
    n = 0
    for per in d.get("IOKitPersonalities", {}).values():
        for k in KEYS:
            v = per.get(k)
            if isinstance(v, str) and not v.startswith("../"):
                if "/" in v:
                    die(f"{accel}: {k} = {v!r} is not a plain bundle name")
                per[k] = REL + v
                n += 1
    if n == 0:
        die(f"{accel}: no Metal/OpenGL/video bundle name found")
    a_ids = ids(d["IOKitPersonalities"])
    save(p, d)
    print(f"   {accel}: {n} bundle names now point at /Library/GPUBundles")

    f_ids = ids(load(f"{ex}/{fb}.kext/Contents/Info.plist").get("IOKitPersonalities", {}))
    if not a_ids or not f_ids:
        die("a kext lists no Intel device ids")
    tmp = f"{setdir}/DEVICES.tmp"
    with open(tmp, "w") as h:
        h.write("accel " + " ".join(sorted(a_ids)) + "\n")
        h.write("fb " + " ".join(sorted(f_ids)) + "\n")
    os.replace(tmp, f"{setdir}/DEVICES")
    print(f"   device ids: accelerator {len(a_ids)}, framebuffer {len(f_ids)}")
    print("INTEL_FIX_OK")


if __name__ == "__main__":
    main()
