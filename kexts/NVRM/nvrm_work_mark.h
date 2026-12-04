/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Which RM escapes show that a client has work for the GPU: allocating a GPFIFO channel (NV_ESC_RM_ALLOC whose hClass is
 * a *_CHANNEL_GPFIFO class). The RTD3 idle test counts only clients that did (kexts/NVRM/nv_rtd3_policy.h). Plain C so a
 * host test compiles it (tools/test_nv_rtd3_policy.py).
 *
 * NVOS21_PARAMETERS and NVOS64_PARAMETERS both begin hRoot, hObjectParent, hObjectNew, hClass (four 32-bit words), so the
 * class is the word at byte 12 of either. GPFIFO channel classes are 0x506f (NV50) and every later generation: the low
 * byte is 0x6f and the high byte is 0x50 or more (0x906f Fermi ... 0xc56f Ampere, 0xc86f Hopper, 0xc96f Blackwell).
 */
#pragma once
#include <stdint.h>
#include <string.h>

#ifndef NV_ESC_RM_ALLOC
#define NV_ESC_RM_ALLOC 0x2B
#endif

static inline int nvrm_class_is_gpfifo_channel(uint32_t cls)
{
    return (cls & 0xFFu) == 0x6Fu && (cls >> 8) >= 0x50u;
}

/* 1 when this escape, with this input, allocates a channel */
static inline int nvrm_alloc_marks_work(uint32_t cmd, const void *data, uint32_t size)
{
    if (cmd != NV_ESC_RM_ALLOC || !data || size < 16) return 0;
    uint32_t cls;
    memcpy(&cls, (const uint8_t *)data + 12, sizeof cls);
    return nvrm_class_is_gpfifo_channel(cls);
}
