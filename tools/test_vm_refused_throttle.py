#!/usr/bin/env python3
"""#387: a full BAR1 window refuses an allocation every frame (about 100 a second on a 256 MB window) and NVAccel logged each
one, a third of the machine's log. Fix 329becb0: the first eight, then every 256th with its count; debug.nvaccel_vm_refused keeps
the exact total. Host test of the rule as written in kexts/NVRM/accel/nvrm-accel.cpp: the source must count with the atomic
increment BEFORE deciding, log under the throttle only, and the throttle, simulated over a minute of refusals, must log a handful of
lines. The control is the pre-fix rule (log every refusal): it must produce the full count, or the simulation proves nothing.

usage: test_vm_refused_throttle.py [repo root]"""
import pathlib, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)

i = src.index('const SInt64 nRefused = OSAddAtomic64(1, &gCntVmRefused) + 1;')
site = src[i:i + 500]
arm('the refusal is counted atomically before the log decision (the exact total stays in debug.nvaccel_vm_refused)',
    site.startswith('const SInt64 nRefused = OSAddAtomic64(1, &gCntVmRefused) + 1;'))
arm('the log sits under the throttle: first eight, then every 256th', 'if (nRefused <= 8 || (nRefused & 255) == 0)' in site
    and site.index('if (nRefused <= 8') < site.index('ALOG('))
arm('the line carries the running count', '#%lld' in site and '(long long)nRefused' in site)

def new(n): return n <= 8 or (n & 255) == 0
def old(n): return True
N = 100 * 60   # a minute of ~100 refusals a second
logged_new = sum(new(n) for n in range(1, N + 1)); logged_old = sum(old(n) for n in range(1, N + 1))
arm('a minute of refusals logs under 40 lines with the throttle', logged_new < 40, f'{logged_new} lines')
arm('control: the pre-fix rule logs every one of them', logged_old == N, f'{logged_old} lines')
arm('the first eight are never dropped', all(new(n) for n in range(1, 9)))
arm('a count is still logged at every 256th, so a field log shows the rate', [n for n in range(1, 1100) if new(n) and n > 8] == [256, 512, 768, 1024])
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
