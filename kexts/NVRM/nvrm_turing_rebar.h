/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Opt-in Resizable BAR capability unlock for NVIDIA Turing GPUs (GTX 16xx / RTX 20xx).
 * Pure helpers with no kernel dependencies so tools/test_turing_rebar.py can compile
 * and test them on a host.
 *
 * Credit: All of the Turing SIZE_OVERRIDE (PCIe Extended Config 0x610) register
 * discovery and unlock mechanism is Scorpion's work (Wallsy19/scorpions-rebar,
 * building on geforce-bar1-resize by noon-at-cgn).
 */
#ifndef NVRM_TURING_REBAR_H
#define NVRM_TURING_REBAR_H

#include <stdint.h>

enum {
    kNvrmTuringVendorId     = 0x10deu,
    kNvrmTuringVendorBlock  = 0x600u,
    kNvrmTuringVendorHead   = 0x604u,
    kNvrmTuringSupported    = 0x60cu,
    kNvrmTuringSizeOverride = 0x610u,
    kNvrmTuringRebarCap     = 0xbb0u,
    kNvrmTuringRebarSizes   = 0xbbcu,

    kNvrmTuringExpectedBlk  = 0x9001000bu,
    kNvrmTuringExpectedHead = 0x02410001u,
    kNvrmTuringSupportedBit = (1u << 11),
    kNvrmTuringOverrideMask = 0x00000f80u,
    kNvrmTuringRebarCapId   = 0x0015u,

    kNvrmTuringRebarMinPow  = 8u,   // 256 MB (1 MB << 8)
    kNvrmTuringRebarMaxPow  = 13u,  // 8192 MB (1 MB << 13, NVRM's proven ceiling)
};

// Decode the opt-in boot-arg `nvrmturingrebar`:
//   0      -> off (default)
//   1      -> default proven target: power 13 (8192 MB)
//   8..13  -> explicit power-of-2 MB ceiling (256 MB .. 8192 MB)
//   other  -> rejected (0) so a typo cannot program an untested aperture size.
static inline unsigned nvrmTuringRebarTargetPow(unsigned argVal)
{
    if (argVal == 0u) return 0u;
    if (argVal == 1u) return kNvrmTuringRebarMaxPow;
    if (argVal >= kNvrmTuringRebarMinPow && argVal <= kNvrmTuringRebarMaxPow) return argVal;
    return 0u;
}

// True only on NVIDIA Turing GPUs exposing the exact vendor-specific SIZE_OVERRIDE
// block at 0x600..0x610 and a PCIe Resizable BAR capability at 0xbb0.
static inline bool nvrmTuringRebarEligible(uint16_t vendor, uint32_t vblk, uint32_t vhdr,
                                           uint32_t vsup, uint32_t rcap)
{
    return vendor == kNvrmTuringVendorId &&
           vblk == kNvrmTuringExpectedBlk &&
           vhdr == kNvrmTuringExpectedHead &&
           (vsup & kNvrmTuringSupportedBit) != 0u &&
           (rcap & 0xffffu) == kNvrmTuringRebarCapId;
}

// True when the Resizable BAR capability sizes register (0xbbc) already advertises
// the requested power-of-2 MB bit (bit targetPow + 4).
static inline bool nvrmTuringRebarAlreadyUnlocked(uint32_t rebarSizesReg, unsigned targetPow)
{
    if (targetPow < kNvrmTuringRebarMinPow || targetPow > kNvrmTuringRebarMaxPow) return false;
    return (rebarSizesReg & (1u << (targetPow + 4u))) != 0u;
}

// Compute the PCIe Extended Config 0x610 (SIZE_OVERRIDE) register value to unlock
// BAR1 sizes up to (1 MB << targetPow), preserving all unrelated bits.
static inline uint32_t nvrmTuringRebarOverrideValue(uint32_t stock, unsigned targetPow)
{
    if (targetPow < kNvrmTuringRebarMinPow || targetPow > kNvrmTuringRebarMaxPow) return stock;
    return (stock & ~kNvrmTuringOverrideMask) | (1u << 11) | ((targetPow - 6u) << 7);
}

#endif
