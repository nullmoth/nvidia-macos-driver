#!/usr/bin/env python3
"""nvfb10bit=1 offers every mode a second time at depth 1, 30-bit colour; without it nothing about the modes changes.

Runs getPixelInformation(), setDisplayMode() and getCurrentDisplayMode(). A depth change of the current mode is a mode set.
Before the first accelerated frame a 30-bit depth waits (macOS would draw into a scanout of another channel order).
The control is the same harness with the depth comparison removed: the depth change is then lost."""
import pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()


def method(signature):
    start = fb.index(signature)
    return fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'FB::')


maxdepth = next(l for l in fb.split('\n') if 'IOIndex maxDepth() const' in l)
pixel, setmode = method('IOReturn NVRMNVDAFramebuffer::getPixelInformation('), method('IOReturn NVRMNVDAFramebuffer::setDisplayMode(')
current = method('IOReturn NVRMNVDAFramebuffer::getCurrentDisplayMode(')
assert fb.count('info->maxDepthIndex = maxDepth();') == 2 and fb.count('info->maxDepthIndex = grouped ? 0 : maxDepth();') == 1
assert 'getPixelFormats() override { return maxDepth() ? kPixelFormats30 : kPixelFormats; }' in fb
submit = method('NvBool NVRMNVDAFramebuffer::submitConfig(struct')
assert 'const IOIndex depth = modeDepth < 0 ? fModeDepth : modeDepth;' in submit
assert submit.index('if (modeset && !fSdrRgbLimited && (depth || (modeDepth < 0 && fScan30)))') < submit.index('if (fOutputBpc)')
switch = method('IOReturn NVRMNVDAFramebuffer::switchMode(')
assert 'hdr ? 1 : 0, false, false, depth);' in switch
assert switch.count('fModeDepth = ') == 1
assert switch.index('ok = submitConfig(') < switch.index('if (testOnly) {') < switch.index('fModeDepth = depth;')
assert switch.index('if (!ok) { if (!fSubmissionFaulted)') < switch.index('fModeDepth = depth;')
admission = switch[switch.index('    if (depth && !testOnly'):switch.index('    const bool want30')]
assert switch.index(admission) < switch.index('createSurface')
fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#define FBLOG(...) do {} while (0)
typedef unsigned NvU32; typedef unsigned UInt32; typedef int IOReturn; typedef int IODisplayModeID; typedef int IOIndex; typedef int IOPixelAperture;
enum { kIOReturnSuccess = 0, kIOReturnError = 1, kIOReturnUnsupportedMode = 2, kIOReturnNotReady = 3, kIOReturnOffline = 4, kIOFBSystemAperture = 0, kIORGBDirectPixels = 2, kIODynamicRangeHDR10 = 2, kIOScaleRotateFlags = 0xf0 };
#define IO32BitDirectPixels "--------RRRRRRRRGGGGGGGGBBBBBBBB"
#define kIO30BitDirectPixels "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB"
struct IOPixelInformation { unsigned bytesPerRow, bytesPerPlane, bitsPerPixel, pixelType, componentCount, bitsPerComponent, componentMasks[8]; char pixelFormat[64]; unsigned flags, activeWidth, activeHeight; };
struct IODetailedTimingInformationV2 { unsigned horizontalScaled, verticalScaled, horizontalActive, verticalActive, pixelClock, scalerFlags, dynamicRange, detailedTimingModeID; };
struct NvKmsKapiDisplayMode { int x; };
static const IODisplayModeID kModeId = 1;
static void nvu_zero(void *p, size_t n) { memset(p, 0, n); }
struct FB {
    unsigned fIndex = 0, fBootW = 2560, fBootH = 1440, fBootPitch = 10240, fW = 2560, fH = 1440, fPitch = 10240, fPitchAlign = 256;
    bool fStandby = false;
    bool fSdrRgbLimited = false;
    bool fTenBitEnabled = true, fDviModeValidation = false, fHdrFrameReady = true, fHdrModeDeferred = false, fModeSet = true, fConsoleCopied = false, fHidden = false;
    IODisplayModeID fCurId = 7; IOIndex fModeDepth = 0; NvKmsKapiDisplayMode fBootMode; IODetailedTimingInformationV2 fCurDT = {}, fDT[1] = {};
    int switches = 0; bool refuse = false;
    bool surroundActive() const { return false; } bool inSurroundMode(int) const { return false; } bool applyMode() { return true; }
    void finishBootConsole() {} void refreshDisplayAudioProperties() {} void publishCursorGeometry(const IODetailedTimingInformationV2 *) {}
    int dtIndex(int m) const { return m == 7 ? 0 : -1; } bool dtIsCurrent(const IODetailedTimingInformationV2 &) const { return true; }
    bool edidModeFor(const IODetailedTimingInformationV2 *, NvKmsKapiDisplayMode *) { return true; } void dtToKapi(const IODetailedTimingInformationV2 *, NvKmsKapiDisplayMode *) {}
    void dtSurfaceSize(const IODetailedTimingInformationV2 *, NvU32 *w, NvU32 *h) { *w = 2560; *h = 1440; }
    IOReturn switchMode(IODisplayModeID id, const NvKmsKapiDisplayMode &, NvU32, NvU32, UInt32, bool = false, bool testOnly = false, IOIndex depth = 0)
    {
ADMISSION        switches++; if (refuse) return kIOReturnUnsupportedMode; fCurId = id; fModeDepth = depth; return kIOReturnSuccess; }
MAXDEPTH
    IOReturn getPixelInformation(IODisplayModeID, IOIndex, IOPixelAperture, IOPixelInformation *);
    IOReturn setDisplayMode(IODisplayModeID, IOIndex);
    IOReturn getCurrentDisplayMode(IODisplayModeID *, IOIndex *);
};
METHODS
int main()
{
    IOPixelInformation p; IODisplayModeID m; IOIndex d;
    { FB f; f.fDT[0] = {0, 0, 2560, 1440, 1, 0, 0, 7};
      assert(!f.getPixelInformation(7, 0, 0, &p) && p.bitsPerComponent == 8 && !strcmp(p.pixelFormat, IO32BitDirectPixels) && p.componentMasks[0] == 0xff0000);
      assert(!f.getPixelInformation(7, 1, 0, &p) && p.bitsPerComponent == 10 && p.bitsPerPixel == 32 && !strcmp(p.pixelFormat, kIO30BitDirectPixels));
      assert(p.componentMasks[0] + p.componentMasks[1] + p.componentMasks[2] == 0x3fffffff && p.bytesPerRow == 10240);
      assert(f.getPixelInformation(7, 2, 0, &p) && f.getPixelInformation(7, -1, 0, &p));
      assert(!f.setDisplayMode(7, 0) && f.switches == 0);
      if (f.setDisplayMode(7, 1) || f.switches != 1) return 3;
      assert(!f.getCurrentDisplayMode(&m, &d) && m == 7 && d == 1);
      assert(!f.setDisplayMode(7, 1) && f.switches == 1);
      f.refuse = true; assert(f.setDisplayMode(7, 0) && f.fModeDepth == 1); f.refuse = false;
      assert(!f.setDisplayMode(7, 0) && f.fModeDepth == 0);
      assert(!f.setDisplayMode(1, 1) && f.fCurId == 1 && f.fModeDepth == 1 && f.setDisplayMode(7, 2)); }
    { FB f; f.fHdrFrameReady = false;
      if (f.setDisplayMode(7, 1) != kIOReturnNotReady || f.switches || !f.fHdrModeDeferred || f.fModeDepth) return 4;
      f.fHdrFrameReady = true; assert(!f.setDisplayMode(7, 1) && f.fModeDepth == 1); }
    { FB f; f.fTenBitEnabled = false; assert(f.getPixelInformation(7, 1, 0, &p) && f.setDisplayMode(7, 1) && !f.switches && f.maxDepth() == 0); }
    { FB f; f.fSdrRgbLimited = true;
      assert(f.maxDepth() == 0 && f.getPixelInformation(7, 1, 0, &p) && f.setDisplayMode(7, 1) && !f.switches);
      f.fSdrRgbLimited = false; assert(f.maxDepth() == 1); }
    { FB f; f.fDviModeValidation = true; assert(f.maxDepth() == 0 && f.setDisplayMode(7, 1)); }
    puts("PASS: depth 1 is 30-bit colour, opt-in, and a real mode set");
}
'''


def run(mode, admit=admission):
    src = fixture.replace('MAXDEPTH', maxdepth).replace('ADMISSION', admit).replace('METHODS', pixel + mode + current)
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d); (d / 't.cpp').write_text(src)
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', '-fsanitize=address,undefined', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
        return subprocess.run([str(d / 't')], capture_output=True, text=True)


r = run(setmode)
assert r.returncode == 0, r.stdout + r.stderr
print(r.stdout.strip())
assert setmode.count(' && depth == fModeDepth') == 2
assert run(setmode.replace(' && depth == fModeDepth', '')).returncode == 3, 'negative control passed'
print('PASS: negative control, without the depth comparison the change is lost')
assert run(setmode, '').returncode == 4, 'negative control passed'
print('PASS: negative control, without the wait the boot screen is drawn in the wrong format')
