#!/usr/bin/env python3
"""The hardware cursor has the desktop's scale.

The cursor plane sits on the raster, after the desktop was scaled to it. setCursorImage copied macOS's image to it pixel
for pixel, so on a 5120x2880 desktop shown on a 3840x2160 raster the pointer was 4/3 too large."""
import pathlib, subprocess, sys, tempfile

R = pathlib.Path(__file__).resolve().parents[1]
PROG = r'''
#include <stdio.h>
#include <vector>
#include "nvrmfb_cursor_scale.h"
static int fails;
static void arm(const char *n, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", n); fails += !ok; }
int main() {
    arm("5120x2880 on 3840x2160: 56x80 becomes 42x60", nvrmfb_cursor_len(56, 3840, 5120) == 42 && nvrmfb_cursor_len(80, 2160, 2880) == 60);
    arm("an unscaled desktop keeps the size", nvrmfb_cursor_len(56, 3840, 3840) == 56);
    arm("a smaller desktop enlarges it", nvrmfb_cursor_len(28, 3840, 1920) == 56);
    arm("never 0", nvrmfb_cursor_len(1, 1000, 8000) == 1);
    arm("control: the old size was 4/3 of the right one", 56 * 3 == 42 * 4);
    std::vector<unsigned> s(256 * 256, 0xffffffffu), d(256 * 256 + 1, 0x12345678u);
    bool flat = true;
    for (unsigned n = 1; n <= 256; n += 5) for (unsigned m = 1; m <= 256; m += 17) {
        d[n * m] = 0x12345678u;
        flat &= nvrmfb_cursor_resample(d.data(), n, m, s.data(), 256, 256);
        for (unsigned i = 0; i < n * m; i++) flat &= d[i] == 0xffffffffu;
        flat &= d[n * m] == 0x12345678u;
    }
    arm("opaque white stays opaque white at every size, nothing written past the end", flat);
    const unsigned edge[2] = { 0xffff0000u, 0x0000ff00u }; unsigned o = 0;
    arm("a transparent neighbour lends no colour", nvrmfb_cursor_resample(&o, 1, 1, edge, 2, 1) && o == 0x80ff0000u);
    std::vector<unsigned> z(64 * 64, 0);
    arm("transparent stays transparent", nvrmfb_cursor_resample(d.data(), 48, 48, z.data(), 64, 64) && d[0] == 0 && d[48 * 48 - 1] == 0);
    arm("over the plane size is refused", !nvrmfb_cursor_resample(d.data(), 257, 1, s.data(), 1, 1) && !nvrmfb_cursor_resample(d.data(), 0, 1, s.data(), 1, 1));
    return fails != 0;
}
'''
src = (R / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text()
fails = 0
def arm(name, ok):
    global fails
    print(("ok   " if ok else "FAIL ") + name); fails += not ok
pack = src[src.index("bool NVRMNVDAFramebuffer::cursorPack()"):src.index("IOReturn NVRMNVDAFramebuffer::setCursorImageLocked(")]
arm("the plane image is resampled", "nvrmfb_cursor_resample(" in pack)
arm("a mode change sizes the image again", "if (result == kIOReturnSuccess && fCurHaveImage) cursorPack();" in src)
with tempfile.TemporaryDirectory() as t:
    c = pathlib.Path(t) / "t.cpp"; c.write_text(PROG)
    subprocess.run(["xcrun", "clang++", "-std=c++17", "-Wall", "-Werror", "-fsanitize=address,undefined", "-I", str(R / "kexts/NVRMFB/fb"), str(c), "-o", t + "/t"], check=True)
    fails += subprocess.run([t + "/t"]).returncode != 0
print("FAILED" if fails else "all ok")
sys.exit(1 if fails else 0)
