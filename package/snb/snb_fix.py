#!/usr/bin/env python3
"""snb_fix.py SETDIR BOARD-ID TEMPLATE

Adapts Apple's macOS 10.13.6 Sandy Bridge graphics kexts (copied into SETDIR/Extensions) for macOS 26:

  AppleIntelHD3000Graphics.kext (the accelerator)
    - the OpenGL, video and GA plug-in names its personalities publish (IOGLBundleName, IOVABundleName,
      IODVDBundleName, and the IOCFPlugInTypes plug-in path) become ../../../Library/GPUBundles/<name>: they are
      resolved from /System/Library/Extensions, so a relative name reaches the copies the kit places in
      /Library/GPUBundles and the sealed system volume is never written.
  AppleIntelSNBGraphicsFB.kext (the framebuffer)
    - Apple's binary holds a fixed list of the twelve Mac models it drives, by board-id (20-character "Mac-..."
      strings, each present once: measured). If BOARD-ID is not one of them, TEMPLATE (one of the twelve, chosen by
      snb_build.sh: a MacBook Pro 8,1 board for a laptop, a Mac mini 5,1 board otherwise, because the framebuffer
      keeps per-model connector tables) is overwritten in place with BOARD-ID, padded with zero bytes to the same
      length, the way OpenCore Legacy Patcher patches it. A BOARD-ID longer than TEMPLATE stops. Already listed: no
      change.

Bundle identifiers stay Apple's: macOS 26.7.1's kernel collections hold neither identifier (measured).
Writes SETDIR/DEVICES, read by install-snb.sh:
    accel <PCI device ids the accelerator matches>  (10.13.6: 0102 0106 0116 0126, and Apple's own typo 0601)
    fb <PCI device ids the framebuffer matches>     (10.13.6: 0102 0106 0116 0126, and 1106 1601)
    board <the board-id the framebuffer now accepts>
(4-digit lowercase hex, Intel vendor 8086 implied).

Exit 0 and "SNB_FIX_OK" when every change applied; anything unexpected exits 1.
"""
import os
import plistlib
import re
import sys

ACCEL, FB = "AppleIntelHD3000Graphics", "AppleIntelSNBGraphicsFB"
KEYS = ("IOGLBundleName", "IOVABundleName", "IODVDBundleName")
REL = "../../../Library/GPUBundles/"
# The board-ids Apple's 10.13.6 framebuffer lists (the same twelve OpenCore Legacy Patcher documents), split by kind.
LAPTOP = ("Mac-94245B3640C91C81", "Mac-94245A3940C91C80", "Mac-942459F5819B171B", "Mac-C08A6BB70A942AC2",
          "Mac-742912EFDBEE19B3", "Mac-94245AF5819B141B")
DESKTOP = ("Mac-8ED6AF5B48C039E1", "Mac-4BC72D62AD45599E", "Mac-7BA5B2794B2CDB12", "Mac-942B5BF58194151B",
           "Mac-942B59F58194171B", "Mac-942B5B3A40C91381")


def die(msg):
    sys.exit(f"snb_fix: {msg}")


def load(p):
    with open(p, "rb") as f:
        return plistlib.load(f)


def save(p, d):
    tmp = p + ".tmp"
    with open(tmp, "wb") as f:
        plistlib.dump(d, f)
    os.replace(tmp, p)


def ids(pers):
    """Device ids of every display-class personality ('IOPCIPrimaryMatch' / 'IOPCIMatch' entries are 0xDDDDVVVV)."""
    out = set()
    for per in pers.values():
        if not str(per.get("IOPCIClassMatch", "")).lower().startswith("0x0300"):
            continue
        for key in ("IOPCIPrimaryMatch", "IOPCIMatch"):
            for w in str(per.get(key, "")).split():
                w = w.lower().split("&")[0]
                # Apple's 10.13.6 framebuffer writes two of its entries without the 0x (measured: "01168086 01268086")
                w = w[2:] if w.startswith("0x") else w
                if not re.fullmatch(r"[0-9a-f]{8}", w):
                    die(f"unexpected match entry {w!r}")
                if w[4:] != "8086":
                    die(f"match entry {w!r} is not an Intel device")
                out.add(w[:4])
    return out


def fix_accel(ex):
    p = f"{ex}/{ACCEL}.kext/Contents/Info.plist"
    d = load(p)
    n = 0
    for per in d.get("IOKitPersonalities", {}).values():
        for k in KEYS:
            v = per.get(k)
            if isinstance(v, str) and v.startswith(REL):
                n += 1  # already adapted (a second run over the same set)
            elif isinstance(v, str):
                if "/" in v:
                    die(f"{ACCEL}: {k} = {v!r} is not a plain bundle name")
                per[k] = REL + v
                n += 1
        cf = per.get("IOCFPlugInTypes")
        if isinstance(cf, dict):
            for t, v in list(cf.items()):
                if isinstance(v, str) and v.startswith(REL):
                    n += 1
                elif isinstance(v, str):
                    if "/" in v:
                        die(f"{ACCEL}: IOCFPlugInTypes {t} = {v!r} is not a plain plug-in name")
                    cf[t] = REL + v
                    n += 1
    if n == 0:
        die(f"{ACCEL}: no OpenGL/video/GA bundle name found")
    a_ids = ids(d.get("IOKitPersonalities", {}))
    save(p, d)
    print(f"   {ACCEL}: {n} bundle names now point at /Library/GPUBundles")
    return a_ids


def fix_board(ex, board, template):
    p = f"{ex}/{FB}.kext/Contents/MacOS/{FB}"
    with open(p, "rb") as f:
        data = bytearray(f.read())
    listed = [b for b in LAPTOP + DESKTOP if data.count(b.encode()) >= 1]
    if len(listed) != len(LAPTOP + DESKTOP):
        die(f"{FB}: expected the 12 known board-ids in the binary, found {len(listed)}")
    if board in listed:
        print(f"   {FB}: board-id {board} is Apple's own; no change")
        return
    if template not in LAPTOP + DESKTOP:
        die(f"template {template} is not one of the framebuffer's twelve board-ids")
    nb = board.encode()
    tb = template.encode()
    if len(nb) > len(tb):
        die(f"board-id {board} is longer than the {len(tb)} bytes the framebuffer's slots hold")
    n = data.count(tb)
    if n != 1:
        die(f"{FB}: {template} appears {n} times, expected once")
    i = data.find(tb)
    data[i:i + len(tb)] = nb + bytes(len(tb) - len(nb))
    tmp = p + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, p)
    print(f"   {FB}: {template} ({'laptop' if template in LAPTOP else 'desktop'} tables) now answers to {board}")


def main():
    if len(sys.argv) != 4:
        die(__doc__.strip().splitlines()[0])
    setdir, board, template = sys.argv[1:]
    if not re.fullmatch(r"Mac-[0-9A-F]{16}", board):
        die(f"board-id {board!r} is not of the Mac-XXXXXXXXXXXXXXXX form")
    ex = f"{setdir}/Extensions"
    a_ids = fix_accel(ex)
    fix_board(ex, board, template)
    f_ids = ids(load(f"{ex}/{FB}.kext/Contents/Info.plist").get("IOKitPersonalities", {}))
    if not a_ids or not f_ids:
        die("a kext lists no Intel device ids")
    tmp = f"{setdir}/DEVICES.tmp"
    with open(tmp, "w") as h:
        h.write("accel " + " ".join(sorted(a_ids)) + "\n")
        h.write("fb " + " ".join(sorted(f_ids)) + "\n")
        h.write(f"board {board}\n")
    os.replace(tmp, f"{setdir}/DEVICES")
    print(f"   device ids: accelerator {' '.join(sorted(a_ids))}; framebuffer {' '.join(sorted(f_ids))}")
    print("SNB_FIX_OK")


if __name__ == "__main__":
    main()
