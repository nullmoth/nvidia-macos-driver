#!/usr/bin/env python3
"""Exercise the production buffered VRAM-copy adapter against sealed-writer and mark races."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "kexts/NVRM/accel/nvrm-accel.cpp"
text = SOURCE.read_text()


def function(source, signature):
    start = source.rindex(signature)
    brace = source.index("{", start)
    depth = 1
    i = brace + 1
    while depth:
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
        i += 1
    return source[start:i]


present = function(text, "static IOReturn nvAccelPresentVramCopy(")
check = function(text, "static void nvAccelFrameTraceCheckCopy(")
name = function(text, "static const char *nvAccelCopyFrameTraceOperationName(")

seal_at = present.index("nvSurfWriterForCopy(")
resource_at = present.index("_ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej")
source_at = present.index("request.sourceMemory = memory->fRmHandle;")
copy_at = present.index("fb->callPlatformFunction(present, false, &request, trace")
assert seal_at < resource_at < source_at < copy_at, (
    "the sealed source writer must be sampled before resource lookup and VRAM source selection"
)
assert "trace->surfaceID != id" in present and "trace->version != NVRM_COPY_FRAME_TRACE_VERSION" in present, (
    "a trace for another IOSurface or ABI version must not be used by the VRAM adapter"
)

transaction = function(text, "IOReturn NVDisplayPipe::performTransaction(")
gpu_route = transaction.index("nvAccelPresentVramCopy(a, fb, s, &copyTrace)")
queued_writer = transaction.index("unsigned copyWriter0 =", 0, gpu_route)
copy_writer_init = transaction.index("unsigned copyWriter = 0", queued_writer, gpu_route)
trace_snapshot = transaction.index("copyTrace.writerToken = copyWriter0;", copy_writer_init, gpu_route)
fallback_seal = transaction.index("copyWriter = copyWriterReady = nvSurfWriterForCopy(copySid, copyWriter0);", gpu_route)
pageoff = transaction.index("nvAccelSurfCopyReady(s, head", fallback_seal)
fallback_writer = transaction.index("copyTrace.writerToken = copyWriter;", pageoff)
fallback_copy = transaction.index("fb->callPlatformFunction(present, false, &request, &copyTrace", fallback_writer)
assert "copyTrace.writerToken = copyWriter;" not in transaction[trace_snapshot:gpu_route] and (
    queued_writer < copy_writer_init < trace_snapshot < gpu_route < fallback_seal < pageoff < fallback_writer < fallback_copy
), (
    "source order must preserve the unmodified entry token for the GPU route and reseal mapped fallback "
    "from copyWriter0 before page-off"
)
print("PASS source order preserves copyWriter0 for GPU and mapped fallback routes")

fixture = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "nvrm_copy_present.h"

using IOReturn = int;
enum { kIOReturnSuccess = 0, kIOReturnUnsupported = -1 };
constexpr unsigned kSurface = 77;
constexpr unsigned kQueuedWriter = 0;
constexpr unsigned kStaleWriter = 11;

static std::string events;
static unsigned currentWriter = 12;
static unsigned sealedWriter = 12;
static unsigned helperCalls;
static unsigned rejectedHelperCalls;
static unsigned currentWriterCalls;
static unsigned cacheCalls;
static unsigned presentCalls;
static unsigned presentResult = kIOReturnSuccess;
static unsigned writerAfterCopy = 13;
static bool mutateWriterDuringCopy = true;
static bool tracingEnabled = true;
static bool requireSealCall = true;
static std::string copyCheck;

static unsigned long long mach_absolute_time()
{
    static unsigned long long tick = 100;
    return ++tick;
}

static bool nvAccelFrameTraceLogAllowed() { return tracingEnabled; }
static unsigned int nvSurfWriterCurrent(unsigned int id)
{
    ++currentWriterCalls;
    assert(id == kSurface);
    return currentWriter;
}

// Host stand-in for the kernel's sealed-writer query. Its call site and arguments
// come from the extracted production adapter, while tests control the sealed version.
static unsigned int nvSurfWriterForCopy(unsigned int id, unsigned int queuedWriter)
{
    ++helperCalls;
    events += 'W';
    assert(id == kSurface);
    if (queuedWriter != kQueuedWriter) {
        ++rejectedHelperCalls;
        return 0;
    }
    return sealedWriter;
}

#define ALOG(format, ...) do { \
    char line[1024]; \
    std::snprintf(line, sizeof line, format, __VA_ARGS__); \
    if (std::strstr(line, "NMFRAME event=copy_check")) copyCheck = line; \
} while (0)

struct OSObject {
    virtual ~OSObject() = default;
    virtual void release() { }
};
struct NVAccel { };
struct IOSurface {
    unsigned getWidth() const { return 640; }
    unsigned getHeight() const { return 480; }
    unsigned getBytesPerRow() const { return 2560; }
    unsigned getSurfaceID() const { return kSurface; }
    unsigned getPixelFormat() const { return NV_IOP_FMT_BGRA; }
};
struct NVVidMemory {
    void *fRmHandle = reinterpret_cast<void *>(0x1234);
    bool fScanout = false;
    unsigned long long fBytes = 2560ull * 480;
    unsigned long long fAllocationCookie = 0xabcdef01ull;
};
struct NVResource final : OSObject {
    unsigned char opaque[128] = {};
    NVVidMemory *memory = nullptr;
};
struct Cache final : OSObject {
    alignas(8) unsigned char bytes[64] = {};
};
static volatile unsigned short validBits[8] = {};
static NVResource resource;
static NVVidMemory memory;
static Cache cache;
static_assert(sizeof(cache.bytes) >= 0x28, "cache fixture has no context slot");

#define OSDynamicCast(type, object) dynamic_cast<type *>(object)
static NVVidMemory *nvres_vidmem(NVResource *r)
{
    events += 'R';
    return r ? r->memory : nullptr;
}
static bool nvAccelResPluginWrote(NVResource *r)
{
    events += 'V';
    if (requireSealCall) {
        assert(helperCalls == 1 && "writer must be sealed before verified source selection");
        assert(events.find('W') < events.find('V'));
    }
    return r != nullptr;
}
static bool nvSVPend(unsigned id, unsigned mode)
{
    return id == kSurface && mode == 2;
}
static bool nvFamLock(NVAccel *, bool)
{
    return true;
}
static void nvFamUnlock(NVAccel *)
{
}
static void * _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej(void *, void *surface, unsigned)
{
    events += 'C';
    ++cacheCalls;
    assert(surface != nullptr);
    *reinterpret_cast<OSObject **>(reinterpret_cast<unsigned char *>(&cache) + 0x20) = &resource;
    return &cache;
}
struct OSSymbol final : OSObject {
    static const OSSymbol *withCStringNoCopy(const char *) { return new OSSymbol; }
    void release() const { }
};
struct IOService final : OSObject {
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *rawRequest, void *rawTrace,
                                  void *, void *)
    {
        events += 'P';
        ++presentCalls;
        auto *request = static_cast<NVRMCopyVramPresentRequest *>(rawRequest);
        assert(request->version == NVRM_COPY_PRESENT_ABI_VERSION);
        assert(request->width == 640 && request->height == 480 && request->pitch == 2560);
        assert(request->sourceMemory == memory.fRmHandle);
        assert(request->allocationCookie == memory.fAllocationCookie);
        auto *trace = static_cast<NVRMCopyFrameTrace *>(rawTrace);
        if (trace && trace->version == NVRM_COPY_FRAME_TRACE_VERSION &&
            presentResult == kIOReturnSuccess) {
            assert(trace->surfaceID == kSurface);
            trace->copied = 1;
            trace->copyBegin = mach_absolute_time();
            trace->copyOperation = NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY;
            trace->copyTick = mach_absolute_time();
            if (mutateWriterDuringCopy) currentWriter = writerAfterCopy;
        }
        return static_cast<IOReturn>(presentResult);
    }
};

{{operation_name}}

{{copy_check}}

{{present}}

static void reset()
{
    events.clear();
    copyCheck.clear();
    currentWriter = 12;
    sealedWriter = 12;
    helperCalls = currentWriterCalls = cacheCalls = 0;
    rejectedHelperCalls = 0;
    presentCalls = 0;
    presentResult = kIOReturnSuccess;
    writerAfterCopy = 13;
    mutateWriterDuringCopy = true;
    tracingEnabled = true;
    requireSealCall = true;
    memory = {};
    resource.memory = &memory;
    cache = {};
    *reinterpret_cast<volatile unsigned short **>(
        reinterpret_cast<unsigned char *>(&resource) + 0x30) = validBits;
    validBits[0] = 0;
    validBits[6] = 1;
}

static NVRMCopyFrameTrace trace()
{
    NVRMCopyFrameTrace t = {};
    t.version = NVRM_COPY_FRAME_TRACE_VERSION;
    t.surfaceID = kSurface;
    t.writerToken = kQueuedWriter;
    t.flip = 7;
    t.pipe = 1;
    return t;
}

int main()
{
    NVAccel accel;
    IOService fb;
    IOSurface surface;

    // A zero entry token can still resolve to the newly sealed source writer.
    reset();
    mutateWriterDuringCopy = false;
    NVRMCopyFrameTrace frame = trace();
    assert(frame.writerToken == kQueuedWriter);
    assert(nvAccelPresentVramCopy(&accel, &fb, &surface, &frame) == kIOReturnSuccess);
    assert(helperCalls == 1 && rejectedHelperCalls == 0 && cacheCalls == 1 && presentCalls == 1);
    assert(frame.writerToken == sealedWriter && currentWriter == sealedWriter);
    nvAccelFrameTraceCheckCopy(&frame);
    assert(copyCheck.find("writer=12") != std::string::npos);
    assert(copyCheck.find("valid=1") != std::string::npos);
    std::puts("PASS zero entry token resolves and copies with a valid sealed writer");

    // A publication after the sealed snapshot makes the existing post-copy check fail.
    reset();
    frame = trace();
    const IOReturn result = nvAccelPresentVramCopy(&accel, &fb, &surface, &frame);
    assert(result == kIOReturnSuccess);
    assert(helperCalls == 1 && rejectedHelperCalls == 0 && cacheCalls == 1 && presentCalls == 1);
    assert(frame.writerToken == sealedWriter);
    assert(events.find('W') < events.find('C'));
    assert(events.find('C') < events.find('R'));
    assert(events.find('R') < events.find('V'));
    assert(events.find('V') < events.find('P'));
    assert(currentWriter == writerAfterCopy);
    nvAccelFrameTraceCheckCopy(&frame);
    assert(copyCheck.find("writer=12") != std::string::npos);
    assert(copyCheck.find("valid=0") != std::string::npos);
    std::puts("PASS sealed writer precedes VRAM source selection; copy-window mark fails the existing check");

    // With no sealed writer, the ordinary copy can continue, but its trace remains unattributed.
    reset();
    sealedWriter = 0;
    frame = trace();
    assert(nvAccelPresentVramCopy(&accel, &fb, &surface, &frame) == kIOReturnSuccess);
    assert(helperCalls == 1 && presentCalls == 1 && frame.writerToken == 0);
    nvAccelFrameTraceCheckCopy(&frame);
    assert(copyCheck.find("writer=0") != std::string::npos);
    assert(copyCheck.find("valid=0") != std::string::npos);
    std::puts("PASS unsealed source carries no writer into its copy check");

    // A nonzero entry token that is stale at the source-query boundary is rejected
    // strictly. The adapter still performs the normal copy and reports writer=0.
    reset();
    mutateWriterDuringCopy = false;
    frame = trace();
    frame.writerToken = kStaleWriter;
    assert(nvAccelPresentVramCopy(&accel, &fb, &surface, &frame) == kIOReturnSuccess);
    assert(helperCalls == 1 && rejectedHelperCalls == 1);
    assert(cacheCalls == 1 && presentCalls == 1 && frame.writerToken == 0);
    nvAccelFrameTraceCheckCopy(&frame);
    assert(copyCheck.find("writer=0") != std::string::npos);
    assert(copyCheck.find("valid=0") != std::string::npos);
    std::puts("PASS stale nonzero entry token is rejected while copy completes unattributed");

    // With tracing off, the caller passes no trace object. The pre-existing copy
    // continues without querying the writer registry.
    reset();
    tracingEnabled = false;
    requireSealCall = false;
    assert(nvAccelPresentVramCopy(&accel, &fb, &surface, nullptr) == kIOReturnSuccess);
    assert(helperCalls == 0 && currentWriterCalls == 0);
    assert(cacheCalls == 1 && presentCalls == 1);
    std::puts("PASS trace-off uses the old copy path without writer queries");

    // Ambiguous trace identities must also avoid attributing a different surface
    // or ABI to the current copy, while preserving the ordinary VRAM route.
    for (unsigned mode = 0; mode < 2; ++mode) {
        reset();
        NVRMCopyFrameTrace off = trace();
        if (mode == 0) {
            off.version = 0;
        } else {
            off.surfaceID = kSurface + 1;
        }
        requireSealCall = false;
        assert(nvAccelPresentVramCopy(&accel, &fb, &surface, &off) == kIOReturnSuccess);
        assert(helperCalls == 0 && currentWriterCalls == 0);
        assert(cacheCalls == 1 && presentCalls == 1);
        nvAccelFrameTraceCheckCopy(&off);
        assert(copyCheck.empty());
    }
    std::puts("PASS invalid trace ABI or IOSurface identity uses the old path without writer queries");

    // The adapter's failed result carries its own writer, but does not claim that
    // the mapped caller fallback ran. Its source-order contract is checked above.
    reset();
    sealedWriter = 12;
    presentResult = kIOReturnUnsupported;
    frame = trace();
    assert(nvAccelPresentVramCopy(&accel, &fb, &surface, &frame) == kIOReturnUnsupported);
    assert(helperCalls == 1 && rejectedHelperCalls == 0 && frame.writerToken == sealedWriter);
    std::puts("PASS refused VRAM route returns without claiming a successful copy");
}
"""

fixture = fixture.replace("{{operation_name}}", name).replace("{{copy_check}}", check).replace("{{present}}", present)

with tempfile.TemporaryDirectory(prefix="nm-vram-writer-") as temporary:
    binary = Path(temporary) / "present-vram-writer"
    cpp = Path(temporary) / "present-vram-writer.cpp"
    cpp.write_text(fixture)
    command = [
        "clang++",
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-I",
        str(ROOT / "kexts/NVRM"),
        str(cpp),
        "-o",
        str(binary),
    ]
    built = subprocess.run(command, capture_output=True, text=True)
    if built.returncode:
        raise SystemExit(built.stdout + built.stderr)
    run = subprocess.run([str(binary)], capture_output=True, text=True)
    if run.returncode:
        raise SystemExit(run.stdout + run.stderr)
    print(run.stdout, end="")
