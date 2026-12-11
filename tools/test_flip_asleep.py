#!/usr/bin/env python3
"""Host-test issue 470's sleep-aware framebuffer flip and scanout contracts.

The fixture lifts the production presentFlipRequest, public flip dispatch, and
nvScanoutInfo branch, with small fakes for the display gate, NVKMS submission,
and RM readiness. It also retains NVAccel's real flip outcome mapping.
"""
import pathlib
import re
import subprocess
import tempfile


root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text()
acc = (root / "kexts/NVRM/accel/nvrm-accel.cpp").read_text()


def definition(source, signature):
    """Return one C++ definition, including its body, by matching its braces."""
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for end in range(opening, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start : end + 1]
    raise AssertionError(f"unterminated C++ definition: {signature}")


present = definition(fb, "IOReturn NVRMNVDAFramebuffer::presentFlipRequest(")
call_start = fb.index("IOReturn NVRMNVDAFramebuffer::callPlatformFunction(")
route_start = fb.index(
    '    if (functionName && functionName->isEqualTo("nvFlipToSurfacePure"))', call_start
)
route_end = fb.index("    const char *name = functionName", route_start)
routes = fb[route_start:route_end]
scanout_start = fb.index(
    "    if (functionName && functionName->isEqualTo(NVRM_VRAM_FN_SCANOUT))", call_start
)
scanout_end = fb.index(
    "    if (functionName && functionName->isEqualTo(NVRM_VRAM_FN_COPY_SCANOUT))", scanout_start
)
scanout = fb[scanout_start:scanout_end]

# Retain the real NVAccel outcome mapping in the host executable too.
outcome_start = acc.index("enum { kNvFlipShown")
outcome_end = acc.index("static bool nvAccelIopAsyncBusy", outcome_start)
outcome = acc[outcome_start:outcome_end]
sync_flip = definition(
    acc,
    "static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)\n{",
)
legacy_flip_to = definition(
    acc, "static bool nvAccelFlipTo(IOAccelResource2 *res, unsigned long long traceFlip)\n{"
)

fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nvrm_gpuva_abi.h"
#include "nvrm_vram_abi.h"

typedef int IOReturn;
typedef unsigned long long UInt64;
enum {
    kIOReturnSuccess = 0,
    kIOReturnBusy = 1,
    kIOReturnNotReady = 2,
    kIOReturnIOError = 3,
    kIOReturnBadArgument = 4,
    kIOReturnUnsupported = 5
};
#define NV_KMS_FLIP_RESULT_IN_PROGRESS 17 // host sentinel used to exercise busy classification
#define FBLOG(...) do { } while (0)
#define ALOG(...) do { } while (0)

struct NVRMFrameTraceInfo {
    UInt64 flip;
    unsigned sid;
    unsigned writer;
    void *surface;
};
static NVRMFrameTraceInfo nvrmFrameTraceRequest(NVRMFlipRequest *request, bool allowed) {
    NVRMFrameTraceInfo info = {};
    if (allowed && request && (request->flags & NVRM_FLIP_FLAG_FRAME_TRACE)) {
        info.sid = request->surfaceID;
        info.writer = request->writerToken;
        info.flip = request->traceFlip;
    }
    return info;
}
static unsigned nvSurfWriterCurrent(unsigned) { return 0; }
static unsigned nvSurfWriterCandidate(unsigned sid) { return nvSurfWriterCurrent(sid); }
static bool nvAccelFrameTraceLogAllowed() { return false; }
static UInt64 mach_absolute_time() { return 1; }

static int OSAddAtomic(int, int *value) { return *value; }
struct NvKmsKapiMemory {};
struct FakeSymbol {
    const char *name;
    bool isEqualTo(const char *other) const { return std::strcmp(name, other) == 0; }
};

static bool gGateValid = true;
static bool gGateHeld = false;
static unsigned gGateEntered = 0;
static unsigned gGateExited = 0;
class NVRMDisplayGate {
    bool valid_;
public:
    explicit NVRMDisplayGate(bool needed = true) : valid_(needed && gGateValid) {
        if (needed) ++gGateEntered;
        if (valid_) { assert(!gGateHeld); gGateHeld = true; }
    }
    ~NVRMDisplayGate() {
        if (valid_) { assert(gGateHeld); gGateHeld = false; ++gGateExited; }
    }
    bool valid() const { return valid_; }
};

class NVRMNVDAFramebuffer {
public:
    bool fHeadSlept = false;
    bool fModeSet = false;
    unsigned fHomePure = 0;
    bool fakeFlipSucceeds = false;
    bool fakeGpuReady = true;
    bool sleepDuringFlip = false;
    int fakeFlipResult = -1;
    unsigned flipCalls = 0;
    unsigned gpuReadyCalls = 0;
    bool lastPure = false;
    NvKmsKapiMemory *lastMemory = nullptr;
    UInt64 fPhys = 0;
    void *fKva = nullptr;
    unsigned fPitch = 0, fH = 0, fW = 0;
    void *fMem = nullptr;
    bool fScan30 = false, fScanWant30 = false, fScanConsole = false;
    bool fSurActive = false, fHidden = false, fConsoleAperture = false;
    bool fHdrEnabled = false, fHdrFrameReady = false;
    int fStopping = 0;
    UInt64 fScanoutGeneration = 1;
    bool managesScanoutCopy() const { return fHdrEnabled; }
    UInt64 fScanLogPhys = 0;
    unsigned fScanLogW = 0, fScanLogH = 0, fScanLogPitch = 0;

    IOReturn presentFlipRequest(NVRMFlipRequest *f, bool pureRequest);
    IOReturn callPlatformFunction(const FakeSymbol *functionName, void *param1) {
''' + routes + r'''
        return kIOReturnUnsupported;
    }
    IOReturn scanout(const FakeSymbol *functionName, void *param1) {
''' + scanout + r'''
        return kIOReturnUnsupported;
    }
    bool flipToMemory(NvKmsKapiMemory *mem, unsigned, unsigned, unsigned,
                      int *rcOut, bool pure, UInt64, unsigned, unsigned, UInt64) {
        assert(gGateHeld);  // the shared display gate must span submission
        ++flipCalls;
        lastMemory = mem;
        lastPure = pure;
        if (rcOut) *rcOut = fakeFlipResult;
        if (sleepDuringFlip) fHeadSlept = true;
        return fakeFlipSucceeds;
    }
    bool rmGpuReady() {
        assert(gGateHeld);  // result classification also runs under that gate
        ++gpuReadyCalls;
        return fakeGpuReady;
    }
};

''' + present + r'''

''' + outcome + r'''

static NvKmsKapiMemory gMemory;
static const FakeSymbol scanoutSelector = { NVRM_VRAM_FN_SCANOUT };
static NVRMFlipRequest makeRequest() {
    return { NVRM_FLIP_ABI_VERSION, 0, &gMemory, 1920, 1080, 7680, -99, 0x1234 };
}

static void assert_valid_scanout(const NVRMVramRequest &request,
                                 UInt64 phys, void *kva, void *memory,
                                 unsigned width, unsigned height, unsigned pitch) {
    assert(request.phys == phys && request.kva == kva && request.handle == memory);
    assert(request.actualSize == (unsigned long long)pitch * height);
    assert(request.width == width && request.height == height && request.pitch == pitch);
}

static void test_scanout_asleep_flag_preserves_mapping_and_format() {
    NVRMNVDAFramebuffer fb;
    int aperture = 1, allocation = 2;
    const UInt64 phys = 0x12345000;
    const unsigned width = 1920, height = 1080, pitch = 8192;
    fb.fPhys = phys;
    fb.fKva = &aperture;
    fb.fPitch = pitch;
    fb.fH = height;
    fb.fW = width;
    fb.fMem = &allocation;
    fb.fScan30 = true;

    NVRMVramRequest awake = {};
    awake.version = NVRM_VRAM_ABI_VERSION;
    awake.flags = 0xffffffffu;
    assert(fb.scanout(&scanoutSelector, &awake) == kIOReturnSuccess);
    assert(awake.flags == NVRM_VRAM_SCANOUT_30BIT); // ASLEEP is absent while this head is awake
    assert_valid_scanout(awake, phys, &aperture, &allocation, width, height, pitch);

    fb.fHeadSlept = true;
    NVRMVramRequest asleep = {};
    asleep.version = NVRM_VRAM_ABI_VERSION;
    assert(fb.scanout(&scanoutSelector, &asleep) == kIOReturnSuccess);
    assert(asleep.flags == (NVRM_VRAM_SCANOUT_30BIT | NVRM_VRAM_SCANOUT_ASLEEP));
    assert_valid_scanout(asleep, phys, &aperture, &allocation, width, height, pitch);
    fb.fHdrEnabled = true;
    NVRMVramRequest hdr = {};
    hdr.version = NVRM_VRAM_ABI_VERSION;
    assert(fb.scanout(&scanoutSelector, &hdr) == kIOReturnSuccess);
    assert(hdr.flags & NVRM_VRAM_SCANOUT_ASLEEP);
    assert(hdr.flags & NVRM_VRAM_SCANOUT_REPORT_FRAME);
    static_assert((NVRM_VRAM_SCANOUT_ASLEEP & NVRM_VRAM_SCANOUT_REPORT_FRAME) == 0);
    fb.fHdrEnabled = false;

    fb.fHeadSlept = false;
    fb.fScan30 = false;
    NVRMVramRequest ordinary = {};
    ordinary.version = NVRM_VRAM_ABI_VERSION;
    assert(fb.scanout(&scanoutSelector, &ordinary) == kIOReturnSuccess);
    assert(ordinary.flags == 0); // a later awake 32-bit scanout clears both flags
    assert_valid_scanout(ordinary, phys, &aperture, &allocation, width, height, pitch);
}

static void test_sleep_short_circuit_and_deferred_wake() {
    NVRMNVDAFramebuffer fb;
    fb.fHeadSlept = true;
    NVRMFlipRequest request = makeRequest();
    const IOReturn asleep = fb.presentFlipRequest(&request, true);
    assert(asleep == kIOReturnNotReady);
    assert(asleep != kIOReturnSuccess);             // sleeping is never reported as a shown frame
    assert(request.flipResult == -1);               // the refused request carries no stale success
    assert(fb.flipCalls == 0 && fb.gpuReadyCalls == 0);
    assert(gGateEntered == 1 && gGateExited == 1 && !gGateHeld);

    fb.fHeadSlept = false;                          // next request after wake can reach the panel
    fb.fakeFlipSucceeds = true;
    request = makeRequest();
    const IOReturn awake = fb.presentFlipRequest(&request, true);
    assert(awake == kIOReturnSuccess && fb.flipCalls == 1);
    assert(fb.lastPure && fb.gpuReadyCalls == 0 && !gGateHeld);
}

static void test_selectors_use_shared_method() {
    const FakeSymbol pureSelector = { "nvFlipToSurfacePure" };
    const FakeSymbol normalSelector = { NVRM_FLIP_FN };
    NVRMNVDAFramebuffer pureFB;
    pureFB.fakeFlipSucceeds = true;
    NVRMFlipRequest pureRequest = makeRequest();
    assert(pureFB.callPlatformFunction(&pureSelector, &pureRequest) == kIOReturnSuccess);
    assert(pureFB.flipCalls == 1 && pureFB.lastPure && pureFB.lastMemory == &gMemory);

    NVRMNVDAFramebuffer normalFB;
    normalFB.fakeFlipSucceeds = true;
    NVRMFlipRequest normalRequest = makeRequest();
    assert(normalFB.callPlatformFunction(&normalSelector, &normalRequest) == kIOReturnSuccess);
    assert(normalFB.flipCalls == 1 && !normalFB.lastPure && normalFB.lastMemory == &gMemory);
}

static void test_failure_standby_busy_and_success() {
    NVRMFlipRequest request = makeRequest();
    NVRMNVDAFramebuffer failed;
    failed.fakeGpuReady = true;
    assert(failed.presentFlipRequest(&request, false) == kIOReturnIOError);
    assert(failed.flipCalls == 1 && failed.gpuReadyCalls == 1);

    NVRMNVDAFramebuffer standby;
    standby.fakeGpuReady = false;
    request = makeRequest();
    assert(standby.presentFlipRequest(&request, false) == kIOReturnNotReady);
    assert(standby.flipCalls == 1 && standby.gpuReadyCalls == 1);

    NVRMNVDAFramebuffer busy;
    busy.fakeFlipResult = NV_KMS_FLIP_RESULT_IN_PROGRESS;
    busy.fakeGpuReady = false;
    request = makeRequest();
    assert(busy.presentFlipRequest(&request, false) == kIOReturnBusy);
    assert(busy.flipCalls == 1 && busy.gpuReadyCalls == 0); // an in-flight flip is not standby

    NVRMNVDAFramebuffer succeeded;
    succeeded.fakeFlipSucceeds = true;
    succeeded.fakeGpuReady = false;
    request = makeRequest();
    assert(succeeded.presentFlipRequest(&request, false) == kIOReturnSuccess);
    assert(succeeded.flipCalls == 1 && succeeded.gpuReadyCalls == 0);

    NVRMNVDAFramebuffer wentToSleep;
    wentToSleep.sleepDuringFlip = true;
    request = makeRequest();
    assert(wentToSleep.presentFlipRequest(&request, false) == kIOReturnNotReady);
    assert(wentToSleep.flipCalls == 1 && wentToSleep.gpuReadyCalls == 0);
    assert(!gGateHeld);
}

static void test_nvaccel_outcomes() {
    int run = 0, strikes = 0; // nvAccelIopAsyncRun's three-refusal rule
    IOReturn sleepFlips[3] = { kIOReturnNotReady, kIOReturnNotReady, kIOReturnNotReady };
    for (IOReturn result : sleepFlips) {
        const int outcome = nvAccelFlipOutcome(result);
        assert(outcome == kNvFlipAsleep);
        if (outcome == kNvFlipRefused && ++run >= 3) strikes++;
    }
    assert(strikes == 0 && run == 0); // sleep drops do not disable async swap
    for (int i = 0; i < 3; i++)
        if (nvAccelFlipOutcome(kIOReturnIOError) == kNvFlipRefused && ++run >= 3) strikes++;
    assert(strikes == 1); // true refusals still count
    assert(nvAccelFlipOutcome(kIOReturnSuccess) == kNvFlipShown);
    assert(nvAccelFlipOutcome(kIOReturnBusy) == kNvFlipKept);
}

int main() {
    test_sleep_short_circuit_and_deferred_wake();
    test_scanout_asleep_flag_preserves_mapping_and_format();
    test_selectors_use_shared_method();
    test_failure_standby_busy_and_success();
    test_nvaccel_outcomes();
    puts("PASS: lifted framebuffer flip and scanout methods, public selectors, sleep/standby/busy/success, and NVAccel outcomes");
}
'''

# These consumers report NotReady as handled so their callers skip copy and
# aperture fallbacks. Scope each guard to its actual function; comments/spacing
# are deliberately irrelevant.
assert re.search(
    r"if\s*\(\s*nvAccelFlipOutcome\s*\(\s*rr\s*\)\s*==\s*kNvFlipAsleep\s*\)\s*return\s+true\s*;",
    sync_flip,
)
assert re.search(
    r"if\s*\(\s*rr\s*==\s*kIOReturnNotReady\s*\)\s*return\s+true\s*;",
    legacy_flip_to,
)

with tempfile.TemporaryDirectory() as directory:
    directory = pathlib.Path(directory)
    source = directory / "test.cpp"
    binary = directory / "test"
    source.write_text(fixture)
    result = subprocess.run(
        [
            "clang++", "-std=c++17", "-Wall", "-Wextra",
            "-I", str(root / "kexts/NVRMFB"), str(source), "-o", str(binary),
        ],
        capture_output=True,
        text=True,
    )
    if result.returncode:
        print(result.stderr[-3000:])
        raise SystemExit(1)
    subprocess.run([str(binary)], check=True)
