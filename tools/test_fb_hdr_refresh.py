#!/usr/bin/env python3
"""A refresh rate the driver adds has an HDR10 twin on the native raster on DisplayPort when 10 bits
fit HBR2 x4, and stays SDR otherwise.

Runs addHdrRefreshModes() on the mode list of a 2560x1440 panel: 144 and 120 Hz from NVKMS, 60 Hz from macOS. The controls
are the same harness without the link limit (144 Hz is then offered in HDR10) and without the connector check (HDMI is)."""
import pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
start = fb.index('unsigned NVRMNVDAFramebuffer::addHdrRefreshModes(')
method = fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'FB::')
assert fb.count('addHdrRefreshModes(addKmsRefreshModes(n))') == 2
fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#define FBLOG(...) do {} while (0)
typedef uint32_t NvU32; typedef uint64_t NvU64;
enum { kIODynamicRangeSDR = 1, kIODynamicRangeHDR10 = 2, kIOPixelEncodingRGB444 = 1, kIOBitsPerColorComponent10 = 4, kIOColorimetryNativeRGB = 1 };
struct IODetailedTimingInformationV2 { uint64_t pixelClock; NvU32 horizontalActive, verticalActive, horizontalScaled, verticalScaled, detailedTimingModeID;
    uint16_t dynamicRange, pixelEncoding, bitsPerColorComponent, colorimetry, dscCompressedBitsPerPixel; };
static void nvu_copy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static struct { NvU32 hdaConnectorType; } gDpy[2] = {{0x400}, {0x800}};
struct FB {
    unsigned fIndex = 0, fBootW = 2560, fBootH = 1440; bool allowed = true; IODetailedTimingInformationV2 fDT[8] = {};
    bool hdrAllowed() const { return allowed; }
    unsigned addHdrRefreshModes(unsigned n);
    const IODetailedTimingInformationV2 *id(unsigned n, NvU32 v) const { for (unsigned i = 0; i < n; i++) if (fDT[i].detailedTimingModeID == v) return &fDT[i]; return nullptr; }
};
METHOD
static IODetailedTimingInformationV2 t(NvU32 id, uint64_t clk, NvU32 w = 2560, NvU32 h = 1440, uint16_t range = 0)
{ IODetailedTimingInformationV2 d = {}; d.pixelClock = clk; d.horizontalActive = w; d.verticalActive = h; d.detailedTimingModeID = id; d.dynamicRange = range; return d; }
int main()
{
    { FB f; f.fDT[0] = t(0x80003000, 241500000, 2560, 1440, 1); f.fDT[1] = t(0x80003001, 241500000, 2560, 1440, 2);
      f.fDT[2] = t(0x11700, 592250000); f.fDT[3] = t(0x11800, 497750000); f.fDT[4] = t(0x10e00, 148350000, 1920, 1080);
      unsigned n = f.addHdrRefreshModes(5);
      if (f.id(n, 0x11780)) return 3;                                                     // 144 Hz: 17.77 Gbit/s
      assert(n == 6); const auto *h = f.id(n, 0x11880);
      assert(h && h->dynamicRange == 2 && h->bitsPerColorComponent == 4 && h->pixelEncoding == 1 && h->colorimetry == 1 && h->pixelClock == 497750000);
      assert(f.id(n, 0x11800)->dynamicRange == 1 && f.id(n, 0x11700)->dynamicRange == 1);
      assert(f.fDT[0].dynamicRange == 1 && f.fDT[1].dynamicRange == 2 && !f.id(n, 0x80003080) && !f.id(n, 0x10e80));
      assert(f.addHdrRefreshModes(n) == n); }                                             // running again adds nothing
    { FB f; f.fDT[0] = t(0x11880, 497750000, 2560, 1440, 2); f.fDT[1] = t(0x11700, 592250000, 2560, 1440, 2);   // the HDR10 mode is in use
      unsigned n = f.addHdrRefreshModes(2);
      assert(n == 3 && f.id(n, 0x11800)->dynamicRange == 1 && f.id(n, 0x11880)->dynamicRange == 2 && f.id(n, 0x11700)->dynamicRange == 1); }
    { FB f; f.fDT[0] = t(0x11800, 497750000); f.fDT[0].horizontalScaled = 1280; f.fDT[0].verticalScaled = 720;
      f.fDT[1] = t(0x20000, 497750000); f.fDT[2] = t(0x11900, 497750000); f.fDT[2].dscCompressedBitsPerPixel = 257; assert(f.addHdrRefreshModes(3) == 3); }
    { FB f; f.allowed = false; f.fDT[0] = t(0x11800, 497750000); assert(f.addHdrRefreshModes(1) == 1 && f.fDT[0].dynamicRange == 0); }
    { FB f; f.fIndex = 1; f.fDT[0] = t(0x11800, 497750000); if (f.addHdrRefreshModes(1) != 1) return 4; }   // HDMI
    { FB f; for (unsigned i = 0; i < 8; i++) f.fDT[i] = t(0x10000 | i << 8, 497750000); assert(f.addHdrRefreshModes(8) == 8); }
    puts("PASS: HDR10 twin at 120 Hz, none at 144 Hz, none when HDR is off");
}
'''


def run(m):
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d); (d / 't.cpp').write_text(fixture.replace('METHOD', m))
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', '-fsanitize=address,undefined', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
        return subprocess.run([str(d / 't')], capture_output=True, text=True)


r = run(method)
assert r.returncode == 0, r.stdout + r.stderr
print(r.stdout.strip())
assert method.count('* 30 > 17280000000ull') == 1
assert run(method.replace('* 30 > 17280000000ull', '* 0 > 17280000000ull')).returncode == 3, 'negative control passed'
print('PASS: negative control, without the link limit 144 Hz is offered')
assert run(method.replace('hdaConnectorType != 0x400', 'hdaConnectorType == 0')).returncode == 4, 'negative control passed'
print('PASS: negative control, without the connector check HDMI is offered it')
