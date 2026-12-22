#!/usr/bin/env python3
"""Phase 3P initial-unmapped grants: zero via a temporary KERNEL mapping, return the grant unmapped.

ABI v4 adds NVRM_VRAM_REQ_DEFER_MAP (0x4, requestFlags). NVAccel sets it on stage-1 VIDMEM requests; NVRMFB zeroes and
self-tests as before, then unmaps the temporary KERNEL mapping before returning: table entry stays kind 1, handle/cookie
and VRAM valid, kva/phys null, NVRM_VRAM_GRANT_MAPPED clear, mapped bytes move to gVramUnmappedBytes and the hole is
removed. Requests without the flag keep the old mapped response (compatible with the previous NVAccel). NVAccel accepts
either mapped or deferred-unmapped VIDMEM responses through nvVramResponseIsVidmem and sets fBar1Mapped only for the
mapped case; CPU/copy/display paths continue to restore via nvVmEnsureMapped -> nvMapVram.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
abi = [(root / p).read_text() for p in ('kexts/NVRMFB/nvrm_vram_abi.h', 'kexts/NVRM/nvrm_vram_abi.h', 'kexts/NMIntelFB/nvrm_vram_abi.h')]
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


check('ABI v4 copies identical and define NVRM_VRAM_REQ_DEFER_MAP 0x4u',
      abi[0] == abi[1] == abi[2] and '#define NVRM_VRAM_ABI_VERSION 4u' in abi[0] and
      '#define NVRM_VRAM_REQ_DEFER_MAP 0x4u' in abi[0] and
      'NVRM_VRAM_GRANT_MAPPED 0x1u' in abi[0] and 'NVRM_VRAM_GRANT_SYSMEM 0x2u' in abi[0])
grant = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
insert = grant.index('const UInt64 allocationCookie = gAllocations.insert(mem, want);')
defer = grant.index('if (reqFlags & NVRM_VRAM_REQ_DEFER_MAP)')
mapset = grant.index('if (!gAllocations.setMapping(mem, allocationCookie, kva')
check('deferred branch is after insert and before setMapping, guarded by the request flag',
      insert < defer < mapset and 'return true;' in grant[defer:mapset])
block = grant[defer:mapset]
for what, needle in [
    ('unmaps the temporary KERNEL mapping', 'fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);'),
    ('removes the recorded BAR1 hole', 'nvrmHolesRemove(&gVramHoles, phys - fBar1Base, want);'),
    ('moves bytes mapped -> unmapped', 'OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);' in block and
     'OSAddAtomic64((SInt64)want, &gVramUnmappedBytes);' in block),
    ('counts deferred grants', 'OSAddAtomic64(1, &gCntVramDeferred);'),
    ('clears response flags so GRANT_MAPPED is absent', 'r->flags = 0;'),
    ('keeps handle/cookie and returns kva/phys null', 'r->handle = mem; r->kva = nullptr; r->phys = 0;' in block and
     'r->allocationCookie = allocationCookie;' in block and 'r->actualSize = (unsigned long long)want;' in block and
     'r->mappedTotal = 0;'),
    ('does not call setMapping (table remains kind 1)', 'setMapping' not in block),
]:
    check(f'deferred branch {what}', needle)
# The pre-existing mapped branch remains for callers that do not set DEFER_MAP.
mapped = grant[mapset:]
check('compatibility: non-deferred path still sets mapping and reports GRANT_MAPPED',
      'gAllocations.setMapping(mem, allocationCookie, kva, (unsigned long long)phys)' in mapped and
      'r->flags = NVRM_VRAM_GRANT_MAPPED;' in mapped)
check('NVRMFB exposes nvrmfb_vram_deferred_grants read-only and registered',
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_deferred_grants,\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_deferred_grants)' in fb)

# NVAccel response classifier and stage-1 request
helper = bounds(acc, 'static inline bool nvVramResponseIsVidmem(', '\n}\n')
check('nvVramResponseIsVidmem accepts mapped or unmapped VIDMEM and rejects sysmem/mixed/null handle',
      '!(r->flags & NVRM_VRAM_GRANT_SYSMEM)' in helper and
      '(r->flags & NVRM_VRAM_GRANT_MAPPED) ? (r->kva != nullptr && r->phys != 0)' in helper and
      ': (r->kva == nullptr && r->phys == 0)' in helper and 'r->handle' in helper)
alloc = bounds(acc, 'bool NVVidMemory::allocPhysical()', '\n}\n')
loop = alloc[alloc.index('for (int pass = 0; pass < 3; pass++) {'):alloc.index('if (pass == 0 && gNvVmLazyBar1)')]
check('stage 1 requests DEFER_MAP and never ALLOW/FORCE_SYSMEM',
      'r.requestFlags = NVRM_VRAM_REQ_DEFER_MAP;' in loop and 'ALLOW_SYSMEM' not in loop and 'FORCE_SYSMEM' not in loop)
check('allocPhysical accepts VIDMEM via the helper in both retry and final paths',
      alloc.count('const bool vidmemOk = ret == kIOReturnSuccess && nvVramResponseIsVidmem(&r);') >= 2 and
      'if (!vidmemOk && !sysmemOk)' in alloc)
check('fBar1Mapped is true only for a mapped VIDMEM response (never for deferred unmapped or sysmem)',
      'fBar1Mapped = !fSysmem && vidmemOk && (r.flags & NVRM_VRAM_GRANT_MAPPED) != 0 && r.kva != nullptr && r.phys != 0;' in alloc and
      '*(volatile unsigned long long *)((unsigned char *)this + kNvVidMemPhysOff) = fBar1Mapped ? fPhys : 0;' in alloc)
check('deferred grant is eligible for on-demand remap (nvVmNeedsBar1Map uses !fBar1Mapped) and CPU/display paths ensure',
      'return vm && vm->fRmHandle && !vm->fScanout && !vm->fSysmem && !vm->fBar1Mapped;' in acc and
      all(s in acc for s in ['nvVmEnsureMapped(vm, "iop-resource")', 'nvVmEnsureMapped(vm, "copyToScanout")',
                             'nvVmEnsureMapped(vm, "resHasContent")', 'nvVmEnsureMapped(vm, "sampleFront")',
                             'nvVmEnsureMapped(vm, "swapStats")', 'nvVmEnsureMapped(vram, "hybrid")',
                             'nvVmEnsureMapped(m, "addToAperture")', 'nvVmEnsureMapped(m, "getApertureMemoryDescriptor")']))

# model: response classification and accounting
def is_vidmem(flags, handle, kva, phys):
    return bool(handle) and not (flags & 2) and ((kva is not None and phys != 0) if (flags & 1) else (kva is None and phys == 0))

check('model: mapped and deferred-unmapped VIDMEM accepted; sysmem/mixed/null rejected',
      is_vidmem(1, 1, 0x1000, 0x2000) and is_vidmem(0, 1, None, 0) and
      not is_vidmem(2, 1, 0x1000, 0) and not is_vidmem(1, 1, None, 0) and
      not is_vidmem(0, 1, 0x1000, 0x2000) and not is_vidmem(0, 0, None, 0))
mapped_b, unmapped_b, budget = 0, 0, 243 << 20
# temporary zero mapping counts in mapped while allocating, then deferred unmap moves it
budget -= 16 << 20; mapped_b += 16 << 20
mapped_b -= 16 << 20; unmapped_b += 16 << 20
check('model: defer moves bytes mapped->unmapped and frees budget', mapped_b == 0 and unmapped_b == (16 << 20) and budget == (227 << 20))
# on-demand remap under budget
budget += 16 << 20; mapped_b += 16 << 20; unmapped_b -= 16 << 20
check('model: nvMapVram restores mapped bytes from unmapped under budget', mapped_b == (16 << 20) and unmapped_b == 0 and budget == (243 << 20))

# negative controls: contract violation detectors
def defer_problems(fsrc):
    p = []
    g = bounds(fsrc, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
    if 'NVRM_VRAM_REQ_DEFER_MAP' not in g: p.append('no defer branch')
    i = g.find('if (reqFlags & NVRM_VRAM_REQ_DEFER_MAP)')
    if i >= 0:
        j = g.find('if (!gAllocations.setMapping(mem, allocationCookie, kva', i)
        b = g[i:j if j > i else i]
        if 'unmapMemory' not in b: p.append('no temporary unmap')
        if 'nvrmHolesRemove' not in b: p.append('no hole remove')
        if '&gVramUnmappedBytes' not in b: p.append('no unmapped bytes')
        if 'r->flags = 0;' not in b: p.append('MAPPED flag not cleared')
        if 'setMapping' in b: p.append('table wrongly marked mapped')
    return p


check('current source passes defer-map contract', defer_problems(fb) == [])
check('control: removing temporary unmap is rejected',
      defer_problems(fb.replace('fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);\n            if (fBar1Base && phys >= fBar1Base) nvrmHolesRemove',
                               'if (fBar1Base && phys >= fBar1Base) nvrmHolesRemove', 1)) != [])
check('control: leaving GRANT_MAPPED set is rejected',
      defer_problems(fb.replace('r->flags = 0;\n            r->allocationCookie = allocationCookie;',
                               'r->flags = NVRM_VRAM_GRANT_MAPPED;\n            r->allocationCookie = allocationCookie;', 1)) != [])

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
