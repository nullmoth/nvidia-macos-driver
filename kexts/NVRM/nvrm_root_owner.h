/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Which RM clients a connection created. Escape 0xE2 (surface VRAM share) names a target RM client and the share is
 * made by the accelerator's KERNEL client (nvrm_surfshare.cpp), so the RM's own check that a user client belongs to the
 * calling file does not run: the connection must check it here. A connection records the handle of every root client
 * it allocated (NV_ESC_RM_ALLOC of NV01_ROOT / NV01_ROOT_NON_PRIV / NV01_ROOT_CLIENT that the RM answered NV_OK) and
 * forgets it when the client is freed. Plain C so tools/test_nvrm_root_owner.py compiles it on the host.
 *
 * Layouts (NVRM.cpp asserts them against nvos.h): NVOS21 (32 bytes) and NVOS64 (48 bytes) both begin hRoot,
 * hObjectParent, hObjectNew, hClass; status is at byte 28 of NVOS21 and byte 40 of NVOS64. NVOS00 (16 bytes, the free) is
 * hRoot, hObjectParent, hObjectOld, status; freeing a client names it as both hRoot and hObjectOld.
 */
#pragma once
#include <stdint.h>
#include <string.h>

enum { kNvRootEscAlloc = 0x2B, kNvRootEscFree = 0x29, kNvRootSlots = 16 };

static inline uint32_t nvrm_root_rd32(const void *d, unsigned off) { uint32_t v; memcpy(&v, (const uint8_t *)d + off, 4); return v; }

static inline int nvrm_class_is_root(uint32_t cls) { return cls == 0x0u || cls == 0x1u || cls == 0x41u; }

/* The root client handle an escape's REPLY shows was allocated, or 0. */
static inline uint32_t nvrm_root_allocated(uint32_t cmd, const void *data, uint32_t size)
{
    if (cmd != kNvRootEscAlloc || !data) return 0;
    unsigned statusOff;
    if (size == 32) statusOff = 28; else if (size == 48) statusOff = 40; else return 0;
    if (nvrm_root_rd32(data, statusOff) != 0 || !nvrm_class_is_root(nvrm_root_rd32(data, 12))) return 0;
    return nvrm_root_rd32(data, 8);
}
/* The root client handle an escape's REPLY shows was freed, or 0. */
static inline uint32_t nvrm_root_freed(uint32_t cmd, const void *data, uint32_t size)
{
    if (cmd != kNvRootEscFree || !data || size != 16) return 0;
    const uint32_t hRoot = nvrm_root_rd32(data, 0);
    if (nvrm_root_rd32(data, 12) != 0 || nvrm_root_rd32(data, 8) != hRoot) return 0;
    return hRoot;
}

static inline int nvrm_root_owned(const uint32_t *roots, uint32_t h)
{
    if (!h) return 0;
    for (unsigned i = 0; i < kNvRootSlots; i++) if (roots[i] == h) return 1;
    return 0;
}
/* Records h in a free slot; with none free the oldest record (by *next) is replaced. */
static inline void nvrm_root_note(uint32_t *roots, unsigned *next, uint32_t h)
{
    if (!h || nvrm_root_owned(roots, h)) return;
    for (unsigned i = 0; i < kNvRootSlots; i++) if (!roots[i]) { roots[i] = h; return; }
    roots[*next % kNvRootSlots] = h;
    *next = (*next + 1) % kNvRootSlots;
}
static inline void nvrm_root_forget(uint32_t *roots, uint32_t h)
{
    if (!h) return;
    for (unsigned i = 0; i < kNvRootSlots; i++) if (roots[i] == h) roots[i] = 0;
}
