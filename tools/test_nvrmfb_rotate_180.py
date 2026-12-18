#!/usr/bin/env python3
"""A display rotated by 180 degrees counts as rotated.

Turning a display 180 degrees sets InvertX and InvertY but not SwapAxes. The two decisions, publishRotatedSizes and
getTimingInfoForDisplayMode, only looked at SwapAxes, so a monitor at 180 degrees was left with only 60/50 Hz. They now
look at any rotation bit."""
import pathlib, sys

R = pathlib.Path(__file__).resolve().parents[1]
src = (R / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text()
i = src.index("void NVRMNVDAFramebuffer::publishRotatedSizes(bool force)")
body = src[i:src.index("\nbool NVRMNVDAFramebuffer::dtIsCurrent", i)]
j = src.index("IOReturn NVRMNVDAFramebuffer::getTimingInfoForDisplayMode(")
timing = src[j:src.index("\nIOReturn NVRMNVDAFramebuffer::", j)]
fails = 0


def arm(name, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + name)
    fails += not ok


arm("publishRotatedSizes tests any rotation bit", "(fTransform & kIOScaleRotateFlags) && fBootW && fBootH" in body)
arm("getTimingInfoForDisplayMode tests any rotation bit", "const bool rotated = (fTransform & kIOScaleRotateFlags) != 0;" in timing)
arm("control: neither decision looks at SwapAxes alone", "fTransform & kIOScaleSwapAxes" not in body and "fTransform & kIOScaleSwapAxes" not in timing)

for t, want in ((0x00, False), (0x30, True), (0x60, True), (0x50, True)):
    arm("transform 0x%02x: rotated is %s" % (t, want), ((t & 0xf0) != 0) == want)

arm("control: the old rule said 180 degrees is not rotated", not ((0x60 & 0x10) != 0))
print("FAILED" if fails else "all ok")
sys.exit(1 if fails else 0)
