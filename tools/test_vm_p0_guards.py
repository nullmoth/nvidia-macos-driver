#!/usr/bin/env python3
"""P0 guards for the NVAccel VM registry and deallocPhysical locking.

Registry: gNvVmReg has 16384 slots (was 4096); when full/unavailable nvVmRegister increments dropped. It had no log and no
dedicated sysctl. This test checks dedicated read-only counters (nvaccel_vm_reg_used/dropped), a throttled full/
unavailable log, and that deallocPhysical now takes gNvVmOpLock -> gNvVmMapLock in the same order as the idle-reclaim
walk -> nvVmUnmap, releasing both on every return path. Negative controls remove the locks or swap the order.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


check('NVAccel registry capacity is 16384 slots',
      'enum { kNvVmReg = 16384, kNvVmRefKinds = 32 };' in acc and
      '"NVVidMemory registry slots in use (of 16384)"' in acc)
check('NVAccel declares atomic registry live/dropped counters',
      'static volatile SInt64 gNvVmRegLive, gNvVmRegDropped;' in acc)
reg = bounds(acc, 'static void nvVmRegister(NVVidMemory *vm)', '\n}\n')
unreg = bounds(acc, 'static void nvVmUnregister(NVVidMemory *vm)', '\n}\n')
check('nvVmRegister counts placed/dropped atomically and logs full/unavailable',
      'OSAddAtomic64(1, &gNvVmRegLive)' in reg and 'OSAddAtomic64(1, &gNvVmRegDropped)' in reg and
      'nvVmRegDropAlarm("FULL"' in reg and 'nvVmRegDropAlarm("unavailable"' in reg)
alarm = bounds(acc, 'static void nvVmRegDropAlarm(', '\n}\n')
check('registry drop alarm is throttled (first 8 then every 256th) and names live/dropped/limit',
      '(n <= 8 || (n & 255) == 0)' in alarm and 'registry %s' in alarm and
      'unsigned live, unsigned dropped' in alarm and 'kNvVmReg' in alarm)
check('unregister decrements the counter only when it removes a slot',
      'OSAddAtomic64(-1, &gNvVmRegLive)' in unreg and 'gNvVmReg[i] = nullptr' in unreg)
check('dedicated read-only sysctls are declared and registered',
      'NVACCEL_CNT(nvaccel_vm_reg_used,      gNvVmRegLive,' in acc and
      'NVACCEL_CNT(nvaccel_vm_reg_dropped,   gNvVmRegDropped,' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_reg_used)' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_reg_dropped)' in acc)

# deallocPhysical locking
de = bounds(acc, 'void NVVidMemory::deallocPhysical()', '\n}\n')
check('deallocPhysical takes opLock then mapLock (same order as reclaim -> nvVmUnmap)',
      'IOLock *opLock = nvVmOpLock();' in de and 'IOLock *mapLock = nvVmMapLock();' in de and
      de.index('IOLockLock(opLock)') < de.index('IOLockLock(mapLock)'))
pairs = len(re.findall(r'if \(mapLock\) IOLockUnlock\(mapLock\);\s*if \(opLock\) IOLockUnlock\(opLock\);', de))
check('deallocPhysical releases mapLock then opLock on every path (2 early returns + normal)',
      de.count('IOLockUnlock(mapLock)') == 3 and de.count('IOLockUnlock(opLock)') == 3 and pairs == 3, f'unlock pairs={pairs}')
reclaim_def = bounds(acc, 'static unsigned long long nvVmReclaimIdleMappings(NVVidMemory *except, const char *why)\n{', '\n}\n')
unmap_def = bounds(acc, 'static bool nvVmUnmap(', '\n}\n')
check('reclaim still holds opLock across the walk and nvVmUnmap keeps mapLock inside it',
      'IOLockLock(opLock);' in reclaim_def and 'IOLockLock(lk);' in unmap_def)


def lock_problems(src):
    p = []
    if 'void NVVidMemory::deallocPhysical()' not in src: return ['no deallocPhysical']
    body = bounds(src, 'void NVVidMemory::deallocPhysical()', '\n}\n')
    if 'nvVmOpLock()' not in body or 'nvVmMapLock()' not in body: p.append('missing lock acquisition')
    if 'IOLockLock(opLock)' not in body or 'IOLockLock(mapLock)' not in body: p.append('missing lock calls')
    elif body.index('IOLockLock(opLock)') > body.index('IOLockLock(mapLock)'): p.append('mapLock before opLock')
    if body.count('if (mapLock) IOLockUnlock(mapLock);') != 3 or body.count('if (opLock) IOLockUnlock(opLock);') != 3:
        p.append('missing unlock on one of the 3 paths')
    elif body.index('IOLockUnlock(mapLock)') > body.index('IOLockUnlock(opLock)'):
        p.append('unlock order')
    return p


check('current deallocPhysical passes lock detector', lock_problems(acc) == [])
old = acc.replace('IOLock *opLock = nvVmOpLock();\n    IOLock *mapLock = nvVmMapLock();\n    if (opLock) IOLockLock(opLock);\n    if (mapLock) IOLockLock(mapLock);\n', '')
old = old.replace('if (mapLock) IOLockUnlock(mapLock);\n        if (opLock) IOLockUnlock(opLock);\n', '')
old = old.replace('if (mapLock) IOLockUnlock(mapLock);\n    if (opLock) IOLockUnlock(opLock);\n', '')
check('control: deallocPhysical without locks is rejected', lock_problems(old) != [], str(lock_problems(old)))
old2 = acc.replace('IOLockLock(opLock);\n    if (mapLock) IOLockLock(mapLock);', 'IOLockLock(mapLock);\n    IOLockLock(opLock);')
check('control: reversed lock order is rejected', lock_problems(old2) != [], str(lock_problems(old2)))
old3 = acc.replace('        if (mapLock) IOLockUnlock(mapLock);\n        if (opLock) IOLockUnlock(opLock);\n        return;', '        return;', 1)
check('control: missing early-return unlock is rejected', lock_problems(old3) != [], str(lock_problems(old3)))

old_reg = acc.replace('OSAddAtomic64(1, &gNvVmRegDropped)', '0')
check('control: removing dropped counter update is rejected', 'OSAddAtomic64(1, &gNvVmRegDropped)' not in old_reg)
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
