/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once

// Kernel-only platform call from NVAccel to NVRM: report the RM reference counts of a live NVKMS KAPI memory object.
// NVAccel asks before releasing an idle surface backing, so it never frees a memory object another RM client (the
// Metal plugin/NVK) still holds as a duplicate. dupCount counts Memory objects sharing the descriptor (1 = only the
// KAPI owner's object); refCount is the descriptor reference count (same source, including any non-Memory references).
// Nothing is modified by the query. One copy of this header is shared by NVRM and NVAccel.
#define NVRM_KAPI_REF_ABI_VERSION 1u
#define NVRM_KAPI_REF_FN          "nvKapiRefs"

struct NVRMKapiRefsRequest {
    unsigned int       version;   // NVRM_KAPI_REF_ABI_VERSION
    unsigned int       status;    // NV_STATUS from NVRM; 0 = NV_OK
    void              *kapiDevice;
    void              *kapiMemory;
    unsigned int       dupCount;  // 1 = only the KAPI owner's Memory object
    unsigned int       refCount;  // 1 = no extra descriptor references
    unsigned int       allocated; // 1 when the memory handle resolved
    unsigned int       pad;
    unsigned long long usec;
};
