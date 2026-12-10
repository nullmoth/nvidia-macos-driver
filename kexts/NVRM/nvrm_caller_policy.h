/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// Who may do what through the kext's user clients, as pure functions so tools/test_caller_policy.py runs them on the
// host. The kext supplies the facts (uid, bar ranges, RAM size); nothing here touches the kernel.
#pragma once
#include <stdint.h>

// The window server's account on stock macOS. Root and this account are the privileged callers.
enum { kNvWindowServerUid = 88 };

static inline int nvrm_uid_privileged(uint32_t uid) { return uid == 0 || uid == kNvWindowServerUid; }

// [start, start+size) lies inside [base, base+len), with no wrap-around and a non-empty range.
static inline int nvrm_range_inside(uint64_t base, uint64_t len, uint64_t start, uint64_t size)
{
    if (!base || !len || !size) return 0;
    if (start + size < start) return 0;
    return start >= base && start + size <= base + len;
}

// A device mapping that an unprivileged caller should not hold: it is inside one of the card's bars but not inside the
// framebuffer aperture, so it can be the register file.
static inline int nvrm_bar_map_unprivileged_beyond_fb(int inAnyBar, int inFramebuffer, int privileged)
{
    return !privileged && inAnyBar && !inFramebuffer;
}
// 1 when the mapping may be made. Root and the window server map anything inside a bar; everyone else the framebuffer only.
// With `enforce` 0 (boot-arg nvrmbarmap=0) nothing is refused and the caller only logs what it would have refused.
static inline int nvrm_bar_map_admit(int inAnyBar, int inFramebuffer, int privileged, int enforce)
{
    return !(enforce && nvrm_bar_map_unprivileged_beyond_fb(inAnyBar, inFramebuffer, privileged));
}

// Pinned user pages. The total is a quarter of RAM, at least 1 GiB, counted in 4 KiB pages. An unprivileged caller
// may use three quarters of it, so root and the window server keep a reserve when users have filled their share.
enum { kNvPinPage = 4096 };
static inline uint64_t nvrm_pin_cap_pages(uint64_t ram_bytes)
{
    uint64_t cap = ram_bytes / 4;
    const uint64_t floor = (uint64_t)1 << 30;
    if (cap < floor) cap = floor;
    return cap / kNvPinPage;
}
// 1 when `add` more pages fit given `live` already pinned.
static inline int nvrm_pin_admit(uint64_t live, uint64_t add, uint64_t cap_pages, int privileged)
{
    const uint64_t limit = privileged ? cap_pages : cap_pages - cap_pages / 4;
    if (add > limit || live > limit - add) return 0;
    return 1;
}
// The ceiling nvrmpincap does not switch off. nvrm_pin_admit's cap is only logged by default, and a pin is a kernel
// wire (IOMemoryDescriptor::prepare), which no per-user wire limit covers: without this an ordinary process could wire
// nearly all of RAM and stall the machine. An unprivileged pin may not take the total past three quarters of RAM, far
// above anything a game pins and below the point the system stops making progress. `live` includes `add` already.
static inline int nvrm_pin_hard_admit(uint64_t live_after, uint64_t ram_bytes, int privileged)
{
    if (privileged) return 1;
    const uint64_t ram_pages = ram_bytes / kNvPinPage;
    return live_after <= ram_pages - ram_pages / 4;
}

static inline uint64_t nvrm_sysmem_cap_pages(uint64_t ram_bytes, uint64_t override_mb)
{
    if (override_mb > 0) {
        const uint64_t pages_per_mb = (uint64_t)1 << 8;
        if (override_mb > (~(uint64_t)0) / pages_per_mb) return (~(uint64_t)0) / 2;
        return override_mb * pages_per_mb;
    }
    uint64_t cap = ram_bytes / 3;
    const uint64_t floor = (uint64_t)1 << 30;
    if (cap < floor) cap = floor;
    return cap / kNvPinPage;
}

static inline int nvrm_sysmem_admit(uint64_t live, uint64_t add, uint64_t cap_pages, int privileged)
{
    const uint64_t limit = privileged ? cap_pages : cap_pages - cap_pages / 4;
    if (add > limit || live > limit - add) return 0;
    return 1;
}
