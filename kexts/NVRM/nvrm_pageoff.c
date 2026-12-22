/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

// NVIDIA's open-gpu-kernel-modules headers (third-party) carry their own integer-conversion warnings under the kernel
// compiler's defaults; the exception is scoped to these includes and our code below stays checked.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#include <nv.h>
#include <nv-priv.h>
#include <os/os.h>
#include <osapi.h>
#include "gpu/gpu.h"
#include <core/thread_state.h>
#include <core/locks.h>
#include <mem_mgr/mem.h>
#include "kernel/gpu/mem_mgr/mem_mgr.h"
#include "kernel/gpu/mem_mgr/ce_utils.h"
#include "ctrl/ctrl0050.h"
#include "rmapi/rs_utils.h"
#include "resserv/rs_server.h"
#include "resserv/rs_client.h"
#pragma clang diagnostic pop

#include "nvrm_kapi_zero_abi.h"
#include "nvrm_kapi_ref_abi.h"
extern unsigned int nvrm_kapi_mem_handle(const void *mem);
extern int nvrm_kapi_dev_handles(const void *dev, unsigned int *hClient,
                                 unsigned int *hDevice, unsigned int *hSubDevice);

NV_STATUS nvrm_ce_copy_to_pages(nv_state_t *nv, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 pageCount,
                                NvU64 length, NvU64 *pUsec);

volatile NvU64 nvrm_pageoff_last_runs, nvrm_pageoff_last_pages, nvrm_pageoff_coalesced, nvrm_pageoff_perpage;

static NV_STATUS _nvrmCopyRun(OBJGPU *pGpu, struct CeUtils *pCe, MEMORY_DESCRIPTOR *pSrc, NvU64 srcOff, NvU64 phys, NvU64 bytes,
                              NvU64 *pWorkId)
{
    MEMORY_DESCRIPTOR *pDst = NULL;
    NV_STATUS st = memdescCreate(&pDst, pGpu, bytes, 0, NV_TRUE, ADDR_SYSMEM, NV_MEMORY_CACHED, MEMDESC_FLAGS_NONE);
    if (st != NV_OK) return st;
    memdescDescribe(pDst, ADDR_SYSMEM, phys, bytes);
    CEUTILS_MEMCOPY_PARAMS p = {0};
    p.pDstMemDesc = pDst;  p.dstOffset = 0;
    p.pSrcMemDesc = pSrc;  p.srcOffset = srcOff;
    p.length = bytes;
    p.flags = NV0050_CTRL_MEMSET_FLAGS_ASYNC;
    st = ceutilsMemcopy(pCe, &p);
    if (st == NV_OK) *pWorkId = p.submittedWorkId;
    memdescDestroy(pDst);
    return st;
}

static NV_STATUS _nvrmCopyLocked(OBJGPU *pGpu, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 pageCount, NvU64 length)
{
    MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    RsClient *pClient = NULL;
    Memory *pMemory = NULL;
    MEMORY_DESCRIPTOR *pDst = NULL;
    NV_STATUS st;

    if (pMemoryManager == NULL) return NV_ERR_INVALID_STATE;
    if (pMemoryManager->pCeUtils == NULL) {
        st = memmgrInitCeUtils(pMemoryManager, NV_FALSE, NV_TRUE);
        if (st != NV_OK) return st;
    }
    st = serverGetClientUnderLock(&g_resServ, hClient, &pClient);
    if (st != NV_OK) return st;
    st = memGetByHandle(pClient, hMemory, &pMemory);
    if (st != NV_OK) return st;
    if (length > memdescGetSize(pMemory->pMemDesc) || length > pageCount * RM_PAGE_SIZE) return NV_ERR_INVALID_ARGUMENT;

    NvU64 runs = 1, i;
    for (i = 1; i < pageCount; i++) if (pages[i] != pages[i - 1] + RM_PAGE_SIZE) runs++;
    nvrm_pageoff_last_runs = runs; nvrm_pageoff_last_pages = pageCount;
    if (runs * 2 <= pageCount) {
        NvU64 off = 0, workId = 0, n;
        NvBool submitted = NV_FALSE;
        nvrm_pageoff_coalesced++;
        for (i = 0; off < length && i < pageCount; i += n) {
            for (n = 1; i + n < pageCount && pages[i + n] == pages[i] + n * RM_PAGE_SIZE; n++) {}
            NvU64 bytes = n * RM_PAGE_SIZE;
            if (bytes > length - off) bytes = length - off;
            st = _nvrmCopyRun(pGpu, pMemoryManager->pCeUtils, pMemory->pMemDesc, off, pages[i], bytes, &workId);
            if (st != NV_OK) break;
            submitted = NV_TRUE;
            off += bytes;
        }
        // Wait for any run that was already submitted even if a later run failed to submit: returning early would let
        // the caller unwire/free the IOSurface pages while the copy engine still writes into them.
        if (submitted) {
            NvU32 spins = 0;
            while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < workId) {
                if (++spins > 200000) { st = NV_ERR_TIMEOUT; break; }
                osDelayUs(10);
            }
        }
        return st;
    }
    nvrm_pageoff_perpage++;

    st = memdescCreate(&pDst, pGpu, pageCount * RM_PAGE_SIZE, 0, NV_FALSE, ADDR_SYSMEM, NV_MEMORY_CACHED, MEMDESC_FLAGS_NONE);
    if (st != NV_OK) return st;
    memdescFillPages(pDst, 0, (NvU64 *)pages, (NvU32)pageCount, RM_PAGE_SIZE);

    CEUTILS_MEMCOPY_PARAMS p = {0};
    p.pDstMemDesc = pDst;  p.dstOffset = 0;
    p.pSrcMemDesc = pMemory->pMemDesc;  p.srcOffset = 0;
    p.length = length;
    st = ceutilsMemcopy(pMemoryManager->pCeUtils, &p);
    if (st == NV_OK) {
        NvU32 spins = 0;
        while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {
            if (++spins > 200000) { st = NV_ERR_TIMEOUT; break; }
            osDelayUs(10);
        }
    }
    memdescDestroy(pDst);
    return st;
}

NV_STATUS nvrm_ce_copy_to_pages(nv_state_t *nv, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 pageCount,
                                NvU64 length, NvU64 *pUsec)
{
    THREAD_STATE_NODE threadState;
    NV_STATUS st;
    void *fp;
    nvidia_stack_t *sp = NULL;
    NvU64 t0 = 0, t1 = 0;
    OBJGPU *pGpu = NV_GET_NV_PRIV_PGPU(nv);

    if (pGpu == NULL || pages == NULL || pageCount == 0 || length == 0) return NV_ERR_INVALID_ARGUMENT;
    NV_ENTER_RM_RUNTIME(sp, fp);
    threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE);
    t0 = osGetMonotonicTimeNs();
    if ((st = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
        if ((st = rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
            st = _nvrmCopyLocked(pGpu, hClient, hMemory, pages, pageCount, length);
            rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
        }
        rmapiLockRelease();
    }
    t1 = osGetMonotonicTimeNs();
    if (pUsec) *pUsec = (t1 - t0) / 1000;
    threadStateFree(&threadState, THREAD_STATE_FLAGS_NONE);
    NV_EXIT_RM_RUNTIME(sp, fp);
    return st;
}

// Zero a VIDMEM allocation through the copy engine. Like the page-off copy above this uses the RM memory handle
// directly, so the caller needs no kernel BAR1 mapping of the object (the mapping, budget and holes stay untouched).
// Runs under the RM API lock and GPU locks because ceutilsMemset submits work on the GPU's copy-engine channel.
static NV_STATUS _nvrmMemsetLocked(OBJGPU *pGpu, NvU32 hClient, NvU32 hMemory, NvU64 length)
{
    MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    RsClient *pClient = NULL;
    Memory *pMemory = NULL;
    NV_STATUS st;

    if (pMemoryManager == NULL) return NV_ERR_INVALID_STATE;
    if (pMemoryManager->pCeUtils == NULL) {
        st = memmgrInitCeUtils(pMemoryManager, NV_FALSE, NV_TRUE);
        if (st != NV_OK) return st;
    }
    st = serverGetClientUnderLock(&g_resServ, hClient, &pClient);
    if (st != NV_OK) return st;
    st = memGetByHandle(pClient, hMemory, &pMemory);
    if (st != NV_OK) return st;
    if (pMemory == NULL || pMemory->pMemDesc == NULL) return NV_ERR_INVALID_ARGUMENT;
    if (length == 0 || length > memdescGetSize(pMemory->pMemDesc)) return NV_ERR_INVALID_ARGUMENT;

    CEUTILS_MEMSET_PARAMS p = {0};
    p.pMemDesc = pMemory->pMemDesc;
    p.offset = 0;
    p.length = length;
    p.pattern = 0;
    p.flags = NV0050_CTRL_MEMSET_FLAGS_ASYNC;
    st = ceutilsMemset(pMemoryManager->pCeUtils, &p);
    if (st == NV_OK) {
        NvU32 spins = 0;
        while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {
            if (++spins > 200000) { st = NV_ERR_TIMEOUT; break; }
            osDelayUs(10);
        }
    }
    return st;
}

NV_STATUS nvrm_ce_memset(nv_state_t *nv, NvU32 hClient, NvU32 hMemory, NvU64 length, NvU64 *pUsec)
{
    THREAD_STATE_NODE threadState;
    NV_STATUS st;
    void *fp;
    nvidia_stack_t *sp = NULL;
    NvU64 t0 = 0, t1 = 0;
    OBJGPU *pGpu = NV_GET_NV_PRIV_PGPU(nv);

    if (pGpu == NULL || length == 0) return NV_ERR_INVALID_ARGUMENT;
    NV_ENTER_RM_RUNTIME(sp, fp);
    threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE);
    t0 = osGetMonotonicTimeNs();
    if ((st = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
        if ((st = rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
            st = _nvrmMemsetLocked(pGpu, hClient, hMemory, length);
            rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
        }
        rmapiLockRelease();
    }
    t1 = osGetMonotonicTimeNs();
    if (pUsec) *pUsec = (t1 - t0) / 1000;
    threadStateFree(&threadState, THREAD_STATE_FLAGS_NONE);
    NV_EXIT_RM_RUNTIME(sp, fp);
    return st;
}

// Reverse of the page-off CE copy: write IOSurface pages into a VIDMEM allocation through the copy engine. The source
// is a page array (one physical address per 4 KiB page) and the destination is the RM memory handle; no kernel BAR1
// mapping is created. Used when an idle surface backing is reallocated and its system pages must be restored before
// the plugin/NVK imports the new handle again.
static NV_STATUS _nvrmCopyRunFromPages(OBJGPU *pGpu, struct CeUtils *pCe, MEMORY_DESCRIPTOR *pDstVram,
                                       NvU64 dstOff, NvU64 phys, NvU64 bytes, NvU64 *pWorkId)
{
    MEMORY_DESCRIPTOR *pSrc = NULL;
    NV_STATUS st = memdescCreate(&pSrc, pGpu, bytes, 0, NV_TRUE, ADDR_SYSMEM, NV_MEMORY_CACHED, MEMDESC_FLAGS_NONE);
    if (st != NV_OK) return st;
    memdescDescribe(pSrc, ADDR_SYSMEM, phys, bytes);
    CEUTILS_MEMCOPY_PARAMS p = {0};
    p.pDstMemDesc = pDstVram; p.dstOffset = dstOff;
    p.pSrcMemDesc = pSrc; p.srcOffset = 0;
    p.length = bytes;
    p.flags = NV0050_CTRL_MEMSET_FLAGS_ASYNC;
    st = ceutilsMemcopy(pCe, &p);
    if (st == NV_OK) *pWorkId = p.submittedWorkId;
    memdescDestroy(pSrc);
    return st;
}

static NV_STATUS _nvrmCopyFromPagesLocked(OBJGPU *pGpu, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 pageCount, NvU64 length)
{
    MemoryManager *pMemoryManager = GPU_GET_MEMORY_MANAGER(pGpu);
    RsClient *pClient = NULL;
    Memory *pMemory = NULL;
    MEMORY_DESCRIPTOR *pSrc = NULL;
    NV_STATUS st;

    if (pMemoryManager == NULL) return NV_ERR_INVALID_STATE;
    if (pMemoryManager->pCeUtils == NULL) {
        st = memmgrInitCeUtils(pMemoryManager, NV_FALSE, NV_TRUE);
        if (st != NV_OK) return st;
    }
    st = serverGetClientUnderLock(&g_resServ, hClient, &pClient);
    if (st != NV_OK) return st;
    st = memGetByHandle(pClient, hMemory, &pMemory);
    if (st != NV_OK) return st;
    if (pMemory == NULL || pMemory->pMemDesc == NULL) return NV_ERR_INVALID_ARGUMENT;
    if (length > memdescGetSize(pMemory->pMemDesc) || length > pageCount * RM_PAGE_SIZE) return NV_ERR_INVALID_ARGUMENT;

    NvU64 runs = 1, i;
    for (i = 1; i < pageCount; i++) if (pages[i] != pages[i - 1] + RM_PAGE_SIZE) runs++;
    if (runs * 2 <= pageCount) {
        NvU64 off = 0, workId = 0, n;
        NvBool submitted = NV_FALSE;
        for (i = 0; off < length && i < pageCount; i += n) {
            for (n = 1; i + n < pageCount && pages[i + n] == pages[i] + n * RM_PAGE_SIZE; n++) {}
            NvU64 bytes = n * RM_PAGE_SIZE;
            if (bytes > length - off) bytes = length - off;
            st = _nvrmCopyRunFromPages(pGpu, pMemoryManager->pCeUtils, pMemory->pMemDesc, off, pages[i], bytes, &workId);
            if (st != NV_OK) break;
            submitted = NV_TRUE;
            off += bytes;
        }
        // Wait for any run that was already submitted even if a later run failed to submit: the caller completes the
        // IOSurface memory descriptor (unwiring its pages) as soon as this returns, so a submitted CE DMA must finish.
        if (submitted) {
            NvU32 spins = 0;
            while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < workId) {
                if (++spins > 200000) { st = NV_ERR_TIMEOUT; break; }
                osDelayUs(10);
            }
        }
        return st;
    }

    st = memdescCreate(&pSrc, pGpu, pageCount * RM_PAGE_SIZE, 0, NV_FALSE, ADDR_SYSMEM, NV_MEMORY_CACHED, MEMDESC_FLAGS_NONE);
    if (st != NV_OK) return st;
    memdescFillPages(pSrc, 0, (NvU64 *)pages, (NvU32)pageCount, RM_PAGE_SIZE);
    CEUTILS_MEMCOPY_PARAMS p = {0};
    p.pDstMemDesc = pMemory->pMemDesc; p.dstOffset = 0;
    p.pSrcMemDesc = pSrc; p.srcOffset = 0;
    p.length = length;
    p.flags = NV0050_CTRL_MEMSET_FLAGS_ASYNC;
    st = ceutilsMemcopy(pMemoryManager->pCeUtils, &p);
    if (st == NV_OK) {
        NvU32 spins = 0;
        while (ceutilsUpdateProgress(pMemoryManager->pCeUtils) < p.submittedWorkId) {
            if (++spins > 200000) { st = NV_ERR_TIMEOUT; break; }
            osDelayUs(10);
        }
    }
    memdescDestroy(pSrc);
    return st;
}

NV_STATUS nvrm_ce_copy_from_pages(nv_state_t *nv, NvU32 hClient, NvU32 hMemory, const NvU64 *pages, NvU64 pageCount,
                                  NvU64 length, NvU64 *pUsec)
{
    THREAD_STATE_NODE threadState;
    NV_STATUS st;
    void *fp;
    nvidia_stack_t *sp = NULL;
    OBJGPU *pGpu = NV_GET_NV_PRIV_PGPU(nv);
    NvU64 t0 = 0, t1 = 0;

    if (pGpu == NULL || pages == NULL || pageCount == 0 || length == 0) return NV_ERR_INVALID_ARGUMENT;
    NV_ENTER_RM_RUNTIME(sp, fp);
    threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE);
    t0 = osGetMonotonicTimeNs();
    if ((st = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
        if ((st = rmDeviceGpuLocksAcquire(pGpu, GPUS_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
            st = _nvrmCopyFromPagesLocked(pGpu, hClient, hMemory, pages, pageCount, length);
            rmDeviceGpuLocksRelease(pGpu, GPUS_LOCK_FLAGS_NONE, NULL);
        }
        rmapiLockRelease();
    }
    t1 = osGetMonotonicTimeNs();
    if (pUsec) *pUsec = (t1 - t0) / 1000;
    threadStateFree(&threadState, THREAD_STATE_FLAGS_NONE);
    NV_EXIT_RM_RUNTIME(sp, fp);
    return st;
}

// Kernel query: how many RM Memory objects share the descriptor, and its reference count. Called under the RM API
// lock only (no GPU lock/CE work); returns counts for NVAccel's idle-backing release guard.
static NV_STATUS _nvrmKapiRefsLocked(NvU32 hClient, NvU32 hMemory, NvU32 *pDupCount, NvU32 *pRefCount)
{
    RsClient *pClient = NULL;
    Memory *pMemory = NULL;
    NV_STATUS st = serverGetClientUnderLock(&g_resServ, hClient, &pClient);
    if (st != NV_OK) return st;
    st = memGetByHandle(pClient, hMemory, &pMemory);
    if (st != NV_OK) return st;
    if (pMemory == NULL || pMemory->pMemDesc == NULL) return NV_ERR_INVALID_ARGUMENT;
    *pDupCount = pMemory->pMemDesc->DupCount;
    *pRefCount = pMemory->pMemDesc->RefCount;
    return NV_OK;
}

NV_STATUS nvrm_ce_mem_refs(nv_state_t *nv, NvU32 hClient, NvU32 hMemory, NvU32 *pDupCount, NvU32 *pRefCount, NvU64 *pUsec)
{
    THREAD_STATE_NODE threadState;
    NV_STATUS st;
    void *fp;
    nvidia_stack_t *sp = NULL;
    NvU64 t0 = 0, t1 = 0;

    if (pDupCount == NULL || pRefCount == NULL || nv == NULL) return NV_ERR_INVALID_ARGUMENT;
    *pDupCount = 0; *pRefCount = 0;
    NV_ENTER_RM_RUNTIME(sp, fp);
    threadStateInit(&threadState, THREAD_STATE_FLAGS_NONE);
    t0 = osGetMonotonicTimeNs();
    if ((st = rmapiLockAcquire(API_LOCK_FLAGS_NONE, RM_LOCK_MODULES_OSAPI)) == NV_OK) {
        st = _nvrmKapiRefsLocked(hClient, hMemory, pDupCount, pRefCount);
        rmapiLockRelease();
    }
    t1 = osGetMonotonicTimeNs();
    if (pUsec) *pUsec = (t1 - t0) / 1000;
    threadStateFree(&threadState, THREAD_STATE_FLAGS_NONE);
    NV_EXIT_RM_RUNTIME(sp, fp);
    return st;
}

int nvrm_kapi_refs(struct NVRMKapiRefsRequest *r, void *nv)
{
    if (!r || r->version != NVRM_KAPI_REF_ABI_VERSION) {
        if (r) r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
        return 1;
    }
    r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
    r->dupCount = r->refCount = r->allocated = 0;
    r->usec = 0;
    if (!nv || !r->kapiDevice || !r->kapiMemory) return 1;
    unsigned int c = 0, d = 0, s = 0;
    if (!nvrm_kapi_dev_handles(r->kapiDevice, &c, &d, &s) || !c) {
        r->status = (unsigned int)NV_ERR_INVALID_STATE;
        return 0;
    }
    unsigned int m = nvrm_kapi_mem_handle(r->kapiMemory);
    if (!m) {
        r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
        return 0;
    }
    NvU32 dup = 0, refs = 0;
    NvU64 us = 0;
    r->status = (unsigned int)nvrm_ce_mem_refs((nv_state_t *)nv, c, m, &dup, &refs, &us);
    r->dupCount = dup; r->refCount = refs; r->usec = us;
    r->allocated = r->status == 0 ? 1u : 0u;
    return 0;
}

// NVRMFB platform call: zero the KAPI memory object referenced by r through the copy engine. Returns non-zero only
// for a malformed request; r->status carries the NV_STATUS of the RM/CE operation.
int nvrm_kapi_zero(struct NVRMKapiZeroRequest *r, void *nv)
{
    if (!r || r->version != NVRM_KAPI_ZERO_ABI_VERSION) {
        if (r) r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
        return 1;
    }
    r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
    r->usec = 0;
    if (!nv || !r->kapiDevice || !r->kapiMemory || !r->length) return 1;
    unsigned int c = 0, d = 0, s = 0;
    if (!nvrm_kapi_dev_handles(r->kapiDevice, &c, &d, &s) || !c) {
        r->status = (unsigned int)NV_ERR_INVALID_STATE;
        return 1;
    }
    unsigned int m = nvrm_kapi_mem_handle(r->kapiMemory);
    if (!m) {
        r->status = (unsigned int)NV_ERR_INVALID_ARGUMENT;
        return 1;
    }
    NvU64 us = 0;
    r->status = (unsigned int)nvrm_ce_memset((nv_state_t *)nv, c, m, (NvU64)r->length, &us);
    r->usec = us;
    return 0;
}
