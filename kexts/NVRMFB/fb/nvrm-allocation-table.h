/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once
// Calls must hold the shared display/allocation gate. A cookie never repeats.
template<class Memory, unsigned Capacity> class NVRMAllocationTable {
    // A mapped entry has non-null kva and phys; an unmapped grant keeps the entry (memory/bytes/cookie) with both null
    // so the 4096-entry table does not grow another byte per slot for a state bit.
    struct Entry { Memory *memory; unsigned long long bytes, cookie; void *kva; unsigned long long phys; } entries[Capacity] = {};
    unsigned long long nextCookie = 1;
public:
    unsigned long long insert(Memory *memory, unsigned long long bytes) {
        if (!memory || !bytes || nextCookie == ~0ULL) return 0;
        for (unsigned i = 0; i < Capacity; ++i) if (entries[i].memory == memory) return 0;
        for (unsigned i = 0; i < Capacity; ++i) if (!entries[i].memory) {
            const unsigned long long cookie = nextCookie++;
            entries[i] = {memory, bytes, cookie, nullptr, 0}; return cookie;
        }
        return 0;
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
            if (entries[i].memory == memory && entries[i].cookie == cookie && !entries[i].kva && !entries[i].phys) {
                entries[i].kva = kva; entries[i].phys = phys; return true;
            }
        return false;
    }
    bool getMapping(Memory *memory, unsigned long long cookie, void **kvaOut, unsigned long long *physOut) const {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kva && entries[i].phys) {
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
                return true;
            }
        return false;
    }
    bool clearMapping(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, void **kvaOut, unsigned long long *physOut) {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie && entries[i].kva && entries[i].phys) {
                if (bytesOut) *bytesOut = entries[i].bytes;
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
                entries[i].kva = nullptr; entries[i].phys = 0;
                return true;
            }
        return false;
    }
    bool take(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, bool *mappedOut, void **kvaOut, unsigned long long *physOut) {
        if (!memory || !cookie) return false;
        for (unsigned i = 0; i < Capacity; ++i)
            if (entries[i].memory == memory && entries[i].cookie == cookie) {
                if (bytesOut) *bytesOut = entries[i].bytes;
                if (mappedOut) *mappedOut = entries[i].kva != nullptr && entries[i].phys != 0;
                if (kvaOut) *kvaOut = entries[i].kva;
                if (physOut) *physOut = entries[i].phys;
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
