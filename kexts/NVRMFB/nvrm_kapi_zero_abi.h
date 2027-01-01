/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once

// Kernel-only platform call from NVRMFB to NVRM: zero a live NVKMS KAPI memory object through the copy engine without
// creating a kernel BAR1 mapping. Requested only for initially-unmapped VIDMEM grants (NVRM_VRAM_REQ_DEFER_MAP); the
// caller (NVRMFB) keeps the normal temporary-mapping path as a fallback when this returns a non-zero status.
// The two copies of this header (kexts/NVRM and kexts/NVRMFB) must stay identical.
#define NVRM_KAPI_ZERO_ABI_VERSION 1u
#define NVRM_KAPI_ZERO_FN          "nvKapiZero"

struct NVRMKapiZeroRequest {
    unsigned int       version;     // NVRM_KAPI_ZERO_ABI_VERSION
    unsigned int       status;      // NV_STATUS from NVRM; 0 = NV_OK
    void              *kapiDevice;  // struct NvKmsKapiDevice *
    void              *kapiMemory;  // struct NvKmsKapiMemory * (VIDMEM allocation)
    unsigned long long length;      // bytes to zero from offset 0 (must fit the allocation)
    unsigned long long usec;        // time spent in the RM/CE call
};
