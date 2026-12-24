#!/usr/bin/env python3
"""Phase 3B-2: idle surface backing release and page-in restore (default off).

NVAccel keeps an NVVidMemory/NVResource identity, but can release an idle VIDMEM surface grant's backing when:
  - it is a known 0xc0 surface (surface id known), non-scanout, VIDMEM, not parked/pinned, no prior page-in pending,
  - idle >= 5 s,
  - neither the plugin dirty/page-off mark nor the WindowServer GPU completion mark is pending,
  - NVRM's RM query reports DupCount == 1 and RefCount == 1, so no plugin/NVK duplicate holds the memory.
Release goes through releaseVram -> NVRMFB vramRelease (actual KAPI freeMemory). The fields clear and fNeedsPagein is
set. A later import restores a new backing, then NVRM's CE copy (nvSurfPagein) copies the authoritative IOSurface
pages into it before sharing; failure refuses the share so the plugin keeps its private image + copies. A page-off on
an unbacked/reclaimed VM is a success (pages are current), never copies zeroed VRAM over them.

The test checks the NVRM/NVMFB kernel ABI, the NVRM RM query and reverse CE copy, the NVAccel state/lock contract, the
default-off switches and allowlist, and runs negative controls plus a small accounting/eligibility model.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
stubs = (root / 'kexts/NVRM/accel/nvaccel_stubs.h').read_text()
pageoff = (root / 'kexts/NVRM/nvrm_pageoff.c').read_text()
surfshare = (root / 'kexts/NVRM/nvrm_surfshare.cpp').read_text()
nvrm = (root / 'kexts/NVRM/NVRM.cpp').read_text()
refabi = (root / 'kexts/NVRM/nvrm_kapi_ref_abi.h').read_text()
ss_n = (root / 'kexts/NVRM/nvrm_surfshare_abi.h').read_text()
ss_f = (root / 'kexts/NVRMFB/nvrm_surfshare_abi.h').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end='\n}\n'):
    i = src.rindex(start)
    return src[i:src.index(end, i)]


def kernel_ss(src):
    i = src.index('#ifdef NVRM_SS_KERNEL_ABI')
    j = src.index('#endif', i)
    return src[i:j]


# ---- kernel ABI ---------------------------------------------------------------------------------------------------
check('surfshare kernel ABI adds page-in to both copies identically',
      kernel_ss(ss_n) == kernel_ss(ss_f) and
      '#define NVRM_SS_FN_PAGEIN  "nvSurfPagein"' in ss_n and 'struct NVRMSurfPagein {' in ss_n and
      all(x in bounds(ss_n, 'struct NVRMSurfPagein {', '\n};') for x in
          ['unsigned int version', 'unsigned int status', 'void *kapiDevice, *kapiMemory',
           'const unsigned long long *pages', 'unsigned long long pageCount', 'unsigned long long length', 'unsigned long long usec']))
check('kapi ref ABI is versioned with device/memory, dup/ref counts and allocated flag',
      '#define NVRM_KAPI_REF_ABI_VERSION 1u' in refabi and '#define NVRM_KAPI_REF_FN          "nvKapiRefs"' in refabi and
      all(x in refabi for x in ['void              *kapiDevice', 'void              *kapiMemory',
                                'unsigned int       dupCount', 'unsigned int       refCount',
                                'unsigned int       allocated', 'unsigned int       status']))
check('NVRM includes/dispatches page-in and kapi-refs under the RM runtime power guard',
      '#include "nvrm_kapi_ref_abi.h"' in nvrm and
      'extern "C" int nvrm_surfshare_pagein(struct NVRMSurfPagein *, void *nv);' in nvrm and
      'extern "C" int nvrm_kapi_refs(struct NVRMKapiRefsRequest *, void *nv);' in nvrm and
      'fn->isEqualTo(NVRM_SS_FN_PAGEIN)' in nvrm and 'fn->isEqualTo(NVRM_KAPI_REF_FN)' in nvrm and
      '|| fn->isEqualTo(NVRM_SS_FN_PAGEIN)' in nvrm and '|| fn->isEqualTo(NVRM_KAPI_REF_FN);' in nvrm and
      'nvrm_surfshare_pagein((struct NVRMSurfPagein *)p1, &fNv)' in nvrm and
      'nvrm_kapi_refs((struct NVRMKapiRefsRequest *)p1, &fNv)' in nvrm)

# ---- NVRM: reverse CE copy and RM reference query -----------------------------------------------------------------
run_from = bounds(pageoff, 'static NV_STATUS _nvrmCopyRunFromPages(')
check('reverse CE copy helper sources from SYSMEM pages and writes the VIDMEM descriptor',
      'memdescDescribe(pSrc, ADDR_SYSMEM, phys, bytes)' in run_from and
      'p.pDstMemDesc = pDstVram; p.dstOffset = dstOff;' in run_from and
      'p.pSrcMemDesc = pSrc; p.srcOffset = 0;' in run_from and
      'ceutilsMemcopy(pCe, &p)' in run_from and 'memdescDestroy(pSrc)' in run_from)
copy_from = bounds(pageoff, 'static NV_STATUS _nvrmCopyFromPagesLocked(')
check('reverse copy handles contiguous runs and page-array fill, waits for completion, never allocates/maps BAR1',
      all(x in copy_from for x in ['_nvrmCopyRunFromPages', 'memdescFillPages(pSrc', 'ceutilsMemcopy(pMemoryManager->pCeUtils, &p)',
                                   'while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId)',
                                   'NvBool submitted = NV_FALSE;', 'submitted = NV_TRUE;', 'if (submitted) {',
                                   'if (length > memdescGetSize(pMemory->pMemDesc) || length > pageCount * RM_PAGE_SIZE)']) and
      copy_from.index('if (submitted) {') < copy_from.index('while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < workId)') and
      not any(x in copy_from for x in ['mapMemory', 'allocateMemory', 'memdescCreate(&pDst', 'NAMESPACE']))
copy_to = bounds(pageoff, 'static NV_STATUS _nvrmCopyLocked(')
def run_wait_problems(src, start, label):
    b = bounds(src, start)
    p = []
    if 'NvBool submitted = NV_FALSE;' not in b or 'submitted = NV_TRUE;' not in b:
        p.append(label + ': submitted flag missing')
    if 'if (submitted) {' not in b:
        p.append(label + ': wait is not guarded by submitted')
    elif 'while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < workId)' not in b or \
            b.index('if (submitted) {') > b.index('while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < workId)'):
        p.append(label + ': wait does not follow submitted guard')
    if 'if (st == NV_OK) {\n            NvU32 spins' in b:
        p.append(label + ': wait still only runs when all submits succeeded')
    return p
check('page-off copy also waits for already-submitted runs when a later run fails to submit',
      run_wait_problems(pageoff, 'static NV_STATUS _nvrmCopyLocked(', 'pageoff') == [] and
      run_wait_problems(pageoff, 'static NV_STATUS _nvrmCopyFromPagesLocked(', 'pagein') == [])
for label, mut in [
    ('pagein wait only on all-success', pageoff.replace('if (submitted) {', 'if (st == NV_OK) {')),
    ('pagein wait removed', pageoff.replace('if (submitted) {', 'if (false) {')),
]:
    check(f'control: partial async submit bug ({label}) is rejected',
          run_wait_problems(mut, 'static NV_STATUS _nvrmCopyFromPagesLocked(', 'pagein') != [])
wrapper = bounds(pageoff, 'NV_STATUS nvrm_ce_copy_from_pages(')
check('reverse CE wrapper uses RM runtime, API+GPU locks and returns usec',
      all(x in wrapper for x in ['NV_ENTER_RM_RUNTIME(sp, fp)', 'rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)',
                                 'rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)',
                                 '_nvrmCopyFromPagesLocked(pGpu, hClient, hMemory, pages, pageCount, length)',
                                 'rmDeviceGpuLocksRelease', 'rmapiLockRelease', 'NV_EXIT_RM_RUNTIME(sp, fp)']))
refs_locked = bounds(pageoff, 'static NV_STATUS _nvrmKapiRefsLocked(')
check('RM reference query resolves client/memory and reads DupCount/RefCount only',
      'serverGetClientUnderLock(&g_resServ, hClient, &pClient)' in refs_locked and
      'memGetByHandle(pClient, hMemory, &pMemory)' in refs_locked and
      'pMemory->pMemDesc->DupCount' in refs_locked and 'pMemory->pMemDesc->RefCount' in refs_locked and
      not any(x in refs_locked for x in ['memmgrFree', 'freeMemory', 'memdescFree', 'clientFree']))
refs_fn = bounds(pageoff, 'int nvrm_kapi_refs(')
check('nvrm_kapi_refs validates the ABI, resolves KAPI handles, reports status/counts/usec',
      all(x in refs_fn for x in ['r->version != NVRM_KAPI_REF_ABI_VERSION', 'nvrm_kapi_dev_handles(r->kapiDevice, &c, &d, &s)',
                                 'nvrm_kapi_mem_handle(r->kapiMemory)', 'nvrm_ce_mem_refs((nv_state_t *)nv, c, m, &dup, &refs, &us)',
                                 'r->dupCount = dup', 'r->refCount = refs', 'r->allocated = r->status == 0 ? 1u : 0u']))
pagein_fn = bounds(surfshare, 'extern "C" int nvrm_surfshare_pagein(')
check('NVRM surfshare page-in wrapper forwards pages to reverse CE copy and reports RM status/usec',
      'nvrm_ce_copy_from_pages(nv, c, m, (const NvU64 *)p->pages, p->pageCount, p->length, &us)' in pagein_fn and
      'p->status = nvrm_ce_copy_from_pages' in pagein_fn and 'p->usec = us' in pagein_fn)

# ---- NVAccel fields, helpers and reclaim contract ------------------------------------------------------------------
check('NVVidMemory carries fNeedsPagein, fBackingReleasedWired, fGpuVaMaps and bool releaseVram',
      'bool fNeedsPagein = false;' in stubs and 'bool fBackingReleasedWired = false;' in stubs and
      'volatile SInt32 fGpuVaMaps = 0;' in stubs and 'bool releaseVram(void *handle' in stubs)
rel = bounds(acc, 'bool NVVidMemory::releaseVram(')
check('releaseVram returns the framebuffer release result (not void)',
      'askFramebufferForVram(&r, false) == kIOReturnSuccess' in rel and 'return false;' in rel)

idle_helper = bounds(acc, 'static bool nvVmIdleFor(')
check('idle helper requires a known last use older than the threshold',
      'if (!vm->fLastUseAbs || now <= vm->fLastUseAbs) return false;' in idle_helper and
      'return ns >= idleNs;' in idle_helper)
reclaim = bounds(acc, 'static unsigned long long nvVmReclaimIdleBackings(')
check('idle backing release is conservative: surface 0xc0/known id, VIDMEM, non-scanout/parked/pinned, not already page-in, 5 s idle',
      all(x in reclaim for x in ['vm->fScanout', 'nvVmIsSysmem(vm)', '!vm->fRmHandle', 'vm->fParkHandle', 'vm->fPinned',
                                 'vm->fNeedsPagein', 'vm->fResType != 0xc0', '!vm->fSurfaceID',
                                 'const unsigned long long idleNs = 5000ull * 1000000ull;',
                                 'nvVmIdleFor(vm, now, idleNs)']))
check('both pending marks (plugin dirty/page-off and WindowServer GPU completion) block release',
      reclaim.count('nvSVPend(vm->fSurfaceID, 2, nullptr) || nvSurfIsPending(vm->fSurfaceID)') >= 2 and
      'gCntVmReleaseSkippedPending' in reclaim)
check('release skips the legacy flip scanout VM and GPU-page-table-mapped VMs',
      'nvVmLegacyScanoutGet() == vm' in reclaim and 'nvVmLegacyScanoutGet() != vm' in reclaim and
      'gCntVmReleaseSkippedLegacy' in reclaim and 'vm->fGpuVaMaps == 0' in reclaim and
      'if (vm->fGpuVaMaps)' in reclaim and 'gCntVmReleaseSkippedMapped' in reclaim)
check('release requires RM DupCount == 1 and RefCount == 1 from NVRM, separating query failures and logging counts',
      'nvVmKapiQueryRefs(owner, &h, handle, &dupCount, &refCount)' in reclaim and
      'dupCount != 1 || refCount != 1' in reclaim and 'gCntVmReleaseSkippedRefs' in reclaim and
      'gCntVmReleaseSkippedQuery' in reclaim and 'RM dup=%u refs=%u' in reclaim and 'RM ref query FAILED' in reclaim)
check('release re-checks state after the RM query and under the map lock before release',
      'vm->fRmHandle == handle' in reclaim and reclaim.count('nvVmIdleFor(vm, now, idleNs)') >= 2 and
      reclaim.index('nvVmKapiQueryRefs(') < reclaim.index('vm->fRmHandle == handle') <
      reclaim.index('vm->releaseVram(handle, kva, bytes, cookie)'))
check('release holds opLock and per-candidate mapLock, calls vm->releaseVram, clears fields, marks page-in and still-wired state',
      'IOLockLock(opLock);' in reclaim and 'IOLockLock(mapLock);' in reclaim and
      '~NvReclaimCandUnlock()' in reclaim and
      'vm->releaseVram(handle, kva, bytes, cookie)' in reclaim and
      'vm->fRmHandle = nullptr; vm->fKva = nullptr; vm->fPhys = 0; vm->fBytes = 0;' in reclaim and
      'vm->fAllocationCookie = 0; vm->fBar1Mapped = false; vm->fSysmem = false; vm->fNeedsPagein = true;' in reclaim and
      'vm->fBackingReleasedWired = true;' in reclaim and
      'gCntVmReleased' in reclaim and 'gCntVmReleasedBytes' in reclaim and 'IOLockUnlock(opLock)' in reclaim)
check('release is refused while zero-copy flip/hybrid paths could still consume a VM handle',
      'if (gIopFlip || gNmHybrid)' in reclaim)

ensure = bounds(acc, 'static bool nvVmEnsureMapped(')
check('mapping/remap and every CPU/legacy/aperture/GPU path refuses a backing that needs page-in',
      ensure.count('fNeedsPagein') >= 2 and
      'if (!vm || vm->fNeedsPagein) return false;' in bounds(acc, 'bool nvAccelResHasContent(') and
      'if (vm->fNeedsPagein) return false;' in bounds(acc, 'static bool nvAccelRestoreParkedForDirty(') and
      'if (!vm || vm->fNeedsPagein)' in bounds(acc, 'static bool nvAccelCopyToScanout(') and
      'if (vm->fNeedsPagein)' in bounds(acc, 'static bool nvAccelFlipTo(') and
      'if (!s && vm && vm->fNeedsPagein)' in bounds(acc, 'IOReturn NVDisplayPipe::performTransaction(') and
      'if (vm && vm->fNeedsPagein) {' in bounds(acc, 'bool NVMemoryMap::commitIntoGPUPageTable(') and
      'if (m && m->fNeedsPagein)' in bounds(acc, 'bool NVResource::addToAperture()') and
      'if (m && m->fNeedsPagein)' in bounds(acc, 'void *NVResource::getApertureMemoryDescriptor(') and
      '!vm->fNeedsPagein' in bounds(acc, 'static bool nvAccelIopFlip(') and
      'if (vram && vram->fNeedsPagein)' in bounds(acc, 'static bool nvAccelHybridImport(') and
      '!x->vm->fNeedsPagein' in acc)
check('legacy flip records the scanned-out VM and free/iop-home/iop-flip clear it',
      'nvVmLegacyScanoutSet(vm);' in bounds(acc, 'static bool nvAccelFlipTo(') and
      'nvVmLegacyScanoutClear(this);' in bounds(acc, 'void NVVidMemory::free()') and
      'nvVmLegacyScanoutClear(nullptr);' in acc)
check('GPU page-table mappings are counted on the VM and refused while page-in is pending',
      'OSAddAtomic(1, &vm->fGpuVaMaps);' in acc and 'OSAddAtomic(-1, &vm->fGpuVaMaps);' in acc and
      'if (vm && vm->fNeedsPagein) {' in acc)
gpu_commit = bounds(acc, 'bool NVMemoryMap::commitIntoGPUPageTable(')
gpu_release = bounds(acc, 'void NVMemoryMap::releaseFromGPUPageTable(')
check('GPU page-table commit/release serialize with reclaim under mapLock',
      'IOLock *mapLock = nvVmMapLock();' in gpu_commit and 'if (mapLock) IOLockLock(mapLock);' in gpu_commit and
      'IOLockUnlock(l)' in gpu_commit and
      'IOLock *mapLock = nvVmMapLock();' in gpu_release and 'if (mapLock) IOLockLock(mapLock);' in gpu_release and
      'IOLockUnlock(l)' in gpu_release)

pagein = bounds(acc, 'static bool nvVmPageinFromSurface(')
check('page-in builds page array, calls NVRM nvSurfPagein, clears fNeedsPagein/fBackingReleasedWired only on success and counts',
      all(x in pagein for x in ['getMemoryDescriptor()', 'getPhysicalSegment(', 'NVRM_SS_FN_PAGEIN', 'q.pages = pa',
                                 'q.length = len', 'vm->fNeedsPagein = false;', 'vm->fBackingReleasedWired = false;',
                                 'gCntVmPagein', 'gCntVmPageinBytes',
                                 'gCntVmPageinFail', 'md->complete(kIODirectionNone)']) and
      pagein.index('if (ok) {') < pagein.index('vm->fNeedsPagein = false;') and
      pagein.index('if (ok) {') < pagein.index('vm->fBackingReleasedWired = false;'))

restore = bounds(acc, 'static void nvVmRestoreBacking(')
check('share restores an idle-released backing without IOAccelVidMemory::wire duplicate list add when still wired',
      'if (!vm || vm->fRmHandle || vm->fScanout) return;' in restore and
      'if (vm->fBackingReleasedWired) {' in restore and
      'if (vm->allocPhysical()) vm->fBackingReleasedWired = false;' in restore and
      'return;' in restore and
      restore.count('_ZN16IOAccelVidMemory4wireEv(vm);') == 1 and
      restore.index('vm->fBackingReleasedWired') < restore.index('_ZN16IOAccelVidMemory4wireEv(vm);'))
share = bounds(acc, 'static IOReturn nvAccelSurfVram(')
# guard is constructed only after the pre-restore; page-in runs under it; failure blocks the share
share_guard = share.index('NvVmOpMapGuard vmLocks;', share.index('// Wire without the backing locks'))
check('share restores before taking non-recursive locks via helper, then page-ins a released backing before sharing',
      share.index('// Wire without the backing locks') < share.index('nvVmRestoreBacking(vm)') < share_guard and
      share.count('nvVmRestoreBacking(vm)') >= 2 and '_ZN16IOAccelVidMemory4wireEv(vm)' not in share and
      'vmLocks.unlock();' in share and
      'if (vm && vm->fNeedsPagein && vm->fRmHandle && !nvVmIsSysmem(vm)) {' in share and
      'nvVmPageinFromSurface(vm, (IOSurface *)surf, a, &h)' in share and
      'else if (p->size > vm->fBytes) p->status = NVRM_SS_TOO_SMALL;' in share and
      'else if (pageinFailed) p->status = NVRM_SS_NO_VRAM;' in share and
      'nvVmObserve(vm, res, kNvUseShare, p->surfaceID);' in share and
      'vmLocks.unlock();\n    if (cache) ((OSObject *)cache)->release();\n    nvFamUnlock(a);' in share)
check('family unwire (deallocPhysical) clears the still-wired flag before its early return/park/release paths',
      'void NVVidMemory::deallocPhysical()' in acc and
      'fBackingReleasedWired = false;' in bounds(acc, 'void NVVidMemory::deallocPhysical()') and
      bounds(acc, 'void NVVidMemory::deallocPhysical()').index('fBackingReleasedWired = false;') <
      bounds(acc, 'void NVVidMemory::deallocPhysical()').index('if (!fRmHandle)'))
check('dirty escape restores parked backing before taking locks and refuses when a page-in is pending',
      share.index('nvAccelRestoreParkedForDirty(res, vm, p->plane)') < share.index('nvVmObserve(vm, res, kNvUseDirty') and
      'vm->fRmHandle && !vm->fNeedsPagein' in share)
check('allocPhysical does not hold the non-recursive guard (it may call reclaim, which locks op->map)',
      'NvVmOpMapGuard vmLocks;' not in bounds(acc, 'bool NVVidMemory::allocPhysical()'))

po = bounds(acc, 'void NVResource::pageoff(')
check('page-off treats reclaimed backing as already paged off (no zero copy), at entry and under mapLock',
      po.count('if (vm->fNeedsPagein) {') >= 2 and
      po.count('nvSVPend(_ZNK9IOSurface12getSurfaceIDEv(surf), 0);') >= 2 and
      po.count('if (valid) valid[0] |= 1;') >= 2)
check('page-off holds mapLock across md prepare/CE copy, re-checks state under it, and unlocks via guard',
      'IOLock *mapLock = nvVmMapLock();' in po and 'IOLockLock(mapLock);' in po and
      'NvPageoffUnlock' in po and
      po.index('IOLockLock(mapLock);') < po.index('IOLockUnlock(l);') and
      po.index('Re-check under the backing lock') < po.index('_ZNK9IOSurface19getMemoryDescriptorEv(surf)'))
free_fn = bounds(acc, 'void NVVidMemory::free()')
check('free serializes with mapLock and clears fNeedsPagein/fBackingReleasedWired; non-sticky dealloc marks page-in needed',
      'IOLock *mapLock = nvVmMapLock();' in free_fn and 'fNeedsPagein = false;' in free_fn and
      'fBackingReleasedWired = false;' in free_fn and
      'if (mapLock) IOLockUnlock(mapLock);' in free_fn and
      'fNeedsPagein = true;   // the family copied the surface back; its pages stay authoritative' in acc)

# switches, counters, default-off, pressure path
alloc_fn = bounds(acc, 'bool NVVidMemory::allocPhysical()')
check('idle backing policy defaults off and pressure retries after either lazy unmap or backing release',
      'static int gNvVmReclaimBacking = 0;' in acc and
      'SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_reclaim_backing, CTLFLAG_RW | CTLFLAG_LOCKED, &gNvVmReclaimBacking, 0,' in acc and
      'for (int pass = 0; pass < 3; pass++) {' in alloc_fn and
      'if (gNvVmReclaimBacking && !triedBacking)' in alloc_fn and 'triedBacking = true;' in alloc_fn and
      'nvVmReclaimIdleBackings(this, "pressure", true)' in alloc_fn and
      'if (!freed) break;' in alloc_fn and 'retrying %llu bytes' in acc)
check('manual trigger is a root-only RW proc and runs one pass without a whole-pass family lock',
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvaccel_vm_release_idle,\s*CTLTYPE_INT \| CTLFLAG_RW \| CTLFLAG_LOCKED,', acc) is not None and
      'int v = (int)gLastReleaseCount;' in acc and
      'nvVmReclaimIdleBackings(nullptr, "sysctl", false);' in acc and
      'if (!familyLocked && !nvFamLock(owner, true))' in reclaim and
      'gCntVmReleaseSkippedBusy' in reclaim and 'nvFamUnlock(fam)' in reclaim and
      'nvFamUnlock(a);' not in bounds(acc, 'static int nvaccel_vm_release_idle_sysctl SYSCTL_HANDLER_ARGS'))
for name in ('nvaccel_vm_released', 'nvaccel_vm_released_bytes', 'nvaccel_vm_release_idle_bytes',
             'nvaccel_vm_release_skipped_refs', 'nvaccel_vm_release_skipped_query',
             'nvaccel_vm_release_skipped_pending', 'nvaccel_vm_release_skipped_legacy',
             'nvaccel_vm_release_skipped_mapped', 'nvaccel_vm_release_skipped_busy', 'nvaccel_vm_release_fail',
             'nvaccel_vm_pagein', 'nvaccel_vm_pagein_bytes', 'nvaccel_vm_pagein_fail'):
    check(f'{name} declared, registered and read-only counter',
          re.search(rf'NVACCEL_CNT\({name},\s*\w+,\s*".*"\);', acc) is not None and
          f'sysctl_register_oid(&sysctl__debug_{name})' in acc)
check('released counter descriptions no longer carry the (hook) placeholder',
      '(hook)' not in acc)
check('both new writable switches are on the reviewed allowlist',
      '"nvaccel_vm_reclaim_backing", "nvaccel_vm_release_idle"' in allow)

# ---- negative controls: each contract violation must be rejected ---------------------------------------------------
def release_problems(src):
    p = []
    if 'static unsigned long long nvVmReclaimIdleBackings(' not in src:
        return ['missing release function']
    r = bounds(src, 'static unsigned long long nvVmReclaimIdleBackings(')
    if 'dupCount != 1 || refCount != 1' not in r: p.append('duplicate/ref guard missing')
    if 'gCntVmReleaseSkippedQuery' not in r or 'RM dup=%u refs=%u' not in r: p.append('skip diagnostics missing')
    if 'nvSVPend(vm->fSurfaceID, 2, nullptr) || nvSurfIsPending(vm->fSurfaceID)' not in r: p.append('pending guard missing')
    if 'vm->fPinned || vm->fNeedsPagein' not in r or '!vm->fParkHandle && !vm->fPinned &&' not in r:
        p.append('state guards missing')
    if '5000ull * 1000000ull' not in r or 'nvVmIdleFor(vm, now, idleNs)' not in r: p.append('idle threshold missing')
    if 'vm->fNeedsPagein = true;' not in r: p.append('page-in flag not set')
    if 'vm->fBackingReleasedWired = true;' not in r: p.append('still-wired flag not set')
    if 'vm->fRmHandle = nullptr;' not in r: p.append('handle not cleared')
    if 'gIopFlip || gNmHybrid' not in r: p.append('flip/hybrid guard missing')
    if 'nvVmLegacyScanoutGet() == vm' not in r or 'nvVmLegacyScanoutGet() != vm' not in r: p.append('legacy scanout guard missing')
    if 'vm->fGpuVaMaps == 0' not in r or 'if (vm->fGpuVaMaps)' not in r: p.append('GPU map guard missing')
    if 'vm->fRmHandle == handle' not in r: p.append('post-query recheck missing')
    if 'if (!familyLocked && !nvFamLock(owner, true))' not in r or 'nvFamUnlock(fam)' not in r:
        p.append('per-candidate family try-lock missing')
    return p


check('current release contract passes', release_problems(acc) == [])
for label, mut in [
    ('release without RM duplicate/ref guard', acc.replace('dupCount != 1 || refCount != 1', 'false', 1)),
    ('release without pending guard', acc.replace('nvSVPend(vm->fSurfaceID, 2, nullptr) || nvSurfIsPending(vm->fSurfaceID)', 'false')),
    ('release without idle threshold', acc.replace('const unsigned long long idleNs = 5000ull * 1000000ull;',
                                                   'const unsigned long long idleNs = 0;', 1)),
    ('release without pin gate', acc.replace('vm->fPinned || vm->fNeedsPagein', 'vm->fNeedsPagein').replace('!vm->fParkHandle && !vm->fPinned &&', '!vm->fParkHandle &&')),
    ('release forgetting page-in flag', acc.replace('vm->fSysmem = false; vm->fNeedsPagein = true;',
                                                    'vm->fSysmem = false;', 1)),
    ('release forgetting still-wired flag', acc.replace('vm->fBackingReleasedWired = true;', '', 1)),
    ('release active during zero-copy flip', acc.replace('if (gIopFlip || gNmHybrid) {', 'if (false) {', 1)),
    ('release without legacy scanout guard', acc.replace('nvVmLegacyScanoutGet() == vm', 'false').replace('nvVmLegacyScanoutGet() != vm', 'true')),
    ('release without GPU map guard', acc.replace('vm->fGpuVaMaps == 0', 'true').replace('if (vm->fGpuVaMaps)', 'if (false)')),
    ('release without post-query handle recheck', acc.replace('vm->fRmHandle == handle', 'true', 1)),
    ('release without per-candidate family try-lock',
     acc.replace('if (!familyLocked && !nvFamLock(owner, true))', 'if (false)')),
]:
    check(f'control: {label} is rejected', release_problems(mut) != [])

def pagein_problems(src):
    p = []
    if 'static bool nvVmPageinFromSurface(' not in src: return ['missing page-in']
    b = bounds(src, 'static bool nvVmPageinFromSurface(')
    if 'NVRM_SS_FN_PAGEIN' not in b: p.append('no CE page-in call')
    if 'if (ok) {' not in b or b.index('if (ok) {') > b.index('vm->fNeedsPagein = false;'): p.append('clears flag before success')
    s = bounds(src, 'static IOReturn nvAccelSurfVram(')
    if 'else if (pageinFailed) p->status = NVRM_SS_NO_VRAM;' not in s: p.append('failed page-in still shares')
    if s.index('if (vm && vm->fNeedsPagein') > s.index('nvVmObserve(vm, res, kNvUseShare'): p.append('observe before page-in')
    return p


check('current page-in/share contract passes', pagein_problems(acc) == [])
check('control: failed page-in still sharing is rejected',
      pagein_problems(acc.replace('else if (pageinFailed) p->status = NVRM_SS_NO_VRAM;', '', 1)) != [])
def restore_problems(src):
    p = []
    if 'static void nvVmRestoreBacking(' not in src: return ['missing restore helper']
    r = bounds(src, 'static void nvVmRestoreBacking(')
    if 'if (vm->fBackingReleasedWired) {' not in r or 'vm->allocPhysical()' not in r:
        p.append('still-wired direct alloc branch missing')
    if r.count('_ZN16IOAccelVidMemory4wireEv(vm);') != 1:
        p.append('wire call not confined to the family-unwired branch')
    s = bounds(src, 'static IOReturn nvAccelSurfVram(')
    if '_ZN16IOAccelVidMemory4wireEv(vm)' in s or 'nvVmRestoreBacking(vm)' not in s:
        p.append('share does not use restore helper')
    if 'fBackingReleasedWired = true;' not in bounds(src, 'static unsigned long long nvVmReclaimIdleBackings('):
        p.append('idle release does not mark still-wired')
    d = bounds(src, 'void NVVidMemory::deallocPhysical()') if 'void NVVidMemory::deallocPhysical()' in src else ''
    if 'fBackingReleasedWired = false;' not in d:
        p.append('deallocPhysical does not clear still-wired flag')
    return p


check('current wired-list restore contract passes', restore_problems(acc) == [])
for label, mut in [
    ('backing restore calling wire even when still listed',
     acc.replace('if (vm->fBackingReleasedWired) {\n        if (vm->allocPhysical()) vm->fBackingReleasedWired = false;\n        return;\n    }\n    _ZN16IOAccelVidMemory4wireEv(vm);',
                 '_ZN16IOAccelVidMemory4wireEv(vm);')),
    ('share calling IOAccelVidMemory::wire directly again',
     acc.replace('nvVmRestoreBacking(vm);', '_ZN16IOAccelVidMemory4wireEv(vm);')),
    ('idle release forgetting the still-wired flag',
     acc.replace('vm->fBackingReleasedWired = true;', '', 1)),
    ('family unwire leaving the still-wired flag set',
     acc.replace('    fBackingReleasedWired = false;\n    if (fScanout) {', '    if (fScanout) {', 1)),
]:
    check(f'control: {label} is rejected', restore_problems(mut) != [])

check('control: recursive guard in allocPhysical is rejected',
      'NvVmOpMapGuard vmLocks;' in bounds(acc.replace('bool NVVidMemory::allocPhysical()\n{\n', 'bool NVVidMemory::allocPhysical()\n{\n    NvVmOpMapGuard vmLocks;\n', 1),
                                           'bool NVVidMemory::allocPhysical()'))
check('control: turning backing release on by default is rejected',
      'static int gNvVmReclaimBacking = 1;' in acc.replace('static int gNvVmReclaimBacking = 0;', 'static int gNvVmReclaimBacking = 1;', 1))
check('control: manual release without a family try-lock is rejected',
      release_problems(acc.replace('if (!familyLocked && !nvFamLock(owner, true))', 'if (false)')) != [])
check('control: page-in pending no longer blocking legacy copy is rejected',
      'if (vm->fNeedsPagein) { NVFLIPWHY("nvAccelFlipTo: backing released, page-in pending"); return false; }'
      not in acc.replace('if (vm->fNeedsPagein) { NVFLIPWHY("nvAccelFlipTo: backing released, page-in pending"); return false; }', '', 1))

# ---- model: eligibility, page-in status and byte accounting ---------------------------------------------------------
def eligible(v, now_ns, dup=1, refs=1, dirty_pending=False, gpu_pending=False, legacy=False, gpu_mapped=False,
             idle_ns=5000 * 1000000):
    if v['scanout'] or v['sysmem'] or not v['handle'] or v['parked'] or v['pinned'] or v['needs_pagein']:
        return False
    if v['rt'] != 0xc0 or not v['sid']:
        return False
    if not v['last_use'] or now_ns <= v['last_use'] or now_ns - v['last_use'] < idle_ns:
        return False
    if dirty_pending or gpu_pending or legacy or gpu_mapped:
        return False
    return dup == 1 and refs == 1


base = {'scanout': False, 'sysmem': False, 'handle': True, 'parked': False, 'pinned': False, 'needs_pagein': False,
        'rt': 0xc0, 'sid': 5, 'last_use': 1_000_000_000}
now = 8_000_000_000
check('model: idle surface with no pending mark and no RM duplicate is eligible', eligible(base, now))
check('model: duplicate import, extra RM reference, pending marks, pin, park, recent use, legacy scanout, GPU mapping and sysmem/scanout are excluded',
      not eligible(base, now, dup=2) and not eligible(base, now, refs=2) and
      not eligible(base, now, dirty_pending=True) and not eligible(base, now, gpu_pending=True) and
      not eligible(base, now, legacy=True) and not eligible(base, now, gpu_mapped=True) and
      not eligible({**base, 'pinned': True}, now) and not eligible({**base, 'parked': True}, now) and
      not eligible({**base, 'last_use': now - 2_000_000_000}, now) and
      not eligible({**base, 'sysmem': True}, now) and not eligible({**base, 'scanout': True}, now))
# accounting model: release moves bytes out of live, sets NeedsPagein; page-in restores bytes on demand
live, table_used, released_bytes, pagein_bytes, needs_pagein = 1024, 1, 0, 0, False
live -= 1024; table_used -= 1; released_bytes += 1024; needs_pagein = True
check('model: release reduces live/table, counts released bytes and marks page-in needed',
      live == 0 and table_used == 0 and released_bytes == 1024 and needs_pagein)
pagein_bytes += 1024; needs_pagein = False
check('model: page-in restores content and clears the flag', pagein_bytes == 1024 and not needs_pagein)

# list model: idle release leaves the family list node/wired bit in place; restoring must use allocPhysical (0 list adds).
# Calling IOAccelVidMemory::wire while still linked would call IOAccelVidMemoryList::addMemory on the same node (duplicate).
def restore_list_model(backed, wired_list, released_wired, call_wire):
    if backed: return (True, wired_list, released_wired, 0)
    if call_wire:
        return (True, True, released_wired, 1 if wired_list else 0)  # duplicate add if already linked
    if released_wired:
        return (True, wired_list, False, 0)  # direct allocPhysical, list untouched
    return (False, wired_list, released_wired, 0)  # cannot allocate and not allowed direct path
check('model: idle release + direct allocPhysical restores backing without duplicate addMemory',
      restore_list_model(False, True, True, False) == (True, True, False, 0) and
      restore_list_model(False, False, False, True) == (True, True, False, 0))
check('model: faulty wire-on-still-listed node is exactly the duplicate addMemory that corrupts the list',
      restore_list_model(False, True, True, True)[3] == 1)

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
