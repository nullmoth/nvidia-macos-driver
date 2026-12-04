/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Derived refresh rates (boot-arg nvfbderived=1, off by default; #478). A 240 or 300 Hz panel publishes only its high rates, and
// a compositor that cannot make 4.17 ms a frame drops frames at 240 Hz where 120 Hz would be steady. The native timing with the
// pixel clock divided by 2 or 4 and the same totals is the same signal at a lower rate (240 -> 120 -> 60, 300 -> 150 -> 75).
// Pure functions, no kernel calls: tools/test_derived_rates.py compiles this header on a host.
#pragma once
#include <stdint.h>

enum { kNvrmDerivedMinNativeHz = 100, kNvrmDerivedMinHz = 48, kNvrmDerivedMinPclk = 25000000u };

// the refresh rate of a timing with this pixel clock and these totals, rounded
static inline unsigned nvrmRateHz(uint64_t pclk, uint64_t htotal, uint64_t vtotal)
{
    const uint64_t tot = htotal * vtotal;
    return tot ? (unsigned)((pclk + tot / 2) / tot) : 0;
}

// The pixel clock of the timing derived from `pclk` by dividing the rate by div (2 or 4); 0 when no valid timing results: a native
// rate under 100 Hz (the panel already offers usable rates), a derived rate under 48 Hz, a pixel clock under 25 MHz (below what a
// link can carry), or a divisor other than 2 or 4. Rounded to the nearest kHz so the derived rate lands on the intended value.
static inline uint64_t nvrmDerivedPclk(uint64_t pclk, uint64_t htotal, uint64_t vtotal, unsigned div)
{
    if (div != 2 && div != 4) return 0;
    const unsigned hz = nvrmRateHz(pclk, htotal, vtotal);
    if (hz < kNvrmDerivedMinNativeHz || (hz + div / 2) / div < kNvrmDerivedMinHz) return 0;
    const uint64_t d = (pclk + div / 2) / div, kHz = (d + 500) / 1000 * 1000;
    return kHz >= kNvrmDerivedMinPclk ? kHz : 0;
}

// Mode IDs: 0x40000 | div << 12 | derived Hz, below Apple's reserved range and distinct from DSR (0x20000) and rotated (0x30000).
static inline uint32_t nvrmDerivedModeId(unsigned div, unsigned hz) { return 0x40000u | (div << 12) | (hz & 0xfffu); }
