// NVRMLegacy: runs the NullMoth Vulkan/Metal stack on GeForce cards that the open NVIDIA kernel driver does not
// support (Kepler, Maxwell, Pascal), on top of NVIDIA's own Resource Manager from the 387.10.10.10.40.140 web driver.
//
// NVDAResmanWeb.kext exports the RM API to other kexts (NvRmAlloc, NvRmControl, NvRmMapMemory, ...). Each export is a
// thin wrapper that fills the classic NVOS parameter block and calls the RM dispatcher with the same function numbers
// the Linux escapes use. Object names, memory classes, channels and some controls follow other rules in this RM than in
// the 610 one the userland driver is written for; nvrml_r387.h translates them. nvrml_accel.h serves NVAccel (Metal).
//
// This kext gives userland the same connection contract as NVRM.kext (selectors 0-3 and 6, escape payloads,
// clientMemoryForType for mappings), so the userland driver needs no second transport.
//
// Security: the RM trusts every pointer a kernel caller hands it. Userland pointers therefore never reach it:
//   - controls and object classes are allow-listed, and only pointer-free parameter blocks pass through;
//   - the few requests that carry pointers (V1 list controls, host memory import) are rebuilt here with kernel buffers;
//   - each connection may only use RM clients it created itself, and copies another client's object only when NVAccel
//     has just shared that very surface with it;
//   - only memory and channel objects can be mapped, within their size;
//   - CPU mappings are made into the caller's task here and torn down here (redirected, then unmapped) before the
//     RM mapping or the memory object behind them is released, so no user mapping outlives its pages.

#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/OSAtomic.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include "nvrml_policy.h"
#include "nvrml_rom.h"
#include "nvrml_screens.h"
#include <IOKit/graphics/IOFramebuffer.h>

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
NvU32 NvRmIdleChannels(NvU32 hClient, NvU32 hDevice, NvU32 hChannel, NvU32 count, void *clients, void *devices, void *channels,
                       NvU32 flags, NvU32 timeoutUs);                                               // nvrml_sleep.h
NvU32 NvRmPowerManagement(NvU32 hClient, NvU32 hDevice, NvU8 screen, NvU32 action, void *unused);   // nvrml_sleep.h
NvU8 NvRmIsInitialized(void);      // sets only the low byte of the register: read as 32 bits it is true at random

extern struct pmap *kernel_pmap;
ppnum_t pmap_find_phys(struct pmap *map, addr64_t va);
}

#define LOG(fmt, ...) IOLog("NVRMLegacy: " fmt "\n", ##__VA_ARGS__)

// What nvrml_r387.h and nvrml_accel.h need from the kernel.
static inline void *nvrml_zalloc(size_t n) { return IOMallocZero(n); }
static inline void nvrml_zfree(void *p, size_t n) { IOFree(p, n); }
static NvU64 nvrml_phys(void *kva)
{
    const ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)(uintptr_t)kva);
    return pn ? ptoa_64(pn) + ((uintptr_t)kva & PAGE_MASK) : 0;
}
// n 4 KB pages as physical ranges, neighbours joined. Two passes, so the list is exactly as long as it has to be.
template <typename PageAt> static IOMemoryDescriptor *describePages(NvU64 n, PageAt pageAt)
{
    IOAddressRange *r = nullptr;
    NvU64 ranges = 0;
    for (int pass = 0; pass < 2; pass++) {
        NvU64 k = 0, end = 0;
        for (NvU64 i = 0; i < n; i++) {
            const NvU64 pa = pageAt(i);
            if (!pa || (pass && k > ranges)) { if (r) IOFree(r, ranges * sizeof *r); return nullptr; }
            if (k && pa == end) { if (r) r[k - 1].length += PAGE_SIZE; }
            else if (pass && k == ranges) { IOFree(r, ranges * sizeof *r); return nullptr; }
            else { if (r) r[k] = IOAddressRange{ pa, PAGE_SIZE }; k++; }
            end = pa + PAGE_SIZE;
        }
        if (pass) break;
        ranges = k;
        if (!ranges || !(r = (IOAddressRange *)IOMallocZero(ranges * sizeof *r))) return nullptr;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRanges(r, (UInt32)ranges, kIODirectionInOut | kIOMemoryMapperNone, nullptr);
    IOFree(r, ranges * sizeof *r);      // the descriptor keeps its own copy
    return md;
}
static bool nvrml_copy_out(const unsigned long long *pages, NvU64 count, const void *src, NvU64 length)
{
    IOMemoryDescriptor *md = describePages(count, [pages](NvU64 i) { return (NvU64)pages[i]; });
    if (!md) return false;
    const bool ok = md->writeBytes(0, src, (IOByteCount)length) == (IOByteCount)length;
    md->release();
    return ok;
}
#define NVRML_ALOG LOG
#include "nvrml_accel.h"

// nvrml_r387.h names constants and layouts itself so it can run on the host; these tie them to NVIDIA's headers.
static_assert(N387_ERR_DUPLICATE_NAME == NV_ERR_INSERT_DUPLICATE_NAME && N387_ERR_RESOURCES == NV_ERR_INSUFFICIENT_RESOURCES &&
              N387_ERR_ARGUMENT == NV_ERR_INVALID_ARGUMENT && N387_ERR_CLIENT == NV_ERR_INVALID_CLIENT &&
              N387_ERR_LIMIT == NV_ERR_INVALID_LIMIT && N387_ERR_HANDLE == NV_ERR_INVALID_OBJECT_HANDLE &&
              N387_ERR_PARENT == NV_ERR_INVALID_OBJECT_PARENT && N387_ERR_PARAM_STRUCT == NV_ERR_INVALID_PARAM_STRUCT &&
              N387_ERR_STATE == NV_ERR_INVALID_STATE && N387_ERR_NO_MEMORY == NV_ERR_NO_MEMORY &&
              N387_ERR_NOT_SUPPORTED == NV_ERR_NOT_SUPPORTED, "status codes");
static_assert(N387_HEAP_IGNORE_BANK == NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT && N387_HEAP_FIXED == NVOS32_ALLOC_FLAGS_FIXED_ADDRESS_ALLOCATE &&
              N387_HEAP_ALIGN_FORCE == NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE && N387_HEAP_NO_SCANOUT == NVOS32_ALLOC_FLAGS_NO_SCANOUT &&
              N387_HEAP_HANDLE_PROVIDED == NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED &&
              N387_HEAP_MAP_NOT_REQUIRED == NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED && N387_HEAP_VIRTUAL == NVOS32_ALLOC_FLAGS_VIRTUAL &&
              N387_HEAP_ALLOC_SIZE == NVOS32_FUNCTION_ALLOC_SIZE, "heap flags");
static_assert(N387_ATTR_PAGE_SIZE_MASK == DRF_SHIFTMASK(NVOS32_ATTR_PAGE_SIZE) && N387_ATTR_PAGE_SIZE_4KB == DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) &&
              N387_ATTR_LOCATION_MASK == DRF_SHIFTMASK(NVOS32_ATTR_LOCATION) && N387_ATTR_COHERENCY_MASK == DRF_SHIFTMASK(NVOS32_ATTR_COHERENCY) &&
              N387_ATTR_CONTIGUOUS == DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS) &&
              N387_ATTR_COHERENCY_WC == DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE), "heap attributes");
static_assert(N387_DMA_KEEP == (DRF_SHIFTMASK(NVOS46_FLAGS_ACCESS) | DRF_SHIFTMASK(NVOS46_FLAGS_CACHE_SNOOP)) &&
              N387_DMA_KIND_VIRTUAL == DRF_DEF(OS46, _FLAGS, _PAGE_KIND, _VIRTUAL) &&
              N387_DMA_FIXED == DRF_DEF(OS46, _FLAGS, _DMA_OFFSET_FIXED, _TRUE), "GPU mapping flags");
#define SAME(a, fa, b, fb) static_assert(offsetof(a, fa) == offsetof(b, fb), #b "." #fb)
SAME(N610Mem, type, NV_MEMORY_ALLOCATION_PARAMS, type); SAME(N610Mem, flags, NV_MEMORY_ALLOCATION_PARAMS, flags);
SAME(N610Mem, width, NV_MEMORY_ALLOCATION_PARAMS, width); SAME(N610Mem, attr, NV_MEMORY_ALLOCATION_PARAMS, attr);
SAME(N610Mem, attr2, NV_MEMORY_ALLOCATION_PARAMS, attr2); SAME(N610Mem, format, NV_MEMORY_ALLOCATION_PARAMS, format);
SAME(N610Mem, comprCovg, NV_MEMORY_ALLOCATION_PARAMS, comprCovg); SAME(N610Mem, zcullCovg, NV_MEMORY_ALLOCATION_PARAMS, zcullCovg);
SAME(N610Mem, size, NV_MEMORY_ALLOCATION_PARAMS, size); SAME(N610Mem, alignment, NV_MEMORY_ALLOCATION_PARAMS, alignment);
SAME(N610Mem, offset, NV_MEMORY_ALLOCATION_PARAMS, offset); SAME(N610Mem, limit, NV_MEMORY_ALLOCATION_PARAMS, limit);
SAME(N610Mem, ctagOffset, NV_MEMORY_ALLOCATION_PARAMS, ctagOffset);
SAME(N610CtxDma, flags, NV_CONTEXT_DMA_ALLOCATION_PARAMS, flags); SAME(N610CtxDma, hMemory, NV_CONTEXT_DMA_ALLOCATION_PARAMS, hMemory);
SAME(N610CtxDma, offset, NV_CONTEXT_DMA_ALLOCATION_PARAMS, offset); SAME(N610CtxDma, limit, NV_CONTEXT_DMA_ALLOCATION_PARAMS, limit);
SAME(N610Channel, hObjectError, NV_CHANNEL_ALLOC_PARAMS, hObjectError); SAME(N610Channel, gpFifoOffset, NV_CHANNEL_ALLOC_PARAMS, gpFifoOffset);
SAME(N610Channel, gpFifoEntries, NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries); SAME(N610Channel, flags, NV_CHANNEL_ALLOC_PARAMS, flags);
SAME(N610Channel, hContextShare, NV_CHANNEL_ALLOC_PARAMS, hContextShare);
#undef SAME
static_assert(sizeof(N610Mem) == sizeof(NV_MEMORY_ALLOCATION_PARAMS), "NV_MEMORY_ALLOCATION_PARAMS");

static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_PRIVILEGED_CHANNEL) == kNvrmlChanPrivileged, "nvrml_policy.h flag bit");
static_assert(DRF_SHIFTMASK(NVOS04_FLAGS_CHANNEL_DENY_PHYSICAL_MODE_CE) == kNvrmlChanDenyPhysCE, "nvrml_policy.h flag bit");
// boot-arg nvrmlchan: channels for accounts other than root and the window server (nvrml_channel_admit). Read at start; setProperties can set it later.
static uint32_t gChanValve = 0;

// Connection types, as the userland driver opens them: 0 = control node, 1 = device node.
enum { kTypeCtl = 0, kTypeDev = 1 };
// A desktop keeps some thousands of buffers mapped (measured on the RTX path), so the mapping limit is far above that.
enum { kMaxClients = 16, kMaxMaps = 16384, kMaxHostMem = 256 };
// The connection, mapping and import tables are shared by every process. Without a reserve one ordinary process could
// fill each of them and leave the window server unable to open a connection or map anything. Callers with uid >= 500
// may use at most three quarters of each table, and one such process at most kConnsPerPid connections; system
// accounts (root, _windowserver) may use all of it. The same split NVRM.kext's client table uses.
enum { kConnSlots = 64, kConnsPerPid = 32 };
static inline bool userShareFull(unsigned used, unsigned total) { return used >= total - total / 4; }

class NVRMLegacy;

// One host-memory import: user pages wired and mapped into the kernel for the RM, released on free or close.
struct HostMem { NvU32 hClient, hMemory; IOMemoryDescriptor *md; IOMemoryMap *map; };
// One CPU mapping the RM made: the user sees only `cookie`. Kept by the connection that owns hClient.
struct MapRec { MapRec *next; NvU64 cookie; NvU32 hClient, hDevice, hMemory; void *kva; NvU64 len;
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
    // Every object of those clients, and the translation of their requests. A free is narrow (only that object's own
    // mappings) when the handle is known and has no children; anything else - client, device, subdevice, or a handle
    // with no record - tears down all of the client's mappings first (fail safe).
    Nvrml387 fRm;
    MapRec *fMaps = nullptr;

    bool ownsClient(NvU32 h) const { if (!h) return false; for (NvU32 c : fClients) if (c == h) return true; return false; }
    bool addClient(NvU32 h) { for (NvU32 &c : fClients) if (!c) { c = h; return true; } return false; }
    void dropClient(NvU32 h) { for (NvU32 &c : fClients) if (c == h) c = 0; }
    IOReturn esc(uint32_t cmd, void *data, uint32_t size);
    IOReturn surfaceEsc(uint32_t cmd, void *data, uint32_t size);
    NV_STATUS control(NVOS54_PARAMETERS *p, void *userParams);
    NV_STATUS alloc(NVOS21_PARAMETERS *p);
    NV_STATUS allocMemory(nv_ioctl_nvos02_parameters_with_fd *p);
    NV_STATUS mapMemory(nv_ioctl_nvos33_parameters_with_fd *p);
    NV_STATUS unmapMemory(NVOS34_PARAMETERS *p);
    void releaseHostMem(NvU32 hClient, NvU32 hMemory);
    void releaseMaps(NvU32 hClient, NvU32 hMemory);
    NV_STATUS dropMap(MapRec **link);
};

class NVRMLegacy : public IOService {
    OSDeclareDefaultStructors(NVRMLegacy)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setProperties(OSObject *props) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    IOPCIDevice *fPci = nullptr;
    IOLock *fLock = nullptr;
    NVRMLegacyClient *fConns[kConnSlots] = {};
    unsigned fMapCount = 0;
    HostMem fHost[kMaxHostMem] = {};
    // The accelerator's side. Its own lock: NVAccel calls in while it holds its own, and must never wait for a
    // connection that is waiting for NVAccel. Order: fLock, then fAccelLock; nothing takes them the other way round.
    NvrmlAccel fAccel;
    IOLock *fAccelLock = nullptr;

    // System sleep. Everything that reaches the RM for an app or for NVAccel holds one of the two locks and passes its
    // gate first; the state changes only with both held. So once it says asleep, the sleep thread has the card to itself.
    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;
    bool gate(IOLock *held);            // true: the card may be used until `held` is released. May wait for a wake.
    bool lost() const { return fPm == kPmLost; }
    // nvrml_sleep.h's steps
    bool saveBus();
    bool restoreBus();
    bool answers();
    bool markMemory() { return fAccel.markMemory(); }
    bool memoryKept() { return fAccel.memoryKept(); }
    bool canPower();
    bool channelsIdle();
    bool channelsStart();
    NvU32 rmPower(char screen, unsigned action);
private:
    static void sleepThread(void *self, wait_result_t);
    static void wakeThread(void *self, wait_result_t);
    void joinPower();
    void cardSleep();
    void cardWake();
    IOReturn practice();
    bool setPm(NvrmlPm s, const char *text, UInt32 turn);
    void holdApps(bool on);
    bool waitForStep(unsigned seconds);
    bool startStep(thread_continue_t step);
    volatile NvrmlPm fPm = kPmRunning;
    volatile UInt32 fStep = 0;          // 1 while a sleep or wake step runs on its thread
    volatile UInt32 fPmTurn = 0;        // counts the steps; one that was given up on finds another number here
    volatile UInt32 fPractice = 0;
    bool fPmJoined = false;
    unsigned fSleeps = 0;
    IOMemoryMap *fRegs = nullptr;
    UInt32 fBoot0 = 0, fBar[6] = {};
    UInt16 fCmd = 0;
    NvrmlChannel *fRun = nullptr;
    NvU32 fRunCount = 0;

    static void waitForRm(void *self, wait_result_t);
    void claim(NvU32 gpu);
    IOReturn releaseScreens();
    bool fScreensOut = false;           // under fLock
    volatile bool fReady = false;       // the RM has the card; before that no call may reach the RM
    volatile bool fStop = false, fWaiting = false;
};

// Gives NVIDIA's RM the laptop's VBIOS (nvrml_rom.h). It has to be there before NVDAStartupWeb's probe, which brings the
// card up. IOKit first picks every driver that matches and loads its kext, then probes them by score, so the higher score
// is what puts this one first. Making NVDAStartupWeb match on a property set here does not work: it is then not picked in
// this round, and Apple's IONDRVFramebuffer takes its match category. probe does all the work and never starts anything.
class NVRMLegacyRom : public IOService {
    OSDeclareDefaultStructors(NVRMLegacyRom)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
};

OSDefineMetaClassAndStructors(NVRMLegacy, IOService)
OSDefineMetaClassAndStructors(NVRMLegacyRom, IOService)
OSDefineMetaClassAndStructors(NVRMLegacyClient, IOUserClient)

// ---------------------------------------------------------------------------------------------------------------
// The laptop's VBIOS

static int readAcpiRom(void *ctx, uint32_t off, uint8_t *dst)
{
    OSNumber *o = OSNumber::withNumber(off, 32), *l = OSNumber::withNumber(kNvrmlRomChunk, 32);
    OSObject *args[] = { o, l }, *res = nullptr;
    int got = -1;
    if (o && l && ((IOACPIPlatformDevice *)ctx)->evaluateObject("_ROM", &res, args, 2) == kIOReturnSuccess)
        if (OSData *d = OSDynamicCast(OSData, res)) {
            const unsigned n = d->getLength() < kNvrmlRomChunk ? d->getLength() : kNvrmlRomChunk;
            memcpy(dst, d->getBytesNoCopy(), n);
            got = (int)n;
        }
    OSSafeReleaseNULL(res); OSSafeReleaseNULL(o); OSSafeReleaseNULL(l);
    return got;
}

static void supplyRom(IOPCIDevice *pci)
{
    uint32_t on = 1;
    PE_parse_boot_argn("nvrmlrom", &on, sizeof on);
    if (!on) { LOG("VBIOS: nvrmlrom=0, the laptop's firmware is not asked"); return; }
    if (pci->getProperty("NVDA,BMP")) { LOG("VBIOS: NVDA,BMP is set already, kept"); return; }
    OSObject *held = pci->copyProperty("acpi-device");
    // By name, as NVIDIA's own driver does it: no link against the ACPI family
    IOACPIPlatformDevice *acpi = held && held->metaCast("IOACPIPlatformDevice") ? (IOACPIPlatformDevice *)held : nullptr;
    if (!acpi || acpi->validateObject("_ROM") != kIOReturnSuccess) LOG("VBIOS: none in this Mac's firmware; the card has to have its own");
    else if (NvRmIsInitialized()) LOG("VBIOS: too late, NVIDIA's RM is already up");
    else if (uint8_t *buf = (uint8_t *)IOMallocZero(kNvrmlRomMax)) {
        const char *why = "";
        const uint16_t dev = pci->configRead16(kIOPCIConfigDeviceID);
        const uint32_t n = nvrml_rom_read(readAcpiRom, acpi, buf, pci->configRead16(kIOPCIConfigVendorID), dev, &why);
        OSData *d = n ? OSData::withBytes(buf, n) : nullptr;
        if (d && pci->setProperty("NVDA,BMP", d)) LOG("VBIOS: %u bytes for 10de:%04x from the laptop's firmware", n, dev);
        else LOG("VBIOS: the laptop's firmware image is not used: %s", n ? "no memory" : why);
        OSSafeReleaseNULL(d);
        IOFree(buf, kNvrmlRomMax);
    }
    OSSafeReleaseNULL(held);
}

IOService *NVRMLegacyRom::probe(IOService *provider, SInt32 *)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || pci->getProperty("nvrml-rom")) return nullptr;
    supplyRom(pci);
    pci->setProperty("nvrml-rom", "checked");
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// Service

// The RM's id of the card on PCI bus `bus` (the only one it lists, if none is on that bus), 0 when it lists no card.
// NvRmIsInitialized says only that the RM is there; this is what says that it took the card.
static NvU32 attachedGpu(NvU32 bus)
{
    NvU32 c = 0, ids[32], id = 0;
    if (NvRmAllocRoot(&c) != NV_OK) return 0;
    for (NvU32 &i : ids) i = ~0u;
    if (NvRmControl(c, c, 0x201, ids, sizeof ids) == NV_OK)      // GPU_GET_ATTACHED_IDS, as nvrml_accel.h
        for (NvU32 i : ids) if (i != ~0u && (!id || ((i >> 8) & 0xFF) == bus)) id = i;
    NvRmFree(c, c, c);
    return id;
}

bool NVRMLegacy::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fLock = IOLockAlloc();
    fAccelLock = IOLockAlloc();
    if (!fLock || !fAccelLock) return false;
    if (!PE_parse_boot_argn("nvrmlchan", &gChanValve, sizeof gChanValve)) gChanValve = 0;
    if (gChanValve) LOG("nvrmlchan=%u: GPU channels for every account (%s)", gChanValve,
                        gChanValve == 1 ? "physical-mode copies denied" : "the RM's own channel privilege");
    setName("NVRMLegacy");
    // The RM brings the card up when WindowServer first opens the web driver's framebuffer, and WindowServer starts only
    // when every driver's start() has returned. Waiting here would hold up the very thing waited for.
    thread_t t = nullptr;
    fWaiting = true;
    retain();
    if (kernel_thread_start(waitForRm, this, &t) != KERN_SUCCESS) { fWaiting = false; release(); return false; }
    thread_deallocate(t);
    return true;
}

void NVRMLegacy::waitForRm(void *self, wait_result_t)
{
    NVRMLegacy *me = (NVRMLegacy *)self;
    LOG("waiting for NVIDIA's RM to start the card");
    for (int i = 0; i < 6000 && !me->fStop && !NvRmIsInitialized(); i++) IOSleep(100);
    NvU32 gpu = 0;
    if (!me->fStop && NvRmIsInitialized())
        for (int i = 0; i < 100 && !me->fStop && !(gpu = attachedGpu(me->fPci->getBusNumber())); i++) IOSleep(100);
    if (gpu && !me->fStop) me->claim(gpu);
    else if (!me->fStop) LOG("%s", NvRmIsInitialized() ? "NVIDIA's RM is up, but it does not list the card" : "NVIDIA's RM did not come up in 10 minutes");
    me->fWaiting = false;
    me->release();
    thread_terminate(current_thread());
}

// The RM has the card: from here on clients and NVAccel are served.
void NVRMLegacy::claim(NvU32 gpu)
{
    LOG("NVIDIA's RM started the card, GPU id 0x%x", gpu);
    fPci->setProperty("nvrml-gpu-id", gpu, 32);
    joinPower();
    fReady = true;
    registerService();
    // NVAccel starts only on a card with this property (the same handshake NVRM.kext gives it).
    fPci->setProperty("nvrm-claimed", kOSBooleanTrue);
    LOG("ready on %04x:%04x", fPci->configRead16(kIOPCIConfigVendorID), fPci->configRead16(kIOPCIConfigDeviceID));
    // NVAccel was refused while the card was not claimed, so the card is offered again (#777). A driver already running on
    // it keeps its match category.
    fPci->registerService();
}

// ---------------------------------------------------------------------------------------------------------------
// System sleep (nvrml_sleep.h)

// Under the card's IOPCIDevice, so this driver goes down before the slot loses power and comes back after it has power again.
void NVRMLegacy::joinPower()
{
    static IOPMPowerState states[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    uint32_t on = 1;
    PE_parse_boot_argn("nvrmlsleep", &on, sizeof on);
    if (!on) { setProperty("nvrml-sleep", "off (nvrmlsleep=0)"); LOG("sleep: off, the card is lost when the Mac sleeps"); return; }
    PMinit();
    fPci->joinPMtree(this);
    registerPowerDriver(this, states, 2);
    changePowerStateTo(1);
    fPmJoined = true;
    setProperty("nvrml-sleep", "ready");
    LOG("sleep: the card is saved before the Mac sleeps and restored after it wakes");
}

// The apps' own mappings of the card. While held, an access waits in the kernel's page fault until the card is back, instead
// of reading a card that is half restored. (System memory that is not one contiguous run stays usable, which does no harm.)
void NVRMLegacy::holdApps(bool on)
{
    for (NVRMLegacyClient *c : fConns)
        for (MapRec *m = c ? c->fMaps : nullptr; m; m = m->next) m->md->redirect(nullptr, on);
}

// Never waits without a limit: a request that hangs inside the RM keeps its lock, and must not take the Mac's sleep along.
// False when the state was not set: a lock was not to be had, or `turn` is over (this step was given up on).
bool NVRMLegacy::setPm(NvrmlPm s, const char *text, UInt32 turn)
{
    bool a = false, b = false;
    for (int i = 0; i < (s == kPmLost ? 200 : 1000) && !b; i++) {
        if (!a) a = IOLockTryLock(fLock);
        if (a) b = IOLockTryLock(fAccelLock);
        if (!b) IOSleep(10);
    }
    const bool mine = turn == fPmTurn, set = mine && (b || s == kPmLost);
    if (b && mine) holdApps(s == kPmAsleep);
    if (set) { fPm = s; IOLockWakeup(fLock, (void *)&fPm, false); }
    if (b) IOLockUnlock(fAccelLock);
    if (a) IOLockUnlock(fLock);
    if (set) setProperty("nvrml-sleep", text);
    return set;
}

bool NVRMLegacy::gate(IOLock *held)
{
    AbsoluteTime until = 0;
    for (bool late = false;;) {
        const NvrmlGateStep g = nvrml_gate(fPm, late);
        if (g != kGateWait) return g == kGateGo;
        if (!until) clock_interval_to_deadline(45, kSecondScale, &until);      // does not run while the Mac sleeps
        late = IOLockSleepDeadline(held, (void *)&fPm, until, THREAD_UNINT) == THREAD_TIMED_OUT;
    }
}

bool NVRMLegacy::startStep(thread_continue_t step)
{
    thread_t t = nullptr;
    OSIncrementAtomic((volatile SInt32 *)&fPmTurn);
    fStep = 1;
    retain();
    if (kernel_thread_start(step, this, &t) != KERN_SUCCESS) { fStep = 0; release(); return false; }
    thread_deallocate(t);
    return true;
}

bool NVRMLegacy::waitForStep(unsigned seconds)
{
    for (unsigned i = 0; fStep && i < seconds * 100; i++) IOSleep(10);
    return !fStep;
}

// Each step runs on a thread of its own. Going to sleep waits for it, for a limited time: an RM that hangs costs the card,
// not the Mac. Waking does not wait at all, so the Mac's screen never depends on this card.
IOReturn NVRMLegacy::setPowerState(unsigned long ordinal, IOService *)
{
    if (!fPmJoined || fStop) return kIOPMAckImplied;
    if (ordinal == 0) cardSleep(); else cardWake();
    return kIOPMAckImplied;
}

void NVRMLegacy::cardSleep()
{
    const bool idle = waitForStep(40);                  // a wake that is still being worked on
    if (lost() || (idle && fPm == kPmAsleep)) return;
    const char *why = !idle ? "lost: waking took too long" : nullptr;
    if (idle && (!startStep(sleepThread) || !waitForStep(30))) why = "lost: saving the card took too long";
    if (why) { OSIncrementAtomic((volatile SInt32 *)&fPmTurn); LOG("sleep: %s", why); setPm(kPmLost, why, fPmTurn); }
}

void NVRMLegacy::cardWake()
{
    if (fPm == kPmAsleep && !fStep && !startStep(wakeThread)) setPm(kPmLost, "lost: no thread to wake the card", fPmTurn);
}

// The same two steps while the Mac stays awake and the card keeps its power, so a fault shows on a working screen first.
IOReturn NVRMLegacy::practice()
{
    if (!fPmJoined) return kIOReturnUnsupported;
    if (!OSCompareAndSwap(0, 1, &fPractice)) return kIOReturnBusy;
    LOG("practice: saving and restoring the card, the Mac stays awake");
    cardSleep();
    IOSleep(1000);
    cardWake();
    if (!waitForStep(40)) { OSIncrementAtomic((volatile SInt32 *)&fPmTurn); setPm(kPmLost, "lost: waking took too long", fPmTurn); }
    fPractice = 0;
    return fPm == kPmRunning ? kIOReturnSuccess : kIOReturnDeviceError;
}

void NVRMLegacy::sleepThread(void *self, wait_result_t)
{
    NVRMLegacy *me = (NVRMLegacy *)self;
    const UInt32 turn = me->fPmTurn;
    const uint64_t t0 = mach_absolute_time();
    IOLockLock(me->fAccelLock);
    const bool up = me->fAccel.ready(me->fPci->getBusNumber());
    IOLockUnlock(me->fAccelLock);
    me->fSleeps++;
    LOG("sleep #%u: saving the card", me->fSleeps);
    const char *why = !up ? "the RM gives no access to the card" : !me->setPm(kPmAsleep, "asleep", turn) ? "a request to the card did not end" : nullptr;
    if (!why) {
        IOSleep(200);                   // no more work comes in; this lets the card finish what it has
        why = nvrml_card_sleep(*me);
    }
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    LOG("sleep #%u: %s, %llu ms, %u channels", me->fSleeps, why ? why : "saved", ns / 1000000ULL, me->fRunCount);
    // Not saved: the RM must not be asked to restore it.
    if (why) me->setPm(kPmLost, why, turn);
    me->fStep = 0;
    me->release();
    thread_terminate(current_thread());
}

void NVRMLegacy::wakeThread(void *self, wait_result_t)
{
    NVRMLegacy *me = (NVRMLegacy *)self;
    const UInt32 turn = me->fPmTurn;
    const uint64_t t0 = mach_absolute_time();
    LOG("wake #%u: restoring the card", me->fSleeps);
    const char *why = nvrml_card_wake(*me);
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    LOG("wake #%u: %s, %llu ms", me->fSleeps, why ? why : "the card is back, its memory was kept", ns / 1000000ULL);
    if (!why) me->setProperty("nvrml-sleep-count", me->fSleeps, 32);
    me->setPm(why ? kPmLost : kPmRunning, why ? why : "ready", turn);
    me->fStep = 0;
    me->release();
    thread_terminate(current_thread());
}

NvU32 NVRMLegacy::rmPower(char screen, unsigned action)
{
    return NvRmPowerManagement(fAccel.client(), fAccel.device(), (NvU8)screen, action, nullptr);
}

bool NVRMLegacy::saveBus()
{
    if (!fRegs) fRegs = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!fRegs) return false;
    fCmd = fPci->configRead16(kIOPCIConfigCommand);
    for (unsigned i = 0; i < 6; i++) fBar[i] = fPci->configRead32(kIOPCIConfigBaseAddress0 + i * 4);
    fBoot0 = *(volatile UInt32 *)fRegs->getVirtualAddress();        // PMC_BOOT_0: the chip's own name
    return fBoot0 && fBoot0 != 0xFFFFFFFFu;
}

bool NVRMLegacy::canPower()
{
    const IOVirtualAddress r = fRegs->getVirtualAddress();
    return !nvrml_no_display(fBoot0, *(volatile UInt32 *)(r + 0x021c04));
}

// IOPCIFamily restores the card's configuration. Checked, and put right where it differs, before the RM touches a register.
bool NVRMLegacy::restoreBus()
{
    for (int i = 0; i < 60 && fPci->configRead16(kIOPCIConfigVendorID) != 0x10de; i++) IOSleep(50);
    if (fPci->configRead16(kIOPCIConfigVendorID) != 0x10de) return false;
    unsigned moved = 0;
    for (unsigned i = 0; i < 6; i++) if (fPci->configRead32(kIOPCIConfigBaseAddress0 + i * 4) != fBar[i]) moved++;
    if (moved) {
        fPci->configWrite16(kIOPCIConfigCommand, fPci->configRead16(kIOPCIConfigCommand) & ~kIOPCICommandMemorySpace);
        for (unsigned i = 0; i < 6; i++) fPci->configWrite32(kIOPCIConfigBaseAddress0 + i * 4, fBar[i]);
    }
    const UInt16 want = kIOPCICommandMemorySpace | kIOPCICommandBusMaster, cmd = fPci->configRead16(kIOPCIConfigCommand);
    if ((cmd & want) != (fCmd & want)) fPci->configWrite16(kIOPCIConfigCommand, cmd | (fCmd & want));
    bool ok = true;
    for (unsigned i = 0; i < 6; i++) if (fPci->configRead32(kIOPCIConfigBaseAddress0 + i * 4) != fBar[i]) ok = false;
    LOG("wake #%u: on the bus, %u address registers put back, command 0x%04x", fSleeps, moved, fPci->configRead16(kIOPCIConfigCommand));
    return ok;
}

bool NVRMLegacy::answers()
{
    UInt32 v = 0;
    for (int i = 0; i < 40; i++) {
        if ((v = *(volatile UInt32 *)fRegs->getVirtualAddress()) == fBoot0) return true;
        IOSleep(50);
    }
    LOG("wake #%u: the chip reads 0x%08x, was 0x%08x", fSleeps, v, fBoot0);
    return false;
}

// Remembers every running channel and waits until it has done its work. By handle: the connections' records are not touched.
bool NVRMLegacy::channelsIdle()
{
    if (fRun) IOFree(fRun, fRunCount * sizeof *fRun);
    fRun = nullptr; fRunCount = 0;
    NvU32 n = 0, k = 0;
    IOLockLock(fLock);
    for (NVRMLegacyClient *s : fConns) if (s) n += s->fRm.runningChannels(nullptr, 0);
    if (n && (fRun = (NvrmlChannel *)IOMallocZero(n * sizeof *fRun)))
        for (NVRMLegacyClient *s : fConns) if (s) k += s->fRm.runningChannels(fRun + k, n - k);
    IOLockUnlock(fLock);
    if (n && !fRun) return false;
    fRunCount = n;
    for (NvU32 i = 0; i < n; i++) {
        const NvrmlChannel &c = fRun[i];
        const NvU32 st = NvRmIdleChannels(c.client, c.device, c.h, 1, nullptr, nullptr, nullptr, kNvrmlIdleFlags, kNvrmlIdleWait);
        if (st != NV_OK) { LOG("channel 0x%x of 0x%x: still busy, 0x%x", c.h, c.client, st); return false; }
    }
    return true;
}

// The RM brings the channels back itself. This starts one that it left out, and changes nothing on one that runs.
bool NVRMLegacy::channelsStart()
{
    bool ok = true;
    for (NvU32 i = 0; i < fRunCount; i++) {
        NvU8 q[8] = { 1 };
        const NvU32 st = NvRmControl(fRun[i].client, fRun[i].h, 0xA06F0103, q, 1);      // as Nvrml387::schedule
        if (st != NV_OK) { ok = false; LOG("channel 0x%x of 0x%x: start refused, 0x%x", fRun[i].h, fRun[i].client, st); }
    }
    return ok;
}

// Two members of IOGraphicsFamily that its headers do not declare. Both are exported.
extern "C" IOService *IOFB_copyController(IOFramebuffer *fb, int how) __asm("__ZN13IOFramebuffer14copyControllerEi");
extern "C" void IOFB_unhook(void *controller, IOFramebuffer *fb) __asm("__ZN14IOFBController8unhookFBEP13IOFramebuffer");

struct NvrmlFbPeek : public IOFramebuffer {      // reads two flags the family keeps for its subclasses
    static bool isDead(IOFramebuffer *fb)   { return ((NvrmlFbPeek *)fb)->dead; }
    static bool isOpened(IOFramebuffer *fb) { return ((NvrmlFbPeek *)fb)->opened; }
};

struct NvrmlGate : public IOWorkLoop {
    static void close(IOWorkLoop *w) { ((NvrmlGate *)w)->closeGate(); }
    static void open(IOWorkLoop *w)  { ((NvrmlGate *)w)->openGate(); }
};

// See nvrml_screens.h. Everything is decided and done with the family's two gates closed, in the order the family closes them.
IOReturn NVRMLegacy::releaseScreens()
{
    enum { kMax = 8, kSlots = 32 };
    IOFramebuffer *fb[kMax] = {};
    unsigned n = 0;
    bool more = false;
    OSIterator *it = IORegistryIterator::iterateOver(fPci, gIOServicePlane, kIORegistryIterateRecursively);
    if (!it) return kIOReturnNoMemory;
    while (OSObject *o = it->getNextObject()) {
        IOFramebuffer *f = OSDynamicCast(IOFramebuffer, o);
        if (!f) continue;
        if (n == kMax) { more = true; break; }
        f->retain();
        fb[n++] = f;
    }
    it->release();

    NvrmlScreensVerdict v = more ? kScreensOdd : n ? kScreensRelease : kScreensNone;
    IOWorkLoop *sys = n ? fb[0]->getGraphicsSystemWorkLoop() : nullptr;
    if (v == kScreensRelease && !sys) v = kScreensNotTried;
    if (v == kScreensRelease) {
        NvrmlGate::close(sys);
        NvrmlScreen s[kMax] = {};
        IOService *c = nullptr;
        for (unsigned i = 0; i < n; i++) {
            s[i].dead = NvrmlFbPeek::isDead(fb[i]);
            s[i].opened = NvrmlFbPeek::isOpened(fb[i]);
            if (!fb[i]->getWorkLoop()) continue;            // no controller yet; copyController would make one
            IOService *x = IOFB_copyController(fb[i], 2);
            s[i].controller = x;
            if (!c) c = x; else if (x) x->release();
        }
        IOWorkLoop *own = fb[0]->getWorkLoop();
        if (own) NvrmlGate::close(own);
        // struct IOFBController: the framebuffers by index at 0x18, the highest index in use at 0x194.
        const void *const *slots = c ? (const void *const *)((const char *)c + 0x18) : nullptr;
        const uint32_t top = c ? *(const uint32_t *)((const char *)c + 0x194) : kSlots;
        v = nvrml_screens_check(s, (const void *const *)fb, n, slots, c && top < kSlots ? top + 1 : 0);
        if (v == kScreensRelease) for (unsigned i = 0; i < n; i++) IOFB_unhook(c, fb[i]);
        if (own) NvrmlGate::open(own);
        NvrmlGate::open(sys);
        if (c) c->release();
    }
    for (unsigned i = 0; i < n; i++) fb[i]->release();
    LOG("empty screens on the card: %u, %s", n, nvrml_screens_text(v));
    setProperty("nvrml-screens", nvrml_screens_text(v));
    return v == kScreensRelease || v == kScreensNone ? kIOReturnSuccess : v == kScreensNotTried ? kIOReturnNotReady : kIOReturnUnsupported;
}

// Root only. {"nvrml-metal" = 1 or 2} starts NVAccel on the running card, as the boot-args nvaccel=1 and nvrmlchan=1 or 2
// would. It lasts until the next restart, so a crash in the Metal path does not come back at every start.
// {"nvrml-screens" = 1} takes the card's empty screens out of the display power vote, also until the next restart.
// {"nvrml-sleep" = 1} saves and restores the card once, as system sleep does, while the Mac stays awake.
IOReturn NVRMLegacy::setProperties(OSObject *props)
{
    OSDictionary *d = OSDynamicCast(OSDictionary, props);
    OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject("nvrml-metal")) : nullptr;
    OSNumber *w = d ? OSDynamicCast(OSNumber, d->getObject("nvrml-screens")) : nullptr;
    OSNumber *p = d ? OSDynamicCast(OSNumber, d->getObject("nvrml-sleep")) : nullptr;
    if (!n && !w && !p) return IOService::setProperties(props);
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
    if (!fReady || lost()) return kIOReturnNotReady;
    if (w) {
        if (w->unsigned32BitValue() != 1) return kIOReturnBadArgument;
        IOLockLock(fLock);
        const bool done = fScreensOut;
        fScreensOut = true;                 // one caller at a time, and never twice
        IOLockUnlock(fLock);
        if (!done) {
            const IOReturn r = releaseScreens();
            if (r != kIOReturnSuccess) { IOLockLock(fLock); fScreensOut = false; IOLockUnlock(fLock); return r; }
        }
        if (!n && !p) return kIOReturnSuccess;
    }
    if (p) {
        const IOReturn r = p->unsigned32BitValue() == 1 ? practice() : kIOReturnBadArgument;
        if (r != kIOReturnSuccess || !n) return r;
    }
    const uint32_t v = n->unsigned32BitValue();
    if (v != 1 && v != 2) return kIOReturnBadArgument;
    gChanValve = v;
    LOG("Metal asked for until the next restart (channels %u)", v);
    fPci->setProperty("nvrml-metal", kOSBooleanTrue);
    fPci->registerService();        // offers the card to NVAccel again
    return kIOReturnSuccess;
}

void NVRMLegacy::stop(IOService *provider)
{
    fStop = true;
    while (fWaiting) IOSleep(10);
    if (fPmJoined) { PMstop(); fPmJoined = false; }
    waitForStep(40);
    OSSafeReleaseNULL(fRegs);
    if (fRun) { IOFree(fRun, fRunCount * sizeof *fRun); fRun = nullptr; fRunCount = 0; }
    if (fAccelLock) { IOLockLock(fAccelLock); if (!lost()) fAccel.stop(); IOLockUnlock(fAccelLock); IOLockFree(fAccelLock); fAccelLock = nullptr; }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOService::stop(provider);
}

IOReturn NVRMLegacy::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                   IOUserClient **handler)
{
    if (type != kTypeCtl && type != kTypeDev) return kIOReturnBadArgument;
    if (!fReady || lost()) return kIOReturnNotReady;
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
// The memory, GPU-address and surface calls that NullMoth's framebuffer and NVRM.kext serve on an RTX card go to fAccel.
IOReturn NVRMLegacy::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo("nvNewAccelClient")) {
        IOUserClient **out = (IOUserClient **)p3;
        const UInt32 type = (UInt32)(uintptr_t)p2;
        if (!out || !p1 || (type != kTypeCtl && type != kTypeDev)) return kIOReturnBadArgument;
        *out = nullptr;
        if (!fReady || lost()) return kIOReturnNotReady;
        NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);
        if (!c) return kIOReturnNoMemory;
        c->setOwner(this);
        if (!c->initWithTask((task_t)p1, nullptr, type, nullptr)) { c->release(); return kIOReturnNoResources; }
        *out = c;
        return kIOReturnSuccess;
    }
    enum { kAllocVram, kFreeVram, kHandles, kVaAlloc, kVaMap, kVaFree, kShare, kPageOff };
    static const char *const names[] = { NVRM_VRAM_FN_ALLOC, NVRM_VRAM_FN_FREE, NVRM_GPUVA_FN_HANDLES, NVRM_GPUVA_FN_ALLOC,
                                         NVRM_GPUVA_FN_MAP, NVRM_GPUVA_FN_FREE, NVRM_SS_FN_RM, NVRM_SS_FN_PAGEOFF };
    for (unsigned i = 0; fn && p1 && fAccelLock && i < sizeof names / sizeof names[0]; i++) {
        if (!fn->isEqualTo(names[i])) continue;
        IOReturn r = kIOReturnNotReady;
        if (!fReady) return r;
        IOLockLock(fAccelLock);
        if (gate(fAccelLock) && fAccel.ready(fPci->getBusNumber())) {
            bool ok = true;
            switch (i) {
            case kAllocVram: ok = fAccel.allocVram((struct NVRMVramRequest *)p1); break;
            case kFreeVram:  ok = fAccel.freeVram((struct NVRMVramRequest *)p1); break;
            case kHandles:   ok = fAccel.handles((struct NVRMRmHandles *)p1); break;
            case kVaAlloc:   ok = fAccel.vaAlloc((struct NVRMGpuVaRequest *)p1); break;
            case kVaMap:     ok = fAccel.vaMap((struct NVRMGpuVaRequest *)p1); break;
            case kVaFree:    ok = fAccel.vaFree((struct NVRMGpuVaRequest *)p1); break;
            case kShare:     fAccel.share((struct NVRMSurfShareRm *)p1); break;        // these two answer in ->status
            case kPageOff:   fAccel.pageOff((struct NVRMSurfPageoff *)p1); break;
            }
            r = ok ? kIOReturnSuccess : i == kAllocVram ? kIOReturnNoMemory : kIOReturnError;
        }
        IOLockUnlock(fAccelLock);
        return r;
    }
    // Anything else (nvFlipToSurface, nvScanoutInfo, ...) gets IOService's answer: unsupported.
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
    for (MapRec **l = &fMaps; *l; ) {
        if ((*l)->hClient != hClient || (hMemory && (*l)->hMemory != hMemory)) l = &(*l)->next;
        else dropMap(l);
    }
}

NV_STATUS NVRMLegacyClient::dropMap(MapRec **link)
{
    MapRec *m = *link;
    *link = m->next;
    m->md->redirect(nullptr, true);
    m->umap->unmap(); m->umap->release();
    m->md->release();
    NV_STATUS st = fOwner->lost() ? NV_ERR_GPU_IS_LOST : NvRmUnmapMemory(m->hClient, m->hDevice, m->hMemory, m->kva, 0);
    IOFree(m, sizeof *m);
    fOwner->fMapCount--;
    return st;
}

IOReturn NVRMLegacyClient::clientClose(void)
{
    if (OSCompareAndSwap(0, 1, &fClosed) && fOwner) {
        IOLockLock(fOwner->fLock);
        // With the card lost after sleep the RM is not called again: the app's mappings go, but what the RM holds (and the
        // host memory it may still point at) stays until the next restart.
        const bool card = fOwner->gate(fOwner->fLock);
        // Freeing an RM client frees every object under it; drop its CPU mappings and host imports first.
        for (NvU32 &h : fClients) {
            if (!h) continue;
            releaseMaps(h, 0);
            if (card) releaseHostMem(h, 0);
            IOLockLock(fOwner->fAccelLock); fOwner->fAccel.forget(h); IOLockUnlock(fOwner->fAccelLock);
            if (card) fRm.free(h, h, h);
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
    fRm.destroy();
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
    IOReturn r = cmd == NVRM_ESC_SURF_VRAM || cmd == NVRM_ESC_SURF_DIRTY ? me->surfaceEsc(cmd, buf, size) : me->esc(cmd, buf, size);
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
    case NV2080_CTRL_CMD_GPU_GET_SHORT_NAME_STRING:
    case NV2080_CTRL_CMD_GR_CTXSW_PREEMPTION_BIND:
    case NV2080_CTRL_CMD_GR_CTXSW_ZCULL_BIND:
    case NV2080_CTRL_CMD_GR_SET_CTXSW_PREEMPTION_MODE:
    case NV2080_CTRL_CMD_MC_GET_ARCH_INFO:
    case NV2080_CTRL_CMD_PERF_BOOST:
    case NV2080_CTRL_CMD_TIMER_GET_TIME:
    case NV906F_CTRL_CMD_GET_MMU_FAULT_INFO:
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
        if (v2->grInfoListSize > NV0080_CTRL_GR_INFO_MAX_SIZE) return NV_ERR_INVALID_ARGUMENT;
        for (NvU32 i = 0; i < v2->grInfoListSize; i++) {
            NvU32 data = 0;
            NV_STATUS st = fRm.grInfo(p->hClient, p->hObject, v2->grInfoList[i].index, &data);
            if (st != NV_OK) return st;
            v2->grInfoList[i].data = data;
        }
        return NV_OK;
    }
    case NV2080_CTRL_CMD_GR_GET_GPC_MASK:
    case NV2080_CTRL_CMD_GR_GET_TPC_MASK: {
        const bool gpc = p->cmd == NV2080_CTRL_CMD_GR_GET_GPC_MASK;
        if (p->paramsSize != (gpc ? sizeof(NV2080_CTRL_GR_GET_GPC_MASK_PARAMS) : sizeof(NV2080_CTRL_GR_GET_TPC_MASK_PARAMS)))
            return NV_ERR_INVALID_PARAM_STRUCT;
        NvU32 gpcs = 0, perGpc = 0, tpcs = 0;
        NV_STATUS st = fRm.topology(p->hClient, p->hObject, &gpcs, &perGpc, &tpcs);
        if (st != NV_OK) return st;
        if (gpc) ((NV2080_CTRL_GR_GET_GPC_MASK_PARAMS *)kparams)->gpcMask = Nvrml387::lowBits(gpcs);
        else {
            auto *t = (NV2080_CTRL_GR_GET_TPC_MASK_PARAMS *)kparams;
            t->tpcMask = Nvrml387::lowBits(Nvrml387::tpcsInGpc(t->gpcId, gpcs, perGpc, tpcs));
        }
        return NV_OK;
    }
    case NV2080_CTRL_CMD_GPU_GET_NAME_STRING:
        return fRm.nameString(p->hClient, p->hObject, kparams, p->paramsSize);
    case NVA06F_CTRL_CMD_GPFIFO_SCHEDULE:
        return fRm.schedule(p->hClient, p->hObject, *(const NvU8 *)kparams != 0);
    case NVA06F_CTRL_CMD_BIND:
        return NV_OK;          // this RM ties a channel to its engine when the engine object is made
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
    case 0x90f1: return 0;     // FERMI_VASPACE_A: the device's own address space, whatever is asked for
    case 0x0002: return 32;    // NV01_CONTEXT_DMA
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
        NV_STATUS st = fRm.allocRoot(&h);
        if (st != NV_OK) return st;
        if (!addClient(h)) { fRm.free(h, h, h); return NV_ERR_INSUFFICIENT_RESOURCES; }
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
    if (sz == 0 || NvP64_VALUE(p->pAllocParms) == NULL)
        return fRm.alloc(p->hRoot, p->hObjectParent, &p->hObjectNew, p->hClass, NULL);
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
    } else if (p->hClass == NV01_DEVICE_0) {   // whose address space the device shares: only one of the caller's own
        NV0080_ALLOC_PARAMETERS *d = (NV0080_ALLOC_PARAMETERS *)k;
        if (d->hClientShare && !ownsClient(d->hClientShare)) { IOFree(k, sz); return NV_ERR_INVALID_CLIENT; }
    }
    NV_STATUS st = fRm.alloc(p->hRoot, p->hObjectParent, &p->hObjectNew, p->hClass, k);
    if (st == NV_OK) copyout(k, (user_addr_t)NvP64_VALUE(p->pAllocParms), sz);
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
    if (!slot || !fRm.room()) return NV_ERR_INSUFFICIENT_RESOURCES;
    if (!fRm.deviceOf(p->hRoot, p->hObjectParent)) return NV_ERR_INVALID_OBJECT_PARENT;
    if (!p->hObjectNew) p->hObjectNew = fRm.newHandle(p->hRoot);
    else if (fRm.find(p->hRoot, p->hObjectNew)) return NV_ERR_INSERT_DUPLICATE_NAME;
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
    fRm.record(p->hRoot, p->hObjectNew, p->hObjectParent, p->hClass, kObjHostmem)->size = len;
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
    // Memory within its size, or a channel's control page. Never a device or subdevice: those map the register aperture.
    const NvrmlObj *o = fRm.find(p->hClient, p->hMemory);
    if (!o) return NV_ERR_INVALID_OBJECT_HANDLE;
    const NvU64 size = o->kind == kObjChannel ? (NvU64)PAGE_SIZE
                     : o->kind == kObjVram || o->kind == kObjSysmem || o->kind == kObjHostmem ? o->size : 0;
    if (p->offset > size || p->length > size - p->offset) return NV_ERR_INVALID_LIMIT;
    if (fOwner->fMapCount >= kMaxMaps || (!fSystem && userShareFull(fOwner->fMapCount, kMaxMaps))) return NV_ERR_INSUFFICIENT_RESOURCES;
    MapRec *m = (MapRec *)IOMallocZero(sizeof(MapRec));
    if (!m) return NV_ERR_NO_MEMORY;
    // The caller's choice for framebuffer memory. System memory is write-combined in this RM, and a second mapping of
    // the same page with another cache type is undefined on x86.
    const IOOptionBits cache = o->kind == kObjSysmem ? (IOOptionBits)kIOMapWriteCombineCache : (IOOptionBits)cachingOf(p->flags);
    void *kva = nullptr;
    NV_STATUS st = NvRmMapMemory(p->hClient, p->hDevice, p->hMemory, p->offset, p->length, &kva, p->flags & DRF_SHIFTMASK(NVOS33_FLAGS_ACCESS));
    if (st != NV_OK) { IOFree(m, sizeof *m); return st; }
    const uintptr_t base = (uintptr_t)kva & ~(uintptr_t)PAGE_MASK;
    const NvU64 off = (uintptr_t)kva & PAGE_MASK;
    IOMemoryDescriptor *md = describePages(round_page(p->length + off) / PAGE_SIZE,
                                           [base](NvU64 i) { return nvrml_phys((void *)(base + i * PAGE_SIZE)); });
    IOMemoryMap *umap = md ? md->createMappingInTask(fTask, 0, kIOMapAnywhere | cache) : nullptr;
    if (!umap) {
        NvRmUnmapMemory(p->hClient, p->hDevice, p->hMemory, kva, 0);
        IOFree(m, sizeof *m);
        if (!md) return NV_ERR_INVALID_ADDRESS;
        md->release();
        return NV_ERR_NO_MEMORY;
    }
    const NvU64 uva = umap->getVirtualAddress() + off;
    *m = MapRec{ fMaps, uva, p->hClient, p->hDevice, p->hMemory, kva, p->length, md, umap };
    fMaps = m; fOwner->fMapCount++;
    p->pLinearAddress = (NvP64)uva;
    return NV_OK;
}

NV_STATUS NVRMLegacyClient::unmapMemory(NVOS34_PARAMETERS *p)
{
    if (!ownsClient(p->hClient)) return NV_ERR_INVALID_CLIENT;
    for (MapRec **l = &fMaps; *l; l = &(*l)->next)
        if ((*l)->cookie == (NvU64)p->pLinearAddress && (*l)->hClient == p->hClient) return dropMap(l);
    return NV_ERR_INVALID_ARGUMENT;
}

// Mappings are made in mapMemory; nothing is handed out through IOConnectMapMemory.
IOReturn NVRMLegacyClient::clientMemoryForType(UInt32, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }

// ---------------------------------------------------------------------------------------------------------------
// Escape dispatch

// A surface's VRAM for the caller, or a mark on it: NVAccel's to answer. Outside fLock, because NVAccel calls back into
// this kext and may be waited for by a thread that holds its own lock.
IOReturn NVRMLegacyClient::surfaceEsc(uint32_t cmd, void *data, uint32_t size)
{
    if (size != sizeof(struct NVRMSurfShareEsc)) return kIOReturnBadArgument;
    struct NVRMSurfShareEsc *ss = (struct NVRMSurfShareEsc *)data;
    ss->status = NVRM_SS_OFF;
    if (cmd == NVRM_ESC_SURF_VRAM) {
        IOLockLock(fOwner->fLock);
        const bool own = !fClosed && ownsClient(ss->hClient);
        IOLockUnlock(fOwner->fLock);
        ss->hSrcClient = ss->hSrcMemory = 0;
        if (!own) return kIOReturnSuccess;
    }
    static IOService *accel;       // NVAccel is never unloaded; NVRM.kext keeps it the same way
    if (!accel) {
        OSDictionary *m = IOService::serviceMatching("NVAccel");
        if (m) { accel = IOService::waitForMatchingService(m, 100ULL * 1000 * 1000); m->release(); }
        if (!accel) return kIOReturnSuccess;
    }
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVACCEL_SS_FN);
    if (sym) {
        accel->callPlatformFunction(sym, false, ss, (void *)current_task(), (void *)(uintptr_t)cmd, nullptr);
        sym->release();
    }
    return kIOReturnSuccess;
}

IOReturn NVRMLegacyClient::esc(uint32_t cmd, void *data, uint32_t size)
{
    IOLockLock(fOwner->fLock);
    const bool card = fOwner->gate(fOwner->fLock);       // may wait, so before the look at fClosed
    if (fClosed) { IOLockUnlock(fOwner->fLock); return kIOReturnNotAttached; }   // nothing would free what it makes now
    if (!card) { IOLockUnlock(fOwner->fLock); return kIOReturnNotReady; }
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
        IOLockLock(fOwner->fAccelLock);      // the RM's own number for the card
        ci->gpu_id = fOwner->fAccel.ready(d->getBusNumber()) ? fOwner->fAccel.gpuId() : (NvU32)((ci->pci_info.bus << 8) | ci->pci_info.slot);
        IOLockUnlock(fOwner->fAccelLock);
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
        const bool wide = p->hObjectOld == p->hRoot || !fRm.isLeaf(p->hRoot, p->hObjectOld);
        releaseMaps(p->hRoot, wide ? 0 : p->hObjectOld);
        releaseHostMem(p->hRoot, wide ? 0 : p->hObjectOld);
        if (p->hObjectOld == p->hRoot) { IOLockLock(fOwner->fAccelLock); fOwner->fAccel.forget(p->hRoot); IOLockUnlock(fOwner->fAccelLock); }
        p->status = fRm.free(p->hRoot, p->hObjectParent, p->hObjectOld);
        if (p->status == NV_OK && p->hObjectOld == p->hRoot) dropClient(p->hRoot);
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
        p->status = fRm.mapDma(p->hClient, p->hDevice, p->hDma, p->hMemory, p->offset, p->length, p->flags, p->dmaOffset,
                               &dmaOffset);
        p->dmaOffset = dmaOffset;
        break;
    }
    case NV_ESC_RM_UNMAP_MEMORY_DMA: {
        if (size != sizeof(NVOS47_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS47_PARAMETERS *p = (NVOS47_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        p->status = fRm.unmapDma(p->hClient, p->hDevice, p->hDma, p->dmaOffset);
        break;
    }
    case NV_ESC_RM_DUP_OBJECT: {
        if (size != sizeof(NVOS55_PARAMETERS)) { r = kIOReturnBadArgument; break; }
        NVOS55_PARAMETERS *p = (NVOS55_PARAMETERS *)data;
        if (!ownsClient(p->hClient)) { p->status = NV_ERR_INVALID_CLIENT; break; }
        if (ownsClient(p->hClientSrc)) {
            const NvrmlObj *o = fRm.find(p->hClientSrc, p->hObjectSrc);
            const bool memory = o && (o->kind == kObjVram || o->kind == kObjSysmem);
            p->status = memory ? fRm.dup(p->hClient, p->hParent, &p->hObject, p->hClientSrc, p->hObjectSrc, p->flags,
                                         (NvrmlKind)o->kind, o->size, o->cls) : NV_ERR_INVALID_OBJECT_HANDLE;
            break;
        }
        IOLockLock(fOwner->fAccelLock);
        p->status = p->hClientSrc == fOwner->fAccel.client()
                  ? fOwner->fAccel.dupGranted(fRm, p->hClient, p->hParent, &p->hObject, p->hObjectSrc, p->flags) : NV_ERR_INVALID_CLIENT;
        IOLockUnlock(fOwner->fAccelLock);
        break;
    }
    default:
        r = kIOReturnUnsupported;
    }
    IOLockUnlock(fOwner->fLock);
    return r;
}
