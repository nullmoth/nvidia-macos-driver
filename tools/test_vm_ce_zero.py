#!/usr/bin/env python3
"""Phase 3P2: zero initially-unmapped VIDMEM grants through the copy engine instead of a temporary KERNEL map.

3C8 returns NVRM_VRAM_REQ_DEFER_MAP grants unmapped, but it still maps the new VIDMEM object into BAR1 once only to
zero and self-test it, then unmaps it. This optional path (debug.nvrmfb_vram_ce_zero=1, default 0) asks NVRM over a
kernel-only platform call (nvKapiZero) to zero the KAPI memory object through the copy engine. NVRM resolves the
KAPI device/memory handles to an RM client/memory and calls ceutilsMemset under the RM API and GPU locks, waiting for
completion; no KERNEL mapping, BAR1 hole or budget entry is ever created for the grant. A failed CE call is counted
and falls back to the existing temporary-mapping path. The probe (debug.nvrmfb_vram_ce_probe=1) does one 1 MiB
deferred grant, checks that it stayed unmapped and used CE, remaps it on demand, verifies start/middle/end qwords are
zero, and releases it. The two nvrm_kapi_zero_abi.h copies must stay identical.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
nvrm = (root / 'kexts/NVRM/NVRM.cpp').read_text()
pageoff = (root / 'kexts/NVRM/nvrm_pageoff.c').read_text()
hdr_n = (root / 'kexts/NVRM/nvrm_kapi_zero_abi.h').read_text()
hdr_f = (root / 'kexts/NVRMFB/nvrm_kapi_zero_abi.h').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end, from_pos=0):
    i = src.index(start, from_pos)
    return src[i:src.index(end, i)]


check('kernel ABI header copies identical and define version/function/request layout',
      hdr_n == hdr_f and '#define NVRM_KAPI_ZERO_ABI_VERSION 1u' in hdr_n and
      '#define NVRM_KAPI_ZERO_FN          "nvKapiZero"' in hdr_n and
      all(x in hdr_n for x in ['struct NVRMKapiZeroRequest', 'unsigned int       version;', 'unsigned int       status;',
                               'void              *kapiDevice;', 'void              *kapiMemory;',
                               'unsigned long long length;', 'unsigned long long usec;']))

# NVRM copy-engine implementation
memset_fn = bounds(pageoff, 'static NV_STATUS _nvrmMemsetLocked(', '\n}\n')
check('NVRM memset helper resolves the RM client/memory handle and uses ceutilsMemset with completion wait',
      all(s in memset_fn for s in ['memmgrInitCeUtils(pMemoryManager, NV_FALSE, NV_TRUE)', 'serverGetClientUnderLock(&g_resServ, hClient, &pClient)',
                                   'memGetByHandle(pClient, hMemory, &pMemory)', 'memdescGetSize(pMemory->pMemDesc)',
                                   'CEUTILS_MEMSET_PARAMS p = {0};', 'p.pMemDesc = pMemory->pMemDesc;', 'p.offset = 0;',
                                   'p.length = length;', 'p.pattern = 0;', 'p.flags = NV0050_CTRL_MEMSET_FLAGS_ASYNC;',
                                   'ceutilsMemset(pMemoryManager->pCeUtils, &p)', 'while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {',
                                   'NV_ERR_TIMEOUT']))
check('NVRM memset helper never maps/allocates the object into BAR1 or KAPI',
      not any(s in memset_fn for s in ['mapMemory', 'unmapMemory', 'allocateMemory', 'freeMemory']))
wrapper = bounds(pageoff, 'NV_STATUS nvrm_ce_memset(', '\n}\n')
check('NVRM CE wrapper holds RM runtime, API lock and GPU locks around the memset helper',
      all(s in wrapper for s in ['NV_ENTER_RM_RUNTIME(sp, fp)', 'threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE)',
                                 'rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)',
                                 'rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)',
                                 '_nvrmMemsetLocked(pGpu, hClient, hMemory, length)', 'rmDeviceGpuLocksRelease',
                                 'rmapiLockRelease', 'NV_EXIT_RM_RUNTIME(sp, fp)']))
kapi = bounds(pageoff, 'int nvrm_kapi_zero(', '\n}\n')
check('NVRM platform call validates the request, resolves KAPI handles and returns RM status/usec',
      all(s in kapi for s in ['r->version != NVRM_KAPI_ZERO_ABI_VERSION', 'nvrm_kapi_dev_handles(r->kapiDevice, &c, &d, &s)',
                              'nvrm_kapi_mem_handle(r->kapiMemory)', 'nvrm_ce_memset((nv_state_t *)nv, c, m, (NvU64)r->length, &us)',
                              'r->status = (unsigned int)', 'r->usec = us']) and
      'mapMemory' not in kapi)
check('NVRM dispatches NVRMKapiZero under the RM runtime power guard',
      '#include "nvrm_kapi_zero_abi.h"' in nvrm and 'extern "C" int nvrm_kapi_zero(struct NVRMKapiZeroRequest *, void *nv);' in nvrm and
      'fn->isEqualTo(NVRM_KAPI_ZERO_FN)' in nvrm and
      '|| fn->isEqualTo(NVRM_KAPI_ZERO_FN)' in nvrm and
      'nvrm_kapi_zero((struct NVRMKapiZeroRequest *)p1, &fNv)' in nvrm)

# NVRMFB wiring, switch, counters and probe
check('NVRMFB includes the kernel-only zero ABI header', '#include "nvrm_kapi_zero_abi.h"' in fb)
check('CE zero is switchable, default-off and its counters/probe are declared and registered',
      re.search(r'static int gVramCeZero = 0;', fb) is not None and
      re.search(r'SYSCTL_INT\(_debug, OID_AUTO, nvrmfb_vram_ce_zero,\s*CTLFLAG_RW \| CTLFLAG_LOCKED,\s*&gVramCeZero, 0,', fb) is not None and
      all(re.search(rf'SYSCTL_QUAD\(_debug, OID_AUTO, {n},\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None for n in
          ('nvrmfb_vram_ce_zero_grants', 'nvrmfb_vram_ce_zero_bytes', 'nvrmfb_vram_ce_zero_fail')) and
      all(f'sysctl_register_oid(&sysctl__debug_{n})' in fb for n in
          ('nvrmfb_vram_ce_zero', 'nvrmfb_vram_ce_zero_grants', 'nvrmfb_vram_ce_zero_bytes', 'nvrmfb_vram_ce_zero_fail',
           'nvrmfb_vram_ce_probe')) and
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvrmfb_vram_ce_probe,\s*CTLTYPE_INT \| CTLFLAG_RW \| CTLFLAG_LOCKED,', fb) is not None)
check('new writable sysctls are on the reviewed allowlist',
      '"nvrmfb_vram_ce_zero", "nvrmfb_vram_ce_probe"' in allow)
helper = bounds(fb, 'bool NVRMNVDAFramebuffer::vramCeZero(', '\n}\n')
check('NVRMFB CE helper finds NVRM, calls nvKapiZero and requires both IOReturn and RM NV_OK',
      all(s in helper for s in ['getMetaClass()->getClassName(), "NVRM"', 'NVRM_KAPI_ZERO_FN', 'NVRM_KAPI_ZERO_ABI_VERSION',
                                'rm->callPlatformFunction(fn, false, &z, NULL, NULL, NULL)',
                                'if (ret == kIOReturnSuccess && z.status == 0)',
                                'OSAddAtomic64(1, &gCntVramCeZero)', 'OSAddAtomic64((SInt64)bytes, &gCntVramCeZeroBytes)',
                                'OSAddAtomic64(1, &gCntVramCeZeroFail)', 'return false;']) and
      'mapMemory' not in helper and 'unmapMemory' not in helper)
grant = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
alloc_pos = grant.index('struct NvKmsKapiMemory *m = fKms->allocateMemory(fDev, &mp);')
ce_guard = grant.index('if ((reqFlags & NVRM_VRAM_REQ_DEFER_MAP) != 0 && gVramCeZero)')
map_pos = grant.index('if (!fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k)', alloc_pos)
check('CE path runs after allocateMemory and before any KERNEL map, only for DEFER_MAP with the switch on',
      alloc_pos < ce_guard < map_pos and 'vramCeZero(want, fDev, m)' in grant[ce_guard:map_pos])
ce_block = grant[ce_guard:map_pos]
check('CE success inserts a kind-1 grant and returns it unmapped with handle/cookie kept, without map/unmap',
      all(s in ce_block for s in ['gAllocations.insert(m, want)', 'allocationCookie', 'OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);',
                                  'OSAddAtomic64((SInt64)want, &gVramUnmappedBytes);', 'OSAddAtomic64(1, &gCntVramDeferred);',
                                  'r->flags = 0;', 'r->allocationCookie = allocationCookie;', 'advanceFlipEpoch();',
                                  'r->handle = m; r->kva = nullptr; r->phys = 0;', 'r->actualSize = (unsigned long long)want;',
                                  'r->mappedTotal = 0;', 'OSAddAtomic64(1, &gCntGrant);', 'return true;']) and
      'mapMemory' not in ce_block and 'unmapMemory' not in ce_block and 'setMapping' not in ce_block)
check('CE insert-full failure counts/logs, frees the object, and leaves the mapped reservation for the pass cleanup',
      'if (!allocationCookie) {' in ce_block and 'gCntVramInsertFail' in ce_block and
      'fKms->freeMemory(fDev, m);' in ce_block and 'break;' in ce_block and 'gVramMappedBytes' not in ce_block.split('if (!allocationCookie) {', 1)[1].split('}', 1)[0])
# Fallback: when the helper returns false, execution must continue with m into the existing map path.
check('CE failure falls through to the unchanged temporary KERNEL mapping path',
      'if (vramCeZero(want, fDev, m)) {' in grant and map_pos > ce_guard and
      'fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k)' in grant[map_pos:map_pos + 400])
# Probe checks
probe = bounds(fb, 'bool NVRMNVDAFramebuffer::vramProbeCe()', '\n}\n')
check('CE probe requires the switch, checks the grant stayed unmapped and used CE, remaps and verifies zero qwords',
      all(s in probe for s in ['if (!gVramCeZero)', 'r.requestFlags = NVRM_VRAM_REQ_DEFER_MAP;', 'r.flags != 0', 'r.kva != nullptr',
                               'r.phys != 0', 'ceDelta != 1', 'failDelta != 0', 'vramMap(&r)', 'q[pick[i]] != 0',
                               'vramRelease(&r)']))
check('CE probe sysctl is validated and refuses values other than 1',
      'if (v != 1) return EINVAL;' in bounds(fb, 'static int nvrmfb_vram_ce_probe_sysctl', '\n}\n'))

# Model: CE-zero grant accounting (no budget/hole), fallback temporary map, remap, probe cleanup.
def ce_zero_grant(state, ce_ok=True):
    if ce_ok:
        state['used'] += 1; state['unmapped'] += 16; state['ce'] += 1
    else:
        # the fallback temp-map path maps, inserts and the deferred branch unmaps: same final accounting, counted as fail
        state['unmapped'] += 16; state['used'] += 1; state['fallback'] += 1

st = {'mapped': 0, 'unmapped': 0, 'parked': 0, 'budget': 0, 'used': 0, 'ce': 0, 'fallback': 0}
ce_zero_grant(st)
check('model: CE-zero deferred grant adds unmapped with mapped/budget/hole untouched',
      st['mapped'] == 0 and st['unmapped'] == 16 and st['parked'] == 0 and st['budget'] == 0 and st['used'] == 1 and
      st['ce'] == 1 and st['fallback'] == 0)
# on-demand remap (vramMap) moves bytes unmapped -> mapped when budget allows
if st['budget'] + 16 <= 243:
    st['budget'] += 16; st['mapped'] += 16; st['unmapped'] -= 16
check('model: on-demand remap moves the CE-zeroed grant from unmapped to mapped',
      st['mapped'] == 16 and st['unmapped'] == 0 and st['budget'] == 16)
# release frees mapped bytes and slot
st['budget'] -= 16; st['mapped'] -= 16; st['used'] -= 1
check('model: release frees mapped budget and table slot',
      st['mapped'] == 0 and st['budget'] == 0 and st['used'] == 0)
# fallback path when CE is unavailable: same final accounting, counted as fail
ce_before, fail_before = st['ce'], st['fallback']
ce_zero_grant(st, ce_ok=False)
check('model: CE failure fallback still returns a deferred unmapped grant with identical accounting',
      st['mapped'] == 0 and st['unmapped'] == 16 and st['budget'] == 0 and st['used'] == 1 and
      st['ce'] == ce_before and st['fallback'] == fail_before + 1)

# Negative controls: mutations of the real source must be caught by the same rules.
def ce_problems(fsrc, nsrc, psrc):
    p = []
    g = bounds(fsrc, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
    try:
        a = g.index('struct NvKmsKapiMemory *m = fKms->allocateMemory(fDev, &mp);')
        c = g.index('if ((reqFlags & NVRM_VRAM_REQ_DEFER_MAP) != 0 && gVramCeZero)', a)
        mp = g.index('if (!fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k)', a)
        b = g[c:mp]
    except ValueError:
        return ['CE branch anchor missing']
    if not a < c < mp: p.append('CE branch out of order')
    if 'r->flags = 0;' not in b: p.append('CE grant flags not cleared')
    if 'r->kva = nullptr; r->phys = 0;' not in b: p.append('CE grant reports mapped kva/phys')
    if 'gAllocations.insert(m, want)' not in b or 'setMapping' in b: p.append('CE grant not kind-1 table insert')
    if 'OSAddAtomic64((SInt64)want, &gVramUnmappedBytes)' not in b: p.append('CE grant not counted unmapped')
    if 'mapMemory' in b or 'unmapMemory' in b: p.append('CE path maps BAR1')
    if 'fKms->freeMemory(fDev, m);' not in b.split('if (!allocationCookie) {', 1)[-1].split('}', 1)[0]:
        p.append('CE insert-full failure does not free')
    if 'if (vramCeZero(want, fDev, m)) {' not in g: p.append('CE result not checked')
    h = bounds(fsrc, 'bool NVRMNVDAFramebuffer::vramCeZero(', '\n}\n')
    if 'ret == kIOReturnSuccess && z.status == 0' not in h: p.append('helper ignores RM status/IOReturn')
    if 'OSAddAtomic64(1, &gCntVramCeZeroFail)' not in h: p.append('helper does not count failure')
    mf = bounds(psrc, 'static NV_STATUS _nvrmMemsetLocked(', '\n}\n')
    if 'ceutilsMemset(pMemoryManager->pCeUtils, &p)' not in mf: p.append('NVRM helper does not call ceutilsMemset')
    if 'while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {' not in mf: p.append('NVRM helper does not wait')
    if 'NV0050_CTRL_MEMSET_FLAGS_ASYNC' not in mf: p.append('NVRM helper not async')
    if 'mapMemory' in mf: p.append('NVRM helper maps BAR1')
    if 'if (fn->isEqualTo(NVRM_KAPI_ZERO_FN))' not in nsrc or 'nvrm_kapi_zero((struct NVRMKapiZeroRequest *)p1, &fNv)' not in nsrc:
        p.append('NVRM dispatch missing')
    return p


check('current source passes CE-zero contract', ce_problems(fb, nvrm, pageoff) == [])
check('control: CE grant wrongly marked mapped is rejected',
      ce_problems(fb.replace('r->flags = 0;\n                    r->allocationCookie = allocationCookie;',
                             'r->flags = NVRM_VRAM_GRANT_MAPPED;\n                    r->allocationCookie = allocationCookie;', 1),
                  nvrm, pageoff) != [])
check('control: CE grant leaking kva/phys is rejected',
      ce_problems(fb.replace('r->handle = m; r->kva = nullptr; r->phys = 0;',
                             'r->handle = m; r->kva = k; r->phys = (unsigned long long)p;', 1),
                  nvrm, pageoff) != [])
check('control: CE grant using setMapping instead of kind-1 insert is rejected',
      ce_problems(fb.replace('const UInt64 allocationCookie = gAllocations.insert(m, want);',
                             'const UInt64 allocationCookie = gAllocations.insert(m, want) && gAllocations.setMapping(m, 1, &z, 1);', 1),
                  nvrm, pageoff) != [])
check('control: helper ignoring RM status is rejected',
      ce_problems(fb.replace('if (ret == kIOReturnSuccess && z.status == 0) {',
                             'if (ret == kIOReturnSuccess) {', 1), nvrm, pageoff) != [])
check('control: helper not counting failure is rejected',
      ce_problems(fb.replace('OSAddAtomic64(1, &gCntVramCeZeroFail);', '/* no fail count */'), nvrm, pageoff) != [])
check('control: NVRM helper missing completion wait is rejected',
      ce_problems(fb, nvrm, pageoff.replace('while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {',
                                            'while (0) {')) != [])
check('control: NVRM helper mapping BAR1 is rejected',
      ce_problems(fb, nvrm, pageoff.replace('ceutilsMemset(pMemoryManager->pCeUtils, &p);',
                                            'mapMemory(0, 0, 0, 0); ceutilsMemset(pMemoryManager->pCeUtils, &p);', 1)) != [])
check('control: NVRM dispatch removing the power-guard rmCall entry is rejected',
      ce_problems(fb, nvrm.replace('if (fn->isEqualTo(NVRM_KAPI_ZERO_FN))\n            return nvrm_kapi_zero((struct NVRMKapiZeroRequest *)p1, &fNv) ? kIOReturnIOError : kIOReturnSuccess;', '', 1), pageoff) != [])

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
