/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#pragma once

#define NVRM_VRAM_ABI_VERSION 2u
#define NVRM_VRAM_FN_ALLOC    "nvAllocVram"
#define NVRM_VRAM_FN_FREE     "nvFreeVram"

#define NVRM_VRAM_FN_SCANOUT  "nvScanoutInfo"
#define NVRM_VRAM_FN_FRAME_READY "nvScanoutFrameReady"
#define NVRM_VRAM_FN_COPY_SCANOUT "nvCopyScanout"
#define NVRM_VRAM_SCANOUT_30BIT 0x1u // Reply format is X2B10G10R10.
#define NVRM_VRAM_SCANOUT_REPORT_FRAME 0x2u // Report the first completed copy for HDR admission.
#define NVRM_VRAM_SCANOUT_MANAGED_COPY 0x4u // Copy through NVRMFB to serialize scanout format changes.
#define NVRM_VRAM_SCANOUT_COPY_ONLY 0x8u // Route the next frame through the copy path.

#define NVRM_VRAM_SCANOUT_L10R_FLIP 0x10u // This 30-bit head accepts an l10r IOSurface directly.

#define NVRM_VRAM_BAR1_BUDGET (192ull * 1024ull * 1024ull)

struct NVRMVramRequest {
    unsigned int       version;
    unsigned int       flags;
    unsigned long long size;
    unsigned long long actualSize;
    unsigned long long phys;
    void              *kva;
    void              *handle;
    unsigned long long mappedTotal;
    unsigned int width, height, pitch;
    unsigned long long allocationCookie;
};

struct NVRMScanoutCopy {
    unsigned int version;
    unsigned int width, height, pitch, format;
    const volatile unsigned int *pixels;
    unsigned long long generation; // From nvScanoutInfo's allocationCookie.
};
