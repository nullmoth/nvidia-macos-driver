#!/usr/bin/env python3
"""Exercise the production copy/flip path with two software NVKMS heads."""
from rotation.test_support import FB, ROOT, method, run


accel = (ROOT / "kexts/NVRM/accel/nvrm-accel.cpp").read_text()
transaction = method(accel, "IOReturn NVDisplayPipe::performTransaction(")
assert "s && !buffered && nvAccelIopFlip(" in transaction
assert 'const bool gopPanel = head == kNvrmGopSlot && fb->metaCast(NVRM_GOP_PANEL);' in transaction
assert 'const bool buffered = fb->metaCast("NVRMNVDAFramebuffer") &&' in transaction
buffered = transaction[transaction.index("if (buffered) {"):]
assert buffered.index("callPlatformFunction(present") < buffered.index("return kIOReturnSuccess;\n    }")
assert buffered.index("return kIOReturnSuccess;\n    }") < buffered.index("askFramebufferForScanout(")
assert "nvAccelSurfCopyReady(s, head, buffered || gopPanel)" in transaction
assert transaction.index("if (gopPanel) {") < transaction.index("if (buffered) {")
assert transaction.index("NVRMCopyFrameTrace copyTrace = {};") < transaction.index("else if (s) {")
assert "&copyTrace, nullptr, nullptr" in transaction
assert "copyTrace.surfaceID = copySid" in transaction and "copyTrace.writerToken = copyWriter0" in transaction
assert "copyTrace.flip = nvAccelFrameTraceOperation()" in transaction and "copyTrace.pipe = head" in transaction

copy_present = method(FB, "IOReturn NVRMNVDAFramebuffer::presentCopiedFrame(")
copy_submit = method(FB, "IOReturn NVRMNVDAFramebuffer::submitCopiedScanout(")
copy_fire = method(FB, "void NVRMNVDAFramebuffer::copyPresentFire(")
trace_emit = method(FB, "static void nvrmFrameTraceEmit(")
copy_gpu = method(FB, "IOReturn NVRMNVDAFramebuffer::copyVramToScanout(")
copy_cpu = method(FB, "void NVRMNVDAFramebuffer::copyPixelsToScanout(")
assert "nvrmFrameTraceEmitBufferedCopyBegin(frameTrace)" in copy_present
assert "nvrmFrameTraceEmitBufferedCopy(frameTrace)" in copy_present
assert "nvrmCopyFrameTraceCopy(&back->trace, frameTrace)" in copy_present and "back->trace = {};" in copy_present
assert "copyVramToScanout(*back, source, length, frameTrace)" in copy_present
assert "copyPixelsToScanout(*back, request, frameTrace)" in copy_present
assert copy_gpu.index("nvrmCopyFrameTraceBegin(copyTrace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY)") < copy_gpu.index("rm->callPlatformFunction(fn")
assert copy_cpu.index("nvrmCopyFrameTraceBegin(copyTrace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY)") < copy_cpu.index("nvu_copy(")
assert "frameTrace.surface = back.surface;" in copy_submit
assert "submitConfig(cfg, rep, NV_TRUE, false, false, true, -1, true, false, -1, frameTracePtr)" in copy_submit
assert "submitCopiedScanout(back, back.trace.copied ? &back.trace : nullptr)" in copy_fire
assert "back.trace = {};" in copy_fire
assert copy_fire.index("submitCopiedScanout(back, back.trace.copied ? &back.trace : nullptr)") < copy_fire.rindex("back.trace = {};")
assert 'strcmp(event, "copy") == 0 ? " route=buffered" : ""' in trace_emit
assert '"NMFRAME event=%s t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu identity=%s%s\\n"' in trace_emit

fixture = r'''
#include "../../NVRM/nvrm_copy_present.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using IOReturn = int;
using NvU16 = unsigned short;
using UInt64 = unsigned long long;
using thread_call_param_t = void *;
struct NVRMFrameTraceInfo { UInt64 flip = 0; unsigned sid = 0, writer = 0; void *surface = nullptr; };
uint64_t ticks = 1;
static constexpr unsigned kMicrosecondScale = 1;
uint64_t mach_absolute_time() { return ticks; }
void clock_interval_to_deadline(unsigned interval, unsigned, uint64_t *out) { *out = ticks + interval; }
std::vector<std::string> nmframeLines;
void IOLog(const char *format, ...) {
    char line[512]; va_list args; va_start(args, format); std::vsnprintf(line, sizeof line, format, args); va_end(args);
    nmframeLines.emplace_back(line);
}
void kprintf(const char *, ...) {}
enum { kIOReturnSuccess, kIOReturnUnsupported, kIOReturnNotReady, kIOReturnBadArgument,
       kIOReturnBusy, kIOReturnNoMemory, kIOReturnIOError };
enum { NV_FALSE, NV_TRUE, NV_KMS_FLIP_RESULT_IN_PROGRESS };
enum { NVKMS_KAPI_LAYER_PRIMARY_IDX = 0, NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE = 1 };
struct Surface { unsigned words[8] = {}; };
struct NvKmsKapiMemory { unsigned pixel = 90; };
struct NvKmsKapiRequestedModeSetConfig {
    unsigned headsMask;
    struct Head {
        struct ModeSet { unsigned bActive, numDisplays, displays[1], mode; } modeSetConfig;
        struct Layer {
            struct Config {
                Surface *surface;
                NvU16 srcWidth, srcHeight, dstWidth, dstHeight;
                struct Composition { unsigned compMode; } compParams;
                unsigned minPresentInterval, tearing;
            } config;
            struct Flags { bool surfaceChanged; } flags;
        } layerRequestedConfig[1];
    } headRequestedConfig[8];
};
struct NvKmsKapiModeSetReplyConfig { int flipResult; };
struct NVRMDisplayGate { bool valid() { return true; } };
struct NVRMHeadGateState {};
struct NVRMHeadGate { NVRMHeadGate(int, NVRMHeadGateState &, bool) {} bool valid() { return true; } };
struct NVRMCallReference { explicit NVRMCallReference(void *) {} };
int startLock() { return 0; }
void nvrmfbInstallSysctl() {}
void *IOMalloc(size_t size) { return std::malloc(size); }
void IOFree(void *memory, size_t) { std::free(memory); }
void nvu_zero(void *memory, size_t size) { std::memset(memory, 0, size); }
int OSAddAtomic(int value, int *counter) { return *counter += value; }
void OSAddAtomic64(int value, long long *counter) { *counter += value; }
bool OSCompareAndSwap(int, int, unsigned *) { return false; }
#define FBLOG(...) ((void)0)
long long gCopyPresentLatched, gCopyPresentBusy, gCopyPresentFailed;
long long gCopyPresentQueued, gCopyPresentDeferred, gCopyPresentLatchedHead[8];
int gCopyPresentGpu;
bool gCopyPresentGpuFaulted;
unsigned emittedCopyHead = ~0u;
UInt64 emittedCopyFlip = 0;
void nvrmFrameTraceEmit(const char *event, UInt64, unsigned, unsigned, unsigned head, unsigned, UInt64 flip) {
    if (std::strcmp(event, "copy") == 0) { emittedCopyHead = head; emittedCopyFlip = flip; }
}
struct {
    unsigned size(NvKmsKapiMemory *, UInt64 cookie) const { return cookie == 53 ? 32 : 0; }
} gAllocations;
COPY_METHOD
@@TRACE_HELPERS@@

struct NVRMNVDAFramebuffer {
    struct CopyScanout {
        Surface *surface = nullptr;
        void *kva = nullptr;
        unsigned pitch = 16, width = 2, height = 2;
        NvKmsKapiMemory *quarantinedSource = nullptr;
        NVRMCopyFrameTrace trace = {};
    };
    Surface home, owned[3];
    CopyScanout fCopyScanout[3];
    Surface *fSurf = &home, *fFrontSurf = fSurf;
    Surface *fCopyRetiring = nullptr;
    CopyScanout *fCopyQueued = nullptr;
    uint64_t fCopyQueuedDeadline = 0;
    void *fCopyPresentCall = nullptr;
    unsigned scheduled = 0;
    void *fKms = this, *fDev = this;
    bool fCopyPresent = true, fCopyAwaitingLatch = false;
    bool fSubmissionSeen = false, fSubmissionFaulted = false;
    bool fModeSet = true, fConsoleAperture = false, fPowerOn = true, fHeadSlept = false, fDpyLost = false;
    bool pending = false, statusAvailable = true, canAllocate = true, accept = true;
    IOReturn gpuCopyResult = kIOReturnSuccess;
    unsigned fHead, fIndex = 0, fDisplay = 5, fMode = 9;
    unsigned fW = 2, fH = 2, fPitch = 16, fRasterW = 4, fRasterH = 4;
    unsigned fTransform = 0, fCurTransform = 0, fServerFresh = 0, fCopyPresents = 0;
    unsigned preparations = 0, commits = 0, firstPixelAtCommit = 0;
    NVRMFrameTraceInfo acceptedTrace = {};
    int fStopping = 0, fPrimaryGate = 0;
    NVRMHeadGateState headGate;
    struct { void *proc = nullptr; } fConnect;

    explicit NVRMNVDAFramebuffer(unsigned head) : fHead(head), fIndex(head + 10) {}
    NVRMHeadGateState &primaryGate() { return headGate; }
    bool fHidden = false, fSurActive = false, fSurBuilding = false;
    bool fSurQuarantined = false, fHdrActive = false, fScan30 = false;
    bool fScanWant30 = false;
    bool requiresScanoutCopy() const { return fHdrActive || fScan30 || fScanWant30; }
    bool copyPresentSupported() const;
    bool rmGpuReady() { return true; }
    bool waitFlipDone(unsigned us) { assert(us == 0); return statusAvailable && !pending; }
    uint64_t vblPeriodAbs() { return 16667; }
    void scheduleCall(void *call, uint64_t) { assert(call == fCopyPresentCall && call); ++scheduled; }
    void notifyConnectionChanged(int) {}
    bool prepareCopyScanout(CopyScanout &slot) {
        ++preparations;
        assert((!slot.surface || (slot.surface != fFrontSurf && slot.surface != fCopyRetiring)) &&
               (!pending || (statusAvailable && fCopyPresentCall && fCopyAwaitingLatch)));
        if (!canAllocate) return false;
        slot.surface = &owned[&slot - fCopyScanout];
        slot.kva = slot.surface->words;
        return true;
    }
    bool submitConfig(NvKmsKapiRequestedModeSetConfig *cfg, NvKmsKapiModeSetReplyConfig *rep,
                      bool commit, bool bootstrap, bool cursorOnly, bool frame, int hdrMode, bool deferred, bool, long,
                      const NVRMFrameTraceInfo *frameTrace = nullptr) {
        assert(commit && !bootstrap && !cursorOnly && frame && deferred);
        assert(cfg->headsMask == 1u << fHead);
        const auto &head = cfg->headRequestedConfig[fHead];
        const auto &layer = head.layerRequestedConfig[0];
        assert(head.modeSetConfig.bActive && head.modeSetConfig.displays[0] == fDisplay);
        assert(layer.flags.surfaceChanged && layer.config.srcWidth == fW && layer.config.dstWidth == fRasterW);
        assert(layer.config.minPresentInterval == 1 && !layer.config.tearing);
        assert(!pending && statusAvailable && layer.config.surface != fFrontSurf && layer.config.surface != &home);
        ++commits;
        acceptedTrace = frameTrace ? *frameTrace : NVRMFrameTraceInfo{};
        firstPixelAtCommit = layer.config.surface->words[0];
        rep->flipResult = accept ? 0 : 3;
        if (accept) fSubmissionSeen = pending = true;
        return accept;
    }
    bool copyPresentReady();
    bool copyFlipPending();
    IOReturn copyVramToScanout(CopyScanout &back, NvKmsKapiMemory *source, UInt64 length,
                               NVRMCopyFrameTrace *trace) {
        assert(source && length == 32 && !back.quarantinedSource);
        if (gpuCopyResult == kIOReturnSuccess) {
            nvrmCopyFrameTraceBegin(trace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY);
            back.surface->words[0] = source->pixel;
        }
        if (gpuCopyResult == kIOReturnIOError) {
            back.quarantinedSource = source;
            gCopyPresentGpuFaulted = true;
        }
        return gpuCopyResult;
    }
    void copyPixelsToScanout(CopyScanout &back, const NVRMCopyPresentRequest &request,
                             NVRMCopyFrameTrace *trace);
    IOReturn submitCopiedScanout(CopyScanout &, const NVRMCopyFrameTrace *trace = nullptr);
    static void copyPresentFire(thread_call_param_t, thread_call_param_t);
    IOReturn presentCopiedFrame(const NVRMCopyPresentRequest &request,
                               NvKmsKapiMemory *source = nullptr, UInt64 cookie = 0,
                               NVRMCopyFrameTrace *trace = nullptr);
};
PRODUCTION_METHOD

int main() {
    NVRMNVDAFramebuffer main(0), secondary(1);
    unsigned pixels[] = {1, 2, 9, 3, 4, 9};
    NVRMCopyPresentRequest frame = {NVRM_COPY_PRESENT_ABI_VERSION, NV_IOP_FMT_BGRA, 2, 2, 12, pixels};
    NVRMNVDAFramebuffer unsupported(0);
    const auto unsupportedModes = {&NVRMNVDAFramebuffer::fHdrActive, &NVRMNVDAFramebuffer::fScan30,
                                   &NVRMNVDAFramebuffer::fSurActive, &NVRMNVDAFramebuffer::fScanWant30};
    for (auto mode : unsupportedModes) {
        unsupported.*mode = true;
        assert(unsupported.presentCopiedFrame(frame, nullptr, 0) == kIOReturnUnsupported);
        unsupported.*mode = false;
    }
    NVRMNVDAFramebuffer traced(7); // Physical FB head deliberately differs from ordinary pipe slots.
    NVRMCopyFrameTrace immediateTrace = {NVRM_COPY_FRAME_TRACE_VERSION, 77, 19, 0, 0, 701, 0, 0, NVRM_COPY_FRAME_TRACE_OP_NONE, 0};
    assert(traced.presentCopiedFrame(frame, nullptr, 0, &immediateTrace) == kIOReturnSuccess);
    assert(immediateTrace.copied && immediateTrace.head == 7 && immediateTrace.copyTick);
    assert(immediateTrace.copyBegin && immediateTrace.copyBegin <= immediateTrace.copyTick);
    assert(immediateTrace.copyOperation == NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY);
    assert(immediateTrace.pipe == 17);
    assert(nmframeLines.size() == 2);
    assert(nmframeLines[0].find("event=copy_begin t=") != std::string::npos &&
           nmframeLines[0].find("sid=77 writer=19 pipe=17 head=7 head_space=kms flip=701 route=buffered op=private_cpu_mapped_copy") != std::string::npos);
    assert(nmframeLines[1].find("event=copy t=") != std::string::npos &&
           nmframeLines[1].find("copy_begin=") != std::string::npos &&
           nmframeLines[1].find("copy_end=") != std::string::npos);
    assert(traced.acceptedTrace.flip == 701 && traced.acceptedTrace.sid == 77 &&
           traced.acceptedTrace.writer == 19 && traced.acceptedTrace.surface == traced.fFrontSurf);
    bool immediateUsesPrivateScanout = false;
    for (const auto &slot : traced.fCopyScanout)
        immediateUsesPrivateScanout |= slot.surface == traced.fFrontSurf;
    assert(immediateUsesPrivateScanout && traced.fFrontSurf != &traced.home &&
           traced.fFrontSurf->words[0] == pixels[0]);

    struct LegacyTraceV1 {
        unsigned version, surfaceID, writerToken, copied, head;
        unsigned long long flip, copyTick;
    } legacyTrace = {NVRM_COPY_FRAME_TRACE_V1_VERSION, 78, 20, 0, 0, 702, 0};
    static_assert(sizeof(legacyTrace) == 40, "legacy trace must remain a 40-byte object");
    NVRMNVDAFramebuffer legacy(6);
    const auto linesBeforeLegacy = nmframeLines.size();
    assert(legacy.presentCopiedFrame(frame, nullptr, 0,
           reinterpret_cast<NVRMCopyFrameTrace *>(&legacyTrace)) == kIOReturnSuccess);
    assert(legacyTrace.copied && legacyTrace.head == 6 && legacyTrace.copyTick);
    assert(nmframeLines.size() == linesBeforeLegacy && emittedCopyHead == 6 && emittedCopyFlip == 702);

    assert(main.presentCopiedFrame(frame) == kIOReturnSuccess);
    Surface *front = main.fFrontSurf;
    assert(main.firstPixelAtCommit == 1 && front->words[1] == 2 && front->words[4] == 3);
    assert(front->words[2] == 0 && main.home.words[0] == 0);
    pixels[0] = 7;
    assert(main.presentCopiedFrame(frame) == kIOReturnBusy && main.preparations == 1);
    assert(front->words[0] == 1);
    assert(secondary.presentCopiedFrame(frame) == kIOReturnSuccess && secondary.firstPixelAtCommit == 7);
    assert(main.fFrontSurf == front && front->words[0] == 1);
    main.pending = false;
    main.statusAvailable = false;
    assert(main.presentCopiedFrame(frame) == kIOReturnBusy && main.preparations == 1);
    main.statusAvailable = true;
    main.canAllocate = false;
    assert(main.presentCopiedFrame(frame) == kIOReturnNoMemory && main.fFrontSurf == front);
    main.canAllocate = true;
    main.accept = false;
    assert(main.presentCopiedFrame(frame) == kIOReturnIOError && main.fFrontSurf == front);
    main.accept = true;
    assert(main.presentCopiedFrame(frame) == kIOReturnSuccess && main.fFrontSurf != front);
    assert(main.fFrontSurf->words[0] == 7 && front->words[0] == 1);
    main.pending = false;
    ++frame.width;
    assert(main.presentCopiedFrame(frame) == kIOReturnBadArgument && main.commits == 3);
    --frame.width;
    frame.format = NV_IOP_FMT_L10R;
    pixels[0] = 1023u << 20;
    assert(main.presentCopiedFrame(frame) == kIOReturnSuccess && main.fFrontSurf == front);
    assert(main.firstPixelAtCommit == 0xffff0000u && secondary.fFrontSurf->words[0] == 7);
    assert(gCopyPresentLatched == 2 && gCopyPresentBusy == 2 && gCopyPresentFailed == 3);
    NVRMNVDAFramebuffer tight(0);
    tight.fPitch = tight.fCopyScanout[0].pitch = tight.fCopyScanout[1].pitch = 8;
    frame.format = NV_IOP_FMT_BGRA;
    frame.pitch = 8;
    assert(tight.presentCopiedFrame(frame) == kIOReturnSuccess);
    assert(!std::memcmp(tight.fFrontSurf->words, pixels, 4 * sizeof(unsigned)));
    assert(tight.fFrontSurf->words[4] == 0);

    NVRMNVDAFramebuffer queued(0);
    queued.fCopyPresentCall = &queued;
    frame.pitch = 12;
    pixels[0] = 41;
    assert(queued.presentCopiedFrame(frame) == kIOReturnSuccess);
    auto *first = queued.fFrontSurf;
    queued.pending = false;
    pixels[0] = 42;
    assert(queued.presentCopiedFrame(frame) == kIOReturnSuccess);
    auto *second = queued.fFrontSurf;
    pixels[0] = 43;
    NVRMCopyFrameTrace firstQueuedTrace = {NVRM_COPY_FRAME_TRACE_VERSION, 88, 29, 0, 0, 802, 0, 0, NVRM_COPY_FRAME_TRACE_OP_NONE, 0};
    assert(queued.presentCopiedFrame(frame, nullptr, 0, &firstQueuedTrace) == kIOReturnBusy);
    assert(queued.fCopyQueued && queued.commits == 2 && queued.scheduled == 1);
    auto *queuedSlot = queued.fCopyQueued;
    assert(queuedSlot->trace.copied && queuedSlot->trace.flip == 802 && queuedSlot->trace.head == 0);
    assert(first->words[0] == 41 && second->words[0] == 42);
    assert(queued.fCopyQueued->surface != first && queued.fCopyQueued->surface != second);
    queued.copyPresentFire(&queued, nullptr);
    assert(queued.scheduled == 2 && queued.commits == 2);
    pixels[0] = 44;
    NVRMCopyFrameTrace replacementTrace = {NVRM_COPY_FRAME_TRACE_VERSION, 89, 30, 0, 0, 803, 0, 0, NVRM_COPY_FRAME_TRACE_OP_NONE, 0};
    assert(queued.presentCopiedFrame(frame, nullptr, 0, &replacementTrace) == kIOReturnBusy);
    assert(queued.fCopyQueued == queuedSlot && queuedSlot->trace.flip == 803 && queuedSlot->trace.surfaceID == 89);
    pixels[0] = 45;
    queued.pending = false;
    queued.copyPresentFire(&queued, nullptr);
    assert(queued.commits == 3 && queued.firstPixelAtCommit == 44 && !queued.fCopyQueued);
    assert(queued.acceptedTrace.flip == 803 && queued.acceptedTrace.sid == 89 &&
           queued.acceptedTrace.writer == 30 && queued.acceptedTrace.surface == queued.fFrontSurf);
    assert(queuedSlot->surface == queued.fFrontSurf && queuedSlot->surface != &queued.home &&
           queuedSlot->surface != first && queuedSlot->surface != second);
    assert(!queuedSlot->trace.copied && !queuedSlot->trace.flip && !queuedSlot->trace.surfaceID &&
           !queuedSlot->trace.writerToken);
    assert(gCopyPresentQueued == 2 && gCopyPresentDeferred == 1 && gCopyPresentLatchedHead[0] >= 2);
    assert(first->words[0] == 41 && second->words[0] == 42);

    NVRMCopyFrameTrace expiredTrace = {NVRM_COPY_FRAME_TRACE_VERSION, 90, 31, 0, 0, 804, 0, 0, NVRM_COPY_FRAME_TRACE_OP_NONE, 0};
    assert(queued.presentCopiedFrame(frame, nullptr, 0, &expiredTrace) == kIOReturnBusy);
    ticks = queued.fCopyQueuedDeadline;
    auto *last = queued.fFrontSurf;
    auto *expiredSlot = queued.fCopyQueued;
    queued.copyPresentFire(&queued, nullptr);
    assert(queued.commits == 3 && queued.fFrontSurf == last && !queued.fCopyQueued);
    assert(expiredSlot && !expiredSlot->trace.copied);
    assert(queued.presentCopiedFrame(frame) == kIOReturnBusy);
    queued.fDpyLost = true;
    queued.copyPresentFire(&queued, nullptr);
    assert(queued.commits == 3 && queued.fFrontSurf == last && !queued.fCopyQueued);
    NVRMNVDAFramebuffer gpu(0);
    NvKmsKapiMemory source;
    auto gpuFrame = frame;
    gpuFrame.pitch = 16;
    gpuFrame.pixels = nullptr;
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 53) == kIOReturnUnsupported);
    gCopyPresentGpu = 1;
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 0) == kIOReturnUnsupported);
    assert(gpu.presentCopiedFrame(frame, &source, 53) == kIOReturnUnsupported);
    assert(!gpu.preparations);
    gpu.gpuCopyResult = kIOReturnUnsupported;
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 53) == kIOReturnUnsupported && !gpu.commits);
    gpu.gpuCopyResult = kIOReturnSuccess;
    NVRMCopyFrameTrace gpuTrace = {NVRM_COPY_FRAME_TRACE_VERSION, 91, 32, 0, 0, 805, 0, 0, NVRM_COPY_FRAME_TRACE_OP_NONE, 0};
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 53, &gpuTrace) == kIOReturnSuccess);
    assert(gpu.firstPixelAtCommit == source.pixel);
    assert(gpuTrace.copied && gpuTrace.head == 0 && gpu.acceptedTrace.flip == 805 &&
           gpu.acceptedTrace.surface == gpu.fFrontSurf);
    assert(gpuTrace.copyBegin && gpuTrace.copyBegin <= gpuTrace.copyTick &&
           gpuTrace.copyOperation == NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY);
    gpu.pending = false;
    gpu.gpuCopyResult = kIOReturnIOError;
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 53) == kIOReturnIOError && gpu.commits == 1);
    assert(gpu.fCopyScanout[1].quarantinedSource == &source);
    assert(gpu.presentCopiedFrame(gpuFrame, &source, 53) == kIOReturnUnsupported);
    assert(gpu.presentCopiedFrame(frame) == kIOReturnSuccess && gpu.commits == 2);
    assert(gpu.fFrontSurf == gpu.fCopyScanout[2].surface);
    std::puts("PASS: independent heads, latch safety, pitch, l10r, playback queue and direct copy fallback/quarantine");
}
'''

methods = (
    "bool NVRMNVDAFramebuffer::copyPresentSupported(",
    "bool NVRMNVDAFramebuffer::copyPresentReady(",
    "bool NVRMNVDAFramebuffer::copyFlipPending(",
    "IOReturn NVRMNVDAFramebuffer::submitCopiedScanout(",
    "void NVRMNVDAFramebuffer::copyPresentFire(",
    "IOReturn NVRMNVDAFramebuffer::presentCopiedFrame(",
    "void NVRMNVDAFramebuffer::copyPixelsToScanout(",
)
trace_helpers = "\n".join(method(FB, signature) for signature in (
    "static bool nvrmCopyFrameTraceVersionValid(",
    "static bool nvrmCopyFrameTraceHasV2(",
    "static void nvrmCopyFrameTraceCopy(",
    "static const char *nvrmCopyFrameTraceOperationName(",
    "static void nvrmCopyFrameTraceBegin(",
    "static void nvrmFrameTraceEmitBufferedCopyBegin(",
    "static void nvrmFrameTraceEmitBufferedCopy(",
))
assert "if (!deferLatch) fCopyQueued = nullptr;" in method(FB, "NvBool NVRMNVDAFramebuffer::submitConfig(")
assert "&fCopyPresentCall" in method(FB, "void NVRMNVDAFramebuffer::stop(")
run(fixture.replace("COPY_METHOD", method(FB, "static inline void nvu_copy("))
    .replace("@@TRACE_HELPERS@@", trace_helpers)
    .replace("PRODUCTION_METHOD", "\n".join(method(FB, name) for name in methods)))
