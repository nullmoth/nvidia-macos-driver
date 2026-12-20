// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Unscaled 4K rasters up to 160 Hz over DisplayPort with DSC. The high-refresh timings carry the DSC fields
// nvrm-fb.cpp fills in for macOS (257/16.06 bpp, 4 slices for 4K), and the HDR10 twin copies them unchanged.
// Timing support is not a guarantee of link bandwidth. NVKMS still validates the mode set (and chooses DSC itself
// from the timings and the display's capabilities).
static inline bool nvrmHdr30Raster(const IODetailedTimingInformationV2 &d)
{
    if (d.horizontalActive != 3840 || d.verticalActive != 2160 || d.horizontalScaled || d.verticalScaled ||
        d.scalerFlags || (d.signalConfig & kIOInterlacedCEATiming) || !d.horizontalBlanking || !d.verticalBlanking ||
        d.horizontalBlanking > 4096 || d.verticalBlanking > 2160 || d.pixelClock > 1600000000ull ||
        (d.dynamicRange && d.dynamicRange != kIODynamicRangeSDR && d.dynamicRange != kIODynamicRangeHDR10) ||
        (d.bitsPerColorComponent && d.bitsPerColorComponent != kIOBitsPerColorComponent10) ||
        (d.pixelEncoding && d.pixelEncoding != kIOPixelEncodingRGB444)) return false;
    const UInt64 total = (UInt64)(3840 + d.horizontalBlanking) * (2160 + d.verticalBlanking);
    const UInt64 mhz = (d.pixelClock * 1000 + total / 2) / total;
    return (mhz >= 29950 && mhz <= 30050) || (mhz >= 49900 && mhz <= 50100) ||
           (mhz >= 59900 && mhz <= 60100) || (mhz >= 99800 && mhz <= 100200) ||
           (mhz >= 119700 && mhz <= 120300) || (mhz >= 143800 && mhz <= 144200) ||
           (mhz >= 159700 && mhz <= 160300);
}

// An HDR10 twin is a mode in the 0x5xx00 range carrying the same raster with HDR10 RGB10 BT.2100 and the DSC fields
// copied from its SDR source. Every such mode is RGB10 at depth 0. Index zero remains 8 bpc for the console, SDR,
// scaled modes and the 29.97 Hz control.
static inline bool nvrmHdr4Primary10(const IODetailedTimingInformationV2 &d)
{
    return (d.detailedTimingModeID & 0xffff0000u) == 0x00050000u &&
           d.dynamicRange == kIODynamicRangeHDR10 &&
           d.pixelEncoding == kIOPixelEncodingRGB444 && d.colorimetry == kIOColorimetryBT2100 &&
           d.bitsPerColorComponent == kIOBitsPerColorComponent10 && nvrmHdr30Raster(d);
}
