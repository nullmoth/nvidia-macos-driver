#!/usr/bin/env python3
"""Exercise the production console handoff, matched frame copies and HDR timing admission."""

from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()


def method(signature):
    start = fb.index(signature)
    return fb[start:fb.index('\n}\n', start) + 3].replace('NVRMNVDAFramebuffer::', 'FB::')


methods = ''.join(method(signature) for signature in (
    'bool NVRMNVDAFramebuffer::setScanout30(',
    'bool NVRMNVDAFramebuffer::promoteScanout(',
    'IOReturn NVRMNVDAFramebuffer::copyScanout(',
    'void NVRMNVDAFramebuffer::demoteScanout(',
    'void NVRMNVDAFramebuffer::close(',
    'void NVRMNVDAFramebuffer::restorePromotion(',
    'unsigned NVRMNVDAFramebuffer::addHdrRefreshModes(',
)).replace('super::close()', 'consoleClose()')
modeset = method('IOReturn NVRMNVDAFramebuffer::switchMode(')
decision = re.search(r'    const bool want30 = .*?;\n(?:    //[^\n]*\n)*    const bool tenBit = .*?;\n', modeset).group(0)
publish = re.search(r'    fScan30 = tenBit;\n    fScanWant30 = .*?;\n    fScanDemoted = .*?;\n', modeset).group(0)
boot_apply = method('bool NVRMNVDAFramebuffer::applyMode(')
boot_arm = re.search(r'^    if \(ok && maxDepth\(\).*?;$', boot_apply, re.M).group()
route = re.search(r'    bool requiresScanoutCopy\(\) const\n    \{.*?\n    \}', fb, re.S).group()
flip = method('bool NVRMNVDAFramebuffer::flipToMemory(')
assert 'hr->flags.colorBpcChanged = NV_TRUE;' in flip
assert flip.index('submitConfig(cfg, rep, NV_FALSE') < flip.index('nvu_zero_wide(fKva')
assert flip.index('nvu_zero_wide(fKva') < flip.index('submitConfig(cfg, rep, NV_TRUE')
assert 'commit < (testOnly ? 1 : 2)' in modeset
assert modeset.index('if (testOnly) {') < modeset.index('fHdrActive = hdr;')
assert 'if (!waitForLatch && nvrmFlipLatchMode(gFlipLatch, gFlipLatchAuto, flipWaitUs() * 800ull) == 2 && !surround)' in fb
assert 'restorePromotion();' in method('IOReturn NVRMNVDAFramebuffer::newUserClient(')
assert 'if (l10r ? !canFlipL10r() : (fScan30 || fScanWant30 || fScanConsole)) return false;' in method('bool NVRMNVDAFramebuffer::flipToMemory(')

fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "nvrm_vram_abi.h"
#include "nv_iop_pixel.h"

#define FBLOG(...) ((void)0)
using UInt32 = uint32_t;
static unsigned long long mach_absolute_time() { static unsigned long long tick; return ++tick; }
using UInt64 = uint64_t;
using NvU64 = uint64_t;
using IODisplayModeID = int;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnNoMemory, kIOReturnNotReady, kIOReturnBadArgument,
       kIOReturnBusy, kIOReturnUnsupported };
enum { NvKmsSurfaceMemoryFormatX8R8G8B8 = 1, NvKmsSurfaceMemoryFormatX2B10G10R10 = 2,
       NV_KMS_FLIP_RESULT_IN_PROGRESS = 2 };
enum { kIODynamicRangeSDR = 1, kIODynamicRangeHDR10 = 2, kIOPixelEncodingRGB444 = 1,
       kIOBitsPerColorComponent10 = 2, kIOColorimetryNativeRGB = 4 };

struct IORecursiveLock { unsigned depth; };
static IORecursiveLock management{};
static IORecursiveLock *startLock() { return &management; }
static void IORecursiveLockLock(IORecursiveLock *lock) { ++lock->depth; }
static void IORecursiveLockUnlock(IORecursiveLock *lock) { assert(lock->depth); --lock->depth; }
struct NVRMDisplayGate {
    bool enabled;
    explicit NVRMDisplayGate(bool active = true) : enabled(active) { if (enabled) IORecursiveLockLock(startLock()); }
    ~NVRMDisplayGate() { if (enabled) IORecursiveLockUnlock(startLock()); }
    bool valid() const { return enabled; }
};
struct NVRMHeadGate {
    unsigned &depth;
    NVRMHeadGate(IORecursiveLock *lock, unsigned &head, bool) : depth(head) { assert(lock->depth); ++depth; }
    ~NVRMHeadGate() { assert(management.depth && depth); --depth; }
    bool valid() const { return true; }
};
static int OSAddAtomic(int, int *value) { return *value; }
static void nvu_zero_wide(void *data, size_t size) { memset(data, 0, size); }
static void nvu_copy(void *dest, const void *src, size_t size) { memcpy(dest, src, size); }
struct NvKmsKapiSurface { int format; };
struct NvKmsKapiCreateSurfaceParams {
    struct { void *memory; unsigned offset, pitch; } planes[1];
    unsigned width, height;
    int format;
};
struct Kms {
    NvKmsKapiSurface surfaces[4]{};
    unsigned created = 0;
    NvKmsKapiSurface *createSurface(void *, const NvKmsKapiCreateSurfaceParams *params) {
        assert(created < 4);
        auto *surface = &surfaces[created++];
        surface->format = params->format;
        return surface;
    }
};
struct IODetailedTimingInformationV2 {
    unsigned horizontalScaled, verticalScaled, scalerFlags, horizontalActive, verticalActive;
    unsigned horizontalBlanking, verticalBlanking, dscCompressedBitsPerPixel, detailedTimingModeID;
    unsigned dynamicRange, pixelEncoding, bitsPerColorComponent, colorimetry;
    uint64_t pixelClock;
};
struct NvKmsKapiDisplayMode { uint64_t clock; };
static int gNDpy = 1;
static struct { unsigned hdaConnectorType; bool mst; } gDpy[] = {{0x400, false}};
static void (*duringCopy)();
static unsigned *activeHead;
#define nv_iop_convert_row(dst, src, width, fmt, scan30) checkedCopy(dst, src, width, fmt, scan30)
static void checkedCopy(volatile unsigned *dst, const volatile unsigned *src, unsigned width, unsigned fmt, bool scan30) {
    assert(!management.depth && *activeHead && "only the current head may be reserved during the copy");
    if (duringCopy) duringCopy();
    (nv_iop_convert_row)(dst, src, width, fmt, scan30);
}

struct FB {
    Kms kms, *fKms = &kms;
    void *fDev = this, *fMem = this;
    NvKmsKapiSurface *fSurf = nullptr, *fRetiredSurf = nullptr, *fFrontSurf = nullptr;
    unsigned pixels[16]{}, fW = 4, fH = 4, fPitch = 16, fHead = 0, fIndex = 0, fBootW = 2560, fBootH = 1440;
    unsigned headDepth = 0, latchBlue = 0, latchStale = 0;
    void *fKva = pixels;
    UInt64 fMemBytes = sizeof pixels, fScanoutGeneration = 1;
    bool fSdrRgbLimited = false;
    bool fHdrEnabled = true, fTenBitEnabled = false, fHdrFrameReady = false, fScanConsole = false;
    bool fL10rFlipEnabled = false;
    unsigned depth = 0;
    bool fScan30 = false, fScanWant30 = false, fScanDemoted = false, fDviModeValidation = false;
    bool fHdrActive = false, fModeSet = true, fConsoleCopied = false, fConsoleAperture = false;
    bool fHeadSlept = false, fDpyLost = false, fSubmissionFaulted = false, fSurActive = false, fHidden = false;
    bool gpuReady = true, canFlip = true, allowHdrLink = true;
    int linkBpc = 0;
    int fStopping = 0, flipResult = -1, flips = 0, closes = 0, validations = 0;
    IODetailedTimingInformationV2 fDT[8]{};

    bool managesScanoutCopy() const { return (fHdrEnabled || fTenBitEnabled) && !fDviModeValidation; }
    int maxDepth() { return fTenBitEnabled && !fSdrRgbLimited && !fDviModeValidation && !fSurActive ? 1 : 0; }
ROUTE
    bool rmGpuReady() { return gpuReady; }
    bool hdrAllowed() { return fHdrEnabled && !fDviModeValidation; }
    unsigned &primaryGate() { return headDepth; }
    void noteHdrFrame() { assert(management.depth && headDepth && !fScanConsole); fHdrFrameReady = true; }
    bool flipToMemory(void *memory, unsigned, unsigned, unsigned, int *rc, bool pure, UInt64 = 0, unsigned = 0, unsigned = 0, UInt64 = 0, bool latch = false, int bpc = -1) {
        assert(!memory && pure && management.depth && headDepth);
        assert(latch && "a format flip must wait for the hardware latch");
        if (bpc == 10 && !allowHdrLink) return false;
        assert(bpc >= 0);
        CLEAR
        ++flips;
        if (canFlip) linkBpc = bpc;
        if (rc) *rc = canFlip ? 0 : flipResult;
        if (canFlip) fFrontSurf = fSurf;
        // What the panel shows until the frame is copied or the console draws.
        if (canFlip && fSurf->format == 2) latchBlue = blue();
        if (canFlip && fSurf->format == 1) latchStale = pixels[0];
        return canFlip;
    }
    void modeSet(bool hdr, int depth = 0) {
        DECISION
        NvKmsKapiCreateSurfaceParams params{};
        params.format = tenBit ? NvKmsSurfaceMemoryFormatX2B10G10R10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
        fSurf = fFrontSurf = kms.createSurface(fDev, &params);
        PUBLISH
    }
    void bootMode() {
        modeSet(false);
        fScanWant30 = false;
        const bool ok = true;
        BOOT_ARM
    }
    void consoleClose() {
        ++closes;
        assert(!management.depth && !headDepth);
    }
    unsigned blue() const { return fFrontSurf->format == 2 ? (pixels[0] >> 20) & 0x3ff : (pixels[0] & 0xff) * 4; }
    bool edidModeFor(const IODetailedTimingInformationV2 *timing, NvKmsKapiDisplayMode *mode) {
        dtToKapi(timing, mode);
        return true;
    }
    void dtToKapi(const IODetailedTimingInformationV2 *timing, NvKmsKapiDisplayMode *mode) { mode->clock = timing->pixelClock; }
    IOReturn switchMode(IODisplayModeID id, const NvKmsKapiDisplayMode &mode, unsigned w, unsigned h,
                        unsigned rotation, bool hdr, bool justTest) {
        assert(id & 0x80);
        assert(!rotation && hdr && justTest && w == fBootW && h == fBootH);
        assert(mode.clock <= 576000000 && management.depth == 1);
        ++validations;
        return allowHdrLink ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    bool setScanout30(bool, int *), promoteScanout();
    void demoteScanout(), close(), restorePromotion();
    IOReturn copyScanout(const NVRMScanoutCopy &, NVRMScanoutCopyTrace * = nullptr);
    unsigned addHdrRefreshModes(unsigned, unsigned);
};
METHODS

int main() {
    FB head;
    head.fTenBitEnabled = true;
    head.bootMode();
    head.pixels[0] = 0xff000000;
    if (head.blue()) { printf("boot blue %u\n", head.blue()); return 3; }

    activeHead = &head.headDepth;
    unsigned framePixels[16] = {0xff102060};
    NVRMScanoutCopy frame = {NVRM_VRAM_ABI_VERSION, 4, 4, 16, NV_IOP_FMT_BGRA,
                            framePixels, head.fScanoutGeneration};
    assert(head.fScanWant30 && !head.fScan30);
    duringCopy = [] { NVRMDisplayGate otherDisplay; assert(management.depth == 1); };
    assert(head.copyScanout(frame) == kIOReturnSuccess);
    duringCopy = nullptr;
    if (head.latchBlue) { printf("latch blue %u\n", head.latchBlue); return 5; }
    assert(head.fScan30 && head.fHdrFrameReady && head.flips == 1 && head.linkBpc == 10);
    assert(head.pixels[0] == nv_iop_bgra_to_x2b10g10r10(framePixels[0]));
    for (unsigned i = 0; i < 3; ++i) {
        const auto stale = frame;
        head.close();
        if (head.latchStale) { printf("latch stale\n"); return 6; }
        head.pixels[0] = 0x00ffffff;
        if (head.blue() != 1020) { printf("shutdown blue %u\n", head.blue()); return 4; }
        assert(head.linkBpc == 0 && head.fScanConsole && !head.fHdrFrameReady && head.closes == int(i + 1));
        assert(head.copyScanout(stale) == kIOReturnNotReady);
        head.restorePromotion();
        assert(head.copyScanout(stale) == kIOReturnNotReady);
        frame.generation = head.fScanoutGeneration;
        head.pixels[0] = 0xff000000;
        assert(head.copyScanout(frame) == kIOReturnSuccess && head.fScan30 && !head.latchBlue);
    }
    assert(head.kms.created == 2 && head.flips == 7);
    assert(head.pixels[0]);
    head.canFlip = false;
    head.close();
    assert(head.closes == 4 && head.fScan30 && head.fScanConsole && !head.pixels[0]);
    head.restorePromotion();
    frame.generation = head.fScanoutGeneration;
    head.fHeadSlept = true;
    assert(head.copyScanout(frame) == kIOReturnNotReady);
    head.fHeadSlept = false;
    head.gpuReady = false;
    assert(head.copyScanout(frame) == kIOReturnNotReady);
    head.gpuReady = true;
    head.fSurActive = true;
    assert(head.copyScanout(frame) == kIOReturnNotReady);
    const int oldFlips = head.flips;
    head.close();
    assert(head.flips == oldFlips && !head.fScanConsole);
    head.fSurActive = false;

    // A controller that rejects 10 bpc can still display the current SDR
    // frame, and subsequent frames can use the fast route again.
    FB narrow;
    narrow.fTenBitEnabled = true;
    narrow.fHdrEnabled = false;
    narrow.allowHdrLink = false;
    narrow.bootMode();
    activeHead = &narrow.headDepth;
    frame.generation = narrow.fScanoutGeneration;
    assert(narrow.requiresScanoutCopy());
    assert(narrow.copyScanout(frame) == kIOReturnSuccess);
    assert(!narrow.requiresScanoutCopy() && !narrow.fScan30 && !narrow.fScanWant30);
    assert(narrow.linkBpc == 0 && !narrow.flips && narrow.pixels[0] == framePixels[0]);
    narrow.fDviModeValidation = true;
    narrow.bootMode();
    assert(!narrow.requiresScanoutCopy());

    auto &sd = head.fDT[0];
    sd = {0, 0, 0, 2560, 1440, 160, 80, 0, 0x11800, kIODynamicRangeSDR, 1, 1, 1, 496128000};
    auto &fast = head.fDT[1];
    fast = sd;
    fast.pixelClock = 595353600;
    fast.detailedTimingModeID = 0x11900;
    head.allowHdrLink = false;
    assert(head.addHdrRefreshModes(0, 2) == 2 && head.validations == 1);
    head.allowHdrLink = true;
    assert(head.addHdrRefreshModes(0, 2) == 3 && head.validations == 2);
    assert(head.fDT[2].detailedTimingModeID == 0x11880 && head.fDT[2].dynamicRange == kIODynamicRangeHDR10);
    assert(head.addHdrRefreshModes(0, 3) == 3 && head.validations == 2);
    gDpy[0].mst = true;
    assert(head.addHdrRefreshModes(0, 2) == 2 && head.validations == 2);
    gDpy[0] = {0x800, false};
    assert(head.addHdrRefreshModes(0, 2) == 2 && head.validations == 2);
    head.fHdrEnabled = false;
    gDpy[0] = {0x400, false};
    assert(head.addHdrRefreshModes(0, 2) == 2 && head.validations == 2);
    puts("PASS: console format, stale copies, latch and HDR timing validation");
}
'''


clear = 'nvu_zero_wide(fKva, (size_t)fPitch * fH);'
assert clear in flip

def run(decision_text, implementations=methods, clear_text=clear):
    source = (fixture.replace('DECISION', decision_text).replace('PUBLISH', publish)
              .replace('METHODS', implementations).replace('ROUTE', route)
              .replace('BOOT_ARM', boot_arm).replace('CLEAR', clear_text))
    with tempfile.TemporaryDirectory() as scratch:
        path = Path(scratch)
        (path / 'test.cpp').write_text(source)
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', '-fsanitize=address,undefined',
                        '-I', str(root / 'kexts/NVRMFB'), '-I', str(root / 'kexts/NVRM/accel'),
                        str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
        return subprocess.run([str(path / 'test')], capture_output=True, text=True)


result = run(decision)
assert result.returncode == 0, result.stdout + result.stderr
print(result.stdout.strip())
boot_control = run(re.sub(r'const bool tenBit = .*?;', 'const bool tenBit = want30 || depth;', decision))
assert boot_control.returncode == 3 and boot_control.stdout.strip() == 'boot blue 1008', boot_control
close_control = run(decision, methods.replace('if (managesScanoutCopy()) demoteScanout();', ''))
assert close_control.returncode == 4 and close_control.stdout.strip() == 'shutdown blue 15', close_control
flash_control = run(decision, clear_text='if (bpc != 10) ' + clear)
assert flash_control.returncode == 5 and flash_control.stdout.strip() == 'latch blue 1008', flash_control
stale_control = run(decision, clear_text='if (bpc == 10) ' + clear)
assert stale_control.returncode == 6 and stale_control.stdout.strip() == 'latch stale', stale_control
print('PASS: controls reproduce blue boot background, blue flash, rainbow at shutdown and yellow shutdown text')
