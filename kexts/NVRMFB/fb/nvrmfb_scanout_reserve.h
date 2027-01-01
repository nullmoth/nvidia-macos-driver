/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
// How much scanout memory a head reserves when it starts, and whether a monitor identified later fits in it.
//
// The reservation used to follow the mode list of whatever EDID the display link returned first. After a warm restart a
// DisplayPort monitor can still be waking up at that moment: the link then reports a placeholder 1920x1080 display, the
// head reserved memory for 1920x1200, and when the real EDID arrived five seconds later (3440x1440 in the report) its
// modes no longer fitted, so the desktop stayed at 1920x1080 until the next cold start.
// The reservation now has a floor that does not depend on the first EDID: a 3840x2160 desktop (about 32 MB per
// connected head). A monitor identified later keeps its own ceilings whenever its largest desktop fits in the memory
// that was really allocated. Pure, so tools/test_scanout_reserve.py runs it on the host.
#pragma once
enum { kNvrmFbReserveFloorW = 3840, kNvrmFbReserveFloorH = 2160 };
// Bytes a w x h desktop of 32-bit pixels needs with rows aligned to `align` (a power of two), rounded up to 64 KB as the
// allocation is. 0 when a dimension is 0 or the alignment is not a power of two.
static inline unsigned long long nvrmfb_scanout_bytes(unsigned w, unsigned h, unsigned align)
{
    if (!w || !h || !align || (align & (align - 1))) return 0;
    const unsigned long long pitch = ((unsigned long long)w * 4 + align - 1) & ~((unsigned long long)align - 1);
    return (pitch * h + 0xffffull) & ~0xffffull;
}
// The floor for a BAR1 of barLen bytes (0 = not known) shared by `heads` connected heads (at least 1). Every connected head
// reserves it inside BAR1, so on a small window the 4K floor (about 33 MB a head) took 100 MB of a 256 MB BAR1 with three
// heads and left surfaces 144 MB (#602, the same budget in #364 and #462), and 33 MB of a 64 MB BAR1 (#489). The scanout of
// all heads may take a quarter of a window under 1 GB; the floor is the largest of 4K, 3440x1440 (the reported late-EDID
// case, 19 MB) and 1920x1200 (9 MB) for which every head still fits that quarter. So one head always gets the 4K floor on a
// window of 128 MB or more (a 4K monitor plugged in later is not capped), three heads on 256 MB get 3440x1440 (#602), and a
// 64 MB window gets 1920x1200 (#489). A monitor whose largest desktop is bigger than the floor keeps its own ceilings until
// a restart (nvrmfb_scanout_fits), as it did before the floor existed. 1 GB and above, or unknown, keep the 4K floor.
static inline unsigned long long nvrmfb_scanout_floor(unsigned long long barLen, unsigned align, unsigned heads)
{
    const unsigned long long k4 = nvrmfb_scanout_bytes(kNvrmFbReserveFloorW, kNvrmFbReserveFloorH, align);
    if (!barLen || barLen >= (1ull << 30)) return k4;
    const unsigned long long cursor = 256ull * 256 * 4, quarter = barLen / 4;   // the 256x256 cursor each head also holds
    const unsigned long long n = heads ? heads : 1;
    if ((k4 + cursor) * n <= quarter) return k4;
    const unsigned long long k34 = nvrmfb_scanout_bytes(3440, 1440, align);
    if ((k34 + cursor) * n <= quarter) return k34;
    return nvrmfb_scanout_bytes(1920, 1200, align);
}
// On a small BAR1 window (128-512 MB) with a single connected head, the 4K floor costs up to ~33 MB of the aperture
// before any surface is granted: on a 256 MB BAR1 with a 1920x1080 panel that left the accel budget ~24 MB smaller
// and long-running desktops ran out of BAR1 for a 16 MB video surface (issue #792). A single head on such a window
// reserves what its own mode list/boot raster asks for instead; a 4K panel still asks for its 4K mode size, only the
// late-EDID 4K-after-1080p-placeholder case loses the guarantee and needs a cold start (the same trade documented for
// nvrmfb_scanout_fits below). Larger windows, multi-head layouts (#602) and the 64 MB floor (#489) keep the old rule.
static inline int nvrmfb_scanout_modes_only(unsigned long long barLen, unsigned heads)
{
    return heads <= 1 && barLen >= (128ull << 20) && barLen < (512ull << 20);
}
// What to reserve: the larger of what the mode list asks for, what the boot raster needs, and the floor for this window.
static inline unsigned long long nvrmfb_scanout_reserve_for(unsigned long long modes, unsigned long long boot, unsigned align,
                                                           unsigned long long barLen, unsigned heads)
{
    unsigned long long r = modes > boot ? modes : boot;
    if (nvrmfb_scanout_modes_only(barLen, heads)) return r;
    const unsigned long long floor_ = nvrmfb_scanout_floor(barLen, align, heads);
    return r > floor_ ? r : floor_;
}
// The size-independent form (window unknown): the 4K floor.
static inline unsigned long long nvrmfb_scanout_reserve(unsigned long long modes, unsigned long long boot, unsigned align)
{
    return nvrmfb_scanout_reserve_for(modes, boot, align, 0, 1);
}
// Whether a monitor whose largest desktop is w x h can be scanned out of `allocated` bytes.
static inline int nvrmfb_scanout_fits(unsigned w, unsigned h, unsigned align, unsigned long long allocated)
{
    const unsigned long long need = nvrmfb_scanout_bytes(w, h, align);
    return need && need <= allocated;
}
