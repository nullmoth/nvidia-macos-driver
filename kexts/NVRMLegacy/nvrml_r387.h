// nvrml_r387.h - what the 610-era requests of the userland driver become on NVIDIA's 387 resource manager.
//
// The 387 RM answers the same NvRm* calls, but not with the same rules: it does not name objects for the caller, it has
// no VRAM or virtual-memory class with the 610 parameter block, a channel needs a context DMA over its address space,
// and several controls have other sizes or numbers. This file holds those differences and nothing else. It calls the
// NvRm* exports directly and uses no IOKit, so tools/test_nvrml_r387.py runs it on the host against a model of the RM.
//
// The 387 layouts and the translation rules come from GreenMetal's nvrm_r387.h and libnvrm387, which run on a GTX 960
// (GM206) with this same web driver build:
//
//   Copyright (c) 2026 The GreenMetal authors
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
//   rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
//   permit persons to whom the Software is furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all copies or substantial portions of
//   the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
//   THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
//   CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
//   IN THE SOFTWARE.
//
// Not measured on a first-generation Maxwell (GM107/GM108) card yet.
//
// The includer provides NvU32/NvU64, the NvRm* prototypes, and nvrml_zalloc(size) / nvrml_zfree(ptr, size).
// Nothing here locks: one Nvrml387 belongs to one lock of its owner.

#pragma once
#include <stddef.h>
#include "nvrml_sleep.h"

// Status codes and constants of the RM interface. NVRMLegacy.cpp checks each against NVIDIA's headers when it compiles.
enum : NvU32 {
    N387_OK = 0, N387_ERR_DUPLICATE_NAME = 0x19, N387_ERR_RESOURCES = 0x1A, N387_ERR_ARGUMENT = 0x1F,
    N387_ERR_CLIENT = 0x23, N387_ERR_LIMIT = 0x2E, N387_ERR_HANDLE = 0x33, N387_ERR_PARENT = 0x36,
    N387_ERR_PARAM_STRUCT = 0x3A, N387_ERR_STATE = 0x40, N387_ERR_NO_MEMORY = 0x51, N387_ERR_NOT_SUPPORTED = 0x56,
};
enum : NvU32 {
    // NVOS32 allocation flags
    N387_HEAP_IGNORE_BANK = 0x1, N387_HEAP_FIXED = 0x10, N387_HEAP_ALIGN_FORCE = 0x100, N387_HEAP_NO_SCANOUT = 0x1000,
    N387_HEAP_HANDLE_PROVIDED = 0x4000, N387_HEAP_MAP_NOT_REQUIRED = 0x8000, N387_HEAP_VIRTUAL = 0x80000,
    N387_HEAP_ALLOC_SIZE = 2,
    // NVOS32 attributes
    N387_ATTR_PAGE_SIZE_MASK = 3u << 23, N387_ATTR_PAGE_SIZE_4KB = 1u << 23, N387_ATTR_LOCATION_MASK = 3u << 25,
    N387_ATTR_CONTIGUOUS = 2u << 27, N387_ATTR_COHERENCY_MASK = 7u << 29, N387_ATTR_COHERENCY_WC = 2u << 29,
    // NVOS46 (map into a GPU address space): access and snoop are the caller's, the rest is decided here
    N387_DMA_KEEP = 0x13, N387_DMA_KIND_VIRTUAL = 1u << 3, N387_DMA_FIXED = 1u << 15,
    // NVOS02: scattered system memory, write-combined. Cached pages read stale unless every GPU mapping snoops.
    N387_SYSMEM_WC = 0x2010,
    N387_CTXDMA_HASH_OFF = 1u << 29,
};

// NVOS32_PARAMETERS of the 387 RM for ALLOC_SIZE: two words after `flags` that later versions do not have, so
// everything from `attr` on sits 8 bytes further than in the 610 header.
struct N387HeapAlloc {
    NvU32 hRoot, hParent, function, hVASpace, ivcHeap, status;
    NvU64 total, free;
    NvU32 owner, hMemory, type, flags, r38, r3c;
    NvU32 attr, format, comprCovg, zcullCovg, partitionStride, width, height, r5c;
    NvU64 size, alignment, offset, limit, address, rangeBegin, rangeEnd;
    NvU32 attr2, ctagOffset;
    NvU32 tail[4];
};
static_assert(sizeof(N387HeapAlloc) == 0xB0 && offsetof(N387HeapAlloc, attr) == 0x40 && offsetof(N387HeapAlloc, size) == 0x60 &&
              offsetof(N387HeapAlloc, offset) == 0x70 && offsetof(N387HeapAlloc, attr2) == 0x98, "387 heap block");

extern "C" {
NvU32 NvRmVidHeapControl(void *pParams);   // copies 0xB0 bytes in and out
NvU32 NvRmAllocContextDma2(NvU32 hClient, NvU32 hDma, NvU32 hClass, NvU32 flags, NvU32 hMemory, NvU64 offset, NvU64 limit);
NvU32 NvRmBindContextDma(NvU32 hClient, NvU32 hChannel, NvU32 hCtxDma);
}

// The 610 parameter blocks the userland driver sends, as far as they are read here (checked in NVRMLegacy.cpp).
struct N610Mem {      // NV_MEMORY_ALLOCATION_PARAMS
    NvU32 owner, type, flags, width, height, pitch, attr, attr2, format, comprCovg, zcullCovg, pad2c;
    NvU64 rangeLo, rangeHi, size, alignment, offset, limit, address;
    NvU32 ctagOffset, hVASpace, internalflags, tag, numaNode, pad7c;
};
static_assert(sizeof(N610Mem) == 128, "610 memory block");
struct N610CtxDma { NvU32 hSubDevice, flags, hMemory, pad; NvU64 offset, limit; };
struct N610Channel { NvU32 hObjectError, hObjectBuffer; NvU64 gpFifoOffset; NvU32 gpFifoEntries, flags, hContextShare; };

enum NvrmlKind : unsigned char { kObjFree = 0, kObjTomb, kObjClient, kObjDevice, kObjSubdevice, kObjVaSpace, kObjVirt,
                                 kObjVram, kObjSysmem, kObjHostmem, kObjCtxDma, kObjChannel, kObjEngine };

struct NvrmlObj {
    NvU32 client, h, parent, cls;
    NvU32 device;              // the device it lives under
    NvU32 maps;                // kObjVirt: head of its mapping list (index + 1)
    unsigned char kind;
    bool inRm;                 // false: exists only here (address spaces and plain reservations)
    bool running;              // kObjChannel: scheduled, so it has to be idle before sleep
    bool reserved;             // kObjVirt: [va, va + size) was taken from the device's range allocator
    NvU64 va, size;
};

struct NvrmlChannel { NvU32 client, device, h; };

class Nvrml387 {
public:
    enum : NvU64 { kVaBase = 0x200000000ull, kVaEnd = 0x8000000000ull,   // above every shader window, inside 40 bits
                   kBigPage = 0x20000, kPage = 0x1000 };
    enum { kMaxObjs = 65536, kMaxSpaces = 16 };

    void destroy() {
        for (Space &s : fSpaces) dropSpace(s);
        if (fObjs) nvrml_zfree(fObjs, fObjCap * sizeof(NvrmlObj));
        if (fMaps) nvrml_zfree(fMaps, fMapCap * sizeof(Map));
        fObjs = nullptr; fMaps = nullptr; fObjCap = fObjUsed = fObjLive = fMapCap = fMapFree = 0;
    }

    // ------------------------------------------------------------------ object records
    NvrmlObj *find(NvU32 c, NvU32 h) {
        if (!fObjCap || !h) return nullptr;
        for (NvU32 i = hash(c, h), n = 0; n < fObjCap; i++, n++) {
            NvrmlObj &o = fObjs[i & (fObjCap - 1)];
            if (o.kind == kObjFree) return nullptr;
            if (o.kind != kObjTomb && o.client == c && o.h == h) return &o;
        }
        return nullptr;
    }
    // Room for one more record. Asked before the RM call, so an object the RM made is never left without a record.
    bool room() {
        if (fObjLive >= kMaxObjs) return false;
        if (fObjCap && (fObjUsed + 1) * 4 <= fObjCap * 3) return true;
        NvU32 cap = fObjCap ? fObjCap : 256;
        while ((fObjLive + 1) * 2 > cap) cap *= 2;
        NvrmlObj *n = (NvrmlObj *)nvrml_zalloc(cap * sizeof(NvrmlObj));
        if (!n) return false;
        NvrmlObj *old = fObjs; const NvU32 oldCap = fObjCap;
        fObjs = n; fObjCap = cap; fObjUsed = fObjLive = 0;
        for (NvU32 i = 0; i < oldCap; i++) if (old[i].kind > kObjTomb) *insert(old[i].client, old[i].h) = old[i];
        if (old) nvrml_zfree(old, oldCap * sizeof(NvrmlObj));
        return true;
    }
    NvrmlObj *record(NvU32 c, NvU32 h, NvU32 parent, NvU32 cls, NvrmlKind kind, bool inRm = true) {
        NvrmlObj *o = insert(c, h);
        *o = NvrmlObj{};
        o->client = c; o->h = h; o->parent = parent; o->cls = cls; o->kind = kind; o->inRm = inRm;
        o->device = kind == kObjDevice ? h : deviceOf(c, parent);
        return o;
    }
    // This RM refuses handle 0 instead of choosing one, and NvRmAlloc could not return its choice.
    NvU32 newHandle(NvU32 c) {
        do { fSeq = (fSeq + 1) & 0xFFFFFF; } while (!fSeq || find(c, 0xD5000000u | fSeq));
        return 0xD5000000u | fSeq;
    }
    NvU32 deviceOf(NvU32 c, NvU32 h) { NvrmlObj *o = find(c, h); return o ? o->device : 0; }
    // True when freeing h can only take h itself down.
    bool isLeaf(NvU32 c, NvU32 h) { NvrmlObj *o = find(c, h); return o && o->kind >= kObjVaSpace; }
    NvU32 count() const { return fObjLive; }

    // ------------------------------------------------------------------ allocation
    NvU32 allocRoot(NvU32 *h) {
        if (!room()) return N387_ERR_RESOURCES;
        *h = 0;
        NvU32 st = NvRmAllocRoot(h);
        if (st == N387_OK) record(*h, *h, 0, 0, kObjClient);
        return st;
    }

    // Everything but a root client. *h may be 0; `params` is the 610 block of the class (a full-sized kernel copy) or null.
    NvU32 alloc(NvU32 c, NvU32 parent, NvU32 *h, NvU32 cls, void *params) {
        if (!find(c, parent)) return N387_ERR_PARENT;
        if (*h && find(c, *h)) return N387_ERR_DUPLICATE_NAME;
        if (!room()) return N387_ERR_RESOURCES;
        const NvU32 n = *h ? *h : newHandle(c);
        const NvU32 st = allocAs(c, parent, n, cls, params);
        if (st == N387_OK) *h = n;
        return st;
    }

    NvU32 allocSysmem(NvU32 c, NvU32 device, NvU32 h, NvU64 *size) {
        const NvU64 bytes = pages(*size);
        if (!bytes) return N387_ERR_ARGUMENT;
        void *addr = nullptr; NvU64 limit = bytes - 1;
        NvU32 st = NvRmAllocMemory64(c, device, h, 0x003e, N387_SYSMEM_WC, &addr, &limit);
        if (st != N387_OK) return st;
        record(c, h, device, 0x003e, kObjSysmem)->size = *size = bytes;
        return st;
    }

    NvU32 allocVram(NvU32 c, NvU32 device, NvU32 h, N610Mem *p) {
        N387HeapAlloc v = {};
        v.hRoot = c; v.hParent = device; v.function = N387_HEAP_ALLOC_SIZE;
        v.owner = kNvrmlOwnerKept; v.hMemory = h; v.type = p->type;       // kept through system sleep
        v.flags = (p->flags & N387_HEAP_ALIGN_FORCE) | N387_HEAP_NO_SCANOUT | N387_HEAP_IGNORE_BANK | N387_HEAP_HANDLE_PROVIDED;
        // 4 KB pages: with 128 KB ones the RM refuses a mapping smaller than, or not aligned to, 128 KB, and the
        // userland driver makes those for small textures and heap slices.
        v.attr = (p->attr & ~(N387_ATTR_LOCATION_MASK | N387_ATTR_COHERENCY_MASK | N387_ATTR_PAGE_SIZE_MASK)) |
                 N387_ATTR_COHERENCY_WC | N387_ATTR_PAGE_SIZE_4KB;
        v.attr2 = p->attr2; v.format = p->format; v.comprCovg = p->comprCovg;
        v.size = pages(p->size); v.alignment = p->alignment;
        if (!v.size) return N387_ERR_ARGUMENT;
        NvU32 st = NvRmVidHeapControl(&v);
        if (st != N387_OK) return st;
        if (v.hMemory != h) { NvRmFree(c, device, v.hMemory); return N387_ERR_HANDLE; }
        p->attr = v.attr; p->attr2 = v.attr2; p->format = v.format;
        p->size = v.size; p->offset = v.offset; p->limit = v.offset + v.limit;
        record(c, h, device, 0x0040, kObjVram)->size = v.size;
        return N387_OK;
    }

    // A range of GPU addresses. Without a page kind it exists only here and is mapped through the device-wide context
    // DMA. With one (tiled textures, depth) the RM must own the reservation, because the kind belongs to it.
    NvU32 allocVirtual(NvU32 c, NvU32 device, NvU32 h, N610Mem *p) {
        Space *s = nullptr;
        NvU32 st = space(c, device, &s);
        if (st != N387_OK) return st;
        const NvU64 want = pages(p->size);
        if (!want || want > kVaEnd - kVaBase) return N387_ERR_ARGUMENT;
        NvU64 align = (p->flags & N387_HEAP_ALIGN_FORCE) ? p->alignment : 0;
        if (align & (align - 1)) return N387_ERR_ARGUMENT;
        if (align < kBigPage) align = kBigPage;
        const NvU64 fixed = (p->flags & N387_HEAP_FIXED) ? p->offset : 0;
        const NvU64 span = p->format ? (want + kBigPage - 1) & ~(NvU64)(kBigPage - 1) : want;
        NvU64 va = 0;
        if (!take(*s, span, align, fixed, &va)) return N387_ERR_NO_MEMORY;
        if (!p->format) {
            NvrmlObj *o = record(c, h, device, 0x50a0, kObjVirt, false);
            o->va = va; o->size = want; o->reserved = true;
            p->offset = va; p->size = want; p->limit = va + want - 1;
            return N387_OK;
        }
        // The range is chosen here and asked for by address, so the RM's own choice cannot land on a plain reservation.
        N387HeapAlloc v = {};
        st = heapVirtual(c, device, h, p, span, align, va, &v);
        if (st == N387_OK && (v.offset != va || v.size > span)) { NvRmFree(c, device, h); st = N387_ERR_LIMIT; }
        if (st != N387_OK) {
            give(*s, va, span);
            if (fixed) return st;
            // Refused by address: take what the RM offers, unless it overlaps something handed out here.
            st = heapVirtual(c, device, h, p, span, align, 0, &v);
            if (st != N387_OK) return st;
            va = v.offset;
            const bool ours = va < kVaEnd && va + v.size > kVaBase;
            NvU64 got = 0;
            if (va < (1ull << 32) || (ours && !take(*s, v.size, kPage, va, &got))) { NvRmFree(c, device, h); return N387_ERR_NO_MEMORY; }
            NvrmlObj *o = record(c, h, device, 0x50a0, kObjVirt);
            o->va = va; o->size = v.size; o->reserved = ours;
        } else {
            NvrmlObj *o = record(c, h, device, 0x50a0, kObjVirt);
            o->va = va; o->size = span; o->reserved = true;
        }
        p->attr = v.attr; p->attr2 = v.attr2; p->format = v.format; p->comprCovg = v.comprCovg; p->zcullCovg = v.zcullCovg;
        p->offset = va; p->size = v.size; p->limit = va + v.size - 1;
        return N387_OK;
    }

    // Copies another client's object in (or one of the caller's own). The caller has checked its right to the source.
    NvU32 dup(NvU32 c, NvU32 parent, NvU32 *h, NvU32 srcClient, NvU32 src, NvU32 flags, NvrmlKind kind, NvU64 size, NvU32 cls) {
        if (!find(c, parent)) return N387_ERR_PARENT;
        if (*h && find(c, *h)) return N387_ERR_DUPLICATE_NAME;
        if (!room()) return N387_ERR_RESOURCES;
        const NvU32 n = *h ? *h : newHandle(c);
        NvU32 st = NvRmDupObject(c, parent, n, srcClient, src, flags);
        if (st != N387_OK) return st;
        record(c, n, parent, cls, kind)->size = size;
        *h = n;
        return N387_OK;
    }

    // ------------------------------------------------------------------ free
    NvU32 free(NvU32 c, NvU32 parentHint, NvU32 h) {
        if (h == c) {
            for (Space &s : fSpaces) if (s.client == c) dropSpace(s);
            NvU32 st = NvRmFree(c, c, c);
            for (NvU32 i = 0; i < fObjCap; i++) if (fObjs[i].kind > kObjTomb && fObjs[i].client == c) erase(&fObjs[i]);
            return st;
        }
        NvrmlObj *o = find(c, h);
        if (!o) return N387_ERR_HANDLE;
        if (o->kind == kObjVirt) unmapAll(o);
        if (!o->inRm) { erase(o); return N387_OK; }
        const NvU32 parent = o->kind == kObjCtxDma ? c : o->parent ? o->parent : parentHint;
        const unsigned char kind = o->kind;
        if (kind == kObjDevice)      // its context DMA hangs off the client, so it does not go down with the device
            for (Space &s : fSpaces) if (s.client == c && s.device == h) { if (s.ctx) NvRmFree(c, c, s.ctx); s.ctx = 0; }
        NvU32 st = NvRmFree(c, parent, h);
        if (st != N387_OK) return st;
        erase(o);
        if (kind == kObjDevice) for (Space &s : fSpaces) if (s.client == c && s.device == h) dropSpace(s);
        if (kind == kObjDevice || kind == kObjSubdevice || kind == kObjChannel) dropOrphans(c);
        return st;
    }

    // ------------------------------------------------------------------ GPU mappings
    // `off` is relative to the reservation, as the 610 RM takes it; *gpuVa is the address the GPU uses.
    NvU32 mapDma(NvU32 c, NvU32 device, NvU32 hVirt, NvU32 hMem, NvU64 memOff, NvU64 len, NvU32 flags, NvU64 off, NvU64 *gpuVa) {
        NvrmlObj *v = find(c, hVirt);
        if (!v || v->kind != kObjVirt || v->device != device || !find(c, hMem)) return N387_ERR_HANDLE;
        if (!len || off > v->size || len > v->size - off) return N387_ERR_LIMIT;
        Space *s = nullptr;
        NvU32 st = space(c, device, &s);
        if (st != N387_OK) return st;
        const NvU32 slot = newMap();
        if (!slot) return N387_ERR_RESOURCES;
        const NvU32 dma = v->inRm ? hVirt : s->ctx;
        const NvU32 fl = (flags & (N387_DMA_KEEP | (v->inRm ? N387_DMA_KIND_VIRTUAL : 0))) | N387_DMA_FIXED;
        NvU64 va = v->va + off;
        st = NvRmMapMemoryDma(c, device, dma, hMem, memOff, len, fl, &va);
        if (st == N387_OK && va != v->va + off) { NvRmUnmapMemoryDma(c, device, dma, hMem, 0, va); st = N387_ERR_LIMIT; }
        if (st != N387_OK) { freeMap(slot); return st; }
        fMaps[slot - 1] = Map{ va, hMem, fl & ~(NvU32)N387_DMA_FIXED, v->maps };
        v->maps = slot;
        if (gpuVa) *gpuVa = va;
        return N387_OK;
    }
    // By the mapping's GPU address.
    NvU32 unmapDma(NvU32 c, NvU32 device, NvU32 hVirt, NvU64 gpuVa) {
        NvrmlObj *v = find(c, hVirt);
        if (!v || v->kind != kObjVirt || v->device != device) return N387_ERR_HANDLE;
        for (NvU32 *link = &v->maps; *link; link = &fMaps[*link - 1].next) {
            const NvU32 slot = *link; const Map m = fMaps[slot - 1];
            if (m.va != gpuVa) continue;
            *link = m.next; freeMap(slot);
            return NvRmUnmapMemoryDma(c, device, v->inRm ? hVirt : ctxOf(c, device), m.hMem, m.flags, m.va);
        }
        return N387_ERR_ARGUMENT;
    }

    // ------------------------------------------------------------------ controls that differ
    // One GR_GET_INFO value by its 610 index. The 387 RM answers on the subdevice, and numbers the entries used here 3
    // lower. Which numbering is in force is read off the SM version, whose major number is 3..6 on Kepler..Pascal.
    NvU32 grInfo(NvU32 c, NvU32 obj, NvU32 index610, NvU32 *data) {
        const NvU32 sub = subdeviceFor(c, obj);
        if (!sub) return N387_ERR_HANDLE;
        if (index610 < 0x0C || index610 > 0x20) return N387_ERR_NOT_SUPPORTED;
        if (fGrShift < 0) {
            NvU32 v = 0;
            if (rawGrInfo(c, sub, 0x0C - 3, &v) == N387_OK && smVersion(v)) fGrShift = 3;
            else if (rawGrInfo(c, sub, 0x0C, &v) == N387_OK && smVersion(v)) fGrShift = 0;
            else return N387_ERR_NOT_SUPPORTED;
        }
        return rawGrInfo(c, sub, index610 - (NvU32)fGrShift, data);
    }
    // The 387 RM has no GPC/TPC mask controls. The counts follow from the core count.
    NvU32 topology(NvU32 c, NvU32 obj, NvU32 *gpcs, NvU32 *tpcPerGpc, NvU32 *tpcs) {
        NvU32 sm = 0, cores = 0, perGpc = 0, smPerTpc = 0, st;
        if ((st = grInfo(c, obj, 0x0C, &sm)) || (st = grInfo(c, obj, 0x1D, &cores)) || (st = grInfo(c, obj, 0x17, &perGpc)) ||
            (st = grInfo(c, obj, 0x20, &smPerTpc))) return st;
        const NvU32 perSm = (sm >> 8) == 3 ? 192 : 128;
        if (!cores || !perGpc || perGpc > 32 || !smPerTpc || smPerTpc > 8) return N387_ERR_STATE;
        *tpcs = cores / perSm / smPerTpc; *tpcPerGpc = perGpc;
        *gpcs = (*tpcs + perGpc - 1) / perGpc;
        return (*gpcs && *gpcs <= 32) ? (NvU32)N387_OK : (NvU32)N387_ERR_STATE;
    }
    static NvU32 lowBits(NvU32 n) { return n >= 32 ? 0xFFFFFFFFu : (1u << n) - 1; }
    static NvU32 tpcsInGpc(NvU32 g, NvU32 gpcs, NvU32 perGpc, NvU32 tpcs) {
        return g >= gpcs ? 0 : g + 1 < gpcs ? perGpc : tpcs - perGpc * (gpcs - 1);
    }
    NvU32 schedule(NvU32 c, NvU32 channel, bool on) {     // the 387 block is the one enable byte
        unsigned char q[8] = { (unsigned char)(on ? 1 : 0) };
        const NvU32 st = NvRmControl(c, channel, 0xA06F0103, q, 1);
        NvrmlObj *o = st == N387_OK ? find(c, channel) : nullptr;
        if (o && o->kind == kObjChannel) o->running = on;
        return st;
    }
    // The running channels, up to `max` into `out` (may be null); returns how many there are.
    NvU32 runningChannels(NvrmlChannel *out, NvU32 max) const {
        NvU32 n = 0;
        for (NvU32 i = 0; i < fObjCap; i++) {
            const NvrmlObj &o = fObjs[i];
            if (o.kind != kObjChannel || !o.running) continue;
            if (out && n < max) out[n] = NvrmlChannel{ o.client, o.device, o.h };
            n++;
        }
        return n;
    }
    // 610 block: flags + 64 ASCII (some versions reserve 128 for UTF-16). 387: always flags + 128.
    NvU32 nameString(NvU32 c, NvU32 sub, void *p, NvU32 size) {
        if (size != 4 + 64 && size != 4 + 128) return N387_ERR_PARAM_STRUCT;
        NvU32 q[33] = {};
        q[0] = *(const NvU32 *)p;
        NvU32 st = NvRmControl(c, sub, 0x20800110, q, sizeof q);
        if (st != N387_OK) return st;
        unsigned char *d = (unsigned char *)p; const unsigned char *b = (const unsigned char *)q;
        for (NvU32 i = 4; i < size; i++) d[i] = b[i];
        d[4 + 63] = 0;
        return N387_OK;
    }

private:
    struct Map { NvU64 va; NvU32 hMem, flags, next; };
    struct Range { NvU64 base, end; };                                   // free: [base, end)
    struct Space { NvU32 client, device, virt, ctx; Range *r; NvU32 n, cap; };

    NvrmlObj *fObjs = nullptr; NvU32 fObjCap = 0, fObjUsed = 0, fObjLive = 0;   // used counts tombstones too
    Map *fMaps = nullptr; NvU32 fMapCap = 0, fMapFree = 0;
    Space fSpaces[kMaxSpaces] = {};
    NvU32 fSeq = 0; int fGrShift = -1;

    static NvU64 pages(NvU64 n) { return n > (1ull << 40) ? 0 : (n + kPage - 1) & ~(NvU64)(kPage - 1); }
    static NvU32 hash(NvU32 c, NvU32 h) { NvU32 x = c * 0x9E3779B1u ^ h * 0x85EBCA77u; x ^= x >> 15; x *= 0x2C1B3C6Du; return x ^ x >> 12; }
    static bool smVersion(NvU32 v) { return (v >> 8) >= 3 && (v >> 8) <= 6; }

    NvrmlObj *insert(NvU32 c, NvU32 h) {      // room() has made sure of a free slot
        for (NvU32 i = hash(c, h);; i++) {
            NvrmlObj &o = fObjs[i & (fObjCap - 1)];
            if (o.kind > kObjTomb) continue;
            if (o.kind == kObjFree) fObjUsed++;
            fObjLive++;
            return &o;
        }
    }
    void erase(NvrmlObj *o) {
        if (o->kind == kObjVirt) {
            for (NvU32 m = o->maps; m; ) { const NvU32 next = fMaps[m - 1].next; freeMap(m); m = next; }
            if (o->reserved)
                for (Space &s : fSpaces) if (s.r && s.client == o->client && s.device == o->device) give(s, o->va, o->size);
        }
        *o = NvrmlObj{}; o->kind = kObjTomb; fObjLive--;
        // A tombstone is only needed while the slot after it is taken.
        NvU32 i = (NvU32)(o - fObjs);
        if (fObjs[(i + 1) & (fObjCap - 1)].kind != kObjFree) return;
        for (; fObjs[i].kind == kObjTomb; i = (i - 1) & (fObjCap - 1)) { fObjs[i].kind = kObjFree; fObjUsed--; }
    }
    // The RM frees children with their parent; their records follow. The freed parent's own record is already gone.
    void dropOrphans(NvU32 c) {
        for (bool more = true; more; ) {
            more = false;
            for (NvU32 i = 0; i < fObjCap; i++) {
                NvrmlObj &o = fObjs[i];
                if (o.kind <= kObjClient || o.client != c || find(c, o.parent)) continue;
                erase(&o); more = true;
            }
        }
    }
    void unmapAll(NvrmlObj *o) {
        const NvU32 dma = o->inRm ? o->h : ctxOf(o->client, o->device);
        while (const NvU32 m = o->maps) {
            const Map g = fMaps[m - 1];
            if (dma) NvRmUnmapMemoryDma(o->client, o->device, dma, g.hMem, g.flags, g.va);
            o->maps = g.next; freeMap(m);
        }
    }

    NvU32 newMap() {
        if (!fMapFree) {
            const NvU32 cap = fMapCap ? fMapCap * 2 : 256;
            if (cap > 4 * kMaxObjs) return 0;
            Map *n = (Map *)nvrml_zalloc(cap * sizeof(Map));
            if (!n) return 0;
            for (NvU32 i = 0; i < fMapCap; i++) n[i] = fMaps[i];
            for (NvU32 i = cap; i > fMapCap; i--) { n[i - 1].next = fMapFree; fMapFree = i; }
            if (fMaps) nvrml_zfree(fMaps, fMapCap * sizeof(Map));
            fMaps = n; fMapCap = cap;
        }
        const NvU32 s = fMapFree; fMapFree = fMaps[s - 1].next;
        return s;
    }
    void freeMap(NvU32 s) { fMaps[s - 1] = Map{ 0, 0, 0, fMapFree }; fMapFree = s; }

    // ------------------------------------------------------------------ a device's GPU address space
    NvU32 ctxOf(NvU32 c, NvU32 d) { for (Space &s : fSpaces) if (s.r && s.client == c && s.device == d) return s.ctx; return 0; }
    void dropSpace(Space &s) { if (s.r) nvrml_zfree(s.r, s.cap * sizeof(Range)); s = Space{}; }
    // The device's default address space: one virtual object over all of it, and the context DMA that maps and channels name.
    NvU32 space(NvU32 c, NvU32 device, Space **out) {
        Space *slot = nullptr;
        for (Space &s : fSpaces) {
            if (s.r && s.client == c && s.device == device) { *out = &s; return N387_OK; }
            if (!s.r && !slot) slot = &s;
        }
        if (!device || !slot) return device ? N387_ERR_RESOURCES : N387_ERR_PARENT;
        const NvU32 hv = newHandle(c), hc = newHandle(c);
        void *addr = nullptr; NvU64 limit = kVaEnd - 1;
        NvU32 st = NvRmAllocMemory64(c, device, hv, 0x0070, N387_SYSMEM_WC, &addr, &limit);
        if (st != N387_OK) return st;
        st = NvRmAllocContextDma2(c, hc, 0x0002, N387_CTXDMA_HASH_OFF, hv, 0, limit);
        if (st != N387_OK) { NvRmFree(c, device, hv); return st; }
        Range *r = (Range *)nvrml_zalloc(64 * sizeof(Range));
        if (!r) { NvRmFree(c, c, hc); NvRmFree(c, device, hv); return N387_ERR_NO_MEMORY; }
        r[0] = Range{ kVaBase, limit < kVaEnd ? limit + 1 : (NvU64)kVaEnd };
        *slot = Space{ c, device, hv, hc, r, 1, 64 };
        *out = slot;
        return N387_OK;
    }
    bool spare(Space &s) {
        if (s.n < s.cap) return true;
        Range *r = (Range *)nvrml_zalloc(2 * s.cap * sizeof(Range));
        if (!r) return false;
        for (NvU32 i = 0; i < s.n; i++) r[i] = s.r[i];
        nvrml_zfree(s.r, s.cap * sizeof(Range));
        s.r = r; s.cap *= 2;
        return true;
    }
    bool take(Space &s, NvU64 size, NvU64 align, NvU64 fixed, NvU64 *out) {
        size = pages(size);
        if (!size || (fixed & (align - 1)) || !spare(s)) return false;
        for (NvU32 i = 0; i < s.n; i++) {
            const Range f = s.r[i];
            const NvU64 a = fixed ? fixed : (f.base + align - 1) & ~(align - 1);
            if (a < f.base || a >= f.end || size > f.end - a) continue;
            const bool before = a > f.base, after = a + size < f.end;
            if (before && after) {
                for (NvU32 k = s.n++; k > i + 1; k--) s.r[k] = s.r[k - 1];
                s.r[i].end = a; s.r[i + 1] = Range{ a + size, f.end };
            } else if (before) s.r[i].end = a;
            else if (after) s.r[i].base = a + size;
            else { s.n--; for (NvU32 k = i; k < s.n; k++) s.r[k] = s.r[k + 1]; }
            *out = a;
            return true;
        }
        return false;
    }
    void give(Space &s, NvU64 base, NvU64 size) {
        const NvU64 end = base + pages(size);
        NvU32 i = 0;
        while (i < s.n && s.r[i].base < base) i++;
        const bool left = i && s.r[i - 1].end == base, right = i < s.n && s.r[i].base == end;
        if (left && right) { s.r[i - 1].end = s.r[i].end; s.n--; for (NvU32 k = i; k < s.n; k++) s.r[k] = s.r[k + 1]; }
        else if (left) s.r[i - 1].end = end;
        else if (right) s.r[i].base = base;
        else if (spare(s)) { for (NvU32 k = s.n++; k > i; k--) s.r[k] = s.r[k - 1]; s.r[i] = Range{ base, end }; }
        // without room for the entry the range stays unused, which costs addresses and nothing else
    }
    NvU32 heapVirtual(NvU32 c, NvU32 device, NvU32 h, const N610Mem *p, NvU64 size, NvU64 align, NvU64 at, N387HeapAlloc *v) {
        *v = N387HeapAlloc{};
        v->hRoot = c; v->hParent = device; v->function = N387_HEAP_ALLOC_SIZE;
        v->owner = 0x4e4d4c47; v->hMemory = h; v->type = p->type;
        v->flags = N387_HEAP_VIRTUAL | N387_HEAP_MAP_NOT_REQUIRED | N387_HEAP_NO_SCANOUT | N387_HEAP_IGNORE_BANK |
                   N387_HEAP_HANDLE_PROVIDED | N387_HEAP_ALIGN_FORCE | (at ? (NvU32)N387_HEAP_FIXED : 0u);
        v->attr = p->attr; v->attr2 = p->attr2; v->format = p->format; v->comprCovg = p->comprCovg;
        v->width = p->width; v->height = p->height; v->ctagOffset = p->ctagOffset;
        v->size = size; v->alignment = align; v->offset = at;
        NvU32 st = NvRmVidHeapControl(v);
        if (st == N387_OK && v->hMemory != h) { NvRmFree(c, device, v->hMemory); return N387_ERR_HANDLE; }
        return st;
    }

    // ------------------------------------------------------------------ classes
    NvU32 allocAs(NvU32 c, NvU32 parent, NvU32 h, NvU32 cls, void *params) {
        const NvU32 device = deviceOf(c, parent);
        NvU32 q[64] = {};                        // this RM takes no size, so a block is always larger than it can read
        NvU32 st;
        switch (cls) {
        case 0x0080: {                           // device: which GPU, and whose address space. The RM manages the rest.
            if (params) { q[0] = ((NvU32 *)params)[0]; q[1] = ((NvU32 *)params)[1]; }
            st = NvRmAlloc(c, parent, h, cls, q);
            if (st == N387_OK) record(c, h, parent, cls, kObjDevice);
            return st;
        }
        case 0x2080:
            if (params) q[0] = *(NvU32 *)params;
            st = NvRmAlloc(c, parent, h, cls, q);
            if (st == N387_OK) record(c, h, parent, cls, kObjSubdevice);
            return st;
        case 0x90f1:                             // channels run in the device's default address space; this only names it
            if (!device) return N387_ERR_PARENT;
            record(c, h, parent, cls, kObjVaSpace, false);
            return N387_OK;
        case 0x0002: {
            const N610CtxDma *p = (const N610CtxDma *)params;
            if (!p || !find(c, p->hMemory)) return N387_ERR_ARGUMENT;
            st = NvRmAllocContextDma2(c, h, cls, p->flags, p->hMemory, p->offset, p->limit);
            if (st == N387_OK) record(c, h, c, cls, kObjCtxDma);      // its parent is the client
            return st;
        }
        case 0x003e: {
            N610Mem *p = (N610Mem *)params;
            if (!p || !device) return p ? N387_ERR_PARENT : N387_ERR_ARGUMENT;
            st = allocSysmem(c, device, h, &p->size);
            if (st == N387_OK) { p->offset = 0; p->limit = p->size - 1; }
            return st;
        }
        case 0x0040: case 0x50a0:
            if (!params || !device) return params ? N387_ERR_PARENT : N387_ERR_ARGUMENT;
            return cls == 0x0040 ? allocVram(c, device, h, (N610Mem *)params) : allocVirtual(c, device, h, (N610Mem *)params);
        case 0xa06f: case 0xa16f: case 0xb06f: case 0xc06f: {
            const N610Channel *p = (const N610Channel *)params;
            Space *s = nullptr;
            if (!p) return N387_ERR_ARGUMENT;
            if (p->hContextShare) return N387_ERR_NOT_SUPPORTED;
            if ((st = space(c, device, &s)) != N387_OK) return st;
            q[0] = p->hObjectError; q[1] = s->ctx;
            q[2] = (NvU32)p->gpFifoOffset; q[3] = (NvU32)(p->gpFifoOffset >> 32);
            q[4] = p->gpFifoEntries; q[5] = p->flags;
            if ((st = NvRmAlloc(c, parent, h, cls, q)) != N387_OK) return st;
            if ((st = NvRmBindContextDma(c, h, s->ctx)) != N387_OK) { NvRmFree(c, parent, h); return st; }
            record(c, h, parent, cls, kObjChannel);
            return N387_OK;
        }
        case 0xa0b5: case 0xb0b5: case 0xc0b5: case 0xc1b5:
            st = allocCopy(c, parent, h, cls, (const NvU32 *)params);
            if (st == N387_OK) record(c, h, parent, cls, kObjEngine);
            return st;
        case 0x902d: case 0xa040: case 0xa140:
        case 0xa097: case 0xa197: case 0xb097: case 0xb197: case 0xc097: case 0xc197:
        case 0xa0c0: case 0xa1c0: case 0xb0c0: case 0xb1c0: case 0xc0c0: case 0xc1c0:
            st = NvRmAlloc(c, parent, h, cls, nullptr);
            if (st == N387_OK) record(c, h, parent, cls, kObjEngine);
            return st;
        }
        return N387_ERR_NOT_SUPPORTED;
    }
    // A graphics channel only takes the copy engine that shares its runlist, and its number differs between chips.
    // No parameters first, then the one the caller named, then the rest. {0, n} = version 0, engine instance n.
    NvU32 allocCopy(NvU32 c, NvU32 parent, NvU32 h, NvU32 cls, const NvU32 *p) {
        const NvU32 first = NvRmAlloc(c, parent, h, cls, nullptr);
        if (first == N387_OK) return first;
        NvU32 named = ~0u;
        if (p && p[0] == 1 && p[1] >= 9 && p[1] < 12) named = p[1] - 9;       // version 1: engine type, COPY0 = 9
        else if (p && p[0] == 0 && p[1] < 3) named = p[1];
        const NvU32 order[4] = { named, 2, 1, 0 };
        for (NvU32 i = 0; i < 4; i++) {
            if (order[i] == ~0u || (i && order[i] == named)) continue;
            NvU32 q[16] = { 0, order[i] };
            if (NvRmAlloc(c, parent, h, cls, q) == N387_OK) return N387_OK;
        }
        return first;
    }

    NvU32 subdeviceFor(NvU32 c, NvU32 h) {
        NvrmlObj *o = find(c, h);
        if (!o || o->kind == kObjSubdevice) return o ? h : 0;
        for (NvU32 i = 0; i < fObjCap; i++)
            if (fObjs[i].kind == kObjSubdevice && fObjs[i].client == c && fObjs[i].parent == h) return fObjs[i].h;
        return 0;
    }
    static NvU32 rawGrInfo(NvU32 c, NvU32 sub, NvU32 index, NvU32 *data) {
        NvU32 e[2] = { index, 0 };
        struct { NvU32 n, pad; void *list; } q = { 1, 0, e };
        NvU32 st = NvRmControl(c, sub, 0x20801201, &q, sizeof q);
        if (st == N387_OK) *data = e[1];
        return st;
    }
};
