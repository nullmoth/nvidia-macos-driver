/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// The cursor plane sits on the raster, after the desktop has been scaled to it, so the head never scales the cursor.
// macOS draws the cursor for the desktop: on a 5120x2880 desktop shown on a 3840x2160 raster it came out 4/3 too large.
// Pure, so tools/test_nvrmfb_cursor_scale.py runs it on the host.
#pragma once

// A length in desktop pixels as raster pixels, to the nearest pixel and never 0.
static inline unsigned nvrmfb_cursor_len(unsigned len, unsigned raster, unsigned desktop)
{
    if (!len || !raster || !desktop || raster == desktop) return len;
    const unsigned r = (unsigned)(((unsigned long long)len * raster + desktop / 2) / desktop);
    return r ? r : 1;
}

// Resamples a straight-alpha ARGB image by area, weighting colour by alpha so transparent pixels do not darken the edge.
// dst is dw*dh, packed. Sizes are at most 256 (the cursor plane), which keeps every sum well inside 64 bits.
static inline bool nvrmfb_cursor_resample(unsigned *dst, unsigned dw, unsigned dh, const unsigned *src, unsigned sw, unsigned sh)
{
    if (!dst || !src || !dw || !dh || !sw || !sh || dw > 256 || dh > 256 || sw > 256 || sh > 256) return false;
    for (unsigned y = 0; y < dh; y++) for (unsigned x = 0; x < dw; x++) {
        // In units of 1/dw (1/dh) source pixel, this pixel covers [x*sw, (x+1)*sw) and source pixel i [i*dw, (i+1)*dw).
        const unsigned x0 = x * sw, x1 = x0 + sw, y0 = y * sh, y1 = y0 + sh;
        unsigned long long a = 0, r = 0, g = 0, b = 0;
        for (unsigned j = y0 / dh; j < sh && j * dh < y1; j++) {
            const unsigned ya = j * dh > y0 ? j * dh : y0, yb = (j + 1) * dh < y1 ? (j + 1) * dh : y1;
            for (unsigned i = x0 / dw; i < sw && i * dw < x1; i++) {
                const unsigned xa = i * dw > x0 ? i * dw : x0, xb = (i + 1) * dw < x1 ? (i + 1) * dw : x1;
                const unsigned p = src[j * sw + i];
                const unsigned long long w = (unsigned long long)(xb - xa) * (yb - ya) * (p >> 24);
                a += w; r += w * ((p >> 16) & 255); g += w * ((p >> 8) & 255); b += w * (p & 255);
            }
        }
        const unsigned long long area = (unsigned long long)sw * sh;
        const unsigned oa = (unsigned)((a + area / 2) / area);
        dst[y * dw + x] = (!a || !oa) ? 0 : (oa << 24) | ((unsigned)((r + a / 2) / a) << 16) |
                                            ((unsigned)((g + a / 2) / a) << 8) | (unsigned)((b + a / 2) / a);
    }
    return true;
}
