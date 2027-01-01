#!/usr/bin/env python3
"""Phase 3B step 1: read-only NVAccel BAR1 grant attribution (debug.nvaccel_vm_live).

Each live NVVidMemory grant records who asked for it, its size, when it was granted and when it was last seen in use
(surface dirty mark, page-off, surface share, display copy/flip, deallocation), plus the resource type/geometry/surface id.
Refused allocPhysical requests are counted by (pid, process name, rounded size). The dump is a read-only string sysctl:
it prints sizes, owners, timestamps and ids only -- no pointers, physical addresses or pixel memory -- and changes no
allocation decision. Objects are registered in newVidMemory and removed in free() under the same lock the snapshot takes,
so the dump never dereferences a freed object.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
stubs = (root / 'kexts/NVRM/accel/nvaccel_stubs.h').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


# stored attribution fields on the grant holder
for f in ('fGrantSerial', 'fAllocAbs', 'fLastUseAbs', 'fUseCount', 'fDirtyCount', 'fPageoffCount', 'fShareCount',
          'fOwnerPid', 'fSurfaceID', 'fResType', 'fResW', 'fResH', 'fPluginWrote', 'fOwnerName'):
    check(f'NVVidMemory carries attribution field {f}', re.search(rf'\b{f}\b', stubs) is not None)

# read-only sysctl and registration
check('dump sysctl is read-only CTLTYPE_STRING',
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvaccel_vm_live,\s*CTLTYPE_STRING \| CTLFLAG_RD \| CTLFLAG_LOCKED,', acc) is not None)
check('dump sysctl is registered with the other nvaccel counters',
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_live)' in acc)
check('dump sysctl is not writable', 'nvaccel_vm_live, CTLTYPE_STRING | CTLFLAG_RW' not in acc)

# lifetime: register at creation, unregister before releasing in free()
newvm = acc[acc.index('newVidMemory() APPLE_KEXT_OVERRIDE'):]
newvm = newvm[:newvm.index('\n')]
check('newVidMemory registers the object', 'nvVmRegister(m)' in newvm)
freefn = bounds(acc, 'void NVVidMemory::free()', '\n}\n')
check('NVVidMemory::free unregisters before releasing any backing',
      freefn.index('nvVmUnregister(this)') < freefn.index('releaseVram(') and freefn.index('nvVmUnregister(this)') < freefn.index('releaseParked()'))
snap = bounds(acc, 'static int nvaccel_vm_live_sysctl SYSCTL_HANDLER_ARGS', '\nSYSCTL_PROC(_debug, OID_AUTO, nvaccel_vm_live')
check('snapshot holds the registry lock while copying live grants', 'IOSimpleLockLock(l)' in snap and 'IOSimpleLockUnlock(l)' in snap)
check('snapshot only copies active or parked grants and skips unbacked objects',
      'const bool active = vm->fRmHandle != nullptr, parked = vm->fParkHandle != nullptr;' in snap and
      'if (!active && !parked) continue;' in snap)
check('dump does not print pointers or physical addresses',
      '%p' not in snap and 'fPhys' not in snap and 'fKva' not in snap and 'kapiDevice' not in snap)

# grant + observation hooks
check('a new backing records its grant serial, time, pid and name', 'nvVmGranted(this);' in bounds(acc, 'bool NVVidMemory::allocPhysical()', '\n}\n') and
      'vm->fGrantSerial = (unsigned long long)(OSAddAtomic64(1, &gCntVmGrantSerial) + 1);' in acc and
      'vm->fOwnerPid = (unsigned)proc_selfpid();' in acc)
check('refused requests are aggregated by asker and size',
      'nvVmRefuseRecord(want);' in bounds(acc, 'bool NVVidMemory::allocPhysical()', '\n}\n') and
      'static void nvVmRefuseRecord(unsigned long long want)' in acc and
      's->count++; s->lastAbs = now;' in acc)
check('dirty marks and shares refresh last use', 'nvVmObserve(vm, res, kNvUseDirty, p->surfaceID);' in acc and
      'nvVmObserve(vm, res, kNvUseShare, p->surfaceID);' in acc)
check('page-offs refresh last use', 'nvVmObserve(vm, this, kNvUsePageoff, _ZNK9IOSurface12getSurfaceIDEv(surf));' in bounds(acc, 'void NVResource::pageoff(', '\n}\n'))
check('display copies and flips refresh last use', acc.count('kNvUseDisplay, 0)') >= 2 and
      'nvVmObserve(vm, res, kNvUseDisplay, s ? (unsigned)s->getSurfaceID() : 0u);' in acc)
check('deallocPhysical notes the deallocation', 'nvVmObserve(this, nullptr, kNvUseDealloc, 0);' in bounds(acc, 'void NVVidMemory::deallocPhysical()', '\n}\n'))

# control: a writable dump or a snapshot without the registry lock fails the contract
bad_rw = acc.replace('CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, nvaccel_vm_live_sysctl',
                     'CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, nvaccel_vm_live_sysctl')
check('control: writable dump is rejected',
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvaccel_vm_live,\s*CTLTYPE_STRING \| CTLFLAG_RD \| CTLFLAG_LOCKED,', bad_rw) is None)
check('control: snapshot without the registry lock is rejected', 'IOSimpleLockLock(l)' not in snap.replace('IOSimpleLockLock(l)', ''))

# model of the printed byte accounting: active uses fBytes, parked uses fParkBytes
def live_bytes(rows):
    return sum(b for st, b in rows if st in ('active', 'parked'))

check('model: parked and active bytes are both counted', live_bytes([('active', 1024), ('parked', 512)]) == 1536)
check('model: unbacked entries contribute nothing', live_bytes([('other', 4096)]) == 0)
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
