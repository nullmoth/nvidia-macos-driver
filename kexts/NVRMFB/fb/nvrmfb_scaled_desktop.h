/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Which rasters may carry a desktop larger than themselves (HiDPI backing stores scaled down by the head).
//
// The rule is "only upscale on the panel's full raster". It was written against the boot raster, which is the panel's
// raster only when the firmware lit the panel natively: a GPU that starts a 3840x2160 monitor at 1024x768 (the only
// display connected) refused every desktop larger than the raster, so HiDPI stopped at "looks like 1920x1080" while the
// same monitor with a second display connected, booted at 4K, offered more (#535). The panel's own largest raster
// (from the NVKMS-validated mode list) counts as well. Pure, so tools/test_scaled_desktop.py runs it on the host.
#pragma once
static inline int nvrmfb_scaled_desktop_raster_ok(unsigned rasterW, unsigned rasterH, unsigned bootW, unsigned bootH,
                                                  unsigned panelW, unsigned panelH)
{
    if (rasterW == bootW && rasterH == bootH) return 1;
    return panelW && panelH && rasterW == panelW && rasterH == panelH;
}
