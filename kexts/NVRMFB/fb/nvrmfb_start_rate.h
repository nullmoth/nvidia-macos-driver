/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Boot argument nvfbhz=N: the refresh rate a display starts at.
//
// A display with modes above 60 Hz always started at its EDID-preferred rate (4K at 95 Hz on the report's monitor), and
// the 160 Hz mode was reachable only through a run-time mode change. With nvfbhz=N the start-up mode is the highest
// validated refresh rate at most N Hz on the same raster. Without the argument nothing changes. Pure, so
// tools/test_start_rate.py runs it on the host. Reported with a patch by the author of issue #93.
#pragma once
// rates[i] is a validated refresh rate (Hz) on the preferred raster, 0 for a slot that is not usable. `preferred` is the
// rate the display would start at. Returns the rate to start at: the highest entry that is at most wantHz + 1, or the
// preferred rate when nothing qualifies (also when wantHz is below 24, which is not a refresh rate to ask for).
static inline unsigned nvrmfb_start_rate(const unsigned *rates, unsigned n, unsigned preferred, unsigned wantHz)
{
    if (wantHz < 24) return preferred;
    unsigned best = preferred > wantHz + 1 ? 0 : preferred;
    for (unsigned i = 0; i < n; i++) {
        const unsigned hz = rates[i];
        if (!hz || hz > wantHz + 1 || hz <= best) continue;
        best = hz;
    }
    return best ? best : preferred;
}
