/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#pragma once

#include "accel/nv_iop_pixel.h"
#include <stddef.h>

#define NVRM_COPY_PRESENT_PROPERTY "NVRMBufferedCopyPresent"
#define NVRM_COPY_PRESENT_VRAM_PROPERTY "NVRMBufferedCopyPresentVRAM"
#define NVRM_COPY_PRESENT_FN "nvPresentCopiedFrame"
#define NVRM_COPY_PRESENT_VRAM_FN "nvPresentCopiedVramFrame"
#define NVRM_COPY_PRESENT_ABI_VERSION 1u
#define NVRM_COPY_FRAME_TRACE_V1_VERSION 1u
#define NVRM_COPY_FRAME_TRACE_VERSION 2u
#define NVRM_COPY_FRAME_TRACE_OP_NONE 0u
#define NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY 1u
#define NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY 2u
#define NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY_NAME "private_gpu_vram_copy"
#define NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY_NAME "private_cpu_mapped_copy"

// Kernel-only, synchronous. The caller owns the mapping until the call returns.
struct NVRMCopyPresentRequest {
    unsigned version, format, width, height, pitch;
    const volatile unsigned *pixels;
};

// Copy into an owned scanout, never scan directly from the compositor's VRAM.
struct NVRMCopyVramPresentRequest {
    unsigned version, width, height, pitch;
    void *sourceMemory;
    unsigned long long allocationCookie;
};

// Optional param2 to the kernel-only copy-present platform functions. Keeping this
// separate from both request prefixes preserves the version-1 request ABI. The first
// 40 bytes remain the version-1 trace prefix; version 2 appends timing and route fields.
// copyTick and copied are outputs written before the synchronous call returns.
struct NVRMCopyFrameTrace {
    unsigned version;
    unsigned surfaceID;
    unsigned writerToken;
    unsigned copied;
    unsigned head;
    unsigned long long flip;
    unsigned long long copyTick;
    unsigned long long copyBegin;
    unsigned copyOperation;
    unsigned pipe;
};
static_assert(offsetof(NVRMCopyFrameTrace, copyBegin) == 40,
              "version-2 trace fields must follow the full version-1 prefix");
