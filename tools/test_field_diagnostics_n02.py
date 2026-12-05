#!/usr/bin/env python3
"""Field-log lines that settle two open causes, checked in the source text (the kext cannot run here).

  boot hold release (#25): carries uptime and cap-timer wait, so a log shows whether the display armed before or after
  the registry went quiet.
  mach port ownership (#384 class, #623, #686): the plugin's only mach_port_deallocate of a task port is the one that returns
  the right task_identity_token_get_task_port handed it, once (the fork's other two release a host port and a region
  object name obtained just before).

usage: test_field_diagnostics_n02.py [repo root]"""
import pathlib, re, sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += 0 if ok else 1


nvrm = (root / 'kexts/NVRM/NVRM.cpp').read_text()
i = nvrm.index('void NVRM::releaseBootHold(')
body = nvrm[i:nvrm.index('\n}\n', i)]
check('the boot hold release line carries uptime and the cap-timer wait',
      'nv_pm_now_ms()' in body and 'fHoldWaitedMs' in body and 'at uptime' in body)

sites, others = [], []
# The fork adds two releases of rights the code obtained just before: the host port from mach_host_self() (sandboxed
# sysconf fallback) and the object name mach_vm_region() returns (lazy-binding rebind). Each must sit within a few lines
# of the call that handed it the right; any other site still fails.
ACQUIRERS = ('mach_host_self()', 'mach_vm_region(')
for f in list((root / 'plugin').glob('*.[mhc]')) + list((root / 'plugin').glob('*.mm')):
    lines = f.read_text(errors='replace').splitlines()
    for n, l in enumerate(lines, 1):
        if 'mach_port_deallocate' not in l:
            continue
        if f.name == 'NVMTLObjects.h':
            sites.append(f'{f.name}:{n}')
        elif any(a in '\n'.join(lines[max(0, n - 6):n]) for a in ACQUIRERS):
            others.append(f'{f.name}:{n}')
        else:
            sites.append(f'{f.name}:{n}')
check('the plugin has exactly one mach_port_deallocate of a task port (nvmtl_owner_check)', len(sites) == 1, ', '.join(sites))
check('every other mach_port_deallocate releases a right obtained on the lines just before it', len(others) == 2, ', '.join(others))
h = (root / 'plugin/NVMTLObjects.h').read_text()
j = h.index('static inline kern_return_t nvmtl_owner_check(')
fn = h[j:h.index('\n}\n', j)]
check('it deallocates the port only after the get call succeeded (one right in, one out)',
      fn.index('!= KERN_SUCCESS) return') < fn.index('mach_port_deallocate'))
print('FAILED' if fails else 'all ok')
sys.exit(1 if fails else 0)
