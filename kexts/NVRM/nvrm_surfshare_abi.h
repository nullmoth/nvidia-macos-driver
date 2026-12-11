/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once
#define NVRM_ESC_SURF_VRAM     0xE2u
#define NVRM_ESC_SURF_DIRTY    0xE3u
#define NVRM_SURFSHARE_VERSION 2u
/* NVRM_ESC_SURF_DIRTY with this plane bit is a WindowServer completion mark (bit 0: 1 pending, 0 ready), not a dirty plane */
#define NVRM_SS_PLANE_GPU_MARK 0x80000000u
/* Opt-in NMFRAME mark: returns a bounded writer token in status; all ordinary GPU_MARK calls keep status=0. */
#define NVRM_SS_PLANE_GPU_MARK_TRACE 0x20000000u
/* Optional qualified writer-group protocol, interpreted only with GPU_MARK set. */
#define NVRM_SS_PLANE_GPU_GROUP 0x40000000u
#define NVRM_SS_PLANE_GPU_GROUP_OP_SHIFT 27u
#define NVRM_SS_PLANE_GPU_GROUP_OP_MASK 0x38000000u
#define NVRM_SS_PLANE_GPU_GROUP_COOKIE_SHIFT 1u
#define NVRM_SS_PLANE_GPU_GROUP_COOKIE_MASK 0x07fffffeu
#define NVRM_SS_PLANE_GPU_GROUP_PROBE 0u
#define NVRM_SS_PLANE_GPU_GROUP_BEGIN 1u
#define NVRM_SS_PLANE_GPU_GROUP_JOIN 2u
#define NVRM_SS_PLANE_GPU_GROUP_READY 3u
#define NVRM_SS_PLANE_GPU_GROUP_PUBLISH 4u
#define NVRM_SS_PLANE_GPU_GROUP_ABORT 5u
#define NVRM_SS_PLANE_GPU_GROUP_PROBE_COOKIE 0x004e4d46u
#define NVRM_SS_PLANE_GPU_GROUP_CAPABILITY 0x4e4d4632u
/* NVRM_ESC_SURF_DIRTY with this plane bit gives up with NVRM_SS_BUSY instead of waiting for the accelerator lock
 * (accelerators that publish NVAccelSurfaceWait) */
#define NVRM_SS_PLANE_TRYLOCK  0x40000000u
#define NVRM_SS_BAD_VERSION   0x80000001u
#define NVRM_SS_OFF           0x80000002u
#define NVRM_SS_NO_SURFACE    0x80000003u
#define NVRM_SS_NO_CACHE      0x80000004u
#define NVRM_SS_NO_VRAM       0x80000005u
#define NVRM_SS_TOO_SMALL     0x80000006u
#define NVRM_SS_BUSY          0x80000007u
struct NVRMSurfShareEsc {
    unsigned int version;
    unsigned int surfaceID;
    unsigned int plane;
    unsigned int hClient;
    unsigned int hSrcClient;
    unsigned int hSrcMemory;
    unsigned int status;
    unsigned int pad;
    unsigned long long size;
};

#ifdef NVRM_SS_KERNEL_ABI
#define NVACCEL_SS_FN   "nvSurfVram"
#define NVRM_SS_FN_PAGEOFF "nvSurfPageoff"
#define NVRM_SS_FN_COPY_MEMORY "nvSurfCopyMemory"
#define NVRM_SS_FN_RM   "nvSurfShareRm"
#define NVRM_SS_RM_VERSION 2u
enum { NVRM_SS_RM_SHARE_KAPI = 5 };
struct NVRMSurfShareRm {
    unsigned int version, op;
    void *kapiDevice, *kapiMemory;
    unsigned int target;
    unsigned int hClient, hObject;
    unsigned int status;
};
struct NVRMSurfPageoff {
    unsigned int version;
    unsigned int status;
    void *kapiDevice, *kapiMemory;
    const unsigned long long *pages;
    unsigned long long pageCount;
    unsigned long long length;
    unsigned long long usec;
};
// These pointers are private, pinned NVKMS allocations on the same device.
enum { NVRM_SS_COPY_UNAVAILABLE, NVRM_SS_COPY_COMPLETE, NVRM_SS_COPY_UNCERTAIN };
struct NVRMSurfCopyMemory {
    unsigned int version, result;
    void *kapiDevice, *sourceMemory, *destinationMemory;
    unsigned long long length;
};
#endif
