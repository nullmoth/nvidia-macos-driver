#!/usr/bin/env python3
"""Exercise the production display power transitions without a display change."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
start = source.index('bool NVRMNVDAFramebuffer::setHeadPower(')
methods = source[start:source.index('IOReturn NVRMNVDAFramebuffer::setAttribute(', start)]
head_off = source[source.index('bool NVRMNVDAFramebuffer::headOff()'):start]
assert 'submitConfig(cfg, rep, NV_TRUE)' in head_off
assert 'fKms->applyModeSetConfig' not in head_off
# the wake retry lives after the GPU-back callback, outside the power methods; it is cut out whole so the real backoff is run
wake_retry = source[source.index('void NVRMNVDAFramebuffer::wakeRetry()'):source.index('IOReturn NVRMNVDAFramebuffer::setAttributeForConnection(')]
assert 'scheduleCall(fGpuWake, deadline)' in wake_retry
connection = source[source.index('IOReturn NVRMNVDAFramebuffer::setAttributeForConnection('):]
# per-connection power stays the 1.14.7 no-op success: head power follows setPowerState only
connection_power = connection[:connection.index('switch (attribute)')]
assert 'return kIOReturnSuccess' in connection_power and 'setHeadPower' not in connection_power
fixture = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
using IOReturn=int;
struct IOService {};
enum { kIOPMAckImplied=0, kIOFBNotifyDidPowerOn=1, kIOFBNotifyWillPowerOff=2 };
static bool disabled=false, lockAvailable=true;
static std::recursive_mutex displayLock;
using IORecursiveLock = std::recursive_mutex;
static IORecursiveLock *startLock() { return &displayLock; }
static bool IORecursiveLockHaveLock(IORecursiveLock *) { return lockAvailable; }
static void *IOThreadSelf() { static char thread; return &thread; }
enum { THREAD_UNINT=0 };
static void IORecursiveLockSleep(IORecursiveLock *,void *,unsigned) { assert(false && "unexpected concurrent power-policy fixture"); }
static void IORecursiveLockWakeup(IORecursiveLock *,void *,bool) {}
HEAD_GATE_INCLUDE
struct NVRMDisplayGate {
    NVRMDisplayGate() { displayLock.lock(); }
    ~NVRMDisplayGate() { displayLock.unlock(); }
    bool valid() { return lockAvailable; }
};
static bool PE_parse_boot_argn(const char*,char*,unsigned long) { return disabled; }
static int OSAddAtomic(int n,int *value) { int old=*value;*value+=n;return old; }
#define FBLOG(...) ((void)0)
// stand-ins for the wake retry's timer: it records the delay it was asked for instead of scheduling a thread call
#define kMillisecondScale 1
static unsigned scheduled=0, lastMs=0;
static void clock_interval_to_deadline(unsigned ms,int,uint64_t *deadline) { *deadline=ms; }
#define FBLOGV(...) ((void)0)
struct NVRMNVDAFramebuffer {
    NVRMHeadGateState fPrimaryGate;
    NVRMHeadGateState &primaryGate() { return fPrimaryGate; }
    bool fHidden=false;
    bool fHeadSlept=false, fModeSet=true, sleepOK=true, wakeOK=true;
    bool fPowerOn=true, pagingState=true, fSysSlept=false, gpuReady=true;
    unsigned familyWakes=0;
    void *fSurf=this;
    unsigned fHead=0, sleeps=0, wakes=0, notifications=0, audioPublishes=0;
    void publishDisplayAudioProperties() { audioPublishes++; }
    unsigned ddcCalls=0; bool ddcLast=true;
    void ddcSetPowered(bool on) { ddcCalls++; ddcLast=on; }   // DDC/CI follows display power (w29-display)
    int fStopping=0, fReflipRc=0;
    void *fGpuWake=(void*)1; unsigned fWakeRetries=0;
    void scheduleCall(void *call,uint64_t ms) { (void)call; scheduled++; lastMs=(unsigned)ms; }
    void wakeRetry();
    bool headOff() { sleeps++; return sleepOK; }
    bool reflip() { wakes++; return wakeOK; }
    void handleEvent(int event) { if(event==kIOFBNotifyDidPowerOn) notifications++; }
    bool rmGpuReady() { return gpuReady; }
    void familyDidWake() { familyWakes++; notifications++; pagingState=true; }
    bool hasLinkDepth = true;
    void removeProperty(const char *name) {
        assert(!__builtin_strcmp(name, "NVRMLastModeLinkBpc"));
        hasLinkDepth = false;
    }
    bool setHeadPower(bool awake);
    IOReturn setPowerState(unsigned long ordinal,IOService *device);
};
'''
checks = r'''
int main() {
    NVRMNVDAFramebuffer f;
    assert(f.setHeadPower(true) && !f.wakes);
    f.sleepOK=false; assert(!f.setHeadPower(false) && !f.fHeadSlept && f.hasLinkDepth);
    f.sleepOK=true; assert(f.setHeadPower(false) && f.fHeadSlept && !f.hasLinkDepth);
    unsigned sleeps=f.sleeps; assert(f.setHeadPower(false) && f.sleeps==sleeps);
    f.wakeOK=false; f.setPowerState(1,nullptr);
    // a failed wake stays retryable, and WindowServer is still told the display is on (1.14.7 behaviour)
    assert(f.fHeadSlept && f.wakes==1 && f.notifications==1);
    // the display's audio is published again only once the head really is back (PR #366)
    assert(f.audioPublishes==0);
    // the refused wake scheduled one retry at 250 ms; further refusals back off 500, 1000, 2000, 2000 ... and stop after 8 per sleep
    assert(scheduled==1 && lastMs==250 && f.fWakeRetries==1);
    { const unsigned want[]={500,1000,2000,2000,2000,2000,2000};
      for (unsigned i=0;i<7;i++) { f.wakeRetry(); assert(scheduled==2+i && lastMs==want[i]); } }
    assert(f.fWakeRetries==8); f.wakeRetry(); assert(scheduled==8 && f.fWakeRetries==8);   // the ninth is not scheduled
    f.wakeOK=true; f.setPowerState(1,nullptr);
    assert(!f.fHeadSlept && f.wakes==2 && f.notifications==2 && f.audioPublishes==1);
    // a good wake clears the count, and a head that is awake is never retried
    assert(f.fWakeRetries==0); { const unsigned sc=scheduled; f.wakeRetry(); assert(scheduled==sc); }
    f.setPowerState(1,nullptr); assert(f.wakes==2);
    f.setPowerState(0,nullptr); assert(f.fHeadSlept);
    // -nvrmnodpms: display sleep leaves the head on, but a head that is off (GPU standby) is still lit again
    disabled=true; unsigned wakes=f.wakes;
    assert(f.setHeadPower(true) && !f.fHeadSlept && f.wakes==wakes+1);
    sleeps=f.sleeps; assert(f.setHeadPower(false) && !f.fHeadSlept && f.sleeps==sleeps);
    wakes=f.wakes;
    disabled=false; f.fStopping=1; assert(!f.setHeadPower(true)); f.fStopping=0;
    lockAvailable=false; assert(!f.setHeadPower(true)); lockAvailable=true;
    assert(f.setHeadPower(true) && !f.fHeadSlept);
    f.fModeSet=false; assert(f.setHeadPower(false) && !f.fHeadSlept);
    f.fModeSet=true;
    // system sleep: NVRM already put the GPU in standby, so the head counts as off without a push to NVKMS
    f.gpuReady=false; sleeps=f.sleeps; f.setPowerState(0,nullptr);
    assert(f.fHeadSlept && f.sleeps==sleeps && !f.fPowerOn);
    // a display wake before NVRM resumed the GPU pushes nothing and leaves the head for NVRM's resume to light
    wakes=f.wakes; unsigned notes=f.notifications; f.setPowerState(1,nullptr);
    assert(f.fHeadSlept && f.wakes==wakes && f.fPowerOn && f.notifications==notes+1 && !f.familyWakes);
    // the first power-on after a system sleep lights the head and does the family's wake work once
    f.setPowerState(0,nullptr); f.gpuReady=true; f.fSysSlept=true; f.pagingState=false;
    notes=f.notifications; f.setPowerState(1,nullptr);
    assert(!f.fHeadSlept && f.wakes==wakes+1 && f.familyWakes==1 && !f.fSysSlept && f.pagingState);
    assert(f.notifications==notes+1);
    f.setPowerState(1,nullptr); assert(f.familyWakes==1 && f.notifications==notes+2);
    // DDC/CI is told about every power transition, awake or asleep, so a sleeping monitor is not sent commands
    unsigned dc=f.ddcCalls; f.setPowerState(0,nullptr); assert(f.ddcCalls==dc+1 && !f.ddcLast);
    f.setPowerState(1,nullptr); assert(f.ddcCalls==dc+2 && f.ddcLast);
    puts("PASS: failed sleep, failed wake retry with notification, audio republished only on a real wake, connection power no-op, repeated requests, opt-out, shutdown, unavailable gate, GPU standby, wake before resume, system wake");
}
'''
with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory)
    include = '#include "' + str(root / 'kexts/NVRMFB/fb/nvrm-head-gate.h') + '"'
    (path / 'test.cpp').write_text(fixture.replace('HEAD_GATE_INCLUDE', include) + methods + wake_retry + checks)
    subprocess.run(['clang++', '-std=c++17', '-pthread', str(path / 'test.cpp'),
                    '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
