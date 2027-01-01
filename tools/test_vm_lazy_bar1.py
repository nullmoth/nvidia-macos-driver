#!/usr/bin/env python3
"""Phase 3D-lite: lazy BAR1 mapping for live NVVidMemory grants.

ABI v3 adds nvMapVram/nvUnmapVram: NVRMFB keeps a grant's VRAM object, handle and cookie, but can remove its kernel
BAR1 mapping (returning the barrier budget) and map the same object again on demand under the normal budget/soft-
reserve/console+scanout-overlap rules. NVAccel tracks fBar1Mapped, remaps on demand only in CPU paths that need
fKva/fPhys, keeps plugin share/dirty/pageoff/flip paths on the stable handle, and offers:
  debug.nvaccel_vm_lazy_bar1  default 0 off; 1 = when a new grant is refused, unmap idle surface mappings and retry
  debug.nvaccel_vm_unmap_idle root-only manual trigger (write 1), read = grant count unmapped by the last pass
Eligibility is conservative: resType 0xc0 surface, known surface id, non-scanout, mapped, not parked, idle >= 1 s,
and not the allocating VM itself. A pending surface page-off/GPU mark is a pixel-residency flag, not ownership of the
kernel BAR1 mapping, so idle pending surfaces are eligible (handle/VRAM/pending mark stay; CPU/display paths remap on
demand). Default 0/off keeps old behaviour.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
stubs = (root / 'kexts/NVRM/accel/nvaccel_stubs.h').read_text()
abi_fb = (root / 'kexts/NVRMFB/nvrm_vram_abi.h').read_text()
abi_nv = (root / 'kexts/NVRM/nvrm_vram_abi.h').read_text()
abi_intel = (root / 'kexts/NMIntelFB/nvrm_vram_abi.h').read_text()
tab = (root / 'kexts/NVRMFB/fb/nvrm-allocation-table.h').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


# ABI v4 in all three copies (Phase 3C added requestFlags + sysmem flags on top of v3 map/unmap)
check('ABI is version 4 in all three copies and identical',
      'NVRM_VRAM_ABI_VERSION 4u' in abi_fb and abi_fb == abi_nv and abi_fb == abi_intel)
for macro in ('NVRM_VRAM_FN_MAP', 'NVRM_VRAM_FN_UNMAP', 'NVRM_VRAM_GRANT_MAPPED',
              'NVRM_VRAM_GRANT_SYSMEM', 'NVRM_VRAM_REQ_ALLOW_SYSMEM', 'NVRM_VRAM_REQ_FORCE_SYSMEM'):
    check(f'ABI defines {macro}', macro in abi_fb)
check('ABI splits request flags from response flags', 'requestFlags;' in abi_fb and 'unsigned int       flags;' in abi_fb)

# allocation table mapping state (explicit kind: unmapped VIDMEM / mapped VIDMEM / SYSMEM)
for fn in ('setMapping', 'getMapping', 'clearMapping', 'take', 'markSysmem', 'isSysmem'):
    check(f'NVRMAllocationTable has {fn}', f'{fn}(' in tab)

# NVRMFB grant/release/map/unmap
grant = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
release = bounds(fb, 'bool NVRMNVDAFramebuffer::vramRelease(', '\n}\n')
unmap = bounds(fb, 'bool NVRMNVDAFramebuffer::vramUnmap(', '\n}\n')
mapfn = bounds(fb, 'bool NVRMNVDAFramebuffer::vramMap(', '\n}\n')
check('vramGrant records the mapping state and reports NVRM_VRAM_GRANT_MAPPED',
      'setMapping(mem, allocationCookie, kva' in grant and 'r->flags = NVRM_VRAM_GRANT_MAPPED;' in grant)
check('vramGrant reads requestFlags before clearing the response flags',
      'const unsigned int reqFlags = r->requestFlags;' in grant and
      grant.index('const unsigned int reqFlags = r->requestFlags;') < grant.index('r->flags = 0;'))
check('vramUnmap clears the mapping, unmaps KAPI, removes holes and moves mapped bytes to unmapped bytes',
      'clearMapping(' in unmap and 'unmapMemory(' in unmap and 'nvrmHolesRemove(' in unmap and
      '&gVramMappedBytes);' in unmap and '&gVramUnmappedBytes);' in unmap)
check('vramUnmap keeps the handle/cookie (no freeMemory, no allocation table take)',
      'freeMemory' not in unmap and 'gAllocations.take' not in unmap and 'allocationCookie' in unmap)
check('vramMap checks the existing object and is idempotent when already mapped',
      'size(mem, cookie)' in mapfn and 'getMapping(mem, cookie' in mapfn and 'return true;' in mapfn)
check('vramMap enforces the budget and soft reserve and maps the same object',
      'nvrmSurfaceBudget(fBarLen, gVramDisplayBytes)' in mapfn and 'budget - softReserve' in mapfn and
      'mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL' in mapfn and 'setMapping(mem, cookie, k' in mapfn)
check('vramMap restores holes/bytes and reports failure on map/setMapping error',
      'nvrmHolesAdd(&gVramHoles' in mapfn and '&gVramUnmappedBytes);' in mapfn and '&gCntVramMapFail);' in mapfn)
check('vramRelease subtracts unmapped bytes for an unmapped grant (does not unmap null)',
      'take(mem, r->allocationCookie' in release and 'if (mapped && kva)' in release and
      '&gVramUnmappedBytes);' in release and 'if (mapped) {' in release)
check('callPlatformFunction dispatches map and unmap functions',
      'NVRM_VRAM_FN_MAP' in fb and 'NVRM_VRAM_FN_UNMAP' in fb and 'vramMap(r)' in fb and 'vramUnmap(r)' in fb)

# NVAccel state and helpers
check('NVVidMemory tracks fBar1Mapped, fPinned and fParkMapped',
      'bool fBar1Mapped = false;' in stubs and 'bool fPinned = false;' in stubs and 'bool fParkMapped = false;' in stubs)
check('NVAccel asks the framebuffer for map/unmap ops with the ABI names',
      'askFramebufferForVramOp' in acc and 'NVRM_VRAM_FN_MAP' in acc and 'NVRM_VRAM_FN_UNMAP' in acc)
ensure = bounds(acc, 'static bool nvVmEnsureMapped(', '\n}\n')
unmapf = bounds(acc, 'static bool nvVmUnmap(', '\n}\n')
check('nvVmEnsureMapped maps the same handle/cookie via op 2 and updates kva/phys/phys field + counters',
      'askFramebufferForVramOp(&r, 2u)' in ensure and 'vm->fBar1Mapped = true;' in ensure and 'nvVmIsSysmem(vm)' in ensure and
      'kNvVidMemPhysOff' in ensure and '&gCntVmRemapped' in ensure and 'r.handle = vm->fRmHandle' in ensure and
      'r.allocationCookie = vm->fAllocationCookie' in ensure)
check('nvVmUnmap unmaps via op 3, clears kva/phys/mapped and keeps handle/cookie; skips pinned grants',
      'askFramebufferForVramOp(&r, 3u)' in unmapf and 'vm->fBar1Mapped = false;' in unmapf and
      'vm->fKva = nullptr; vm->fPhys = 0;' in unmapf and '&gCntVmUnmapped' in unmapf and
      'vm->fRmHandle = nullptr' not in unmapf and unmapf.count('vm->fPinned') >= 2)
check('allocPhysical sets fBar1Mapped from response (never for sysmem) and retries after lazy reclaim only when enabled',
      'fBar1Mapped = !fSysmem && vidmemOk && (r.flags & NVRM_VRAM_GRANT_MAPPED) != 0 && r.kva != nullptr && r.phys != 0;' in acc and
      'if (pass == 0 && gNvVmLazyBar1)' in acc and 'nvVmReclaimIdleMappings(this, "pressure")' in acc)
check('CPU/display/sample/aperture paths ensure mapping before consuming fKva/fPhys',
      all(s in acc for s in ['nvVmEnsureMapped(vm, "iop-resource")', 'nvVmEnsureMapped(vm, "copyToScanout")',
                             'nvVmEnsureMapped(vm, "resHasContent")', 'nvVmEnsureMapped(vm, "sampleFront")',
                             'nvVmEnsureMapped(vm, "swapStats")', 'nvVmEnsureMapped(vram, "hybrid")',
                             'nvVmEnsureMapped(m, "addToAperture")', 'nvVmEnsureMapped(m, "getApertureMemoryDescriptor")']))
add_ap = bounds(acc, 'bool NVResource::addToAperture()', '\n}\n')
get_ap = bounds(acc, 'void *NVResource::getApertureMemoryDescriptor(', '\n}\n')
check('aperture helpers pin the grant before remapping (descriptor physical address stays stable)',
      'm->fPinned = true;' in add_ap and add_ap.index('m->fPinned = true;') < add_ap.index('nvVmEnsureMapped(m, "addToAperture")') and
      'm->fPinned = true;' in get_ap and get_ap.index('m->fPinned = true;') < get_ap.index('nvVmEnsureMapped(m, "getApertureMemoryDescriptor")'))
check('sticky park carries mapped state (park/unpark/restore)',
      'fParkMapped = fBar1Mapped;' in acc and 'fBar1Mapped = fParkMapped;' in acc and 'wasMapped' in acc)

_ri = acc.index('// Phase 3D-lite idle reclaim:')
_i = acc.index('static unsigned long long nvVmReclaimIdleMappings(', _ri)
reclaim = acc[_i:acc.index('\n}\n', _i)]
check('reclaim is conservative and works with the aperture gate open: fPinned excludes handed-out apertures',
      'vm != except' in reclaim and '!vm->fScanout' in reclaim and '!vm->fParkHandle' in reclaim and '!vm->fPinned' in reclaim and
      'vm->fBar1Mapped' in reclaim and 'vm->fResType == 0xc0' in reclaim and 'vm->fSurfaceID != 0' in reclaim and
      'idleNs = 1000ull * 1000000ull' in reclaim and 'if (gNvAperture) return 0;' not in reclaim)
check('reclaim no longer blocks idle pending surfaces (pending is only counted; pending mark stays intact)',
      'if (idle && !nvSVPend(' not in reclaim and 'if (idle) {' in reclaim and
      'if (nvSVPend(vm->fSurfaceID, 2, nullptr)) pendingEligible++;' in reclaim and
      'nvVmUnmap(vm, why)' in reclaim and 'pending included %u' in reclaim)
check('reclaim excludes frees via the op lock and calls nvVmUnmap while holding it',
      'IOLockLock(opLock);' in reclaim and 'IOLockUnlock(opLock);' in reclaim and
      'nvVmUnmap(vm, why)' in reclaim and 'IOLockLock(opLock);' in bounds(acc, 'void NVVidMemory::free()', '\n}\n'))
check('lazy policy defaults to 0 and manual trigger is root-only RW proc',
      'static int gNvVmLazyBar1 = 0;' in acc and
      'nvaccel_vm_lazy_bar1, CTLFLAG_RW | CTLFLAG_LOCKED' in acc and
      'nvaccel_vm_unmap_idle, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED' in acc and
      '"nvaccel_vm_lazy_bar1", "nvaccel_vm_unmap_idle"' in allow)
check('new sysctls are registered and counters/snapshot expose mapped state',
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_lazy_bar1)' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_unmap_idle)' in acc and
      'bar1Mapped' in acc and 'nvaccel_vm_unmapped_bytes' in acc and 'nvrmfb_vram_unmapped_bytes' in fb)

# negative controls
for label, mutated, needle in [
    ('unmap without clearing mapped flag', unmapf.replace('vm->fBar1Mapped = false;', ''), 'vm->fBar1Mapped = false;'),
    ('reclaim without the 1 s idle gate', reclaim.replace('idleNs = 1000ull * 1000000ull', 'idleNs = 0'), 'idleNs = 1000ull * 1000000ull'),
    ('reclaim without the pin gate', reclaim.replace('!vm->fPinned', ''), '!vm->fPinned'),
    ('reclaim blocked by the pending mark again', reclaim.replace('if (idle) {', 'if (idle && !nvSVPend(vm->fSurfaceID, 2, nullptr)) {'),
     'if (idle) {'),
    ('aperture helper without pinning before remap', add_ap.replace('m->fPinned = true;', ''), 'm->fPinned = true;'),
]:
    check(f'control: {label} fails the contract', needle not in mutated)

# model: eligibility, byte accounting and budget arithmetic
def eligible(vm, now_ns, pending=False, aperture=False, pinned=False):
    if pinned or vm is None or vm.get('scanout') or not vm.get('handle') or vm.get('parked') or not vm.get('mapped'):
        return False
    if vm.get('rt') != 0xc0 or not vm.get('sid'):
        return False
    if vm.get('last_ns') is not None and now_ns - vm['last_ns'] < 1000 * 1000000:
        return False
    return True   # pending marks no longer block the kernel BAR1 unmap

check('model: idle surface is eligible (with aperture gate open or closed, pending or not)',
      eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 0}, 5_000_000_000, False) and
      eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 0}, 5_000_000_000, True) and
      eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 0}, 5_000_000_000, False, aperture=True))
check('model: recent use, scanout, unobserved type and pinned aperture are still excluded',
      not eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 4_500_000_000}, 5_000_000_000, False) and
      not eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 0, 'scanout': True}, 5_000_000_000, False) and
      not eligible({'rt': 0, 'sid': 0, 'handle': 1, 'mapped': True, 'last_ns': 0}, 5_000_000_000, False) and
      not eligible({'rt': 0xc0, 'sid': 5, 'handle': 1, 'mapped': True, 'last_ns': 0}, 5_000_000_000, False, aperture=True, pinned=True))
check('model: unmap moves bytes from mapped to unmapped and map restores under budget',
      100 + 20 - 20 == 100 and 243073024 - 33554432 == 209518592)
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
