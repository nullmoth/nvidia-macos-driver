// NVRMLegacy: runs the NullMoth Vulkan/Metal stack on GeForce cards that the open NVIDIA kernel driver does not
// support (Kepler, Maxwell, Pascal), on top of NVIDIA's own Resource Manager from the 387.10.10.10.40.140 web driver.
//
// NVDAResmanWeb.kext exports the RM API to other kexts (NvRmAlloc, NvRmControl, NvRmMapMemory, ...). Each export is a
// thin wrapper that fills the classic NVOS parameter block and calls the RM dispatcher with the same function numbers
// the Linux escapes use, so the requests our userland driver already sends map onto them one to one.
//
// This kext gives userland the same connection contract as NVRM.kext (selectors 0-3 and 6, escape payloads,
// clientMemoryForType for mappings), so the userland driver needs no second transport.
//
// Security: the RM trusts every pointer a kernel caller hands it. Userland pointers therefore never reach it:
//   - controls and object classes are allow-listed, and only pointer-free parameter blocks pass through;
//   - the few requests that carry pointers (V1 list controls, host memory import) are rebuilt here with kernel buffers;
//   - each connection may only use RM clients it created itself;
//   - CPU mappings are made into the caller's task here and torn down here (redirected, then unmapped) before the
//     RM mapping or the memory object behind them is released, so no user mapping outlives its pages.

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <pexpert/pexpert.h>
#include "nvrml_policy.h"

extern "C" {
#include "nvtypes.h"
#include "nvos.h"
#include "nvstatus.h"
#include "nv_escape.h"
#include "nv-ioctl.h"
#include "nv-unix-nvos-params-wrappers.h"
#include "class/cl0000.h"
#include "class/cl0080.h"
#include "class/cl2080.h"
#include "class/cl0071.h"
#include "alloc/alloc_channel.h"
#include "ctrl/ctrl0000/ctrl0000gpu.h"
#include "ctrl/ctrl0080/ctrl0080gpu.h"
#include "ctrl/ctrl0080/ctrl0080gr.h"
#include "ctrl/ctrl2080/ctrl2080fb.h"
#include "ctrl/ctrl2080/ctrl2080gpu.h"
#include "ctrl/ctrl2080/ctrl2080gr.h"
#include "ctrl/ctrl2080/ctrl2080mc.h"
#include "ctrl/ctrl2080/ctrl2080perf.h"
#include "ctrl/ctrl2080/ctrl2080tmr.h"
#include "ctrl/ctrl0080/ctrl0080fifo.h"
#include "ctrl/ctrl906f.h"
#include "ctrl/ctrla06f.h"

// The exports of com.nvidia.web.NVDAResmanWeb (387.10.10.10.40.140). Argument order read from each wrapper's
// prologue, where it stores its arguments into the NVOS block it passes to the dispatcher.
NvU32 NvRmAllocRoot(NvU32 *phClient);
NvU32 NvRmAlloc(NvU32 hClient, NvU32 hParent, NvU32 hObject, NvU32 hClass, void *pAllocParms);
NvU32 NvRmAllocMemory64(NvU32 hClient, NvU32 hParent, NvU32 hMemory, NvU32 hClass, NvU32 flags,
                        void **ppAddress, NvU64 *pLimit);
NvU32 NvRmFree(NvU32 hClient, NvU32 hParent, NvU32 hObject);
NvU32 NvRmControl(NvU32 hClient, NvU32 hObject, NvU32 cmd, void *pParams, NvU32 paramsSize);
NvU32 NvRmMapMemory(NvU32 hClient, NvU32 hDevice, NvU32 hMemory, NvU64 offset, NvU64 length,
                    void **ppLinearAddress, NvU32 flags);
NvU32 NvRmUnmapMemory(NvU32 hClient, NvU32 hDevice, NvU32 hMemory, void *pLinearAddress, NvU32 flags);
NvU32 NvRmMapMemoryDma(NvU32 hClient, NvU32 hDevice, NvU32 hDma, NvU32 hMemory, NvU64 offset, NvU64 length,
                       NvU32 flags, NvU64 *pDmaOffset);
NvU32 NvRmUnmapMemoryDma(NvU32 hClient, NvU32 hDevice, NvU32 hDma, NvU32 hMemory, NvU32 flags, NvU64 dmaOffset);
NvU32 NvRmDupObject(NvU32 hClient, NvU32 hParent, NvU32 hObjectDest, NvU32 hClientSrc, NvU32 hObjectSrc,
                    NvU32 flags);
NvU32 NvRmIsInitialized(void);

extern struct pmap *kernel_pmap;
ppnum_t pmap_find_phys(struct pmap *map, addr64_t va);
}

#define LOG(fmt, ...) IOLog("NVRMLegacy: " fmt "\n", ##__VA_ARGS__)

static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_PRIVILEGED_CHANNEL) == kNvrmlChanPrivileged, "nvrml_policy.h flag bit");
static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_CHANNEL_DENY_PHYSICAL_MODE_CE) == kNvrmlChanDenyPhysCE, "nvrml_policy.h flag bit");
// boot-arg nvrmlchan: channels for accounts other than root and the window server (nvrml_channel_admit). Read once at start.
static uint32_t gChanValve = 0;

// Connection types, as the userland driver opens them: 0 = control node, 1 = device node.
enum { kTypeCtl = 0, kTypeDev = 1 };
enum { kMaxClients = 16, kMaxMaps = 512, kMaxRanges = 64, kMaxHostMem = 256 };
// The connection, mapping and import tables are shared by every process. Without a reserve one ordinary process could
// fill each of them and leave the window server unable to open a connection or map anything. Callers with uid >= 500
// may use at most three quarters of each table, and one such process at most kConnsPerPid connections; system
// accounts (root, _windowserver) may use all of it. The same split NVRM.kext's client table uses.
enum { kConnSlots = 64, kConnsPerPid = 32 };
static inline bool userShareFull(unsigned used, unsigned total) { return used >= total - total / 4; }

class NVRMLegacy;

// One host-memory import: user pages wired and mapped into the kernel for the RM, released on free or close.
struct HostMem { NvU32 hClient, hMemory; IOMemoryDescriptor *md; IOMemoryMap *map; };
// One CPU mapping the RM made: the user sees only `cookie`.
struct MapRec { NvU64 cookie; NvU32 hClient, hDevice, hMemory; void *kva; NvU64 len;
                IOMemoryDescriptor *md; IOMemoryMap *umap; };

class NVRMLegacyClient : public IOUserClient {
    OSDeclareDefaultStructors(NVRMLegacyClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    IOReturn clientClose(void) override;
    void free(void) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

    static IOReturn sGo(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sEsc(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sGetFd(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sBindFd(OSObject *, void *, IOExternalMethodArguments *);
    static IOReturn sUnsupported(OSObject *, void *, IOExternalMethodArguments *);
    // NVAccel (the Metal accelerator) creates connections through nvNewAccelClient and attaches them to one of its own
    // carrier services, so the owner is set by the creator rather than taken from the provider.
    void setOwner(NVRMLegacy *o) { fOwner = o; }

    task_t fTask = nullptr;
    int fPid = 0;
    bool fSystem = false;        // uid < 500 when the connection was opened (root, _windowserver)
    uint32_t fUid = ~0u;         // the opener's uid, for the channel policy (nvrml_policy.h)
    int fBound = -1;
    UInt32 fType = kTypeCtl;
    NVRMLegacy *fOwner = nullptr;
    IOLock *fLock = nullptr;
    volatile UInt32 fClosed = 0;

    // RM clients this connection created; nothing else may be named in its requests.
    NvU32 fClients[kMaxClients] = {};
    // Class of every object this connection allocated successfully. A free stays narrow (only that object's own
    // mappings) when the handle is positively known to be a leaf class; anything else - client, device, subdevice,
    // or a handle not in this table - tears down all of the client's mappings first (fail safe).
    struct Obj { NvU32 hClient, h, parent, cls; } fObjs[1024] = {};
    bool hasRoom() const { for (const Obj &o : fObjs) if (!o.h) return true; return false; }
    // A handle number recorded again (the RM reused it) replaces the old record.
    bool recordObj(NvU32 c, NvU32 h, NvU32 parent, NvU32 cls) {
        for (Obj &o : fObjs) if (o.h && o.hClient == c && o.h == h) { o = Obj{ c, h, parent, cls }; return true; }
        for (Obj &o : fObjs) if (!o.h) { o = Obj{ c, h, parent, cls }; return true; }
        return false;
    }
    // Drops h and every record that descends from it (h == 0: the whole client), so no stale child record can
    // later make a free of a reused handle number look narrow.
    void dropObjs(NvU32 c, NvU32 h) {
        if (!h) { for (Obj &o : fObjs) if (o.hClient == c) o = Obj{}; return; }
        // On the heap: 4 KB is too much for a kernel stack.
        NvU32 *gone = (NvU32 *)IOMalloc(1024 * sizeof(NvU32));
        if (!gone) { for (Obj &o : fObjs) if (o.hClient == c) o = Obj{}; return; }   // fail safe: forget the client
        unsigned n = 0; gone[n++] = h;
        for (bool more = true; more; ) {
            more = false;
            for (Obj &o : fObjs) {
                if (!o.h || o.hClient != c) continue;
                bool hit = o.h == h;
                for (unsigned i = 0; !hit && i < n; i++) hit = o.parent == gone[i];
                if (!hit) continue;
                if (n < 1024 && o.h != h) gone[n++] = o.h;
                o = Obj{}; more = true;
            }
        }
        IOFree(gone, 1024 * sizeof(NvU32));
    }
    // Narrow only when exactly one record matches and it is not a device or subdevice.
    bool isLeaf(NvU32 c, NvU32 h) const {
        int hits = 0; bool container = false;
        for (const Obj &o : fObjs) if (o.h && o.hClient == c && o.h == h) { hits++; container |= o.cls == 0x0080 || o.cls == 0x2080; }
        return hits == 1 && !container;
    }

    bool ownsClient(NvU32 h) const { if (!h) return false; for (NvU32 c : fClients) if (c == h) return true; return false; }
    bool addClient(NvU32 h) { for (NvU32 &c : fClients) if (!c) { c = h; return true; } return false; }
    void dropClient(NvU32 h) { for (NvU32 &c : fClients) if (c == h) c = 0; }
    IOReturn esc(uint32_t cmd, void *data, uint32_t size);
    NV_STATUS control(NVOS54_PARAMETERS *p, void *userParams);
    NV_STATUS alloc(NVOS21_PARAMETERS *p);
    NV_STATUS allocMemory(nv_ioctl_nvos02_parameters_with_fd *p);
    NV_STATUS mapMemory(nv_ioctl_nvos33_parameters_with_fd *p);
    NV_STATUS unmapMemory(NVOS34_PARAMETERS *p);
    void releaseHostMem(NvU32 hClient, NvU32 hMemory);
    void releaseMaps(NvU32 hClient, NvU32 hMemory);
};

class NVRMLegacy : public IOService {
    OSDeclareDefaultStructors(NVRMLegacy)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOPCIDevice *fPci = nullptr;
    IOLock *fLock = nullptr;
    NVRMLegacyClient *fConns[kConnSlots] = {};
    MapRec fMaps[kMaxMaps] = {};
    HostMem fHost[kMaxHostMem] = {};
};

OSDefineMetaClassAndStructors(NVRMLegacy, IOService)
OSDefineMetaClassAndStructors(NVRMLegacyClient, IOUserClient)

// ---------------------------------------------------------------------------------------------------------------
// Service

bool NVRMLegacy::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    // The RM brings the GPU up from NVDAStartupWeb's probe; wait for it (bounded) rather than racing it.
    for (int i = 0; i < 300 && !NvRmIsInitialized(); i++) IOSleep(100);
    if (!NvRmIsInitialized()) { LOG("NVIDIA's RM did not come up in 30 s; not starting"); return false; }
    fLock = IOLockAlloc();
    if (!fLock) return false;
    if (!PE_parse_boot_argn("nvrmlchan", &gChanValve, sizeof gChanValve)) gChanValve = 0;
    if (gChanValve) LOG("nvrmlchan=%u: GPU channels for every account (%s)", gChanValve,
                        gChanValve == 1 ? "physical-mode copies denied" : "the RM's own channel privilege");
    setName("NVRMLegacy");
    registerService();
    // NVAccel waits for this before it starts on the card (the same handshake NVRM.kext gives it).
    fPci->setProperty("nvrm-claimed", kOSBooleanTrue);
    LOG("ready on %04x:%04x", fPci->configRead16(kIOPCIConfigVendorID), fPci->configRead16(kIOPCIConfigDeviceID));
    return true;
}

void NVRMLegacy::stop(IOService *provider)
{
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOService::stop(provider);
}

IOReturn NVRMLegacy::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler)
{
    if (type != kTypeCtl && type != kTypeDev) return kIOReturnBadArgument;
    // nvrml_policy.h: no connection for ordinary accounts (mapping, allocation and control requests are passed to the
    // RM with kernel privilege and are not filtered per request yet)
    const uint32_t uid = kauth_getuid();
    if (!nvrml_client_admit(uid, gChanValve)) {
        static int logged; if (logged < 4) { logged++; LOG("connection refused for uid %u (boot-arg nvrmlchan not set)", uid); }
        return kIOReturnNotPermitted;
    }
    NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);
    if (!c) return kIOReturnNoMemory;
    if (!c->initWithTask(owningTask, securityID, type, properties) || !c->attach(this) || !c->start(this)) {
        c->detach(this); c->release(); return kIOReturnError;
    }
    *handler = c;
    return kIOReturnSuccess;
}

// NVAccel's requests. nvNewAccelClient vends the same connection newUserClient does; NVAccel attaches it to a carrier.
// The GPU-VA and surface-sharing calls NVRM.kext also serves are not offered.
IOReturn NVRMLegacy::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo("nvNewAccelClient")) {
        IOUserClient **out = (IOUserClient **)p3;
        const UInt32 type = (UInt32)(uintptr_t)p2;
        if (!out || !p1 || (type != kTypeCtl && type != kTypeDev)) return kIOReturnBadArgument;
        *out = nullptr;
        NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);
        if (!c) return kIOReturnNoMemory;
        c->setOwner(this);
        if (!c->initWithTask((task_t)p1, nullptr, type, nullptr)) { c->release(); return kIOReturnNoResources; }
        *out = c;
        return kIOReturnSuccess;
    }
    // Anything else (nvGpuVaAlloc/Map/Free, nvSurfShareRm, nvSurfPageoff, ...) gets IOService's answer: unsupported.
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

// ---------------------------------------------------------------------------------------------------------------
// Connection

bool NVRMLegacyClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    fTask = owningTask; fType = type;
    fPid = proc_selfpid();
    fUid = kauth_getuid();
    fSystem = fUid < 500;
    fLock = IOLockAlloc();
    return fLock != nullptr;
}

bool NVRMLegacyClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    if (!fOwner) fOwner = OSDynamicCast(NVRMLegacy, provider);
    if (!fOwner) return false;
    IOLockLock(fOwner->fLock);
    bool placed = false;
    unsigned used = 0, mine = 0;
    for (NVRMLegacyClient *s : fOwner->fConns) if (s) { used++; if (s->fPid == fPid) mine++; }
    const bool overUser = !fSystem && (userShareFull(used, kConnSlots) || mine >= kConnsPerPid);
    if (!overUser)
        for (NVRMLegacyClient *&s : fOwner->fConns) if (!s) { s = this; placed = true; break; }
    IOLockUnlock(fOwner->fLock);
    if (overUser) LOG("connection refused for pid %d: %u of %u in use, %u held by it (rest kept for system accounts)",
                      fPid, used, (unsigned)kConnSlots, mine);
    else if (!placed) LOG("connection table full");
    return placed;
}

void NVRMLegacyClient::releaseHostMem(NvU32 hClient, NvU32 hMemory)
{
    for (HostMem &h : fOwner->fHost) {
        if (!h.md || h.hClient != hClient || (hMemory && h.hMemory != hMemory)) continue;
        if (h.map) h.map->release();
        h.md->complete(); h.md->release();
        h = HostMem{};
    }
}

// Tears down CPU mappings of one memory object (or of every object of a client when hMemory is 0): every user
// mapping of the pages is redirected away and unmapped first, then the RM's kernel mapping is released.
void NVRMLegacyClient::releaseMaps(NvU32 hClient, NvU32 hMemory)
{
    for (MapRec &m : fOwner->fMaps) {
        if (!m.cookie || m.hClient != hClient || (hMemory && m.hMemory != hMemory)) continue;
        if (m.md) m.md->redirect(nullptr, true);
        if (m.umap) { m.umap->unmap(); m.umap->release(); }
        if (m.md) m.md->release();
        NvRmUnmapMemory(m.hClient, m.hDevice, m.hMemory, m.kva, 0);
        m = MapRec{};
    }
}

IOReturn NVRMLegacyClient::clientClose(void)
{
    if (OSCompareAndSwap(0, 1, &fClosed) && fOwner) {
        IOLockLock(fOwner->fLock);
        // Freeing an RM client frees every object under it; drop its CPU mappings and host imports first.
        for (NvU32 &h : fClients) {
            if (!h) continue;
            releaseMaps(h, 0);
            releaseHostMem(h, 0);
            NvRmFree(h, h, h);
            dropObjs(h, 0);
            h = 0;
        }
        for (NVRMLegacyClient *&s : fOwner->fConns) if (s == this) s = nullptr;
        IOLockUnlock(fOwner->fLock);
    }
    terminate();
    return kIOReturnSuccess;
}

void NVRMLegacyClient::free(void)
{
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOUserClient::free();
}

IOReturn NVRMLegacyClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    static const IOExternalMethodDispatch tbl[] = {
        { sGo, 1, 0, 0, 0 },
        { sEsc, 1, kIOUCVariableStructureSize, 0, kIOUCVariableStructureSize },
        { sGetFd, 0, 0, 1, 0 },
        { sBindFd, 1, 0, 0, 0 },
        { sUnsupported, 0, 0, 0, 0 },
        { sUnsupported, 0, 0, 0, 0 },
        // 6 = wait for an RM event. Not offered yet: the userland driver then polls its fences.
        { sUnsupported, 2, 0, 1, 0 },
    };
    if (selector >= sizeof tbl / sizeof tbl[0]) return kIOReturnBadArgument;
    IOExternalMethodDispatch d = tbl[selector];
    return IOUserClient::externalMethod(selector, args, &d, this, reference);
}

IOReturn NVRMLegacyClient::sUnsupported(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnUnsupported; }
// The GPU is brought up by NVIDIA's own kexts; there is nothing to start by hand.
IOReturn NVRMLegacyClient::sGo(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnSuccess; }

IOReturn NVRMLegacyClient::sGetFd(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me) return kIOReturnNotAttached;
    args->scalarOutput[0] = (uint64_t)(int64_t)me->fBound;
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::sBindFd(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me) return kIOReturnNotAttached;
    const int64_t v = (int64_t)args->scalarInput[0];
    if (v > 0x7FFFFFFFLL || v < -0x80000000LL) return kIOReturnBadArgument;
    IOLockLock(me->fOwner->fLock);
    me->fBound = (int)v;
    IOLockUnlock(me->fOwner->fLock);
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::sEsc(OSObject *target, void *, IOExternalMethodArguments *args)
{
    NVRMLegacyClient *me = OSDynamicCast(NVRMLegacyClient, target);
    if (!me || !me->fOwner) return kIOReturnNotAttached;
    uint32_t cmd = (uint32_t)args->scalarInput[0];
    uint32_t size = args->structureInputDescriptor ? (uint32_t)args->structureInputDescriptor->getLength()
                                                   : args->structureInputSize;
    if (size == 0 || size > 4096) return kIOReturnBadArgument;
    void *buf = IOMallocZero(size);
    if (!buf) return kIOReturnNoMemory;
    if (args->structureInputDescriptor) {
        if (args->structureInputDescriptor->prepare() != kIOReturnSuccess) { IOFree(buf, size); return kIOReturnVMError; }
        args->structureInputDescriptor->readBytes(0, buf, size);
        args->structureInputDescriptor->complete();
    } else bcopy(args->structureInput, buf, size);
    IOReturn r = me->esc(cmd, buf, size);
    if (args->structureOutputDescriptor) {
        if (args->structureOutputDescriptor->prepare() == kIOReturnSuccess) {
            args->structureOutputDescriptor->writeBytes(0, buf, size);
            args->structureOutputDescriptor->complete();
        }
    } else if (args->structureOutput && args->structureOutputSize >= size) {
        bcopy(buf, args->structureOutput, size);
        args->structureOutputSize = size;
    }
    IOFree(buf, size);
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// Controls

// Pointer-free controls passed through as they are. Every other control is answered NV_ERR_NOT_SUPPORTED, which the
// userland driver treats as "feature absent".
static bool passThroughControl(NvU32 cmd)
{
    switch (cmd) {
    case NV0080_CTRL_CMD_FIFO_GET_ENGINE_CONTEXT_PROPERTIES:
    case NV2080_CTRL_CMD_GPU_GET_ENGINE_PARTNERLIST:
    case NV2080_CTRL_CMD_GPU_GET_NAME_STRING:
    case NV2080_CTRL_CMD_GPU_GET_SHORT_NAME_STRING:
    case NV2080_CTRL_CMD_GR_CTXSW_PREEMPTION_BIND:
    case NV2080_CTRL_CMD_GR_CTXSW_ZCULL_BIND:
    case NV2080_CTRL_CMD_GR_SET_CTXSW_PREEMPTION_MODE:
    case NV2080_CTRL_CMD_MC_GET_ARCH_INFO:
    case NV2080_CTRL_CMD_PERF_BOOST:
    case NV2080_CTRL_CMD_TIMER_GET_TIME:
    case NV906F_CTRL_CMD_GET_MMU_FAULT_INFO:
    case NVA06F_CTRL_CMD_BIND:
    case NVA06F_CTRL_CMD_GPFIFO_SCHEDULE:
        return true;
    }
    return false;
}

// Largest parameter block a pass-through control may carry (the V2 list controls are the biggest, ~1 KB).
enum { kMaxCtrlParams = 4096 };

NV_STATUS NVRMLegacyClient::control(NVOS54_PARAMETERS *p, void *kparams)
{
    switch (p->cmd) {
    // The V2 list controls carry their lists inline; this RM only has the V1 forms, whose lists are pointers.
    // Rebuilt here with kernel buffers.
    case NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2: {
        if (p->paramsSize != sizeof(NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS *)kparams;
        NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS v1 = {};
        v1.numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE;
        v1.classList = NV_PTR_TO_NvP64(v2->classList);
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &v1, sizeof v1);
        v2->numClasses = st == NV_OK ? NV_MIN(v1.numClasses, (NvU32)NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) : 0;
        return st;
    }
    case NV0080_CTRL_CMD_GR_GET_INFO_V2: {
        if (p->paramsSize != sizeof(NV0080_CTRL_GR_GET_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0080_CTRL_GR_GET_INFO_V2_PARAMS *)kparams;
        NV0080_CTRL_GR_GET_INFO_PARAMS v1 = {};
        v1.grInfoListSize = NV_MIN(v2->grInfoListSize, (NvU32)NV0080_CTRL_GR_INFO_MAX_SIZE);
        v1.grInfoList = NV_PTR_TO_NvP64(v2->grInfoList);
        return NvRmControl(p->hClient, p->hObject, NV0080_CTRL_CMD_GR_GET_INFO, &v1, sizeof v1);
    }
    case NV2080_CTRL_CMD_FB_GET_INFO_V2: {
        if (p->paramsSize != sizeof(NV2080_CTRL_FB_GET_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV2080_CTRL_FB_GET_INFO_V2_PARAMS *)kparams;
        NV2080_CTRL_FB_GET_INFO_PARAMS v1 = {};
        v1.fbInfoListSize = NV_MIN(v2->fbInfoListSize, (NvU32)NV2080_CTRL_FB_INFO_MAX_LIST_SIZE);
        v1.fbInfoList = NV_PTR_TO_NvP64(v2->fbInfoList);
        return NvRmControl(p->hClient, p->hObject, NV2080_CTRL_CMD_FB_GET_INFO, &v1, sizeof v1);
    }
    case NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2: {
        if (p->paramsSize != sizeof(NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS)) return NV_ERR_INVALID_PARAM_STRUCT;
        auto *v2 = (NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS *)kparams;
        NV0000_CTRL_GPU_GET_ID_INFO_PARAMS v1 = {};
        v1.gpuId = v2->gpuId;
        v1.szName = NvP64_NULL;
        NV_STATUS st = NvRmControl(p->hClient, p->hObject, NV0000_CTRL_CMD_GPU_GET_ID_INFO, &v1, sizeof v1);
        if (st == NV_OK) {
            v2->gpuFlags = v1.gpuFlags; v2->deviceInstance = v1.deviceInstance;
            v2->subDeviceInstance = v1.subDeviceInstance; v2->sliStatus = v1.sliStatus;
            v2->boardId = v1.boardId; v2->gpuInstance = v1.gpuInstance; v2->numaId = v1.numaId;
        }
        return st;
    }
    }
    if (!passThroughControl(p->cmd)) return NV_ERR_NOT_SUPPORTED;
    return NvRmControl(p->hClient, p->hObject, p->cmd, kparams, p->paramsSize);
}

// ---------------------------------------------------------------------------------------------------------------
// Object allocation

// Classes a connection may allocate, with the largest parameter block it may pass (sizes from the 610 headers; this
// RM reads the leading fields, which keep their order across versions - checked for the channel block against
// NVIDIA's own GeForceWeb.kext). 0 = no parameters.
static int allocParamsSize(NvU32 cls)
{
    switch (cls) {
    case 0x0080: return 56;    // NV01_DEVICE_0
    case 0x2080: return 4;     // NV20_SUBDEVICE_0
    case 0x90f1: return 56;    // FERMI_VASPACE_A
    case 0x0002: return 32;    // NV01_CONTEXT_DMA
    case 0xa06c: return 20;    // KEPLER_CHANNEL_GROUP_A
    case 0xa06f: case 0xa16f: case 0xb06f: case 0xc06f: return 376;   // Kepler / Maxwell / Pascal GPFIFO channels
    case 0x0040: case 0x003e: case 0x50a0: return 128;  // local / system / virtual memory (NV_MEMORY_ALLOCATION_PARAMS)
    case 0xa0b5: case 0xb0b5: case 0xc0b5: case 0xc1b5: return 8;     // copy engines
    // engine objects with no parameters: 2D, M2MF, 3D and compute for Kepler..Pascal
    case 0x902d: case 0xa040: case 0xa140:
    case 0xa097: case 0xa197: case 0xb097: case 0xb197: case 0xc097: case 0xc197:
    case 0xa0c0: case 0xa1c0: case 0xb0c0: case 0xb1c0: case 0xc0c0: case 0xc1c0:
        return 0;
    }
    return -1;
}

NV_STATUS NVRMLegacyClient::alloc(NVOS21_PARAMETERS *p)
{
    if (p->hClass == NV01_ROOT_CLIENT || p->hClass == NV01_ROOT || p->hClass == NV01_ROOT_NON_PRIV) {
        NvU32 h = 0;
        NV_STATUS st = NvRmAllocRoot(&h);
        if (st != NV_OK) return st;
        if (!addClient(h)) { NvRmFree(h, h, h); return NV_ERR_INSUFFICIENT_RESOURCES; }
        p->hObjectNew = h;
        return NV_OK;
    }
    if (!ownsClient(p->hRoot)) return NV_ERR_INVALID_CLIENT;
    int sz = allocParamsSize(p->hClass);
    if (sz < 0) return NV_ERR_NOT_SUPPORTED;
    // A channel of this kernel-API client may be privileged in the RM (nvrml_policy.h): accounts other than root and
    // the window server are refused unless nvrmlchan is set. A channel always needs its parameter block.
    const bool channel = nvrml_is_channel_class(p->hClass);
    if (channel) {
        uint32_t probe = 0;
        if (!nvrml_channel_admit(fUid, gChanValve, &probe)) {
            LOG("channel refused for pid %d uid %u (boot-arg nvrmlchan not set)", fPid, fUid);
            return NV_ERR_INSUFFICIENT_PERMISSIONS;
        }
        if (NvP64_VALUE(p->pAllocParms) == NULL) return NV_ERR_INVALID_ARGUMENT;
    }
    // Room is checked before the RM call and the record is written only after it succeeds, so a failed or
    // duplicate allocation never touches the table.
    if (!hasRoom()) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (sz == 0 || NvP64_VALUE(p->pAllocParms) == NULL) {
        NV_STATUS st0 = NvRmAlloc(p->hRoot, p->hObjectParent, p->hObjectNew, p->hClass, NULL);
        if (st0 == NV_OK) recordObj(p->hRoot, p->hObjectNew, p->hObjectParent, p->hClass);
        return st0;
    }
    void *k = IOMallocZero(sz);
    if (!k) return NV_ERR_NO_MEMORY;
    if (copyin((user_addr_t)NvP64_VALUE(p->pAllocParms), k, sz)) { IOFree(k, sz); return NV_ERR_INVALID_ARGUMENT; }
    // Fields that are addresses or kernel-only in these blocks are cleared, so nothing user-chosen is used as one.
    if (sz == 376) {   // channel: the memory descriptors after the handles are physical placements for kernel use
        NV_CHANNEL_ALLOC_PARAMS *c = (NV_CHANNEL_ALLOC_PARAMS *)k;
        bzero(&c->instanceMem, sizeof c->instanceMem); bzero(&c->userdMem, sizeof c->userdMem);
        bzero(&c->ramfcMem, sizeof c->ramfcMem); bzero(&c->mthdbufMem, sizeof c->mthdbufMem);
        bzero(&c->errorNotifierMem, sizeof c->errorNotifierMem);
        bzero(&c->eccErrorNotifierMem, sizeof c->eccErrorNotifierMem);
        c->internalFlags = 0;
        NvU32 fl = c->flags;
        if (!nvrml_channel_admit(fUid, gChanValve, &fl)) { IOFree(k, sz); return NV_ERR_INSUFFICIENT_PERMISSIONS; }
        c->flags = fl;
    } else if (sz == 128) {
        NV_MEMORY_ALLOCATION_PARAMS *m = (NV_MEMORY_ALLOCATION_PARAMS *)k;
        m->address = NvP64_NULL;
    }
    NV_STATUS st = NvRmAlloc(p->hRoot, p->hObjectParent, p->hObjectNew, p->hClass, k);
    if (st == NV_OK) { recordObj(p->hRoot, p->hObjectNew, p->hObjectParent, p->hClass); copyout(k, (user_addr_t)NvP64_VALUE(p->pAllocParms), sz); }
    IOFree(k, sz);
    return st;
}

// NVOS02: only host-memory import (OS descriptor) is offered. The user range is wired and mapped into the kernel,
// and that kernel mapping is what the RM is given.
NV_STATUS NVRMLegacyClient::allocMemory(nv_ioctl_nvos02_parameters_with_fd *w)
{
    NVOS02_PARAMETERS *p = &w->params;
    if (!ownsClient(p->hRoot)) return NV_ERR_INVALID_CLIENT;
    if (p->hClass != NV01_MEMORY_SYSTEM_OS_DESCRIPTOR) return NV_ERR_NOT_SUPPORTED;
    user_addr_t ua = (user_addr_t)NvP64_VALUE(p->pMemory);
    NvU64 len = p->limit + 1;
    if (!ua || !len || len > (1ULL << 32) || (ua & PAGE_MASK)) return NV_ERR_INVALID_ARGUMENT;
    HostMem *slot = nullptr;
    unsigned usedHost = 0;
    for (HostMem &h : fOwner->fHost) { if (h.md) usedHost++; else if (!slot) slot = &h; }
    if (!fSystem && userShareFull(usedHost, kMaxHostMem)) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (!slot || !hasRoom()) return NV_ERR_INSUFFICIENT_RESOURCES;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(ua, len, kIODirectionInOut, fTask);
    if (!md) return NV_ERR_NO_MEMORY;
    if (md->prepare() != kIOReturnSuccess) { md->release(); return NV_ERR_INVALID_ADDRESS; }
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map) { md->complete(); md->release(); return NV_ERR_NO_MEMORY; }
    void *kva = (void *)map->getVirtualAddress();
    NvU64 limit = p->limit;
    NV_STATUS st = NvRmAllocMemory64(p->hRoot, p->hObjectParent, p->hObjectNew, p->hClass, p->flags, &kva, &limit);
    if (st != NV_OK) { map->release(); md->complete(); md->release(); return st; }
    *slot = HostMem{ p->hRoot, p->hObjectNew, md, map };
    recordObj(p->hRoot, p->hObjectNew, p->hObjectParent, p->hClass);
    return NV_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// CPU mappings

static NvU32 cachingOf(NvU32 flags)
{
    switch (DRF_VAL(OS33, _FLAGS, _CACHING_TYPE, flags)) {
    case NVOS33_FLAGS_CACHING_TYPE_UNCACHED: return kIOMapInhibitCache;
    case NVOS33_FLAGS_CACHING_TYPE_WRITECOMBINED: return kIOMapWriteCombineCache;
    default: return kIOMapDefaultCache;
    }
}

// NvRmMapMemory maps the object into the kernel; its physical pages are mapped again into the caller's task here.
// The user receives that task address; the mapping is owned by its MapRec and torn down in releaseMaps.
NV_STATUS NVRMLegacyClient::mapMemory(nv_ioctl_nvos33_parameters_with_fd *w)
{
    NVOS33_PARAMETERS *p = &w->params;
    if (!ownsClient(p->hClient)) return NV_ERR_INVALID_CLIENT;
    if (!p->length || p->length > (1ULL << 32)) return NV_ERR_INVALID_ARGUMENT;
    MapRec *slot = nullptr;
    unsigned usedMaps = 0;
    for (MapRec &m : fOwner->fMaps) { if (m.cookie) usedMaps++; else if (!slot) slot = &m; }
    if (!fSystem && userShareFull(usedMaps, kMaxMaps)) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (!slot) return NV_ERR_INSUFFICIENT_RESOURCES;
    void *kva = nullptr;
    NV_STATUS st = NvRmMapMemory(p->hClient, p->hDevice, p->hMemory, p->offset, p->length, &kva, p->flags);
    if (st != NV_OK) return st;
    IOAddressRange r[kMaxRanges];
    UInt32 n = 0;
    const uintptr_t base = (uintptr_t)kva & ~(uintptr_t)PAGE_MASK;
    const NvU64 off = (uintptr_t)kva & PAGE_MASK, len = round_page(p->length + off);
    for (NvU64 o = 0; o < len; o += PAGE_SIZE) {
        ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)(base + o));
        if (!pn) { n = 0; break; }
        NvU64 pa = ptoa_64(pn);
        if (n && r[n - 1].address + r[n - 1].length == pa) r[n - 1].length += PAGE_SIZE;
        else if (n < kMaxRanges) r[n++] = IOAddressRange{ pa, PAGE_SIZE };
        else { n = 0; break; }
    }
    IOMemoryDescriptor *md = n ? IOMemoryDescriptor::withAddressRanges(r, n, kIODirectionInOut | kIOMemoryMapperNone, nullptr)
                               : nullptr;
    IOMemoryMap *umap = md ? md->createMappingInTask(fTask, 0, kIOMapAnywhere | cachingOf(p->flags)) : nullptr;
    if (!umap) {
        if (md) md->release();
        NvRmUnmapMemory(p->hClient, p->hDevice, p->hMemory, kva, 0);
        return n ? NV_ERR_NO_MEMORY : NV_ERR_INVALID_ADDRESS;
    }
    const NvU64 uva = umap->getVirtualAddress() + off;
    *slot = MapRec{ uva, p->hClient, p->hDevice, p->hMemory, kva, p->length, md, umap };
    p->pLinearAddress = (NvP64)uva;
    return NV_OK;
}

NV_STATUS NVRMLegacyClient::unmapMemory(NVOS34_PARAMETERS *p)
{
    if (!ownsClient(p->hClient)) return NV_ERR_INVALID_CLIENT;
    for (MapRec &m : fOwner->fMaps) {
        if (!m.cookie || m.cookie != (NvU64)p->pLinearAddress || m.hClient != p->hClient) continue;
        if (m.md) m.md->redirect(nullptr, true);
        if (m.umap) { m.umap->unmap(); m.umap->release(); }
        if (m.md) m.md->release();
        NV_STATUS st = NvRmUnmapMemory(m.hClient, m.hDevice, m.hMemory, m.kva, p->flags);
        m = MapRec{};
        return st;
    }
    return NV_ERR_INVALID_ARGUMENT;
}

// Mappings are made in mapMemory; nothing is handed out through IOConnectMapMemory.
IOReturn NVRMLegacyClient::clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }

// ---------------------------------------------------------------------------------------------------------------
// Escape dispatch

IOReturn NVRMLegacyClient::esc(uint32_t cmd, void *data, uint32_t size)
{
    IOLockLock(fOwner->fLock);
    IOReturn r = kIOReturnSuccess;
    switch (cmd) {
    case NV_ESC_CHECK_VERSION_STR: {
        // The userland driver was built against a newer RM; this bridge is the compatibility layer, so it agrees.
        if (size < sizeof(nv_ioctl_rm_api_version_t)) { r = kIOReturnBadArgument; break; }
        ((nv_ioctl_rm_api_version_t *)data)->reply = NV_RM_API_VERSION_REPLY_RECOGNIZED;
        break;
    }
    case NV_ESC_CARD_INFO: {
        if (size < sizeof(nv_ioctl_card_info_t)) { r = kIOReturnBadArgument; break; }
        bzero(data, size);
        nv_ioctl_card_info_t *ci = (nv_ioctl_card_info_t *)data;
        IOPCIDevice *d = fOwner->fPci;
        ci->valid = NV_TRUE;
        ci->pci_info.domain = 0; ci->pci_info.bus = d->getBusNumber();
        ci->pci_info.slot = d->getDeviceNumber(); ci->pci_info.function = d->getFunctionNumber();
        ci->pci_info.vendor_id = d->configRead16(kIOPCIConfigVendorID);
        ci->pci_info.device_id = d->configRead16(kIOPCIConfigDeviceID);
        ci->gpu_id = (NvU32)((ci->pci_info.bus << 8) | (ci->pci_info.slot << 3) | ci->pci_info.function);
        break;
    }
    case NV_ESC_REGISTER_FD:
        break;
    case NV_ESC_ALLOC_OS_EVENT:
    case NV_ESC_FREE_OS_EVENT:
        r = kIOReturnUnsupported;
        break;
    case NV_ESC_RM_ALLOC: {
        if (size != sizeof(NVOS21_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS21_PARAMETERS *p = (NVOS21_PARAMETERS *)data;
        p->status = alloc(p);
        break;
    }
    case NV_ESC_RM_ALLOC_MEMORY: {
        if (size != sizeof(nv_ioctl_nvos02_parameters_with_fd)) { r = kIOReturnBadArgument; break; }
        auto *p = (nv_ioctl_nvos02_parameters_with_fd *)data;
        p->params.status = allocMemory(p);
        break;
    }
    case NV_ESC_RM_FREE: {
        if (size != sizeof(NVOS00_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS00_PARAMETERS *p = (NVOS00_PARAMETERS *)data;
        if (!ownsClient(p->hRoot)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        // Every user mapping and host import that the free can destroy goes first. Memory objects live under a
        // device or subdevice, so freeing the client or one of those tears down all of the client's mappings;
        // freeing anything else tears down the mappings of that object only. Done before the free, and kept done
        // if the free then fails: losing a mapping is safe, a mapping that outlives its pages is not.
        const bool wide = p->hObjectOld == p->hRoot || !isLeaf(p->hRoot, p->hObjectOld);
        releaseMaps(p->hRoot, wide ? 0 : p->hObjectOld);
        releaseHostMem(p->hRoot, wide ? 0 : p->hObjectOld);
        p->status = NvRmFree(p->hRoot, p->hObjectParent, p->hObjectOld);
        if (p->status == NV_OK) {
            if (p->hObjectOld == p->hRoot) { dropObjs(p->hRoot, 0); dropClient(p->hRoot); }
            else dropObjs(p->hRoot, p->hObjectOld);
        }
        break;
    }
    case NV_ESC_RM_CONTROL: {
        if (size != sizeof(NVOS54_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS54_PARAMETERS *p = (NVOS54_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        if (!p->paramsSize || p->paramsSize > kMaxCtrlParams || !NvP64_VALUE(p->params)) {
            p->status = NV_ERR_INVALID_ARGUMENT; break; }
        // Always a full, zeroed kMaxCtrlParams buffer: the RM writes its own struct size, which is never larger, so a
        // short paramsSize from the caller cannot make it write past the allocation.
        void *k = IOMallocZero(kMaxCtrlParams);
        if (!k) { p->status = NV_ERR_NO_MEMORY; break; }
        user_addr_t up = (user_addr_t)NvP64_VALUE(p->params);
        if (copyin(up, k, p->paramsSize)) { IOFree(k, kMaxCtrlParams); p->status = NV_ERR_INVALID_ARGUMENT; break; }
        p->status = control(p, k);
        copyout(k, up, p->paramsSize);
        IOFree(k, kMaxCtrlParams);
        break;
    }
    case NV_ESC_RM_MAP_MEMORY: {
        if (size != sizeof(nv_ioctl_nvos33_parameters_with_fd)) { r = kIOReturnBadArgument; break; }
        auto *p = (nv_ioctl_nvos33_parameters_with_fd *)data;
        p->params.status = mapMemory(p);
        break;
    }
    case NV_ESC_RM_UNMAP_MEMORY: {
        if (size != sizeof(NVOS34_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS34_PARAMETERS *p = (NVOS34_PARAMETERS *)data;
        p->status = unmapMemory(p);
        break;
    }
    case NV_ESC_RM_MAP_MEMORY_DMA: {
        if (size != sizeof(NVOS46_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS46_PARAMETERS *p = (NVOS46_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        NvU64 dmaOffset = p->dmaOffset;
        p->status = NvRmMapMemoryDma(p->hClient, p->hDevice, p->hDma, p->hMemory, p->offset, p->length, p->flags,
                                     &dmaOffset);
        p->dmaOffset = dmaOffset;
        break;
    }
    case NV_ESC_RM_UNMAP_MEMORY_DMA: {
        if (size != sizeof(NVOS47_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS47_PARAMETERS *p = (NVOS47_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        p->status = NvRmUnmapMemoryDma(p->hClient, p->hDevice, p->hDma, p->hMemory, p->flags, p->dmaOffset);
        break;
    }
    case NV_ESC_RM_DUP_OBJECT: {
        if (size != sizeof(NVOS55_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS55_PARAMETERS *p = (NVOS55_PARAMETERS *)data;
        if (!ownsClient(p->hClient) || !ownsClient(p->hClientSrc)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        if (!hasRoom()) { p->status = NV_ERR_INSUFFICIENT_RESOURCES; break; }
        p->status = NvRmDupObject(p->hClient, p->hParent, p->hObject, p->hClientSrc, p->hObjectSrc, p->flags);
        // A duplicate carries its source's class; an unknown source is recorded as a device so its free stays wide.
        if (p->status == NV_OK) {
            NvU32 cls = 0x0080;
            for (const Obj &o : fObjs) if (o.h && o.hClient == p->hClientSrc && o.h == p->hObjectSrc) cls = o.cls;
            recordObj(p->hClient, p->hObject, p->hParent, cls);
        }
        break;
    }
    default:
        r = kIOReturnUnsupported;
    }
    IOLockUnlock(fOwner->fLock);
    return r;
}
