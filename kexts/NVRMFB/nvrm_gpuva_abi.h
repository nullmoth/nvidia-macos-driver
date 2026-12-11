/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#include <stddef.h>

#define NVRM_GPUVA_ABI_VERSION 1u

#define NVRM_GPUVA_FLAG_UNMAP_ONLY 1u

#define NVRM_GPUVA_FN_ALLOC   "nvGpuVaAlloc"
#define NVRM_GPUVA_FN_MAP     "nvGpuVaMap"
#define NVRM_GPUVA_FN_FREE    "nvGpuVaFree"
#define NVRM_GPUVA_FN_MAP_SCANOUT "nvScanoutGpuVaMap"

// Asks NVRM for the two kernel pointers a display kext needs. They were IORegistry properties, which any process can
// read, and that gave away the kernel's address layout.
#define NVRM_DISPLAY_PTRS_ABI_VERSION 1u
#define NVRM_DISPLAY_PTRS_FN "nvDisplayPointers"
struct NVRMDisplayPointers {
    unsigned int version;
    void        *kapi;
    void        *physForVa;
};

#define NVRM_FLIP_ABI_VERSION 2u

#define NVRM_FLIP_FLAG_HOME         0x00000001u
#define NVRM_FLIP_FLAG_FRAME_TRACE  0x80000000u

/* Atomically claim one notifier completion for its expected request cookie. */
static inline int nvrm_frame_trace_claim(volatile unsigned long long *slotFlip, unsigned long long expectedFlip)
{
    if (!slotFlip || !expectedFlip) return 0;
    unsigned long long expected = expectedFlip;
    return __atomic_compare_exchange_n(slotFlip, &expected, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

#define NVRM_FLIP_FN  "nvFlipToSurface"
#define NVRM_FLIP_L10R_FN "nvFlipToSurfaceL10r"
#define NVRM_FLIP_FLAG_L10R 0x2u // Used only with the dedicated l10r request name.

struct NVRMFlipRequest {
    unsigned int version;
    unsigned int flags;
    void        *kapiMemory;
    unsigned int width, height;
    unsigned int pitch;
    int          flipResult;
    unsigned long long allocationCookie;
    /* Optional v2 tail. Read only when FRAME_TRACE is set; legacy callers keep the prefix layout above. */
    unsigned int surfaceID;
    unsigned int writerToken;
    unsigned long long traceFlip;
};
static_assert(offsetof(struct NVRMFlipRequest, surfaceID) == 40, "NMFRAME extension must preserve the v2 flip prefix");
#define NVRM_GPUVA_FN_HANDLES "nvRmHandles"

struct NVRMGpuVaRequest {
    unsigned int       version;
    unsigned int       flags;
    void              *kapiDevice;
    void              *kapiMemory;
    unsigned int       hClient;
    unsigned int       hDevice;
    unsigned int       hMemory;
    unsigned int       hVirt;
    unsigned long long size;
    unsigned long long align;
    unsigned long long gpuva;
    unsigned int       isVidmem;
    int                status;
};

// Map the home scanout described earlier by this framebuffer. The framebuffer
// supplies the KAPI memory to RM and returns only the GPU VA and RM map results.
struct NVRMScanoutGpuVaRequest {
    struct NVRMGpuVaRequest map;
    unsigned long long phys;
    unsigned long long bytes;
};

struct NVRMRmHandles {
    unsigned int version;
    void        *kapiDevice;
    unsigned int hClient;
    unsigned int hDevice;
    unsigned int hSubDevice;
};
