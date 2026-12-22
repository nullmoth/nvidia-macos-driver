/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once
// Calls must hold the shared display/allocation gate. A cookie never repeats.
// Phase 3B-2 capacity hardening: the table used to be a linear scan over every slot. It is now indexed by a small
// chained hash on the memory pointer while keeping the same fixed Capacity (no allocation in the gate), so the
// larger grant table needed for long-running desktops stays O(1) per lookup/mapping/release instead of scanning
// every slot on every grant. A slot is never reused before remove/take, and a cookie never repeats.
template<class Memory, unsigned Capacity> class NVRMAllocationTable {
    static_assert(Capacity > 0, "allocation table needs at least one slot");
    // kind: 1 = VIDMEM grant with its kernel BAR1 mapping removed (kva/phys null); 2 = VIDMEM grant mapped in BAR1
    // (kva and phys valid); 3 = SYSMEM grant (kva is a kernel mapping of system memory, phys 0, not in BAR1 budget or
    // holes). memory == nullptr means the slot is free. chain is the next entry index+1 in the same bucket (or in the
    // free list while memory == nullptr); 0 terminates either chain.
    struct Entry { Memory *memory; unsigned long long bytes, cookie; void *kva; unsigned long long phys; unsigned char kind; unsigned int chain; };
    Entry entries[Capacity] = {};
    unsigned int heads[Capacity] = {};
    unsigned int usedCount = 0, freeHead = 0;
    unsigned long long nextCookie = 1;
    bool freeListReady = false;

    static unsigned bucketFor(Memory *memory) {
        unsigned long long v = (unsigned long long)memory;
        v ^= v >> 33; v *= 0xff51afd7ed558ccdULL; v ^= v >> 33; v *= 0xc4ceb9fe1a85ec53ULL; v ^= v >> 33;
        return (unsigned)(v % Capacity);
    }
    void prepareFreeList() {
        if (freeListReady) return;
        for (unsigned i = 0; i < Capacity; ++i)
            entries[i].chain = (i + 1 < Capacity) ? (i + 2) : 0;
        freeHead = 1;
        freeListReady = true;
    }
    Entry *find(Memory *memory, unsigned long long cookie) {
        if (!memory || !cookie || !freeListReady) return nullptr;
        const unsigned b = bucketFor(memory);
        for (unsigned p = heads[b]; p; p = entries[p - 1].chain) {
            Entry &e = entries[p - 1];
            if (e.memory == memory && e.cookie == cookie) return &e;
        }
        return nullptr;
    }
    const Entry *find(Memory *memory, unsigned long long cookie) const {
        if (!memory || !cookie || !freeListReady) return nullptr;
        const unsigned b = bucketFor(memory);
        for (unsigned p = heads[b]; p; p = entries[p - 1].chain) {
            const Entry &e = entries[p - 1];
            if (e.memory == memory && e.cookie == cookie) return &e;
        }
        return nullptr;
    }
    bool unlink(Memory *memory, unsigned long long cookie, unsigned *idxOut) {
        if (!memory || !cookie || !freeListReady) return false;
        const unsigned b = bucketFor(memory);
        unsigned int *link = &heads[b];
        while (*link) {
            const unsigned idx = *link - 1;
            Entry &e = entries[idx];
            if (e.memory == memory && e.cookie == cookie) {
                *link = e.chain;
                if (idxOut) *idxOut = idx;
                return true;
            }
            link = &e.chain;
        }
        return false;
    }
    void releaseSlot(unsigned idx) {
        Entry &e = entries[idx];
        e = Entry{};
        e.chain = freeHead;
        freeHead = idx + 1;
        --usedCount;
    }
public:
    unsigned long long insert(Memory *memory, unsigned long long bytes) {
        if (!memory || !bytes || nextCookie == ~0ULL) return 0;
        prepareFreeList();
        const unsigned b = bucketFor(memory);
        for (unsigned p = heads[b]; p; p = entries[p - 1].chain)
            if (entries[p - 1].memory == memory) return 0;
        if (!freeHead) return 0;
        const unsigned idx = freeHead - 1;
        freeHead = entries[idx].chain;
        const unsigned long long cookie = nextCookie++;
        entries[idx] = {memory, bytes, cookie, nullptr, 0, 1, heads[b]};
        heads[b] = idx + 1;
        ++usedCount;
        return cookie;
    }
    unsigned used() const { return usedCount; }
    unsigned long long size(Memory *memory, unsigned long long cookie) const {
        const Entry *e = find(memory, cookie);
        return e ? e->bytes : 0;
    }
    bool setMapping(Memory *memory, unsigned long long cookie, void *kva, unsigned long long phys) {
        if (!memory || !cookie || !kva || !phys) return false;
        Entry *e = find(memory, cookie);
        if (!e || e->kind != 1 || e->kva || e->phys) return false;
        e->kva = kva; e->phys = phys; e->kind = 2; return true;
    }
    bool markSysmem(Memory *memory, unsigned long long cookie, void *kva) {
        if (!memory || !cookie || !kva) return false;
        Entry *e = find(memory, cookie);
        if (!e || e->kind != 1 || e->kva || e->phys) return false;
        e->kva = kva; e->phys = 0; e->kind = 3; return true;
    }
    bool isSysmem(Memory *memory, unsigned long long cookie) const {
        const Entry *e = find(memory, cookie);
        return e && e->kind == 3;
    }
    bool getMapping(Memory *memory, unsigned long long cookie, void **kvaOut, unsigned long long *physOut) const {
        const Entry *e = find(memory, cookie);
        if (!e || e->kind != 2 || !e->kva || !e->phys) return false;
        if (kvaOut) *kvaOut = e->kva;
        if (physOut) *physOut = e->phys;
        return true;
    }
    bool clearMapping(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, void **kvaOut, unsigned long long *physOut) {
        Entry *e = find(memory, cookie);
        if (!e || e->kind != 2 || !e->kva || !e->phys) return false;
        if (bytesOut) *bytesOut = e->bytes;
        if (kvaOut) *kvaOut = e->kva;
        if (physOut) *physOut = e->phys;
        e->kva = nullptr; e->phys = 0; e->kind = 1;
        return true;
    }
    bool take(Memory *memory, unsigned long long cookie, unsigned long long *bytesOut, bool *mappedOut, void **kvaOut,
              unsigned long long *physOut, bool *sysmemOut = nullptr) {
        unsigned idx = 0;
        if (!unlink(memory, cookie, &idx)) return false;
        Entry &e = entries[idx];
        if (bytesOut) *bytesOut = e.bytes;
        if (mappedOut) *mappedOut = e.kind == 2 && e.kva && e.phys;
        if (kvaOut) *kvaOut = e.kva;
        if (physOut) *physOut = e.phys;
        if (sysmemOut) *sysmemOut = e.kind == 3;
        releaseSlot(idx);
        return true;
    }
    bool remove(Memory *memory, unsigned long long cookie) {
        unsigned idx = 0;
        if (!unlink(memory, cookie, &idx)) return false;
        releaseSlot(idx);
        return true;
    }
};
