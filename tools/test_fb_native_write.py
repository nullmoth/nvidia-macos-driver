from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
def function(signature):
    start = source.index(signature + '(')
    return source[start:source.index('\n}\n', start) + 3]

methods = ''.join(function(signature) for signature in (
    'bool NVRMNVDAFramebuffer::queueDdcControl', 'IOReturn NVRMNVDAFramebuffer::writeDdcBrightness',
    'bool NVRMNVDAFramebuffer::currentDdcBrightnessCheck', 'void NVRMNVDAFramebuffer::armDdcBrightnessCheck',
    'void NVRMNVDAFramebuffer::checkDdcBrightness',
))
fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include "nvrm_ddc_brightness_check.h"
#include "nvrm_ddc_vcp.h"
using UInt64 = uint64_t; using UInt32 = uint32_t; using IOReturn = int;
using IOInterruptState = int;
enum {kIOReturnSuccess, kIOReturnOffline, kIOReturnCannotLock, kNvrmDdcWrite, kMillisecondScale, kIOReturnIOError, kIOReturnNotResponding};
static int sinkLock;
static uint64_t now = 100;
static int OSAddAtomic(int, int* value) {return *value;}
static uint64_t mach_absolute_time() {return now;}
static void clock_interval_to_deadline(unsigned ms, int, uint64_t* deadline) {*deadline = now + ms;}
static void absolutetime_to_nanoseconds(UInt64 ticks, UInt64 *ns) {*ns = ticks * 1000000;}
static IOInterruptState IOSimpleLockLockDisableInterrupt(void *) {return 0;}
static void IOSimpleLockUnlockEnableInterrupt(void *, IOInterruptState) {}
struct NVRMDdcTransaction {
    bool *flag;
    bool acquired;
    explicit NVRMDdcTransaction(bool *busy) : flag(busy), acquired(!__atomic_exchange_n(flag, true, __ATOMIC_ACQUIRE)) {}
    ~NVRMDdcTransaction() { if (acquired) __atomic_store_n(flag, false, __ATOMIC_RELEASE); }
    bool held() const { return acquired; }
};
struct NVRMDisplayGate {
    explicit NVRMDisplayGate(void *lock) { assert(lock == &sinkLock); }
    bool valid() const {return true;}
};
static constexpr unsigned kNVRMDdcProbeReplyMs = 80;
struct TestGate {
    unsigned reports = 0;
    bool busy = false;
    template<typename Fn> IOReturn attemptAction(Fn, void *, void *) {
        if (busy) return kIOReturnCannotLock;
        ++reports;
        return kIOReturnSuccess;
    }
};
#define OSMemberFunctionCast(type, object, method) method
struct NVRMNVDAFramebuffer {
    NVRMBrightnessCheck fDdcCheck;
    UInt64 fDdcGeneration = 1, fDdcBatchUntil = 0, checkAt = 0;
    int fDdcCheckCall = 1;
    unsigned panel = 44, lastSent = 0, reads = 0, dropped = 0, busyReads = 0, arrival = 0;
    UInt32 readback = UINT32_MAX, verifyStatus = UINT32_MAX;
    TestGate gate;
    TestGate *fDdcBrightnessGate = &gate;
    NVRMNVDAFramebuffer() { fDdcCheck.link = fDdcGeneration; }
    bool currentDdcBrightnessCheck(UInt64 serial) const;
    void armDdcBrightnessCheck(UInt64 serial);
    void checkDdcBrightness();
    IOReturn reconcileBrightnessGated(void *, void *, void *, void *) { return 0; }
    bool queueDdcControl(uint8_t, UInt32, UInt32);
    bool input(UInt32 value) { return queueDdcControl(kNvrmVcpBrightness, value, fDdcSinkGeneration); }
    NVRMVcpReply readDdcControl(uint8_t code, UInt32 &value, UInt32 &max, UInt32 &generation, unsigned wait) {
        assert(code == kNvrmVcpBrightness);
        return read(value, max, generation, wait) ? NVRMVcpReply::valid : NVRMVcpReply::retry;
    }
    bool read(UInt32 &value, UInt32 &max, UInt32 &generation, unsigned wait) {
        assert(wait == 80);
        ++reads;
        generation = fDdcSinkGeneration;
        value = panel;
        max = 100;
        if (arrival) { unsigned next = arrival; arrival = 0; input(next); }
        if (busyReads) { --busyReads; return false; }
        return true;
    }

    int fStopping = 0, fDdcBrightnessCall = 0;
    bool fDpyLost = false, fEdidSwapped = false, fHidden = false;
    bool fDdcPowered = true, fDdcInFlight = false, gpuReady = true;
    UInt32 fDdcSinkGeneration = 2;
    UInt64 fDdcPending = 0, fDdcPendingAt = 0;
    UInt64 fDdcVolumePending = 0, fDdcVolumePendingAt = 0;
    UInt64 fDdcWriteAfter = 0, scheduled = 0;
    UInt32 fDdcBusyRetries = 0, timing[5] = {};
    UInt32 speakerVolumeStatus = UINT32_MAX, speakerVolumeWritten = UINT32_MAX;
    void *fFlipCacheLock = this;
    void *fDdcSinkLock = &sinkLock;
    bool rmGpuReady() const {return gpuReady;}
    unsigned writes = 0, brightnessWrites = 0, volumeWrites = 0;
    IOReturn writeDdcBrightness();
    IOReturn ddcTransfer(unsigned op, unsigned addr, unsigned char* msg, unsigned count) {
        assert(op == kNvrmDdcWrite && addr == 0x37 && count == 7);
        if (msg[3] == kNvrmVcpBrightness) {
            assert(nvrmDdcSetsBrightness(msg, count));
            lastSent = (unsigned(msg[4]) << 8) | msg[5];
            if (dropped) --dropped;
            else panel = lastSent;
            ++brightnessWrites;
        } else {
            const unsigned char expected[] = {0x51, 0x84, 0x03, 0x62, 0, 42, 0xf0};
            assert(msg[3] == kNvrmVcpSpeakerVolume && !std::memcmp(msg, expected, count));
            ++volumeWrites;
        }
        ++writes;
        now += 22;
        return kIOReturnSuccess;
    }
    void scheduleCall(int call, UInt64 deadline) {
        if (call == fDdcCheckCall) checkAt = deadline;
        else scheduled = deadline;
    }
    void setProperty(const char *key, UInt32 value, int) {
        if (!std::strcmp(key, "NVRMExternalBrightnessReadback")) readback = value;
        if (!std::strcmp(key, "NVRMExternalBrightnessVerifyStatus")) verifyStatus = value;
        if (!std::strcmp(key, "NVRMExternalSpeakerVolumeWriteStatus")) speakerVolumeStatus = value;
        if (!std::strcmp(key, "NVRMExternalSpeakerVolumeWritten")) speakerVolumeWritten = value;
    }
    void setProperty(const char *key, void *data, size_t size) {
        assert(!std::strcmp(key, "NVRMExternalBrightnessWriteTiming") && size == sizeof timing);
        std::memcpy(timing, data, size);
    }
};
'''
checks = r'''
static void testKeyboardAndReadback() {
    NVRMNVDAFramebuffer fb;
    now = 1000;
    assert(fb.input(45));
    const UInt64 firstSlot = fb.scheduled;
    for (unsigned value = 46; value <= 50; ++value) {
        ++now;
        assert(fb.input(value) && fb.scheduled == firstSlot);
        assert(fb.writeDdcBrightness() == kIOReturnSuccess && fb.writes == 0);
    }
    now = firstSlot;
    assert(fb.writeDdcBrightness() == kIOReturnSuccess && fb.writes == 1 && fb.lastSent == 50);
    fb.checkDdcBrightness();
    assert(fb.reads == 0);
    now = fb.checkAt;
    fb.checkDdcBrightness();
    fb.checkDdcBrightness();
    assert(fb.reads == 1 && fb.readback == 50 && fb.verifyStatus == kIOReturnSuccess);

    fb.panel = 30;
    fb.dropped = 1;
    assert(fb.input(39));
    now = fb.scheduled;
    fb.writeDdcBrightness();
    assert(fb.panel == 30);
    now = fb.checkAt;
    fb.checkDdcBrightness();
    assert(fb.fDdcPending && fb.readback == 30);
    fb.writeDdcBrightness();
    now = fb.checkAt;
    fb.checkDdcBrightness();
    assert(fb.panel == 39 && fb.readback == 39 && !fb.fDdcPending && !fb.fDdcCheck.deadline);

    fb.dropped = 3;
    fb.gate.busy = true;
    assert(fb.input(0));
    now = fb.scheduled;
    fb.writeDdcBrightness();
    now = fb.checkAt;
    fb.checkDdcBrightness();
    fb.writeDdcBrightness();
    now = fb.checkAt;
    fb.checkDdcBrightness();
    assert(fb.gate.reports == 0 && fb.fDdcCheck.deadline && !fb.fDdcPending);
    fb.gate.busy = false;
    now = fb.checkAt;
    fb.checkDdcBrightness();
    assert(fb.verifyStatus == kIOReturnIOError && fb.readback == 39 && fb.gate.reports == 1 && !fb.fDdcPending);
    assert(fb.dropped == 1);

    assert(fb.input(60));
    now = fb.scheduled;
    fb.writeDdcBrightness();
    now = fb.checkAt;
    fb.arrival = 60;
    fb.checkDdcBrightness();
    assert(fb.fDdcPending && !fb.fDdcCheck.resent && fb.gate.reports == 1);
    now = fb.scheduled;
    fb.writeDdcBrightness();
    now = fb.checkAt;
    const unsigned readsBeforeSleep = fb.reads;
    ++fb.fDdcGeneration;
    fb.checkDdcBrightness();
    assert(fb.reads == readsBeforeSleep && !fb.fDdcPending);
    assert(fb.input(100));
    now = fb.scheduled;
    fb.writeDdcBrightness();
    now = fb.checkAt;
    ++fb.fDdcSinkGeneration;
    fb.checkDdcBrightness();
    assert(fb.reads == readsBeforeSleep);

    assert(fb.input(55));
    now = fb.scheduled;
    fb.writeDdcBrightness();
    if (fb.fDdcPending) { now = fb.scheduled; fb.writeDdcBrightness(); }
    fb.busyReads = 5;
    for (int n = 0; n < 4; ++n) { now = fb.checkAt; fb.checkDdcBrightness(); }
    assert(fb.busyReads == 2 && fb.verifyStatus == kIOReturnNotResponding && !fb.fDdcPending);
}
int main() {
    testKeyboardAndReadback();
    now = 100;
    NVRMNVDAFramebuffer fb;
    auto fire = [&]{return fb.writeDdcBrightness();};
    fb.fDdcPending = (UInt64(1) << 32) | 24; // old monitor
    assert(fire() == kIOReturnOffline && fb.writes == 0);
    fb.fDdcPending = (UInt64(2) << 32) | 24;
    fb.fDdcPendingAt = now;
    fb.fDdcWriteAfter = 140;
    assert(fire() == kIOReturnSuccess && fb.scheduled == 140 && fb.fDdcPending && fb.writes == 0);
    now = 141;
    fb.fDdcInFlight = true;
    assert(fire() == kIOReturnCannotLock && fb.fDdcPending && fb.writes == 0);
    fb.fDdcInFlight = false;
    assert(fire() == kIOReturnSuccess && fb.writes == 1 && !fb.fDdcPending && fb.fDdcWriteAfter == 203);
    const UInt32 expectedTiming[] = {41000, 22000, 40000, 1, 0};
    assert(!std::memcmp(fb.timing, expectedTiming, sizeof expectedTiming));
    assert(fb.brightnessWrites == 1 && fb.volumeWrites == 0);
    fb.fDdcPending = (UInt64(2) << 32) | 24;
    now = 210;
    fb.fDdcPowered = false;
    assert(fire() == kIOReturnOffline && fb.writes == 1);
    fb.fDdcPowered = true;
    fb.gpuReady = false;
    fb.fDdcPending = (UInt64(2) << 32) | 24;
    assert(fire() == kIOReturnOffline && fb.writes == 1);
    fb.gpuReady = true;
    fb.fEdidSwapped = true;
    fb.fDdcPending = (UInt64(2) << 32) | 24;
    assert(fire() == kIOReturnOffline && fb.writes == 1);

    NVRMNVDAFramebuffer mixed;
    mixed.fDdcPending = (UInt64(2) << 32) | 24;
    mixed.fDdcPendingAt = 200;
    mixed.fDdcVolumePending = (UInt64(2) << 32) | 43;
    mixed.fDdcVolumePendingAt = 190;
    now = 210;
    assert(mixed.writeDdcBrightness() == kIOReturnSuccess);
    assert(mixed.writes == 1 && mixed.volumeWrites == 1 && mixed.brightnessWrites == 0);
    assert(!mixed.fDdcVolumePending && mixed.fDdcPending);
    assert(mixed.speakerVolumeStatus == kIOReturnSuccess && mixed.speakerVolumeWritten == 42);
    now = mixed.fDdcWriteAfter + 1;
    assert(mixed.writeDdcBrightness() == kIOReturnSuccess);
    assert(mixed.writes == 2 && mixed.volumeWrites == 1 && mixed.brightnessWrites == 1);
    assert(!mixed.fDdcPending && mixed.fDdcVolumePending == 0);
    NVRMNVDAFramebuffer concurrent;
    assert(concurrent.input(50));
    assert(concurrent.queueDdcControl(kNvrmVcpSpeakerVolume, 42, concurrent.fDdcSinkGeneration));
    assert(concurrent.input(51) && !concurrent.scheduled);
    assert(concurrent.writeDdcBrightness() == kIOReturnSuccess && concurrent.volumeWrites == 1);
    assert(concurrent.brightnessWrites == 0 && concurrent.fDdcPending);
    now = concurrent.fDdcWriteAfter;
    assert(concurrent.writeDdcBrightness() == kIOReturnSuccess && concurrent.lastSent == 51);
    puts("PASS: brightness uses the sink lock, preserves I2C pacing, and drops stale or offline writes");
}
'''
with tempfile.TemporaryDirectory() as name:
    src = Path(name) / 'native.cpp'
    exe = Path(name) / 'native'
    src.write_text(fixture + methods + checks)
    subprocess.run(['clang++', '-std=c++17', f'-I{root / "kexts/NVRMFB"}', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
