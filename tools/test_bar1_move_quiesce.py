#!/usr/bin/env python3
"""Every place that rewrites the GPU's BARs or the root port window makes the slot safe first (nvrm_bar_move_policy.h).

One boot of a 256 MB-firmware-BAR1 card stopped on the log line of the HD Audio function's enumeration (10de:22eb, function
1) while NVRM moved BAR1 and the root port window: the verbose console sat in the old BAR1, which nothing decoded for the
moment, and the old code silenced it only AFTER the move. The order is read from NVRM.cpp itself, for the three sites that
write BARs or the window: placeLargeBar1 (the boot move), pciRestoreAfterWake (the same rewrite after sleep) and the
readBARs sizing fallback (all-ones into a BAR with decode off). Each one: console off and siblings quiet (or console off,
for the sizing probe, which moves no window) before the first write, and everything back on every exit.
The negative arms run the same order checks on the pre-fix source (git show of the release) and must FAIL there."""
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(__file__).resolve().parents[1]
F = []


def arm(n, ok):
    print(("ok   " if ok else "FAIL ") + n)
    if not ok:
        F.append(n)


def fn(src, sig):
    a = src.index(sig)
    return src[a:src.index('\n}\n', a)]


def old_source():
    r = subprocess.run(['git', '-C', str(root), 'cat-file', '-e', '45040e97'], capture_output=True)
    if r.returncode:
        return None
    return subprocess.run(['git', '-C', str(root), 'show', '45040e97:kexts/NVRM/NVRM.cpp'], capture_output=True, text=True).stdout


def move_ok(src):
    b = fn(src, 'bool NVRM::placeLargeBar1()')
    first = b.index('fPCI->configWrite16(0x04, cmd & ~0x2)')
    return 0 <= b.find('quiet.silence(') < first and 0 <= b.find('quiet.siblings(') < first


def wake_ok(src):
    b = fn(src, 'bool NVRM::pciRestoreAfterWake()')
    first = min(b.index('s.rp->configWrite32(0x18, s.rpWin[0])'), b.index('fPCI->configWrite16(0x04, cmd & ~0x2)'))
    arms = [i for i in range(len(b)) if b.startswith('armWake();', i)]
    return len(arms) == 2 and 0 <= b.find('armWake();') < first


def probe_ok(src):
    b = fn(src, 'void NVRM::readBARs()')
    return 0 <= b.find('probeQuiet.silence(') < b.index('fPCI->configWrite16(0x04, cmd & ~0x3)')


new = (root / 'kexts/NVRM/NVRM.cpp').read_text()
old = old_source()
st = new[new.index('struct NvrmMoveQuiet {'):]
st = st[:st.index('\n};\n')]
m = fn(new, 'bool NVRM::placeLargeBar1()')

# the guard
arm("the guard silences the console, polls siblings' busy count (bounded), quiets them, and restores both in its destructor",
    'pe->setConsoleInfo(0, kPEDisableScreen)' in st and 'd->getBusyState() != 0 && w <' in st and 'nvrmSiblingCmdQuiet(' in st
    and '~NvrmMoveQuiet() { restoreSiblings(); consoleBack(); }' in st and 'kPEEnableScreen' in st)
arm("NEG: the guard never calls waitQuiet (it takes the IOKit busy lock and could wait behind our own start)", 'waitQuiet(' not in st)
arm("the wait that gives up is logged", 'still matching after' in st)
arm("the header is included", '#include "nvrm_bar_move_policy.h"' in new)

# site: the boot move
arm("boot move: console silenced and siblings quieted before the first decode write", move_ok(new))
arm("boot move: the console is silenced before the siblings are polled", m.index('quiet.silence(') < m.index('quiet.siblings('))
arm("boot move: siblings come back right after the GPU's own memory decode, before the apertures are published",
    m.index('fPCI->configWrite16(0x04, cmd | 0x2);') < m.index('quiet.restoreSiblings();') < m.index('fPCI->setDeviceMemory(arr)'))
arm("boot move: the console stays off only when the move left it dead", 'quiet.consoleOff = false;   // stays off' in m)
arm("boot move: the old silencing after PLACED is gone", 'kPEDisableScreen' not in m)

# site 3: wake
w = fn(new, 'bool NVRM::pciRestoreAfterWake()')
arm("wake: the guard exists before the first write", w.index('NvrmMoveQuiet wakeQuiet') < w.index('s.rp->configWrite32(0x18, s.rpWin[0])'))
arm("wake: armed before the window rewrite AND before the BAR/ReBAR rewrite (two call sites, each ahead of its writes)",
    w.count('armWake();') == 2 and w.index('armWake();') < w.index('s.rp->configWrite32(0x18, s.rpWin[0])')
    and w.rindex('armWake();') < w.index('fPCI->configWrite16(0x04, cmd & ~0x2)'))
arm("wake: only when something differs (arming is inside the winDiff and gpuDiff branches, not unconditional)",
    w.index('if (winDiff) {') < w.index('armWake();') and w.index('if (gpuDiff) {') < w.rindex('armWake();'))
arm("wake: the console test is against this card's BAR1 aperture", 'fNv.bars[NV_GPU_BAR_INDEX_FB].cpu_address' in w)
arm("wake: the order check passes on the fixed source", wake_ok(new))

# site 1: sizing fallback
p = fn(new, 'void NVRM::readBARs()')
arm("sizing probe: console silenced before decode goes off and all-ones is written", probe_ok(new))
arm("sizing probe: the guard is scoped inside the fallback block, so it restores after the BAR is put back",
    p.index('NvrmMoveQuiet probeQuiet') < p.index('fPCI->configWrite16(0x04, cmd & ~0x3)') < p.index('fPCI->configWrite16(0x04, cmd);'))

# the negative arms, on the pre-fix source
if old is None:
    print("SKIP negative arms: 45040e97 not in this repository")
else:
    arm("NEG: the boot-move order check FAILS on the pre-fix source (release 45040e97)", not move_ok(old))
    arm("NEG: the wake order check FAILS on the pre-fix source", 'armWake' not in old and 'NvrmMoveQuiet' not in old)
    arm("NEG: the sizing-probe check FAILS on the pre-fix source", 'probeQuiet' not in old)

t = r'''
#include <cassert>
#include <cstdio>
#include "nvrm_bar_move_policy.h"
int main() {
    assert(nvrmIsSiblingFunction(2, 0, 0, 2, 0, 1));          // the audio function of the same slot
    assert(!nvrmIsSiblingFunction(2, 0, 0, 2, 0, 0));         // not itself
    assert(!nvrmIsSiblingFunction(2, 0, 0, 2, 1, 1));         // another device on the bus
    assert(!nvrmIsSiblingFunction(2, 0, 0, 3, 0, 1));         // another bus
    assert(nvrmSiblingCmdQuiet(0x0006) == 0x0004);            // memory off, bus master kept
    assert(nvrmSiblingCmdQuiet(0x0007) == 0x0005);            // I/O kept
    assert(nvrmSiblingCmdRestore(0x0004, 0x0006) == 0x0006);  // only the cleared bit goes back
    assert(nvrmSiblingCmdRestore(0x0404, 0x0006) == 0x0406);  // bits the sibling's driver set meanwhile stay
    assert(nvrmSiblingCmdRestore(0x0006, 0x0004) == 0x0006);  // a bit that was off before the move is not turned on
    assert(nvrmSiblingCmdRestore(0x0004, 0x0004) == 0x0004);
    const unsigned long long MB = 1ULL << 20;
    assert(nvrmConsoleInOldBar1(0xfff80000000ULL, 0xfff80000000ULL, 256 * MB, true));   // console in the old BAR1, -v
    assert(!nvrmConsoleInOldBar1(0xfff80000000ULL, 0xfff80000000ULL, 256 * MB, false)); // no -v
    assert(!nvrmConsoleInOldBar1(0x80000000ULL, 0xfff80000000ULL, 256 * MB, true));     // another GPU's console
    assert(!nvrmConsoleInOldBar1(0, 0xfff80000000ULL, 256 * MB, true));                 // no console reported
    assert(!nvrmConsoleInOldBar1(0xfff80000000ULL + 256 * MB, 0xfff80000000ULL, 256 * MB, true)); // one past the end
    puts("policy ok"); return 0;
}'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.cpp').write_text(t)
    r = subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', f'-I{root}/kexts/NVRM', str(d / 't.cpp'), '-o', str(d / 't')], capture_output=True, text=True)
    arm("policy helpers compile", r.returncode == 0)
    out = subprocess.run([str(d / 't')], capture_output=True, text=True) if r.returncode == 0 else None
    arm("policy truth table (sibling match, command bits, console-in-old-BAR1)", bool(out) and out.returncode == 0 and 'policy ok' in out.stdout)
sys.exit(1 if F else 0)
