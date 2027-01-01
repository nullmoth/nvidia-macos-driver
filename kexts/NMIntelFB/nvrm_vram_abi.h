/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

#pragma once

#define NVRM_VRAM_ABI_VERSION 4u
#define NVRM_VRAM_FN_ALLOC    "nvAllocVram"
#define NVRM_VRAM_FN_FREE     "nvFreeVram"
// Phase 3D-lite: an existing grant keeps its handle/cookie but its kernel BAR1 mapping can be removed and restored
// on demand. nvUnmapVram frees the BAR1 range/bytes while the VRAM object stays alive; nvMapVram maps the same object
// again (possibly at another BAR1 physical address), still under the BAR1 budget/soft-reserve rules.
#define NVRM_VRAM_FN_MAP      "nvMapVram"
#define NVRM_VRAM_FN_UNMAP    "nvUnmapVram"
// Response flags of nvAllocVram/nvMapVram (NVRMVramRequest::flags): the grant currently has a kernel BAR1 mapping.
#define NVRM_VRAM_GRANT_MAPPED 0x1u
// Phase 3C response flag: the grant is backed by NV01_MEMORY_SYSTEM (useVideoMemory=NV_FALSE). kva is a valid kernel
// mapping, phys is 0, and the grant occupies no BAR1 budget or BAR1 hole; it is never passed to nvMapVram/nvUnmapVram.
#define NVRM_VRAM_GRANT_SYSMEM 0x2u
// Phase 3C request flags (NVRMVramRequest::requestFlags, input to nvAllocVram only):
//   ALLOW_SYSMEM: try normal VIDMEM first; if budget/allocation/map fails, allocate a system-memory backing instead.
//   FORCE_SYSMEM: skip VIDMEM and allocate the system-memory backing directly (forced verification; non-scanout only).
#define NVRM_VRAM_REQ_ALLOW_SYSMEM 0x1u
#define NVRM_VRAM_REQ_FORCE_SYSMEM 0x2u
// Phase 3P (initial-unmapped): zero the VIDMEM object through a temporary KERNEL mapping during allocation, then
// remove that mapping before returning the grant. The response has kva/phys null and NVRM_VRAM_GRANT_MAPPED clear;
// handle/cookie/VRAM stay valid and CPU/copy/display paths restore the mapping with nvMapVram on demand. Requests
// without this flag keep the old fully mapped response (ABI v4 stays source- and binary-layout compatible).
#define NVRM_VRAM_REQ_DEFER_MAP 0x4u

#define NVRM_VRAM_FN_SCANOUT  "nvScanoutInfo"
// P4: read-only pressure/watermark query from NVRMFB. The user-space plugin reads the debug.nvrmfb_vram_pressure*
// sysctls; NVAccel's auto-release loop calls this platform function to get the same pressure and thresholds without
// duplicating the accounting. Adding this function does not change the layout or version of NVRMVramRequest.
#define NVRM_VRAM_FN_PRESSURE "nvVramPressure"
#define NVRM_VRAM_PRESSURE_ABI_VERSION 1u
struct NVRMVramPressure {
    unsigned int       version;
    unsigned int       pressure;      // 0..100: max(live VIDMEM bytes / total VRAM, BAR1 budget occupancy)
    unsigned int       highPct;       // high watermark percentage, clamped 1..100
    unsigned int       lowPct;        // low watermark percentage, clamped 0..highPct-1
    unsigned long long liveBytes;     // live VIDMEM grant bytes (mapped + unmapped)
    unsigned long long unmappedBytes; // live VIDMEM grant bytes without a kernel BAR1 mapping
    unsigned long long totalBytes;    // total VRAM bytes when known, else 0
    unsigned long long budgetBytes;   // BAR1 grant budget bytes in force
    unsigned long long mappedBytes;   // live BAR1-mapped grant bytes
    unsigned long long parkedBytes;   // parked BAR1 bytes
};
// Reply flag of nvScanoutInfo (NVRMVramRequest::flags): the scanout is 30-bit X2B10G10R10, not 8-bit X8R8G8B8. A framebuffer that
// never sets it leaves the 8-bit layout, which is what every accelerator assumed before.
#define NVRM_VRAM_SCANOUT_30BIT 0x1u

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
    // Phase 3C: request bits for nvAllocVram (see NVRM_VRAM_REQ_*); response is in flags. Zero for VIDMEM-only callers.
    unsigned int       requestFlags;
};
