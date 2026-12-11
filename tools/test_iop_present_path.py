#!/usr/bin/env python3
"""The accelerator's present path, run from the shipped source: every frame completes once, after its flip.

The asynchronous swap worker (nvAccelIopAsyncRun), its starter (nvAccelIopAsyncStart) and the copy path's return to the
home surface (nvAccelIopHome) are lifted from nvrm-accel.cpp and run against stub framebuffers. Arms:
  - a flip on the panel completes its transaction once, and busy clears only after the last queued frame;
  - WindowServer's present waits at most the framebuffer's published period (NVRMFlipWaitUs), then queues the frame;
    a newer present replaces a queued one (counted as dropped) and the newest reaches the panel;
  - a frame the framebuffer answers busy is kept (counted late), still completes, and is not a refusal;
  - a present from another pipe is never queued behind this head's flip;
  - the period property is read through a retained copy and released;
  - HOME answered busy or NotReady keeps the head marked flipped so the next copied frame tries again; success or another refusal clears it;
  - two independent heads can present through mixed sleep/wake, with one completion and correct surface ownership per transaction;
  - three genuine refusals still turn async off, while sleep and busy answers do not count as refusals.
Negative controls (each must fail): HOME clearing the flag on busy, and a starter that drops instead of queueing."""
import pathlib
import re
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
scanout_flags = []
for component in ('NVRM', 'NVRMFB'):
    abi = (root / 'kexts' / component / 'nvrm_vram_abi.h').read_text()
    scanout_flags.append(dict(re.findall(r'^#define (NVRM_VRAM_SCANOUT_\w+) (0x[0-9a-f]+)u', abi, re.M)))
assert scanout_flags[0] == scanout_flags[1]
for flag in ('NVRM_VRAM_SCANOUT_ASLEEP', 'NVRM_VRAM_SCANOUT_L10R_FLIP'):
    assert flag in scanout_flags[0]
assert len(set(scanout_flags[0].values())) == len(scanout_flags[0]), 'scanout reply flags must be distinct'

a0 = source.index('// next/nextF: one frame WindowServer presented')
a1 = source.index('static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)\n{')
async_region = source[a0:a1]
h0 = source.index('static IOReturn nvAccelIopHome(IOService *fb, unsigned head)\n{')
h1 = source.index('\n}\n', h0) + 3
home_region = source[h0:h1]

HOME_BUSY = '    if (rr == kIOReturnBusy || rr == kIOReturnNotReady) return rr;\n'
assert home_region.count(HOME_BUSY) == 1
home_control = home_region.replace(HOME_BUSY, '')
home_notready_control = home_region.replace(HOME_BUSY, '    if (rr == kIOReturnBusy) return rr;\n')
QUEUE = 'if (__atomic_load_n(&e->busy, __ATOMIC_ACQUIRE) && gIopAsLock) {'
assert async_region.count(QUEUE) == 1
queue_control = async_region.replace(QUEUE, 'if (false) {')

fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
typedef int IOReturn; typedef int32_t SInt32; typedef int64_t SInt64;
enum : int { kIOReturnSuccess = 0, kIOReturnBusy = (int)0xe00002d5, kIOReturnIOError = (int)0xe00002ca, kIOReturnNoMemory = (int)0xe00002bd, kIOReturnNotReady = (int)0xe00002d8 };
#define ALOG(...) ((void)0)
#define NVRM_FLIP_ABI_VERSION 1
#define NVRM_FLIP_FLAG_L10R 2u
#define NVRM_FLIP_L10R_FN "nvFlipToSurfaceL10r"
#define NVRM_FLIP_FLAG_FRAME_TRACE 0x80000000u
struct NVRMFlipRequest {
    unsigned int version, flags; void *kapiMemory; unsigned int width, height, pitch; int flipResult;
    unsigned long long allocationCookie, traceFlip; unsigned int surfaceID, writerToken;
};
static unsigned nvSurfWriterCurrent(unsigned) { return 0; }
static unsigned nvSurfWriterCandidate(unsigned sid) { return nvSurfWriterCurrent(sid); }
static bool nvAccelFrameTraceLogAllowed() { return true; }
static void nvSVZero(void *p, size_t n) { memset(p, 0, n); }
struct OSObject { int rc = 1; virtual ~OSObject() {} void retain() { rc++; } void release() { rc--; } };
struct OSNumber : OSObject { uint64_t v = 0; uint64_t unsigned64BitValue() const { return v; } };
template <class T> static T *nvCast(OSObject *o) { return dynamic_cast<T *>(o); }
#define OSDynamicCast(T, o) nvCast<T>(o)
struct OSSymbol : OSObject {
    const char *name = nullptr;
    static const OSSymbol *withCStringNoCopy(const char *name) { static OSSymbol s; s.rc = 1000; s.name = name; return &s; }
                             void release() const {} };
struct IOService : OSObject {
    IOReturn answer = kIOReturnSuccess, homeAnswer = kIOReturnSuccess; int calls = 0, homeCalls = 0; OSNumber period; int copies = 0;
    const char *lastMethod = nullptr;
    IOReturn callPlatformFunction(const OSSymbol *method, bool, void *p1, void *, void *, void *) {
        lastMethod = method->name; calls++; NVRMFlipRequest *f = (NVRMFlipRequest *)p1;
        if (f->flags & 1u) { homeCalls++; return homeAnswer; }
        return answer; }
    OSObject *copyProperty(const char *k) { if (strcmp(k, "NVRMFlipWaitUs")) return nullptr; copies++; period.retain(); return &period; }
    bool metaCast(const char *) { return true; }
};
struct IOSurface : OSObject { unsigned id = 0; unsigned getSurfaceID() const { return id; } };
static bool l10rReady = true;
static bool nvSurfWaitReady(unsigned, bool l10r) { return !l10r || l10rReady; }
static const unsigned kNvMaxFB = 5;
static IOSurface *gIopFlipFront[kNvMaxFB], *gIopFlipPrev[kNvMaxFB];
static bool gIopFlipped[kNvMaxFB];
static unsigned gIopFlipLogs;
static int gIopAsync = 1;
static SInt64 gCntIopFlip, gCntIopAsync, gCntIopLate, gCntIopAsyncRefused, gCntIopFlipNo[8], gCntIopAsyncDrop, gCntIopFlipHome, gCntIopL10rFlip;
static SInt64 OSAddAtomic64(SInt64 v, SInt64 *p) { SInt64 o = *p; *p += v; return o; }
static int64_t gClock = 0;
static uint64_t mach_absolute_time() { gClock += 1000; return (uint64_t)gClock; }
static void IOSleep(unsigned ms) { gClock += (int64_t)ms * 1000000; }
enum { kMicrosecondScale = 1000, kMillisecondScale = 1000000, THREAD_UNINT = 0 };
static void clock_interval_to_deadline(uint64_t v, uint64_t scale, uint64_t *out) { *out = (uint64_t)gClock + v * scale; }
using event_t = void *;
struct IOLock { int held; }; static IOLock gL;
static IOLock *IOLockAlloc() { return &gL; } static void IOLockFree(IOLock *) {}
static bool OSCompareAndSwapPtr(void *o, void *n, void *volatile *p) { if (*p != o) return false; *p = n; return true; }
static void IOLockLock(IOLock *l) { assert(!l->held); l->held = 1; } static void IOLockUnlock(IOLock *l) { assert(l->held); l->held = 0; }
static void IOLockWakeup(IOLock *l, event_t, bool) { assert(l->held); }
static int IOLockSleepDeadline(IOLock *l, event_t, uint64_t deadline, int) { assert(l->held); if ((int64_t)deadline > gClock) gClock = (int64_t)deadline; return 0; }
static int gSignals = 0;
extern "C" void _ZN18IOAccelDisplayPipe26signalTransactionInterruptEPv(void *, void *) { gSignals++; }
struct thread_call { void (*fn)(void *, void *); void *p; int pending; bool allocated; };
static thread_call gCall[kNvMaxFB];
static thread_call *thread_call_allocate(void (*fn)(void *, void *), void *p) {
    for (unsigned i = 0; i < kNvMaxFB; ++i) if (!gCall[i].allocated) {
        gCall[i].fn = fn; gCall[i].p = p; gCall[i].pending = 0; gCall[i].allocated = true; return &gCall[i];
    }
    return nullptr;
}
static int thread_call_enter(thread_call *c) { c->pending++; return 0; }
static void runWorker(unsigned head = 0) { assert(head < kNvMaxFB && gCall[head].pending == 1); gCall[head].pending = 0; gCall[head].fn(gCall[head].p, nullptr); }
@@ASYNC@@
@@HOME@@
static NVRMFlipRequest req() { NVRMFlipRequest f; nvSVZero(&f, sizeof f); f.version = NVRM_FLIP_ABI_VERSION; f.width = 8; f.height = 8; f.pitch = 32; return f; }
int main() {
    IOService fb; fb.period.v = 7570;   // 165 Hz: one period and a quarter
    int pipe = 0, otherPipe = 0;
    IOSurface A, B, C, D, E; A.id = 1; B.id = 2; C.id = 3; D.id = 4; E.id = 5;
    NVRMFlipRequest f = req();
    // A flip on the panel completes its transaction once; the head is free afterwards.
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &A, &f));
    assert(nvAccelIopAsyncBusy(&pipe) && "the transaction is incomplete while its flip is in flight");
    runWorker();
    assert(gSignals == 1 && !nvAccelIopAsyncBusy(&pipe) && gIopFlipFront[0] == &A && gIopFlipped[0]);
    // B in flight; C and D presented meanwhile: each present waits one period at most, D replaces C, D reaches the panel.
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &B, &f));
    const int64_t t0 = gClock;
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &C, &f));
    const int64_t held = gClock - t0;
    printf("present over a flip in flight held WindowServer %lld us (published bound %llu us)\n", (long long)(held / 1000), (unsigned long long)fb.period.v);
    assert(held >= 7570000 && held < 8000000 && "the wait is the framebuffer's period, not the old 50 ms");
    assert(fb.copies >= 1 && fb.period.rc == 1 && "the period is read through a retained copy that is released");
    assert(C.rc == 2 && gCntIopAsyncDrop == 0 && "C is queued, not dropped");
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &D, &f));
    assert(C.rc == 1 && D.rc == 2 && gCntIopAsyncDrop == 1 && "D replaces the queued C, which is released and counted dropped");
    assert(gCall[0].pending == 1 && "no second worker is started for a queued frame");
    const int signals0 = gSignals;
    runWorker();
    assert(gSignals == signals0 + 2 && "B and D each complete their transaction once");
    assert(gIopFlipFront[0] == &D && gIopFlipPrev[0] == &B && !nvAccelIopAsyncBusy(&pipe) && "the newest queued frame is on the panel and the head is free");
    // A frame answered busy: kept (counted late), completed, not a refusal.
    fb.answer = kIOReturnBusy;
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &E, &f));
    runWorker();
    assert(gCntIopLate == 1 && gCntIopAsyncRefused == 0 && gIopAsync == 1 && E.rc == 1 && gIopFlipFront[0] == &D);
    assert(gSignals == signals0 + 3 && !nvAccelIopAsyncBusy(&pipe) && "a kept frame still completes its transaction");
    fb.answer = kIOReturnSuccess;
    // A frame answered NotReady (display asleep, GPU in standby): completed, not a refusal and not counted late (#470).
    { const SInt64 lateBefore = gCntIopLate; const int signalsBefore = gSignals;
      fb.answer = kIOReturnNotReady;
      assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &E, &f));
      runWorker();
      assert(gCntIopAsyncRefused == 0 && gIopAsync == 1 && gCntIopLate == lateBefore && "a sleeping display is not a refusal");
      assert(gSignals == signalsBefore + 1 && !nvAccelIopAsyncBusy(&pipe) && "the frame still completes its transaction");
      fb.answer = kIOReturnSuccess; }
    // A present from another pipe is not queued behind this head's flip.
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &A, &f));
    const SInt64 drops = gCntIopAsyncDrop;
    assert(nvAccelIopAsyncStart(&otherPipe, &fb, 0, &C, &f));
    assert(gIopAs[0].next == nullptr && gCntIopAsyncDrop == drops + 1 && C.rc == 1 && "another pipe's frame rode this head's queue");
    runWorker();
    // Head 0 is asleep while head 1 continues presenting. The sleeping frame is released and completes once;
    // head 1's shown frame stays retained on its own head.
    IOService sleepFb, liveFb;
    sleepFb.answer = kIOReturnNotReady; liveFb.answer = kIOReturnSuccess;
    int sleepPipe = 0, livePipe = 0, refusePipe = 0;
    IOSurface asleep, live, wake; asleep.id = 6; live.id = 7; wake.id = 8;
    const int sleepSignals = gSignals;
    assert(nvAccelIopAsyncStart(&sleepPipe, &sleepFb, 0, &asleep, &f));
    assert(nvAccelIopAsyncStart(&livePipe, &liveFb, 1, &live, &f));
    assert(asleep.rc == 2 && live.rc == 2 && nvAccelIopAsyncBusy(&sleepPipe) && nvAccelIopAsyncBusy(&livePipe));
    runWorker(0);
    assert(gSignals == sleepSignals + 1 && !nvAccelIopAsyncBusy(&sleepPipe) && asleep.rc == 1);
    assert(gIopAsync == 1 && gCntIopAsyncRefused == 0 && gIopFlipFront[0] == &A && gIopFlipped[0]);
    runWorker(1);
    assert(gSignals == sleepSignals + 2 && !nvAccelIopAsyncBusy(&livePipe));
    assert(gIopFlipFront[1] == &live && gIopFlipped[1] && live.rc == 2);
    // Wake head 0: the new frame changes only its front; head 1 remains retained and untouched.
    sleepFb.answer = kIOReturnSuccess;
    assert(nvAccelIopAsyncStart(&sleepPipe, &sleepFb, 0, &wake, &f));
    assert(wake.rc == 2 && nvAccelIopAsyncBusy(&sleepPipe));
    runWorker(0);
    assert(gSignals == sleepSignals + 3 && !nvAccelIopAsyncBusy(&sleepPipe));
    assert(gIopFlipFront[0] == &wake && gIopFlipPrev[0] == &A && wake.rc == 2 && A.rc == 2);
    assert(gIopFlipFront[1] == &live && live.rc == 2 && asleep.rc == 1 && gIopAsync == 1);

    // HOME: busy and NotReady preserve the flipped state; success and another refusal clear it.
    gIopFlipped[0] = true; fb.homeAnswer = kIOReturnBusy;
    assert(nvAccelIopHome(&fb, 0) == kIOReturnBusy);
    assert(gIopFlipped[0] && "HOME answered busy was not submitted; the next copy must retry");
    fb.homeAnswer = kIOReturnNotReady;
    assert(nvAccelIopHome(&fb, 0) == kIOReturnNotReady);
    assert(gIopFlipped[0] && "HOME answered NotReady during sleep must preserve the active surface flag");
    fb.homeAnswer = kIOReturnSuccess;
    assert(nvAccelIopHome(&fb, 0) == kIOReturnSuccess && !gIopFlipped[0] && "HOME on the panel clears the flag");
    gIopFlipped[0] = true; fb.homeAnswer = kIOReturnIOError;
    assert(nvAccelIopHome(&fb, 0) == kIOReturnIOError && !gIopFlipped[0] && "an ordinary refused HOME clears the flag");

    // Sleep and busy do not count as refusal strikes. Three genuine I/O refusals still disable async on the third,
    // even when sleep and busy answers occurred between them.
    IOService refuseFb;
    IOSurface R0, R1, R2, R3, R4; R0.id = 9; R1.id = 10; R2.id = 11; R3.id = 12; R4.id = 13;
    const SInt64 refusedBefore = gCntIopAsyncRefused;
    const int refuseSignals = gSignals;
    refuseFb.answer = kIOReturnIOError;
    assert(nvAccelIopAsyncStart(&refusePipe, &refuseFb, 2, &R0, &f)); runWorker(2);
    assert(R0.rc == 1 && gSignals == refuseSignals + 1 && gCntIopAsyncRefused == refusedBefore + 1 && gIopAsync == 1);
    refuseFb.answer = kIOReturnNotReady;
    assert(nvAccelIopAsyncStart(&refusePipe, &refuseFb, 2, &R1, &f)); runWorker(2);
    assert(R1.rc == 1 && gSignals == refuseSignals + 2 && gCntIopAsyncRefused == refusedBefore + 1 && gIopAsync == 1);
    refuseFb.answer = kIOReturnBusy;
    assert(nvAccelIopAsyncStart(&refusePipe, &refuseFb, 2, &R2, &f)); runWorker(2);
    assert(R2.rc == 1 && gSignals == refuseSignals + 3 && gCntIopAsyncRefused == refusedBefore + 1 && gIopAsync == 1);
    refuseFb.answer = kIOReturnIOError;
    assert(nvAccelIopAsyncStart(&refusePipe, &refuseFb, 2, &R3, &f)); runWorker(2);
    assert(R3.rc == 1 && gSignals == refuseSignals + 4 && gCntIopAsyncRefused == refusedBefore + 2 && gIopAsync == 1);
    assert(nvAccelIopAsyncStart(&refusePipe, &refuseFb, 2, &R4, &f)); runWorker(2);
    assert(R4.rc == 1 && gSignals == refuseSignals + 5 && gCntIopAsyncRefused == refusedBefore + 3 && gIopAsync == 0);
    gIopAsync = 1;
    // A 10-bit surface waits for its producer and uses the dedicated request.
    f.flags = NVRM_FLIP_FLAG_L10R;
    fb.answer = kIOReturnSuccess;
    l10rReady = false;
    const int beforeL10r = fb.calls;
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &E, &f));
    runWorker();
    assert(fb.calls == beforeL10r && gCntIopL10rFlip == 0);
    l10rReady = true;
    assert(nvAccelIopAsyncStart(&pipe, &fb, 0, &E, &f));
    runWorker();
    assert(fb.calls == beforeL10r + 1 && gCntIopL10rFlip == 1);
    assert(strcmp(fb.lastMethod, NVRM_FLIP_L10R_FN) == 0);
    printf("OK\n");
    return 0;
}
'''


def build_and_run(async_text, home_text):
    with tempfile.TemporaryDirectory() as d:
        cpp = pathlib.Path(d) / 'tc.cpp'; binp = pathlib.Path(d) / 'tc'
        cpp.write_text(fixture.replace('@@ASYNC@@', async_text).replace('@@HOME@@', home_text))
        subprocess.run(['c++', '-std=c++17', '-O0', '-Wno-everything', str(cpp), '-o', str(binp)], check=True)
        return subprocess.run([str(binp)], capture_output=True, text=True)


r = build_and_run(async_region, home_region)
assert r.returncode == 0 and r.stdout.strip().endswith('OK'), f'present path failed: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}'
print(r.stdout.strip().splitlines()[0])
print('fixed source: PASS (completion/ownership; two-head sleep-wake; three-refusal threshold; HOME retry)')
r = build_and_run(async_region, home_control)
assert r.returncode != 0, 'negative control passed -- the test does not detect HOME clearing the flag on busy'
print('negative control (HOME clears the flag on busy): FAILS as required')
r = build_and_run(async_region, home_notready_control)
assert r.returncode != 0, 'negative control passed -- the test does not detect HOME clearing the flag on NotReady'
print('negative control (HOME clears the flag on NotReady): FAILS as required')
r = build_and_run(queue_control, home_region)
assert r.returncode != 0, 'negative control passed -- the test does not detect a frame dropped instead of queued'
print('negative control (starter drops instead of queueing): FAILS as required')
print('PASS')
