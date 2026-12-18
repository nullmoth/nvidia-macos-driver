#!/usr/bin/env python3
"""#288: the display stack is armed again when a head publishes after a boot that found none (nvrm_rearm_policy.h, host build),
and the kext calls it from the auto-go thread through the one arming function."""
import pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
nv = (root / 'kexts/NVRM/NVRM.cpp').read_text()
F = []
def arm(n, ok):
    print(("ok   " if ok else "FAIL ") + n)
    if not ok: F.append(n)
t = r'''
#include <cassert>
#include <cstdio>
#include "nvrm_rearm_policy.h"
int main() {
    assert(nvrmRearmNext(true, 0, 10) == kRearmDone);     // the boot arming took: nothing to repeat
    assert(nvrmRearmNext(true, 0x1, 10) == kRearmDone);   // even with heads published
    assert(nvrmRearmNext(false, 0, 10) == kRearmWait);    // nothing yet: keep watching
    assert(nvrmRearmNext(false, 0x1, 10) == kRearmNow);   // a head appeared (the hot-plug): arm
    assert(nvrmRearmNext(false, 0x4, 0) == kRearmNow);    // a head on the last poll still arms
    assert(nvrmRearmNext(false, 0, 0) == kRearmDone);     // out of polls: stop
    assert(nvrmRearmNext(false, -1, 5) == kRearmWait);    // an unreadable counter is not a head
    assert(nvrmLateArmAllowed(false, 1, 0));      // level 1 left over, nothing armed: the late arm may run
    assert(nvrmLateArmAllowed(false, -99, -99));          // unreadable levels are not "armed"
    assert(!nvrmLateArmAllowed(false, 4, 0));             // accelerator already at level 4: refuse
    assert(!nvrmLateArmAllowed(false, 1, 1));             // display controller already armed: refuse
    assert(!nvrmLateArmAllowed(true, 1, 0));              // adapter stopping: never
    assert(!nvrmLateArmAllowed(true, -99, -99));
    puts("policy ok"); return 0;
}'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.cpp').write_text(t)
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', f'-I{root}/kexts/NVRM', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
    out = subprocess.run([str(d / 't')], capture_output=True, text=True)
    arm("policy truth table (6 arms incl. an unreadable counter and the last poll)", out.returncode == 0 and 'policy ok' in out.stdout)
arm("NVRM.cpp includes the policy", '#include "nvrm_rearm_policy.h"' in nv)
arm("boot arming and late arming share ONE arming function", nv.count('static int nvrmArmDisplayStack(') == 1 and nv.count('nvrmArmDisplayStack(&') == 2)
arm("the old inline arming loop is gone", nv.count('nvrmSysW("debug.nvaccelfb", 1)') == 1)
arm("the watcher reads the published-heads counter and decides through the policy", 'nvrmRearmNext(false, hm, polls)' in nv and 'debug.nvaccel_heads_published", &hm' in nv)
arm("NEG: the watcher does not restart WindowServer by itself", 'killall' not in nv.split('nvrmArmDisplayStack(&ag2')[1][:800] and 'WindowServer' in nv)
watch = nv.split('NVRM *s = (NVRM *)p0;', 1)[1].split('static void nv_xnu_dump_gsp_regs', 1)[0]
stop = nv.split('void NVRM::stop(IOService *provider)', 1)[1].split('System power-off', 1)[0]
arm("late-arm guard truth table (already armed, stopping and unreadable levels)", 'nvrmLateArmAllowed(false, 1, 0)' in t)
arm("the late arm is guarded: it re-reads the levels and asks nvrmLateArmAllowed before the second arming",
    watch.index('nvrmLateArmAllowed(') < watch.rindex('nvrmArmDisplayStack(&ag2') and watch.count('nvrmLateArmAllowed(') == 1)
arm("the guard's reason is in the code (WindowServer is up, so the boot compare-and-swap cannot apply)", 'cannot apply' in watch and 'left untouched' in watch)
arm("the watcher counts itself in fWatchRunning and leaves the loop when fStopWatch is set",
    'OSIncrementAtomic((volatile SInt32 *)&s->fWatchRunning)' in watch and 'OSDecrementAtomic((volatile SInt32 *)&s->fWatchRunning)' in watch
    and '!s->fStopWatch && (act = nvrmRearmNext' in watch)
arm("the sleep is sliced to 100 ms so a stop is answered quickly (no single 2 s IOSleep left in the loop)", 'IOSleep(2000)' not in watch and 'k < 20 && !s->fStopWatch' in watch)
arm("NVRM::stop sets fStopWatch BEFORE the adapter is shut down and waits, bounded", 'OSCompareAndSwap(0, 1, &fStopWatch)' in stop
    and stop.index('fStopWatch') < stop.index('rm_shutdown_adapter') and 'i < 400 && fWatchRunning' in stop)
arm("the stop flag is also checked right before the late arm (a stop during the last poll)", 's->fStopWatch != 0' in watch)
arm("an unreadable heads counter ends the watcher after 150 misses (no day-long poll of a missing sysctl)", '++unreadable >= 150' in watch)
arm("NEG: no unbounded wait in stop (the loop is a counted for)", 'while (fWatchRunning' not in stop)
print("FAILED" if F else "all ok"); raise SystemExit(1 if F else 0)
