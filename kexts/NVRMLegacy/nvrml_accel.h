// nvrml_accel.h - what NVAccel asks of the card, served by the bridge on the 387 resource manager.
//
// On an RTX card NVAccel gets VRAM, GPU addresses and surface sharing from NullMoth's framebuffer and NVRM. A
// Kepler/Maxwell/Pascal card has neither (and a laptop's second GPU has no framebuffer at all), so the bridge answers the
// same calls through a resource-manager client of its own.
//
// A surface reaches an app like this: NVAccel names the VRAM and the app's RM client, a grant for exactly that pair is
// noted, and the app's next RM_DUP_OBJECT of it is let through once. The 387 RM has no share policy that could hold
// this, so without a grant a connection may only copy objects of its own clients.
//
// No IOKit in here (tools/test_nvrml_r387.py runs it on the host). The includer provides, besides nvrml_r387.h's needs:
//   nvrml_phys(kva)                              physical address behind a kernel address, 0 if none
//   nvrml_copy_out(pages, count, src, length)    copies length bytes to 4 KB physical pages
//   NVRML_ALOG(fmt, ...)
// The owner locks around every call.

#pragma once
#include "nvrml_r387.h"
#include "../NVRM/nvrm_vram_abi.h"
#include "../NVRM/nvrm_gpuva_abi.h"
#ifndef NVRM_SS_KERNEL_ABI
#define NVRM_SS_KERNEL_ABI 1
#endif
#include "../NVRM/nvrm_surfshare_abi.h"

class NvrmlAccel {
public:
    // Every surface is mapped through BAR1, which is 256 MB on these cards. The rest is for the RM and the apps.
    enum : NvU64 { kBar1Budget = 160ull << 20, kGranule = 0x10000 };
    enum { kGrants = 64 };

    // The card on PCI bus `bus`. Tried again on the next request after a failure.
    bool ready(NvU32 bus) {
        if (fSub) return true;
        NvU32 c = 0, ids[32], st = fRm.allocRoot(&c);
        if (st != N387_OK) return failed("client", st);
        for (NvU32 &i : ids) i = ~0u;
        st = NvRmControl(c, c, 0x201, ids, sizeof ids);        // GPU_GET_ATTACHED_IDS
        NvU32 id = ~0u;
        for (NvU32 i : ids) if (st == N387_OK && i != ~0u && (id == ~0u || ((i >> 8) & 0xFF) == bus)) id = i;
        struct { NvU32 gpuId, gpuFlags, device, subdevice; NvU64 name; NvU32 sli, board, gpu, numa; } info = {};
        info.gpuId = id;
        if (st == N387_OK) st = id == ~0u ? (NvU32)N387_ERR_STATE : NvRmControl(c, c, 0x202, &info, sizeof info);   // GPU_GET_ID_INFO
        NvU32 dev = 0, sub = 0;
        NvU32 dp[14] = { info.device, c };
        if (st == N387_OK) st = fRm.alloc(c, c, &dev, 0x0080, dp);
        if (st == N387_OK) st = fRm.alloc(c, dev, &sub, 0x2080, &info.subdevice);
        if (st != N387_OK) { fRm.free(c, c, c); return failed("device", st); }
        fClient = c; fDevice = dev; fSub = sub; fGpuId = id;
        NVRML_ALOG("accelerator client up on GPU 0x%x", id);
        return true;
    }
    NvU32 gpuId() const { return fSub ? fGpuId : 0; }
    NvU32 client() const { return fClient; }
    NvU32 device() const { return fDevice; }

    void stop() {
        while (fVram) { Vram *v = fVram; fVram = v->next; NvRmUnmapMemory(fClient, fDevice, v->h, v->kva, 0); nvrml_zfree(v, sizeof *v); }
        if (fClient) fRm.free(fClient, fClient, fClient);
        fRm.destroy();
        fMark = nullptr;
        fClient = fDevice = fSub = 0; fMapped = 0;
    }

    // ------------------------------------------------------------------ VRAM
    bool allocVram(struct NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION || !r->size || r->size > kBar1Budget) return false;
        const NvU64 want = (r->size + kGranule - 1) & ~(NvU64)(kGranule - 1);
        r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->mappedTotal = fMapped;
        if (fMapped + want > kBar1Budget) return refused("BAR1 budget spent", want, 0);
        Vram *v = (Vram *)nvrml_zalloc(sizeof(Vram));
        if (!v) return false;
        // One contiguous run: NVAccel keeps a single physical address per surface.
        N610Mem p = {};
        p.flags = N387_HEAP_ALIGN_FORCE; p.alignment = kPage; p.size = want;
        p.attr = 4u /* 32 bits */ | 2u << 8 /* A8R8G8B8 */ | N387_ATTR_CONTIGUOUS;
        if (!fRm.room()) { nvrml_zfree(v, sizeof *v); return refused("records", want, N387_ERR_RESOURCES); }
        v->h = fRm.newHandle(fClient);
        NvU32 st = fRm.allocVram(fClient, fDevice, v->h, &p);
        if (st != N387_OK) { nvrml_zfree(v, sizeof *v); return refused("VRAM", want, st); }
        void *kva = nullptr;
        st = NvRmMapMemory(fClient, fDevice, v->h, 0, want, &kva, 0);
        const NvU64 phys = st == N387_OK ? contiguous(kva, want) : 0;
        if (!phys || !answers(kva)) {
            if (st == N387_OK) NvRmUnmapMemory(fClient, fDevice, v->h, kva, 0);
            fRm.free(fClient, fDevice, v->h);
            nvrml_zfree(v, sizeof *v);
            return refused(st != N387_OK ? "BAR1 map" : phys ? "VRAM does not read back" : "no contiguous mapping", want, st);
        }
        v->kva = kva; v->size = want; v->cookie = ++fCookie; v->next = fVram; fVram = v;
        fMapped += want;
        r->handle = v; r->kva = kva; r->phys = phys; r->actualSize = want; r->mappedTotal = fMapped; r->allocationCookie = v->cookie;
        return true;
    }
    bool freeVram(struct NVRMVramRequest *r) {
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return false;
        for (Vram **l = &fVram; *l; l = &(*l)->next) {
            Vram *v = *l;
            if (v != r->handle || v->cookie != r->allocationCookie) continue;
            *l = v->next;
            for (Grant &g : fGrant) if (g.h == v->h) g = Grant{};
            NvRmUnmapMemory(fClient, fDevice, v->h, v->kva, 0);
            fRm.free(fClient, fDevice, v->h);          // an app that copied it keeps the memory alive in the RM
            fMapped -= v->size;
            nvrml_zfree(v, sizeof *v);
            r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->allocationCookie = 0;
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------ system sleep
    // A pattern in a surface like any other, written before sleep. Reading it back after waking shows whether the RM kept
    // the card's memory. A new pattern each time, so what an earlier sleep left there cannot pass.
    bool markMemory() {
        if (!fMark) {
            struct NVRMVramRequest r = {};
            r.version = NVRM_VRAM_ABI_VERSION; r.size = kGranule;
            if (!allocVram(&r)) return false;
            fMark = (volatile NvU32 *)r.kva;
        }
        fMarkSeed += 0x9E3779B9u;
        for (NvU32 i = 0; i < kGranule / 4; i++) fMark[i] = fMarkSeed ^ (i * 0x01000193u);
        __sync_synchronize();
        return memoryKept();
    }
    bool memoryKept() const {
        if (!fMark) return false;
        for (NvU32 i = 0; i < kGranule / 4; i++) if (fMark[i] != (fMarkSeed ^ (i * 0x01000193u))) return false;
        return true;
    }

    // ------------------------------------------------------------------ handles and GPU addresses
    bool handles(struct NVRMRmHandles *r) {
        if (!r || r->version != NVRM_GPUVA_ABI_VERSION) return false;
        r->kapiDevice = this; r->hClient = fClient; r->hDevice = fDevice; r->hSubDevice = fSub;
        return true;
    }
    bool vaAlloc(struct NVRMGpuVaRequest *r) {
        if (!mine(r)) return false;
        r->hVirt = 0; r->gpuva = 0; r->hClient = fClient; r->hDevice = fDevice;
        N610Mem p = {};
        p.size = r->size;
        if (r->align && !(r->align & (r->align - 1)) && r->align <= (1ull << 30)) { p.flags = N387_HEAP_ALIGN_FORCE; p.alignment = r->align; }
        NvU32 h = 0;
        r->status = (int)fRm.alloc(fClient, fDevice, &h, 0x50a0, &p);
        if (r->status) return false;
        r->hVirt = h; r->gpuva = p.offset;
        return true;
    }
    bool vaMap(struct NVRMGpuVaRequest *r) {
        if (!mine(r)) return false;
        const Vram *v = vram(r->kapiMemory);
        if (!v || r->size > v->size) { r->status = N387_ERR_ARGUMENT; return false; }
        NvU64 va = 0;
        r->status = (int)fRm.mapDma(fClient, fDevice, r->hVirt, v->h, 0, (r->size + kPage - 1) & ~(NvU64)(kPage - 1), 0, 0, &va);
        if (r->status) return false;
        r->hMemory = v->h; r->gpuva = va;
        return true;
    }
    bool vaFree(struct NVRMGpuVaRequest *r) {
        if (!mine(r)) return false;
        NvrmlObj *o = fRm.find(fClient, r->hVirt);
        if (!o || o->kind != kObjVirt) { r->status = N387_ERR_HANDLE; return false; }
        if (r->flags & NVRM_GPUVA_FLAG_UNMAP_ONLY) r->status = (int)fRm.unmapDma(fClient, fDevice, r->hVirt, o->va);
        else r->status = (int)fRm.free(fClient, fDevice, r->hVirt);
        return !r->status;
    }

    // ------------------------------------------------------------------ surface sharing
    void share(struct NVRMSurfShareRm *r) {
        if (!r) return;
        r->hClient = r->hObject = 0;
        if (r->version != NVRM_SS_RM_VERSION || r->op != NVRM_SS_RM_SHARE_KAPI) { r->status = NVRM_SS_BAD_VERSION; return; }
        if (r->kapiDevice != this || !r->target) { r->status = NVRM_SS_OFF; return; }
        const Vram *v = vram(r->kapiMemory);
        if (!v) { r->status = NVRM_SS_NO_VRAM; return; }
        fGrant[fNextGrant++ % kGrants] = Grant{ r->target, v->h };
        r->hClient = fClient; r->hObject = v->h; r->status = 0;
    }
    // RM_DUP_OBJECT of a surface into `into`, a client of the asking connection, whose objects are `rm`.
    NvU32 dupGranted(Nvrml387 &rm, NvU32 into, NvU32 parent, NvU32 *h, NvU32 hMem, NvU32 flags) {
        for (Grant &g : fGrant) {
            if (!g.h || g.target != into || g.h != hMem) continue;
            g = Grant{};
            const NvrmlObj *o = fRm.find(fClient, hMem);
            return o ? rm.dup(into, parent, h, fClient, hMem, flags, kObjVram, o->size, o->cls) : (NvU32)N387_ERR_HANDLE;
        }
        return N387_ERR_CLIENT;
    }
    // Client numbers are used again by the RM, so an unused grant must not outlive the client it names.
    void forget(NvU32 target) { for (Grant &g : fGrant) if (g.target == target) g = Grant{}; }

    // The surface's bytes back to system memory, by the CPU through BAR1.
    void pageOff(struct NVRMSurfPageoff *p) {
        if (!p) return;
        if (p->version != NVRM_SS_RM_VERSION) { p->status = NVRM_SS_BAD_VERSION; return; }
        const Vram *v = p->kapiDevice == this ? vram(p->kapiMemory) : nullptr;
        if (!v) { p->status = NVRM_SS_NO_VRAM; return; }
        if (!p->pages || !p->length || p->length > v->size || p->pageCount < (p->length + kPage - 1) / kPage) { p->status = NVRM_SS_TOO_SMALL; return; }
        p->status = nvrml_copy_out(p->pages, p->pageCount, v->kva, p->length) ? 0 : NVRM_SS_OFF;
    }

private:
    enum : NvU64 { kPage = Nvrml387::kPage };
    struct Vram { Vram *next; void *kva; NvU64 size, cookie; NvU32 h; };
    struct Grant { NvU32 target, h; };

    Nvrml387 fRm;
    NvU32 fClient = 0, fDevice = 0, fSub = 0, fGpuId = 0;
    Vram *fVram = nullptr;
    NvU64 fMapped = 0, fCookie = 0;
    Grant fGrant[kGrants] = {};
    volatile NvU32 *fMark = nullptr;
    NvU32 fMarkSeed = 0;
    NvU32 fNextGrant = 0, fRefused = 0, fFailed = 0;

    const Vram *vram(const void *h) const { for (const Vram *v = fVram; v; v = v->next) if (v == h) return v; return nullptr; }
    bool mine(struct NVRMGpuVaRequest *r) const {
        if (!r || r->version != NVRM_GPUVA_ABI_VERSION) return false;
        r->status = r->kapiDevice == this && (r->size || r->hVirt) ? 0 : (int)N387_ERR_ARGUMENT;
        return !r->status;
    }
    static NvU64 contiguous(void *kva, NvU64 size) {
        const NvU64 first = nvrml_phys(kva);
        for (NvU64 o = kPage; first && o < size; o += kPage) if (nvrml_phys((char *)kva + o) != first + o) return 0;
        return first;
    }
    // A window that is not decoding reads as all ones; a surface there would be a black or white screen with no error.
    static bool answers(void *kva) {
        volatile NvU32 *p = (volatile NvU32 *)kva;
        const NvU32 was = p[0];
        p[0] = 0x5AA5C33Cu; __sync_synchronize();
        const bool ok = p[0] == 0x5AA5C33Cu;
        p[0] = was;
        return ok;
    }
    bool refused(const char *why, NvU64 bytes, NvU32 st) {
        if (fRefused++ < 8 || !(fRefused & 255))
            NVRML_ALOG("surface memory refused (#%u, %llu bytes): %s, status 0x%x, %llu MB mapped", fRefused, (unsigned long long)bytes, why, st,
                       (unsigned long long)(fMapped >> 20));
        return false;
    }
    bool failed(const char *what, NvU32 st) {
        if (fFailed++ < 8) NVRML_ALOG("accelerator %s refused by the RM: 0x%x", what, st);
        return false;
    }
};
