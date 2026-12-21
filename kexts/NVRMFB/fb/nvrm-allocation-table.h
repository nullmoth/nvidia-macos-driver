/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once
// Calls must hold the shared display/allocation gate. A cookie never repeats.
template<class Memory, unsigned Capacity> class NVRMAllocationTable {
    // kind: 1 = VIDMEM grant with its kernel BAR1 mapping removed (kva/phys null); 2 = VIDMEM grant mapped in BAR1
    // (kva and phys valid); 3 = SYSMEM grant (kva is a kernel mapping of system memory, phys 0, not in BAR1 budget or
    // holes). memory == nullptr means the slot is free.
    struct Entry { Memory *memory; unsigned long long bytes, cookie; void *kva; unsigned long long phys; unsigned char kind; } entries[Capacity] = {};
    unsigned long long nextCookie = 1;
public:
    unsigned long long insert(Memory *memory, unsigned long long bytes) {
        if (!memory || !bytes || nextCookie == ~0ULL) return 0;
        for (unsigned i = 0; i < Capacity; ++i) if (entries[i].memory == memory) return 0;
        for (unsigned i = 0; i < Capacity; ++i) if (!entries[i].memory) {
            const unsigned long long cookie = nextCookie++;
            entries[i] = {memory, bytes, cookie, nullptr, 0, 1}; return cookie;
        }
        return 0;
    }
    unsigned used() const {
        unsigned n = 0;
        for (unsigned i = 0; i < Capacity; ++i) if (entries[i].memory) ++n;
        return n;
    }
    unsigned long long size(Memory *memory, unsigned long long cookie) const {
        if (!memory || !cookie) return 0;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie) return entries[i].bytes;
        return 0;
    }
    bool setMapping(Memory *memory, unsigned long long cookie, void *kva, unsigned long long phys) {
        if (!memory || !cookie || !kva || !phys) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kind == 1 &&
                !entries[i].kva && !entries[i].phys) {
                entries[i].kva = kva; entries[i].phys = phys; entries[i].kind = 2; return true;
            }
        return false;
    }
    bool markSysmem(Memory *memory, unsigned long long cookie, void *kva) {
        if (!memory || !cookie || !kva) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kind == 1 &&
                !entries[i].kva && !entries[i].phys) {
                entries[i].kva = kva; entries[i].phys = 0; entries[i].kind = 3; return true;
            }
        return false;
    }
    bool isSysmem(Memory *memory, unsigned long long cookie) const {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie) return entries[i].kind == 3;
        return false;
    }
    bool getMapping(Memory *memory, unsigned long long cookie, void **kvaOut, unsigned long long *physOut) const {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kind == 2 &&
                entries[i].kva && entries[i].phys) {
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
                return true;
            }
        return false;
    }
    bool clearMapping(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, void **kvaOut, unsigned long long *physOut) {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kind == 2 &&
                entries[i].kva && entries[i].phys) {
                if (bytesOut) *bytesOut = entries[i].bytes;
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
                entries[i].kva = nullptr; entries[i].phys = 0; entries[i].kind = 1;
                return true;
            }
        return false;
    }
    bool take(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, bool *mappedOut, void **kvaOut,
              unsigned long long *physOut, bool *sysmemOut = nullptr) {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie) {
                if (bytesOut) *bytesOut = entries[i].bytes;
                if (mappedOut) *mappedOut = entries[i].kind == 2 && entries[i].kva && entries[i].phys;
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
                if (sysmemOut) *sysmemOut = entries[i].kind == 3;
                entries[i] = {}; return true;
            }
        return false;
    }
    bool remove(Memory *memory, unsigned long long cookie) {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i) if (entries[i].memory == memory && entries[i].cookie == cookie) {
            entries[i] = {}; return true;
        }
        return false;
    }
};
