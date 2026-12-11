/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "../nvrm_off.h"
#include <IOKit/graphics/IOGraphicsTypes.h>
#ifndef detailedTimingModeID
#define detailedTimingModeID __reservedA[0]
#endif
#include <IOKit/IOService.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include "../nvrm_ddc_abi.h"
#include <IOKit/IOLib.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSData.h>
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include "../nvrm_eld.h"
#include "../nvrm_audio_match.h"
#include "../../NMHDA/nmhda_topology.h"
#include <libkern/c++/OSArray.h>

// Every callback this driver schedules runs one at a time. A plain thread_call that is entered again while it is still
// running starts again on another thread, so a vblank or cursor callback stuck behind the display gate began a new
// thread on every vblank until the 'high' thread_call group reached its 500-thread cap and the kernel panicked (#295).
// THREAD_CALL_OPTIONS_ONCE folds those entries into one more run after the current one returns.
static inline thread_call_t nvrmfbCall(thread_call_func_t fn, thread_call_param_t param)
{
    return thread_call_allocate_with_options(fn, param, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
}
#include "nvrm-hud.h"
#include "nvrm-fb-safety.h"
#include "../nvrm_ddc_brightness_check.h"
#include "nvrmfb_scanout_reserve.h"
#include "nvrmfb_scaled_desktop.h"
#include "nvrmfb_start_rate.h"
#include "nvrm-rotation.h"
#include "../../NVRM/nvrm_display_identity.h"
#include "../../NVRM/nvrm_gopfb.h"
#include "../../NVRM/nv_rtd3_demand.h"
#include "../../NVRM/nvrm_console_abi.h"
#include <IOKit/IOMessage.h>
#include "../nvrm_ddc_vcp.h"
#include "nvrm-allocation-table.h"
#include "nvrm-head-gate.h"
#include "../../NVRM/accel/nv_iop_pixel.h"
static IORecursiveLock *startLock();
class NVRMCallReference {
    OSObject *owner;
    volatile SInt32 *outstanding;
public:
    explicit NVRMCallReference(OSObject *object, volatile SInt32 *count = nullptr) : owner(object), outstanding(count) {}
    ~NVRMCallReference() { if (outstanding) OSAddAtomic(-1, outstanding); owner->release(); }
};
class NVRMDisplayGate {
    IORecursiveLock *lock;
public:
    explicit NVRMDisplayGate(IORecursiveLock *gate) : lock(gate) { if (lock) IORecursiveLockLock(lock); }
    explicit NVRMDisplayGate(bool needed = true) : lock(needed ? startLock() : nullptr)
        { if (lock) IORecursiveLockLock(lock); }
    ~NVRMDisplayGate() { if (lock) IORecursiveLockUnlock(lock); }
    bool valid() const { return lock != nullptr; }
};
class NVRMRotationAttributesGuard {
    IOLock *lock;
public:
    explicit NVRMRotationAttributesGuard(IOLock *value) : lock(value) { if (lock) IOLockLock(lock); }
    ~NVRMRotationAttributesGuard() { if (lock) IOLockUnlock(lock); }
    bool valid() const { return lock != nullptr; }
};
static NVRMAllocationTable<struct NvKmsKapiMemory, 4096> gAllocations;
// The bundled NVKMS headers emit conversion warnings; keep them scoped to these external declarations.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
extern "C" {
#include "nvkms.h"
#include "nvrm_gpuva_abi.h"
}
#pragma clang diagnostic pop
#include "../../NVRM/nvrm_modeset_abi.h"
#include <libkern/OSAtomic.h>
#include "nvrm_vram_abi.h"
#include "../../NVRM/nvrm_copy_present.h"
#define NVRM_SS_KERNEL_ABI 1
#include "../../NVRM/nvrm_surfshare_abi.h"
#ifndef NVRM_COPY_GPU_DEFAULT
#define NVRM_COPY_GPU_DEFAULT 2 // 0 off, 1 forced, 2 validated PCI IDs only
#endif
#include "nvrm-dvi-modes.h"
#include "nvrm-sdr-depth.h"

// Surfaces may use half of a resizable BAR1 (>= 4 GB) and three quarters of a smaller one. WAS: a fixed 192 MB below
// 4 GB, which is 3/4 of the 256 MB firmware window but left a 512 MB or 1 GB BAR1 no better off (issue #27).
// A BAR1 under 256 MB (64 MB on some RTX 2060 boards) gets three quarters of itself too: the 192 MB floor promised
// three times the window, so allocations failed inside mapMemory instead of being budgeted. Unknown (0) keeps 192 MB.
static inline uint64_t nvrmVramBudget(uint64_t barLen)
{
    if (barLen >= (4ull << 30)) return barLen / 2;
    uint64_t b = barLen / 4 * 3;
    if (barLen && barLen < (256ull << 20)) return b;
    return b > NVRM_VRAM_BAR1_BUDGET ? b : NVRM_VRAM_BAR1_BUDGET;
}

// The framebuffer's own scanout and cursor sit in BAR1 (useVideoMemory), yet the accel budget above never counted them,
// so the blind 3/4 fraction both wasted the BAR1 the display was not using on a small display and over-promised it on a
// large one. An RTX 2070 Super (256 MB BAR1, no larger size offered, 3840x2560) spent its 192 MB budget while ~40 MB of
// scanout went uncounted: WindowServer's surfaces were refused and the desktop stayed black with a cursor (user logs:
// "BAR1 budget spent (200015872 of 201326592 bytes)" with NVAccel allocPhysical REFUSED). The budget is now
// the BAR1 the display is not holding, less a margin for RM's own mappings (which are not in gVramMappedBytes); a large
// display lowers it instead of overflowing the aperture. gVramDisplayBytes is the measured scanout+cursor; 0 means the
// scanout is not mapped yet, so the conservative policy stands until it is.
static volatile SInt64 gVramDisplayBytes = 0;
static int gVramDisplayAware = 1;
static inline uint64_t nvrmSurfaceBudget(uint64_t barLen, SInt64 displayBytes)
{
    if (barLen >= (4ull << 30)) return barLen / 2;        // resizable BAR: half, the display is a rounding error
    if (!gVramDisplayAware || displayBytes <= 0)
        return nvrmVramBudget(barLen);                     // display not measured yet -- keep the conservative policy
    // On a 256 MB aperture, a single 1080p H.264 session maps 33.5 MB of video memory, including a contiguous
    // 15.9375 MB reconstruction buffer. A 16 MB margin let desktop surfaces starve that session (RM 0x51), even
    // though total VRAM was plentiful. Reserve a quarter of known apertures up to 256 MB, with a 16 MB minimum.
    // Larger and unknown apertures retain their previous policy, including the half-window budget returned above.
    const bool reserveForEncoder = barLen && barLen <= (256ull << 20);
    const uint64_t margin = reserveForEncoder && barLen >= (64ull << 20) ? barLen / 4 : 16ull << 20;
    const uint64_t reserve = (uint64_t)displayBytes + margin;
    if (reserve >= barLen)
        return reserveForEncoder ? 0 : nvrmVramBudget(barLen); // small BAR: use the existing system-memory fallback
    return barLen - reserve;
}

// EDID base block bytes 21 and 22 hold the panel's physical size in centimetres. macOS wants it in
// millimetres, per mode, through IODisplayModeInformation.imageWidth/imageHeight -- IOGraphicsTypes.h
// calls them "physical width/height of active image if known, in millimeters, otherwise zero", and
// IOFramebuffer passes the two fields straight through (they appear nowhere in IOFramebuffer.cpp).
// Left at zero, Core Graphics has no size for the display: CGDisplayScreenSize() returns the bounds
// at 25.4/72 mm per pixel, every mode carries kDisplayModeTelevisionFlag, and a 21.5" 1920x1080
// panel is reported as a 30-inch TV in About This Mac. Issue #126.
static void nvrmEdidPanelSizeMm(const NvU8 *edid, NvU16 size, NvU16 *mmW, NvU16 *mmH)
{
    *mmW = 0; *mmH = 0;
    if (size < 128) return;
    if (!edid[21] || !edid[22]) return;   // unknown size, or the EDID 1.4 aspect-ratio encoding
    *mmW = (NvU16)(edid[21] * 10);
    *mmH = (NvU16)(edid[22] * 10);
}

typedef NvU64 (*nvrm_phys_for_va_t)(const void *va);
#include <mach/kmod.h>
extern "C" kern_return_t _start(kmod_info_t *ki, void *d); extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.nullmoth.NVRMFB, "0.1", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }
static inline void nvu_zero(void *p, size_t n) { __asm__ __volatile__("rep stosb" : "+D"(p), "+c"(n) : "a"(0) : "memory"); }
static inline void nvu_copy(void *d, const void *s, size_t n) { __asm__ __volatile__("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory"); }
// Clears freshly granted VRAM through its BAR1 mapping. Byte stores are the slow case there: on an RTX 3070 Laptop a byte-wise clear of an
// 8 MB grant took ~180 ms with WindowServer waiting on it; 8-byte stores do the same job with 8x fewer PCIe writes (~20 ms).
static inline void nvu_zero_wide(void *p, size_t n) { size_t q = n >> 3; __asm__ __volatile__("rep stosq" : "+D"(p), "+c"(q) : "a"(0ull) : "memory"); nvu_zero(p, n & 7); }
#define FBTRACE(buf) do { trace(buf); } while (0)
#define FBSEL(a) char _s[5] = { (char)((a) >> 24), (char)((a) >> 16), (char)((a) >> 8), (char)(a), 0 }
#define FBLOG(fmt, ...) do { IOLog("NVRM-fb: " fmt "\n", ##__VA_ARGS__); kprintf("NVRM-fb: " fmt "\n", ##__VA_ARGS__); \
    { char _tb[220]; snprintf(_tb, sizeof _tb, fmt, ##__VA_ARGS__); FBTRACE(_tb); } } while (0)
static const char kPixelFormats[] = IO32BitDirectPixels "\0";
static const char kPixelFormats30[] = IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0";
static const IODisplayModeID kModeId = 1;
static const unsigned kTraceMax = 900;

// Laptop panel brightness. macOS gives the brightness keys and the brightness slider to its built-in
// display, an AppleBacklightDisplay. IOGraphics creates one (AppleBacklightDisplay::probe) for a connection
// that reports kIOConnectionBuiltIn and an LCD from getAppleSense(), provided a service named "backlight"
// existed when the first framebuffer was opened (gIOFBHaveBacklight, IOFramebuffer::open). On Macs that is
// the ACPI PNLF device; here it is this handler, published by the panel's framebuffer before super::start().
// IODisplay finds it below the framebuffer (searchParameterHandlers) and offers "brightness" and
// "linear-brightness" through it; both use the normalized NVKMS request range. The level goes to NVRM
// ("NVRMBacklight": nvKmsSetBacklight on the backlight NVKMS registered), from a thread call, because
// IODisplay calls doIntegerSet() with the framebuffer lock held.
// AppleBacklightDisplay's public source uses 0..255 when no power-state range is published.
static const SInt32 kAppleBacklightDefaultMax = 255;
static const UInt32 kNVRMBacklightSaveDelaySeconds = 2;
#define BLLOG(fmt, ...) do { IOLog("NVRM-fb: " fmt "\n", ##__VA_ARGS__); kprintf("NVRM-fb: " fmt "\n", ##__VA_ARGS__); } while (0)

class NVRMBacklightHandler : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(NVRMBacklightHandler)
    IOService *fRM = nullptr;
    NVRMEdpBacklightRequest fAux = {};
    const OSSymbol *fFn = nullptr;
    thread_call_t fApply = nullptr;
    thread_call_t fPersist = nullptr;
    volatile SInt32 fPending = -1;
    SInt32 fLevel = kNVRMBacklightMax;
    volatile SInt32 fUserLevel = kNVRMBacklightMax;
    volatile SInt32 fPersistPending = -1;
    volatile UInt64 fPersistDeadline = 0;
    SInt32 fRestoreLevel = -1;
    OSDictionary *fParameters = nullptr;
    IOLock *fTargetLock = nullptr;
    bool fDiskEnabled = false;
    bool fUserSelected = false;
    bool fHaveSaved = false;
    bool fDiskRestoreAccepted = false;
    SInt32 fDiskLevel = -1;
    static void applyFire(thread_call_param_t me, thread_call_param_t);
    static void persistFire(thread_call_param_t me, thread_call_param_t);
    static const OSSymbol *sBrightnessProbe, *sLinearBrightnessProbe;
public:
    static NVRMBacklightHandler *withRM(IOService *rm, NvU32 level, const NVRMEdpBacklightRequest *aux);
    bool setDisplay(IODisplay *display) override;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value) override;
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    bool doUpdate() override { return true; }
    void free() override;
    bool diskEnabled() const { return fDiskEnabled; }
    int diskLevel(SInt32 *level, bool restore);
};
OSDefineMetaClassAndStructors(NVRMBacklightHandler, IODisplayParameterHandler)
const OSSymbol *NVRMBacklightHandler::sBrightnessProbe = nullptr;
const OSSymbol *NVRMBacklightHandler::sLinearBrightnessProbe = nullptr;

NVRMBacklightHandler *NVRMBacklightHandler::withRM(IOService *rm, NvU32 level, const NVRMEdpBacklightRequest *aux)
{
    NVRMBacklightHandler *h = OSTypeAlloc(NVRMBacklightHandler);
    if (!h || !h->init()) { OSSafeReleaseNULL(h); return nullptr; }
    h->fRM = rm; rm->retain();
    if (aux) h->fAux = *aux;
    h->fFn = OSSymbol::withCStringNoCopy(aux ? NVRM_EDP_BACKLIGHT_FN : "NVRMBacklight");
    if (!sBrightnessProbe) sBrightnessProbe = OSSymbol::withCStringNoCopy("brightness-probe");
    if (!sLinearBrightnessProbe) sLinearBrightnessProbe = OSSymbol::withCStringNoCopy("linear-brightness-probe");
    h->fApply = nvrmfbCall(applyFire, h);
    h->fPersist = thread_call_allocate_with_options(persistFire, h, THREAD_CALL_PRIORITY_LOW, THREAD_CALL_OPTIONS_ONCE);
    h->fTargetLock = IOLockAlloc();
    UInt32 disk = 0;
    h->fDiskEnabled = PE_parse_boot_argn("nvfbbacklightdisk", &disk, sizeof disk) && disk == 1;
    h->fLevel = (SInt32)nvrm_backlight_from_percent(level <= 100 ? level : 100);
    UInt32 saved;
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (options && nvrm_backlight_read(options, &saved)) {
        h->fHaveSaved = true;
        h->fUserLevel = (SInt32)saved;
        h->fRestoreLevel = (SInt32)saved;
    } else {
        h->fUserLevel = h->fLevel;
    }
    OSSafeReleaseNULL(options);
    if (!h->fFn || !h->fApply || !h->fPersist || !h->fTargetLock) { h->release(); return nullptr; }
    return h;
}

void NVRMBacklightHandler::free()
{
    if (fApply) { thread_call_cancel(fApply); while (!thread_call_free(fApply)) { thread_call_cancel(fApply); IOSleep(1); } fApply = nullptr; }
    if (fPersist) { thread_call_cancel(fPersist); while (!thread_call_free(fPersist)) { thread_call_cancel(fPersist); IOSleep(1); } fPersist = nullptr; }
    OSSafeReleaseNULL(fFn);
    OSSafeReleaseNULL(fRM);
    OSSafeReleaseNULL(fParameters);
    if (fTargetLock) IOLockFree(fTargetLock);
    IODisplayParameterHandler::free();
}

// NVRMFB reports no framebuffer display parameters, so the display may have no IODisplayParameters yet;
// IODisplay::setProperties() only accepts parameters listed there.
bool NVRMBacklightHandler::setDisplay(IODisplay *display)
{
    if (!display) return false;
    OSObject *old = display->copyProperty(gIODisplayParametersKey);
    OSDictionary *cur = OSDynamicCast(OSDictionary, old);
    OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(2);
    OSSafeReleaseNULL(old);
    if (!params) return false;
    IOLockLock(fTargetLock);
    IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, kNVRMBacklightMax);
    SInt32 initial = OSAddAtomic(0, &fUserLevel);
    IODisplay::setParameter(params, gIODisplayBrightnessKey, initial);
    IODisplay::addParameter(params, gIODisplayLinearBrightnessKey, 0, kNVRMBacklightMax);
    IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, initial);
    // CoreDisplay converts between user and linear brightness by writing one probe and reading the other.
    IODisplay::addParameter(params, sBrightnessProbe, 0, kNVRMBacklightMax);
    IODisplay::setParameter(params, sBrightnessProbe, initial);
    IODisplay::addParameter(params, sLinearBrightnessProbe, 0, kNVRMBacklightMax);
    IODisplay::setParameter(params, sLinearBrightnessProbe, initial);
    OSSafeReleaseNULL(fParameters);
    fParameters = params;
    params->retain();
    if (fRestoreLevel >= 0) {
        fPending = fRestoreLevel;
        fRestoreLevel = -1;
        thread_call_enter(fApply);
    }
    IOLockUnlock(fTargetLock);
    display->setProperty(gIODisplayParametersKey, params);
    params->release();
    BLLOG("backlight: brightness parameters on %s, logical level %d/65535", display->getName(), (int)fLevel);
    return true;
}

// User changes arrive with the parameter's own { min, max, value } (IODisplay::setForKey stores the value);
// AppleBacklightDisplay's power states (dim, display sleep, lid) pass the whole IODisplayParameters.
bool NVRMBacklightHandler::doIntegerSet(OSDictionary *params, const OSSymbol *paramName, UInt32 value)
{
    const bool probe = paramName == sBrightnessProbe || paramName == sLinearBrightnessProbe;
    if (!probe && paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey) return false;
    SInt32 level = value > kNVRMBacklightMax ? kNVRMBacklightMax : (SInt32)value;
    IOLockLock(fTargetLock);
    if (probe) {
        // No transfer function is reported by NVKMS; preserve the normalized request without applying it.
        const bool updated = fParameters && IODisplay::setParameter(fParameters,
            paramName == sBrightnessProbe ? sLinearBrightnessProbe : sBrightnessProbe, level);
        IOLockUnlock(fTargetLock);
        return updated;
    }
    bool userRequest = params && params->getObject(gIODisplayValueKey);
    if (userRequest && !fUserSelected && level == (SInt32)kNVRMBacklightMax &&
        ((fDiskEnabled && !fDiskRestoreAccepted) ||
         ((fHaveSaved || fDiskRestoreAccepted) && OSAddAtomic(0, &fUserLevel) < level))) {
        // CoreDisplay can send several default maximum requests while opening
        // a panel. Keep the saved target until the first real adjustment.
        userRequest = false;
    }
    if (userRequest) {
        fUserSelected = true;
        fRestoreLevel = -1;
        uint64_t deadline;
        clock_interval_to_deadline(kNVRMBacklightSaveDelaySeconds, kSecondScale, &deadline);
        __atomic_store_n(&fPersistDeadline, deadline, __ATOMIC_SEQ_CST);
        __atomic_store_n(&fUserLevel, level, __ATOMIC_SEQ_CST);
        if (fParameters) IODisplay::setParameter(fParameters,
            paramName == gIODisplayBrightnessKey ? gIODisplayLinearBrightnessKey : gIODisplayBrightnessKey, level);
    }
    else {
        SInt32 target = OSAddAtomic(0, &fUserLevel);
        if (value == kAppleBacklightDefaultMax || level > target) level = target;
    }
    BLLOG("backlight: %s request logical=%d/65535 user-target=%d/65535",
        userRequest ? "user" : "power", (int)level, (int)OSAddAtomic(0, &fUserLevel));
    fPending = level;
    thread_call_enter(fApply);
    IOLockUnlock(fTargetLock);
    return true;
}

int NVRMBacklightHandler::diskLevel(SInt32 *level, bool restore)
{
    if (!fDiskEnabled) return ENODEV;
    IOLockLock(fTargetLock);
    int result = 0;
    if (!restore) {
        *level = fDiskLevel;
    } else if (*level < 0 || *level > (SInt32)kNVRMBacklightMax) {
        result = EINVAL;
    } else if (fUserSelected || fDiskRestoreAccepted) {
        result = EBUSY;
    } else {
        fDiskRestoreAccepted = true;
        __atomic_store_n(&fUserLevel, *level, __ATOMIC_SEQ_CST);
        if (fParameters) {
            IODisplay::setParameter(fParameters, gIODisplayBrightnessKey, *level);
            IODisplay::setParameter(fParameters, gIODisplayLinearBrightnessKey, *level);
            fPending = *level;
            thread_call_enter(fApply);
        } else {
            fRestoreLevel = *level;
        }
    }
    IOLockUnlock(fTargetLock);
    return result;
}

void NVRMBacklightHandler::applyFire(thread_call_param_t p, thread_call_param_t)
{
    NVRMBacklightHandler *me = (NVRMBacklightHandler *)p;
    SInt32 v;
    do { v = me->fPending; } while (!OSCompareAndSwap((UInt32)v, (UInt32)-1, (volatile UInt32 *)&me->fPending));
    if (v < 0) return;
    NvU32 percent = nvrm_backlight_to_percent((UInt32)v);
    IOReturn r;
    if (me->fAux.displayId) {
        me->fAux.set = true;
        me->fAux.percent = percent;
        r = me->fRM->callPlatformFunction(me->fFn, false, &me->fAux, nullptr, nullptr, nullptr);
    } else {
        r = me->fRM->callPlatformFunction(me->fFn, false, &percent, (void *)1, NULL, NULL);
    }
    if (r == kIOReturnSuccess) {
        me->fLevel = v;
        BLLOG("backlight: applied logical=%d/65535 hardware=%u%% user-target=%d/65535",
            (int)v, (unsigned)percent, (int)OSAddAtomic(0, &me->fUserLevel));
        IOLockLock(me->fTargetLock);
        const uint64_t deadline = __atomic_load_n(&me->fPersistDeadline, __ATOMIC_SEQ_CST);
        if (me->fDiskEnabled && (me->fUserSelected || me->fDiskRestoreAccepted)
            && OSAddAtomic(0, &me->fUserLevel) == v) me->fDiskLevel = v;
        if (deadline && OSAddAtomic(0, &me->fUserLevel) == v) {
            // Only a successfully applied user target becomes eligible for persistence.
            __atomic_store_n(&me->fPersistPending, v, __ATOMIC_SEQ_CST);
            thread_call_enter_delayed(me->fPersist, deadline);
        }
        IOLockUnlock(me->fTargetLock);
    } else BLLOG("backlight: setting %u%% failed (0x%x)", (unsigned)percent, r);
}

// The restore sysctl targets the only opted-in internal NVIDIA panel.
// The framebuffer owns the handler. The registry lock covers publication,
// removal, and taking a reference for a sysctl operation.
static NVRMBacklightHandler *gDiskBacklight;
static unsigned gDiskPanelCount;
static int nvrmfbBacklightDiskSysctl SYSCTL_HANDLER_ARGS
{
    IORecursiveLock *lock = startLock();
    if (!lock) return ENOMEM;
    IORecursiveLockLock(lock);
    auto *handler = gDiskPanelCount == 1 ? gDiskBacklight : nullptr;
    if (handler) handler->retain();
    IORecursiveLockUnlock(lock);
    if (!handler) return ENODEV;
    SInt32 level = -1;
    int result = handler->diskLevel(&level, false);
    if (!result) result = sysctl_handle_int(oidp, &level, 0, req);
    if (!result && req->newptr) result = handler->diskLevel(&level, true);
    handler->release();
    return result;
}
SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_backlight_disk,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            nvrmfbBacklightDiskSysctl, "I", "last applied panel brightness and one-time startup restore");

static void publishDiskBacklight(NVRMBacklightHandler *handler)
{
    if (!handler->diskEnabled()) return;
    IORecursiveLock *lock = startLock();
    if (!lock) return;
    IORecursiveLockLock(lock);
    if (gDiskPanelCount++ == 0) gDiskBacklight = handler;
    static bool installed;
    const bool install = !installed;
    installed = true;
    IORecursiveLockUnlock(lock);
    if (install) sysctl_register_oid(&sysctl__debug_nvrmfb_backlight_disk);
}

static void clearDiskBacklight(NVRMBacklightHandler *handler)
{
    if (!handler->diskEnabled()) return;
    IORecursiveLock *lock = startLock();
    if (!lock) return;
    IORecursiveLockLock(lock);
    if (gDiskBacklight == handler) gDiskBacklight = nullptr;
    if (gDiskPanelCount) --gDiskPanelCount;
    IORecursiveLockUnlock(lock);
}

void NVRMBacklightHandler::persistFire(thread_call_param_t p, thread_call_param_t)
{
    NVRMBacklightHandler *me = (NVRMBacklightHandler *)p;
    SInt32 target = OSAddAtomic(0, &me->fPersistPending);
    if (target < 0 || OSAddAtomic(0, &me->fUserLevel) != target) return;
    uint64_t deadline = __atomic_load_n(&me->fPersistDeadline, __ATOMIC_SEQ_CST);
    if (mach_absolute_time() < deadline) {
        thread_call_enter_delayed(me->fPersist, deadline);
        return;
    }
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    bool saved = options && nvrm_backlight_write(options, (UInt32)target);
    OSSafeReleaseNULL(options);
    if (saved) {
        OSCompareAndSwap((UInt32)target, (UInt32)-1, (volatile UInt32 *)&me->fPersistPending);
    } else {
        BLLOG("backlight: saving logical target %d failed; retrying", (int)target);
        clock_interval_to_deadline(kNVRMBacklightSaveDelaySeconds, kSecondScale, &deadline);
        thread_call_enter_delayed(me->fPersist, deadline);
    }
}

// 1 once this boot's guard clear happened (a head lit, or nothing to light): NVRM reads it (debug.nvrmfb_guard_cleared)
// before putting its start count back after a settle wait, so a display brought up by hand during the wait is not
// counted as a failed start (nvrm_off.h).
static int gGuardCleared;
static void fbGuardCleared(const char *why);
class NVRMNVDAFramebuffer;

class NVRMDdcTransaction {
    bool *flag;
    bool acquired;
public:
    explicit NVRMDdcTransaction(bool *busy) : flag(busy), acquired(!__atomic_exchange_n(flag, true, __ATOMIC_ACQUIRE)) {}
    ~NVRMDdcTransaction() { if (acquired) __atomic_store_n(flag, false, __ATOMIC_RELEASE); }
    bool held() const { return acquired; }
};

// Some displays start answering DDC/CI after the framebuffer publishes the bus.
// Allow about 26 seconds of scheduled waits before giving up on this display attachment.
static constexpr unsigned kNVRMDdcProbeFirstDelayMs = 350;
static constexpr unsigned kNVRMDdcProbeMaxDelayMs = 2000;
static constexpr unsigned kNVRMDdcProbeMaxRetries = 12;
static constexpr unsigned kNVRMDdcProbeReplyMs = 80;
static constexpr unsigned kNVRMDdcProbeAttachReplyMs = 350;
static constexpr unsigned kNVRMDdcProbeMaxReplyMs = 500;

class NVRMExternalBrightness : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(NVRMExternalBrightness)
    NVRMNVDAFramebuffer *fFramebuffer = nullptr;
    OSDictionary *fParameters = nullptr;
    UInt32 fGeneration = 0;
    UInt32 fMaximum = 0;
    const OSSymbol *fVolumeKey = nullptr;
    UInt32 fVolumeGeneration = 0;
    UInt32 fVolumeMaximum = 0;
    bool fVolumeUnsupported = false;
    IODisplay *fRetryDisplay = nullptr;
    UInt32 fRetryGeneration = 0;
    UInt64 fBrightnessDisplayID = 0;
    UInt32 fAttachBrightness = 0;
    UInt32 fAttachMaximum = 0;
    UInt32 fAttachGeneration = 0;
    UInt64 fAttachDeadline = 0;
    unsigned fRetriesLeft = 0;
    unsigned fRetryDelayMs = 0;
    bool readBrightness(UInt32 &value, UInt32 &maximum, UInt32 &generation, unsigned delayMs);
    bool publishParameters(IODisplay *display, bool probeVolume, bool &retry);
public:
    void probeBeforeDisplayMatch();
    void reconcileBrightness(UInt64 serial, UInt32 actual);
    void retryProbe();
    void cancelProbe() { OSSafeReleaseNULL(fRetryDisplay); }
    void setFramebuffer(NVRMNVDAFramebuffer *framebuffer);
    void free() override;
    bool setDisplay(IODisplay *display) override;
    bool doIntegerSet(OSDictionary *params, const OSSymbol *key, UInt32 value) override;
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(NVRMExternalBrightness, IODisplayParameterHandler)

struct NVRMFrameTraceInfo {
    UInt64 flip;
    UInt32 sid;
    UInt32 writer;
    void *surface;
};
static NVRMFrameTraceInfo nvrmFrameTraceRequest(struct NVRMFlipRequest *request, bool allowed)
{
    NVRMFrameTraceInfo info = {};
    if (!allowed || !request || !(request->flags & NVRM_FLIP_FLAG_FRAME_TRACE)) return info;
    // The extension is an opt-in v2 tail. Volatile member reads remain inside this branch, so legacy v2 callers
    // with only the original 40-byte prefix are never read past their allocation.
    volatile struct NVRMFlipRequest *tail = request;
    info.sid = tail->surfaceID;
    info.writer = tail->writerToken;
    info.flip = tail->traceFlip;
    return info;
}
struct NVRMFrameTraceSlot {
    volatile UInt64 flip;
    volatile UInt32 sid, writer, pipe;
};
// Vblank evidence is capture-only and bounded per framebuffer; the IRQ callback only snapshots and queues it.
static const SInt32 kNmFrameTraceVblankMax = 4096;
static volatile SInt64 gNmFrameTraceVblankEpoch = 1;
static bool nvrmFrameTraceSlotActive(NVRMFrameTraceSlot *slots, unsigned head)
{
    if (!slots || head >= 8) return false;
    const UInt64 flip = __atomic_load_n(&slots[head].flip, __ATOMIC_ACQUIRE);
    return flip != 0 && flip != ~0ull;
}
static bool nvrmFrameTraceClaimVblankLine(volatile SInt32 *lines)
{
    if (!lines) return false;
    const SInt32 old = OSAddAtomic(0, lines);
    if (old < 0 || old >= kNmFrameTraceVblankMax) return false;
    // A concurrent timer and hardware delivery may race for the final slot; losing one record is safer than spinning.
    return OSCompareAndSwap((UInt32)old, (UInt32)(old + 1), (volatile UInt32 *)lines);
}
static void nvrmFrameTraceVblankEmit(volatile SInt32 *lines, UInt64 t, UInt32 gpu,
                                    unsigned head, UInt64 count, UInt64 epoch,
                                    const char *source, const char *observation)
{
    if (!t || !count || !epoch || head >= 8 || !source || !observation ||
        !nvrmFrameTraceClaimVblankLine(lines)) return;
    IOLog("NMFRAME event=physical_vblank t=%llu gpu=%u head=%u count=%llu epoch=%llu source=%s observation=%s\n",
          (unsigned long long)t, (unsigned)gpu, head, (unsigned long long)count,
          (unsigned long long)epoch, source, observation);
    kprintf("NMFRAME event=physical_vblank t=%llu gpu=%u head=%u count=%llu epoch=%llu source=%s observation=%s\n",
            (unsigned long long)t, (unsigned)gpu, head, (unsigned long long)count,
            (unsigned long long)epoch, source, observation);
}
// The traced flip path holds NVRMDisplayGate and its primary-head gate from prepare through notifier polling, so a
// second submit cannot replace this per-instance/per-head payload. Latch snapshots identity before the one-shot cookie CAS.
static void nvrmFrameTraceEmit(const char *event, UInt64 t, UInt32 sid, UInt32 writer,
                               unsigned head, unsigned pipe, UInt64 flip)
{
    if (!flip) return;
    const char *identity = sid && writer ? "writer" : "unknown";
    const char *route = strcmp(event, "copy") == 0 ? " route=buffered" : "";
    IOLog("NMFRAME event=%s t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu identity=%s%s\n", event,
          (unsigned long long)t, (unsigned)sid, (unsigned)writer, pipe, head, (unsigned long long)flip, identity, route);
    kprintf("NMFRAME event=%s t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu identity=%s%s\n", event,
            (unsigned long long)t, (unsigned)sid, (unsigned)writer, pipe, head, (unsigned long long)flip, identity, route);
}
static bool nvrmFrameTracePrepare(NVRMFrameTraceSlot *slots, unsigned head, UInt32 sid,
                                  UInt32 writer, unsigned pipe, UInt64 flip)
{
    if (!slots || head >= 8 || !flip) return false;
    volatile UInt64 *slotFlip = &slots[head].flip;
    UInt64 empty = 0;
    const UInt64 preparing = ~0ull;
    if (!__atomic_compare_exchange_n(slotFlip, &empty, preparing, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return false;
    __atomic_store_n(&slots[head].sid, sid, __ATOMIC_RELAXED);
    __atomic_store_n(&slots[head].writer, writer, __ATOMIC_RELAXED);
    __atomic_store_n(&slots[head].pipe, pipe, __ATOMIC_RELAXED);
    __atomic_store_n(slotFlip, flip, __ATOMIC_RELEASE);
    return true;
}
static void nvrmFrameTraceCancel(NVRMFrameTraceSlot *slots, unsigned head, UInt64 flip)
{
    if (!slots || head >= 8) return;
    (void)nvrm_frame_trace_claim(&slots[head].flip, flip);
}
static void nvrmFrameTraceAccepted(NVRMFrameTraceSlot *slots, unsigned head, UInt64 flip, UInt64 t)
{
    if (!slots || head >= 8 || __atomic_load_n(&slots[head].flip, __ATOMIC_ACQUIRE) != flip) return;
    const UInt32 sid = __atomic_load_n(&slots[head].sid, __ATOMIC_RELAXED);
    const UInt32 writer = __atomic_load_n(&slots[head].writer, __ATOMIC_RELAXED);
    const UInt32 pipe = __atomic_load_n(&slots[head].pipe, __ATOMIC_RELAXED);
    nvrmFrameTraceEmit("swap", t, sid, writer, head, pipe, flip);
}
static void nvrmFrameTraceLatch(NVRMFrameTraceSlot *slots, unsigned head, UInt64 t)
{
    if (!slots || head >= 8) return;
    const UInt64 flip = __atomic_load_n(&slots[head].flip, __ATOMIC_ACQUIRE);
    if (!flip || flip == ~0ull) return;
    const UInt32 sid = __atomic_load_n(&slots[head].sid, __ATOMIC_RELAXED);
    const UInt32 writer = __atomic_load_n(&slots[head].writer, __ATOMIC_RELAXED);
    const UInt32 pipe = __atomic_load_n(&slots[head].pipe, __ATOMIC_RELAXED);
    if (!nvrm_frame_trace_claim(&slots[head].flip, flip)) return;
    nvrmFrameTraceEmit("latch", t, sid, writer, head, pipe, flip);
}

class NVRMNVDAFramebuffer : public IOFramebuffer {
    friend class NVRMExternalBrightness;
    OSDeclareDefaultStructors(NVRMNVDAFramebuffer)
    struct NvKmsKapiFunctionsTable *fKms = nullptr; NvU32 fGpuId = 0; nvrm_phys_for_va_t fPhysForVa = nullptr;
    struct NvKmsKapiDevice *fDev = nullptr;
    NvKmsKapiDisplay fDisplay = 0; NvKmsKapiConnector fConnector = 0; NvU32 fHead = 0;
    unsigned fIndex = 0; bool fOwnsHead = false;
    bool fBootConsole = false;
    bool fConsoleCopied = false;
    bool bootConsoleCall(const char *, NvrmConsoleScanout * = nullptr);
    void finishBootConsole();
    bool fInternal = false;     // NVKMS static display info: laptop panel (eDP/LVDS)
    NVRMBacklightHandler *fBacklight = nullptr;   // the panel's brightness control, see NVRMBacklightHandler
    bool fHdrEnabled = false, fTenBitEnabled = false, fHdrCapable = false;
    bool fHdrActive = false, fScan30 = false;
    bool fHdrFrameReady = false, fHdrModeDeferred = false;
    bool fL10rFlipEnabled = false;
    bool canFlipL10r() const
    {
        return fL10rFlipEnabled && fModeSet && fScan30 && !fScanWant30 && !fScanConsole &&
               fModeDepth && !fHdrActive && !fCurTransform && !fHeadSlept && !fDpyLost &&
               !fConsoleAperture && !fSurActive && !fSurBuilding && !fHidden;
    }
    NvU32 fOutputBpc = 0, fOutputFormat = 3, fOutputRange = 0;
    bool hdrAllowed() const { return fHdrEnabled && fHdrCapable && !fDviModeValidation; }
    IOReturn admitHdrMode();
    void noteHdrFrame();
    bool fVrrSupported = false, fVrrOn = false;
    unsigned fVrrMinHz = 0, fVrrMaxHz = 0;
    static bool vrrAllowed();
    IOReturn setVrr(bool on);
    void publishBacklight();
    struct NvKmsKapiDisplayMode fMode = {};
    // the mode NVKMS validated for this display, kept when the boot pair takes the firmware's timing instead (applyMode)
    struct NvKmsKapiDisplayMode fKmsMode = {};
    bool fHaveKmsMode = false;
    bool fDviModeValidation = false;
    struct NvKmsKapiMemory *fMem = nullptr; struct NvKmsKapiSurface *fSurf = nullptr;
    void *fKva = nullptr; NvU64 fPhys = 0, fSize = 0; NvU32 fPitch = 0, fW = 0, fH = 0;
    NvU64 fScanLogPhys = 0; NvU32 fScanLogW = 0, fScanLogH = 0, fScanLogPitch = 0;  // last nvScanoutInfo answer logged
    IODeviceMemory *fConsMem = nullptr; IOMemoryMap *fConsMap = nullptr;
    void *fConsKva = nullptr; NvU64 fConsPhys = 0, fConsSize = 0; NvU32 fConsPitch = 0;
    NvU64 fVtFbBase = 0, fVtFbSize = 0;
    void *fUserPhys = nullptr;
    IOService *fPciNub = nullptr;
    IOService *pciNub();
    IOMemoryDescriptor *fBarMem = nullptr; IOMemoryMap *fBarMap = nullptr;
    void *fBarKva = nullptr; NvU64 fBarLen = 0;
    bool fSpareIndex = false;   // kapiInit stopped because this index has no display to drive (expected, not a failure)
    void surveyBar1();
    bool fConsoleAperture = false;
    NvU64 fBar1Base = 0;
    NvU8 fEdid[NVKMS_KAPI_EDID_BUFFER_SIZE]; NvU16 fEdidSize = 0;
    // The panel's physical size in millimetres, from the EDID's base block. Reported per mode as
    // IODisplayModeInformation.imageWidth/imageHeight; see nvrmEdidPanelSizeMm().
    NvU16 fEdidMmW = 0, fEdidMmH = 0;
    bool fModeSet = false;
    bool fRotationEnabled = false;
    volatile SInt32 fRotationRequesting = 0;
    IOLock *fRotationAttributesLock = nullptr;
    OSArray *fRotationPublishedSizes = nullptr;
    void configureDisplayIdentity(IOService *provider);
    bool configureControllerIdentity(IOService *provider);
    void configureRotation();
    unsigned fHomePure = 0;
    IODetailedTimingInformationV2 fDT[256]; unsigned fNDT = 0;
    static const unsigned kMaxMacTimings = 224;
    IODisplayModeID fCurId = 1;
    struct NvKmsKapiDisplayMode fBootMode = {};
    NvU32 fBootW = 0, fBootH = 0, fBootPitch = 0;
    NvU32 fRasterW = 0, fRasterH = 0;
    // The gamma table WindowServer last set (Night Shift, True Tone, ColorSync calibration, fades), in NVKMS's output-LUT
    // form. Every modeset carries it so a mode change does not drop it; setGammaTable commits it on its own.
    struct NvKmsLutRamps *fGamma = nullptr;
    bool fGammaOn = false;
    // NVKMS 615 takes the output LUT as a surface (the legacy ramp array is gone). Two surfaces, written alternately:
    // the one the head is scanning through is never rewritten underneath it. They live as long as the framebuffer.
    struct NvKmsKapiMemory *fOlutMem[2] = {};
    struct NvKmsKapiSurface *fOlutSurf[2] = {};
    void *fOlutKva[2] = {};
    unsigned fOlutNext = 0;
    struct NvKmsKapiSurface *olutFromGamma();
    unsigned fGammaCommits = 0, fGammaFails = 0;
    IOReturn nvrmSetGamma(UInt32 channels, UInt32 count, UInt32 width, const void *data);
    void dtSurfaceSize(const IODetailedTimingInformationV2 *d, NvU32 *w, NvU32 *h) const;
    UInt32 fCurTransform = 0, fCurMapTransform = 0;
    SInt32 fCurHotX = 0, fCurHotY = 0, fCurTurnedHotX = 0, fCurTurnedHotY = 0;
    NvU32 fCurRasterW = 0, fCurRasterH = 0, fCurDesktopW = 0, fCurDesktopH = 0;
    void publishCursorGeometry(const IODetailedTimingInformationV2 *d);
    UInt32 fTransform = 0;
    volatile UInt32 fServerFresh = 0;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
    void publishStartupTiming();
    void publishRotatedSizes(bool force = true);
    bool dtIsCurrent(const IODetailedTimingInformationV2 &d) const;
    bool dtIsBootRaster(const IODetailedTimingInformationV2 &d) const;
    IODetailedTimingInformationV2 fCurDT = {};
    NvU32 fPitchAlign = 256;
    NvU32 fScalerMaxW = 0, fScalerMaxH = 0;
    // Widest raster offered when it fits the scanout memory. Separate from the scaler limit: a 5120x1440 monitor whose
    // firmware started at 2560x1440 has a 3840-wide scaler limit, yet 5120x1440 needs less memory than 3840x2160.
    NvU32 fRasterMaxW = 0;
    NvU64 fAllocSize = 0, fMemBytes = 0, fModesAllocSize = 0;
    // The scanout and cursor bytes this head mapped into BAR1 (video memory only), counted once into gVramDisplayBytes.
    NvU64 fScanoutBarBytes = 0, fCursorBarBytes = 0;
    unsigned fModeSwitches = 0, fValidateCalls = 0, fValidateOk = 0;
    bool fBootInDT = false;
    bool fKmsModesLogged = false;   // the per-mode NVKMS listing is printed once, on the first enumeration
    int dtIndex(IODisplayModeID id) const;
    bool edidModeFor(const IODetailedTimingInformationV2 *d, struct NvKmsKapiDisplayMode *m);
    unsigned addKmsRefreshModes(unsigned n);
    unsigned addHdrRefreshModes(unsigned first, unsigned count);
    void computeScanoutCaps(NvU32 pitchAlign);
    NvU32 fPanelW = 0, fPanelH = 0;   // the panel's largest validated raster, whatever the firmware lit it at
    unsigned fEdidHits = 0;
    static void dtToKapi(const IODetailedTimingInformationV2 *d, struct NvKmsKapiDisplayMode *m);
    IOReturn switchMode(IODisplayModeID id, const struct NvKmsKapiDisplayMode &m, NvU32 w, NvU32 h,
                        UInt32 transform, bool hdr = false, bool testOnly = false, IOIndex depth = 0);
    void publishTimingCaps();
    bool fTimingCapsPublished = false;   // publishTimingCaps ran (the EDID may arrive later and change the range)
    unsigned fLastOk = 0; int fFlipResult = -99;
    unsigned fParkedCount = 0;
    struct NvKmsKapiMemory *fCurMem = nullptr; struct NvKmsKapiSurface *fCurSurf = nullptr;
    void *fCurKva = nullptr; NvU32 fCurDim = 0;
    NvU32 fCurMaxPx = 0, fCurCompModes = 0;
    SInt32 fCurX = 0, fCurY = 0; bool fCurVisible = false; bool fCurHaveImage = false;
    unsigned fCurApplies = 0; int fCurRc = 0;
    // What the head's cursor shows since the last cursorApply that named its surface (fCurSurf or none). Unknown after a
    // failed apply and after a mode set, whose request names no cursor; the next apply then names it again.
    struct NvKmsKapiSurface *fCurShown = nullptr; bool fCurShownKnown = false;
    // setCursorState only records the position and visibility (under fCurStateLock) and has fCursorCall apply them.
    // WindowServer calls it for every mouse event from its cursor queue while holding CoreDisplay's cursor mutex,
    // which its main thread takes for every event too, so an NVKMS cursor flip (about 0.3 ms, under the display gate)
    // done there stalls the compositor while the mouse moves. A move that arrives while one is queued is applied with
    // it. The worker runs once at a time, with at most one rerun for moves received while it is running.
    // cursorApply and setCursorImage take turns on the display gate alone: a lock of the cursor's own taken before
    // the gate would deadlock with any thread that holds the gate and reaches setCursorImage.
    thread_call_t fCursorCall = nullptr;
    // Count accepted invocations before enqueue, including a callback dispatched but not entered yet.
    volatile SInt32 fCursorOutstanding = 0;
    IOSimpleLock *fCurStateLock = nullptr;
    static void cursorFire(thread_call_param_t p0, thread_call_param_t);
    bool fCursorEnabled = false;
    bool cursorInit();
    bool cursorApply(bool imageChanged = false);
    IOReturn setCursorImageLocked(void *cursorImage);
    uint64_t fVblNext = 0;
    unsigned fHudFrames = 0;
    NvU32 fNumHeads = 0, fNumConnectors = 0;
    struct { IOFBInterruptProc proc; OSObject *target; void *ref; } fVbl = {}, fConnect = {};
    // This instance exists because a display appeared after boot (see gNDpyBoot), and its connect handler has already
    // been fired once -- see connectNotifyFire and enableController.
    bool fHotplugBorn = false, fConnectFired = false;
    bool fHotplugStarted = false;
    bool fStandby = false;
    bool selectInitialMode(NvKmsKapiDisplay display, NvU64 bytes, unsigned alignment,
                           struct NvKmsKapiDisplayMode &mode);
    bool activateStandby();
    volatile SInt32 fConnectOwed = 0;
    bool fEdidSwapped = false;
    void adoptSwappedDisplay();
    void takeEdid(const NvU8 *src, NvU32 size);
    void clearDisplayAudioProperties();
    void publishDisplayAudioProperties();
    void refreshDisplayAudioProperties();
    void publishDisplayAudioPropertiesNow();
    static void audioFire(thread_call_param_t, thread_call_param_t);
    thread_call_t fAudioCall = nullptr;
    IONotifier *fAudioReady = nullptr, *fCodecReady = nullptr;
    static bool audioReady(void *, void *, IOService *, IONotifier *);
    uint64_t fAudioGeneration = 0;
    unsigned fAudioAttempt = 0;
    bool fAudioValid = false;
    uint8_t fAudioCodec[4] = {};
    thread_call_t fConnectNotify = nullptr;
    void notifyConnectionChanged(unsigned delayMs);
    static void connectNotifyFire(thread_call_param_t p0, thread_call_param_t);
    volatile SInt32 fStopping = 0;
    void scheduleCall(thread_call_t call, uint64_t deadline, bool hwVblTrace = false,
                      UInt64 hwVblTraceTick = 0, UInt64 hwVblTraceCount = 0);
    thread_call_t fSampler = nullptr; unsigned fSamples = 0;
    static void trace(const char *s);
    thread_call_t fVblTimer = nullptr;
    struct NvKmsKapiVblankIntrCallback *fHwVblCb = nullptr;
    thread_call_t fHwVblCall = nullptr;
    volatile uint64_t fHwVblLast = 0;
    volatile unsigned long long fHwVblCalls = 0;
    volatile UInt64 fHwVblTraceCount = 0, fVblFallbackTraceCount = 0;
    UInt64 fHwVblTraceEpoch = 0, fHwVblTraceTick = 0, fHwVblTracePendingCount = 0;
    bool fHwVblTracePending = false;
    volatile SInt32 fNmFrameTraceVblLines = 0;
    unsigned fModeSetTicks = 0;
    bool fGopResources = false;
    NvrmRuntimeDemand fRuntimeDemand;
    bool fHwVblWanted = false;
    unsigned fHwVblTries = 0, fHwVblTickAtTry = 0, fVblTicks = 0;
    static void hwVblIntr(NvU64 param, NvU64 timestamp);
    static void hwVblDeliver(thread_call_param_t p0, thread_call_param_t);
    uint64_t vblPeriodAbs();
    thread_call_t fBars = nullptr;
    struct NVFlipEntry { struct NvKmsKapiMemory *mem; struct NvKmsKapiSurface *surf;
                         unsigned w, h, pitch; UInt64 epoch, cookie; struct NvKmsKapiMemory *pin; bool l10r; };
    NVFlipEntry fFlipCache[16] = {};
    IOSimpleLock *fFlipCacheLock = nullptr;
    unsigned    fFlipCacheN = 0, fFlipCount = 0, fFlipRejects = 0, fFlipEvict = 0;
    struct NvKmsKapiSurface *fFrontSurf = nullptr;
    struct CopyScanout {
        struct NvKmsKapiMemory *memory;
        struct NvKmsKapiSurface *surface;
        void *kva;
        NvU32 width, height, pitch;
        NvU64 barBytes;
        struct NvKmsKapiMemory *quarantinedSource;
        NVRMCopyFrameTrace trace;
    };
    CopyScanout fCopyScanout[3] = {};
    struct NvKmsKapiSurface *fCopyRetiring = nullptr;
    CopyScanout *fCopyQueued = nullptr;
    uint64_t fCopyQueuedDeadline = 0;
    thread_call_t fCopyPresentCall = nullptr;
    bool fCopyPresent = false, fCopyAwaitingLatch = false;
    unsigned fCopyPresents = 0;
    bool prepareCopyScanout(CopyScanout &slot);
    void teardownCopyScanout(CopyScanout &slot);
    bool copyFlipPending();
    bool copyPresentSupported() const;
    bool copyPresentReady();
    IOReturn copyVramToScanout(CopyScanout &back, struct NvKmsKapiMemory *source, UInt64 length,
                               NVRMCopyFrameTrace *trace);
    void copyPixelsToScanout(CopyScanout &back, const NVRMCopyPresentRequest &request,
                             NVRMCopyFrameTrace *trace);
    IOReturn submitCopiedScanout(CopyScanout &back, const NVRMCopyFrameTrace *trace = nullptr);
    static void copyPresentFire(thread_call_param_t, thread_call_param_t);
    IOReturn presentCopiedFrame(const NVRMCopyPresentRequest &request,
                               struct NvKmsKapiMemory *source = nullptr, UInt64 cookie = 0,
                               NVRMCopyFrameTrace *trace = nullptr);
    NVRMHeadGateState fPrimaryGate;
    NVRMHeadGateState &primaryGate();
    static void surroundCheck();
    bool planSurround(const unsigned *indices, unsigned count);
    bool switchSurround();
    bool releaseSurround();
    void surroundReplicate(struct NvKmsKapiRequestedModeSetConfig *);
    struct SurMember {
        NVRMNVDAFramebuffer *fb;
        NvKmsKapiDisplay display;
        NvU32 head, x, w;
        struct NvKmsKapiDisplayMode mode;
    } fSur[kNvrmSurMaxMembers] = {};
    struct {
        struct NvKmsKapiSurface *surface;
        struct NvKmsKapiDisplayMode mode;
        IODetailedTimingInformationV2 timing;
        unsigned w, h, pitch, rasterW, rasterH, transform;
        IODisplayModeID id;
        bool hdr, scan30;
    } fSurHome = {};
    IODetailedTimingInformationV2 fSurTiming = {};
    unsigned fSurN = 0;
    bool fSurActive = false, fSurBuilding = false, fSurQuarantined = false, fHidden = false;
    NvU32 fSubmissionHeads = 0;
    // This framebuffer instance owns its per-head cookies; static head-only state would collide across GPUs.
    NVRMFrameTraceSlot fNmFrameTraceSlots[8] = {};
    bool surroundActive() const { return __atomic_load_n(&fSurActive, __ATOMIC_ACQUIRE); }
    bool inSurroundMode(IODisplayModeID mode) const
        { return surroundActive() && mode == (IODisplayModeID)fSurTiming.detailedTimingModeID; }
    static inline volatile SInt32 sFlipLatched[8] = {};
    IOReturn presentFlipRequest(NVRMFlipRequest *f, bool pureRequest, bool l10r = false);
    bool flipToMemory(struct NvKmsKapiMemory *mem, unsigned w, unsigned h, unsigned pitch, int *rcOut,
                      bool pure = false, UInt64 cookie = 0, UInt32 sid = 0, UInt32 writer = 0, UInt64 traceFlip = 0, bool waitForLatch = false,
                      int scanoutBpc = -1, bool l10r = false);
    bool fSubmissionSeen = false, fSubmissionFaulted = false;
    // When the tracked flip was committed, so a flip still pending can be told late (another period will do) from
    // stuck (kFlipStuckUs since its submit, the head is faulted).
    uint64_t fFlipSubmitAbs = 0;
    unsigned fLatchLateLogs = 0;
    enum { kPriorDone = 0, kPriorLate = 1, kPriorStuck = 2 };
    uint64_t flipWaitUs();
    int priorFlipState();
    void publishFlipWait();
    unsigned fRejected = 0;     // commits NVKMS refused on this head, for NVRMRejectedCommits
    uint64_t fEnableAbs = 0;    // when enableController ran, for the first-primary-flip timing line
    bool fFirstPrimaryLogged = false;   // a login screen that never gets one is the black-screen-with-cursor signature
    NvBool submitConfig(struct NvKmsKapiRequestedModeSetConfig *cfg, struct NvKmsKapiModeSetReplyConfig *rep, NvBool commit,
                        bool bootstrap = false, bool cursorOnly = false, bool frame = false, int hdrMode = -1,
                        bool deferLatch = false, bool waitForLatch = false, IOIndex modeDepth = -1,
                        const NVRMFrameTraceInfo *frameTrace = nullptr);
    thread_call_t fReflip = nullptr;
    unsigned fReflips = 0; int fReflipRc = -99;
    enum {
        kPrezeroMaxBuckets = 8,
        kPrezeroPerBucket  = 4,
        kPrezeroMaxSlots   = 32,
    };
    static constexpr NvU64 kPrezeroMinBar1  = 512ull << 20;
    static constexpr NvU64 kPrezeroMaxBlock = 8ull << 20;
    static constexpr NvU64 kPrezeroMaxBytes = 64ull << 20;
    struct NVPrezeroSlot {
        struct NvKmsKapiFunctionsTable *kms;
        struct NvKmsKapiDevice *dev;
        struct NvKmsKapiMemory *mem;
        void *kva;
        NvU64 phys;
        NvU64 size;
    };
    struct NVPrezeroBucket {
        NvU64 size;
        uint64_t stamp;
    };
    IOLock *fPrezeroLock = nullptr;
    IORecursiveLock *fPrezeroGateLock = nullptr;
    thread_call_t fPrezeroCall = nullptr;
    NVPrezeroSlot fPrezeroSlots[kPrezeroMaxSlots] = {};
    unsigned fPrezeroCount = 0;
    NvU64 fPrezeroBytes = 0;
    NVPrezeroBucket fPrezeroBuckets[kPrezeroMaxBuckets] = {};
    uint64_t fPrezeroTick = 0;
    bool fPrezeroSuspended = false;
    bool fPrezeroWorking = false;
    static void prezeroFire(thread_call_param_t p0, thread_call_param_t);
    bool prezeroIsHotSizeLocked(NvU64 sz) const;
    void prezeroCountColdLocked(unsigned *coldSlotsOut, NvU64 *coldBytesOut) const;
    NvU64 prezeroPickNextLocked(bool *needEvictOut, bool recordBlocked) const;
    bool prezeroEvictOneLocked(NVPrezeroSlot *victimOut);
    bool prezeroDrain(bool suspendAndWait);
    bool prezeroDrainUnderGate(NvU64 minBytes = 0);
    unsigned fVblReg = 0;
    unsigned long long fVblCalls = 0;
    unsigned fApertureLogged = 0;
    unsigned fBarPaints = 0;
    thread_call_t fHeadProbe = nullptr; unsigned fProbeStep = 0;
    static void headProbeFire(thread_call_param_t p0, thread_call_param_t);
    bool setHeadActive(bool active);
    static void sampleFire(thread_call_param_t p0, thread_call_param_t);
    static void vblFire(thread_call_param_t p0, thread_call_param_t);
    static void barsFire(thread_call_param_t p0, thread_call_param_t);
    static void reflipFire(thread_call_param_t p0, thread_call_param_t);
    bool reflip();
    bool headOff();
    _Atomic(bool) fHeadSlept = false;  // RM power notifications and scanout queries can run outside the display gate.
    // System sleep: NVRM puts the GPU in standby (NVKMS turns every head off) and resumes it on wake, telling each
    // framebuffer through callPlatformFunction("NVRMGpuPower"). The head is lit again only once the GPU is back.
    bool fPowerOn = true;                 // this framebuffer's own power state (display sleep / system sleep)
    bool fSysSlept = false;               // NVRM put the GPU in standby since this framebuffer last powered on

    thread_call_t fGpuWake = nullptr;
    unsigned fWakeRetries = 0;   // refused display wakes retried since the last good one (bounded, see wakeRetry)
    void wakeRetry();
    static void gpuWakeFire(thread_call_param_t p0, thread_call_param_t);
    bool rmGpuReady();
    void familyDidWake();
    IOReturn familyDidWakeGated(void *, void *, void *, void *);
    IOCommandGate *fWakeGate = nullptr;
    // WillSleep(false) deliveries since the last full wake. IOGraphics sends one per system sleep, also when the sleep
    // starts from a dark wake, and IOGraphicsAccelerator2 counts each as a display mode change in progress; the
    // accelerator is enabled again only when as many DidWake(false) have arrived.
    IONotifier *fSleepTap = nullptr;
    volatile SInt32 fWillSleepOff = 0;
    static IOReturn sleepTap(OSObject *self, void *, IOFramebuffer *, IOIndex event, void *info);
    bool fDpyLost = false;   // the connector is disconnected; re-sense after its EDID is restored
    // macOS can send an all-black output LUT while a connector is coming online.
    // After the connection settles, deliberate fades and blackouts work normally.
    UInt64 fBlackLutDeadline = 0;
    bool fRelightAudioValid = false;   // the reconnect carried a readable EDID, so cached audio may be republished
    static void eventCallback(const struct NvKmsKapiEvent *event) {
        // only display changes are logged: the routine events arrive every minute for as long as the Mac is up, and
        // in sent logs they pushed every boot line past the collector's 512 KB limit
        if (event->type == NVKMS_EVENT_TYPE_DPY_CHANGED || event->type == NVKMS_EVENT_TYPE_DYNAMIC_DPY_CONNECTED)
            FBLOG("kapi event type %d (display change)", (int)event->type);
        if (event->type == NVKMS_EVENT_TYPE_FLIP_OCCURRED && event->u.flipOccurred.head < 8
            && event->u.flipOccurred.layer == NVKMS_KAPI_LAYER_PRIMARY_IDX) {
            OSIncrementAtomic(&sFlipLatched[event->u.flipOccurred.head]);
            flipWake(event->u.flipOccurred.head);
        }
        // A display connected (or a connector changed) after boot: look for it off this context, after a short
        // settle (EDID reads follow the hot-plug interrupt).
        if (event->type == NVKMS_EVENT_TYPE_DPY_CHANGED || event->type == NVKMS_EVENT_TYPE_DYNAMIC_DPY_CONNECTED)
            hotplugKick();
    }
    static void hotplugKick(unsigned delayMs = 1500);
    static void hotplugPollFire(thread_call_param_t, thread_call_param_t);
    static void hotplugFire(thread_call_param_t p0, thread_call_param_t);
    static void flipWake(unsigned head);
    bool waitFlipDone(uint64_t limitUs);
    void flipFaultLog(const char *why);
    bool kapiInit();
    void validateInitialDviMode();
    bool applyMode();
    void hudDraw();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    using IOFramebuffer::setProperty;
    bool setProperty(const OSSymbol *key, OSObject *value) override;
    IOReturn requestProbe(IOOptionBits options) override;
    void free() override;
    IOReturn enableController() override;
    const char *getPixelFormats() override { return maxDepth() ? kPixelFormats30 : kPixelFormats; }
    // macOS builds its mode list from getDisplayModes BEFORE it calls setDetailedTimings, and never re-reads it: a
    // mode added only in setDetailedTimings never reached WindowServer (36 added, 0 shown). So the
    // display's native-raster modes at every refresh rate NVKMS validated are offered from the first query on.
    IOItemCount getDisplayModeCount() override {
        if (surroundActive()) return 1;
        if (!fNDT) {
            unsigned n = 0;
            if (fRotationEnabled && fModeSet && fCurId != kModeId && fCurDT.pixelClock) { fDT[0] = fCurDT; fDT[0].detailedTimingModeID = (UInt32)fCurId; n = 1; }
            fNDT = addKmsRefreshModes(n);
        }
        return (listBootMode() ? 1 : 0) + fNDT; }
    IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override {
        if (surroundActive()) { *allDisplayModes = (IODisplayModeID)fSurTiming.detailedTimingModeID; return kIOReturnSuccess; }
        unsigned k = 0;
        if (listBootMode()) allDisplayModes[k++] = kModeId;
        for (unsigned i = 0; i < fNDT; i++) allDisplayModes[k++] = (IODisplayModeID)fDT[i].detailedTimingModeID;
        return kIOReturnSuccess; }
    bool listBootMode() const {
        if (fBootInDT) return false;
        if (!fTransform || !fBootW) return true;
        for (unsigned i = 0; i < fNDT; i++) if (!(fDT[i].detailedTimingModeID & 0x80000000u) && dtIsBootRaster(fDT[i])) return false;
        return true; }
    IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override;
    IOReturn setDetailedTimings(OSArray *array) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override;
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IODeviceMemory *apertureFor(NvU64 target, IOByteCount bytes);
    bool verifyAperture(NvU64 phys, const char *label);
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    uint32_t fVramLogged = 0;
    IODeviceMemory *getVRAMRange() override;

    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
    bool     vramGrant(struct NVRMVramRequest *r);
    bool     vramRelease(struct NVRMVramRequest *r);
    IOReturn mapScanoutGpuVa(struct NVRMScanoutGpuVaRequest *r);
    uint32_t fVramGrantLogged = 0;
    uint32_t fVramGrants = 0;
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
    IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value) override;
    IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override;
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
    bool setHeadPower(bool awake);
    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;
    IOReturn setCursorImage(void *cursorImage) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    bool isConsoleDevice(void) override { return fBootConsole; }
    // WAS: both returned success and did nothing, so Night Shift, True Tone and calibration changed nothing on screen.
    IOReturn setGammaTable(UInt32 ch, UInt32 n, UInt32 w, void *d) override { return nvrmSetGamma(ch, n, w, d); }
    IOReturn setGammaTable(UInt32 ch, UInt32 n, UInt32 w, void *d, bool) override { return nvrmSetGamma(ch, n, w, d); }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override
        { if (mode) *mode = surroundActive() ? fCurId : kModeId; if (depth) *depth = 0; return kIOReturnSuccess; }
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override
        { if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
          return kIOReturnSuccess; }
    IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value) override;
    IOItemCount getConnectionCount() override { return 1; }
    bool hasDDCConnect(IOIndex) override { return !fDpyLost && !fHidden && fEdidSize >= 128; }
    IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits options, UInt8 *data, IOByteCount *length) override;
    // DDC/CI (boot-arg nvrmfbddc=1): one I2C bus per external display, transfers run by NVRM (nvrm_ddc.cpp).
    IOReturn doI2CRequest(UInt32 bus, struct IOI2CBusTiming *timing, struct IOI2CRequest *request) override;
    bool fDdcOn = false;
    NVRMExternalBrightness *fDdcBrightness = nullptr;
    IOCommandGate *fDdcBrightnessGate = nullptr;
    thread_call_t fDdcBrightnessCall = nullptr;
    thread_call_t fDdcProbeCall = nullptr;
    thread_call_t fDdcCheckCall = nullptr;
    NVRMBrightnessCheck fDdcCheck;
    UInt64 fDdcBatchUntil = 0;
    IORecursiveLock *fDdcSinkLock = nullptr; // native DDC writes and changes to the sink; never taken by flips
    bool fDdcInFlight = false;
    bool fDdcPowered = false;
    bool fDdcSinkHasAudio = false;
    UInt32 fDdcSinkGeneration = 1;
    UInt32 fDdcFastReadGeneration = 0;
    UInt64 fDdcPending = 0; // generation in high word, requested VCP value + 1 in low word
    UInt64 fDdcPendingAt = 0; // paired with fDdcPending under fFlipCacheLock
    UInt64 fDdcVolumePending = 0;
    UInt64 fDdcVolumePendingAt = 0;
    UInt64 fDdcWriteAfter = 0; // accessed while holding fDdcInFlight
    UInt32 fDdcBusyRetries = 0; // accessed only by the serial brightness callback
    void publishDdcBus();
    void publishDdcBrightness();
    static void ddcBrightnessFire(thread_call_param_t, thread_call_param_t);
    IOReturn writeDdcBrightness();
    void armDdcBrightnessCheck(UInt64 serial);
    static void ddcCheckFire(thread_call_param_t, thread_call_param_t);
    void checkDdcBrightness();
    IOReturn reconcileBrightnessGated(void *serial, void *actual, void *, void *);
    bool currentDdcBrightnessCheck(UInt64 serial) const;
    static void ddcProbeFire(thread_call_param_t, thread_call_param_t);
    IOReturn ddcProbeGated(void *, void *, void *, void *);
    void scheduleDdcProbe(unsigned delayMs);
    NVRMVcpReply readDdcControl(uint8_t code, UInt32 &value, UInt32 &maximum, UInt32 &generation, unsigned delayMs);
    bool queueDdcControl(uint8_t code, UInt32 value, UInt32 generation);
    UInt64 fDdcGeneration = 1;
    void invalidateDdc() { __atomic_add_fetch(&fDdcGeneration, 1, __ATOMIC_RELEASE); }
    IOReturn ddcRequest(UInt32 bus, struct IOI2CRequest &request);
    IOReturn ddcTransfer(unsigned op, unsigned addr7, unsigned char *data, unsigned len);
    IOReturn ddcPowerGated(void *on, void *, void *, void *);
    void ddcSetPowered(bool on);
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef) override;
    IOReturn unregisterInterrupt(void *interruptRef) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *interruptRef, UInt32 state) override { return kIOReturnSuccess; }
    // While the kernel's text console owns the home scanout it is drawn, and so scanned out, in 8-bit BGRA. A 30-bit mode
    // changes over at the WindowServer's first frame (promoteScanout) and back when the WindowServer goes (demoteScanout).
    bool fScanWant30 = false, fScanDemoted = false, fScanConsole = false;
    UInt64 fScanoutGeneration = 1;
    bool fSurHomeWant30 = false;   // fSurHome's share of fScanWant30
    struct NvKmsKapiSurface *fRetiredSurf = nullptr;   // the home scanout in the format it is not shown in
    bool managesScanoutCopy() const { return (fHdrEnabled || fTenBitEnabled) && !fDviModeValidation; }
    bool requiresScanoutCopy() const
    {
        return managesScanoutCopy() && (fHdrEnabled || fScan30 || fScanWant30 || fScanConsole);
    }
    IOReturn copyScanout(const NVRMScanoutCopy &frame, NVRMScanoutCopyTrace *trace = nullptr);
    bool setScanout30(bool on, int *rc);
    bool promoteScanout();
    void demoteScanout();
    void restorePromotion();
    void close() override;
    // Depth 1 is the same raster in 30-bit colour, offered with nvfb10bit=1.
    IOIndex fModeDepth = 0, fSurHomeDepth = 0;
    bool fSdrRgbLimited = false;
    IOIndex maxDepth() const { return fTenBitEnabled && !fSdrRgbLimited && !fDviModeValidation && !surroundActive() ? 1 : 0; }
};
OSDefineMetaClassAndStructors(NVRMNVDAFramebuffer, IOFramebuffer)
static bool nvrmCopyFrameTraceVersionValid(const NVRMCopyFrameTrace *trace)
{
    return trace && (trace->version == NVRM_COPY_FRAME_TRACE_V1_VERSION ||
                     trace->version == NVRM_COPY_FRAME_TRACE_VERSION);
}
static bool nvrmCopyFrameTraceHasV2(const NVRMCopyFrameTrace *trace)
{
    return trace && trace->version == NVRM_COPY_FRAME_TRACE_VERSION;
}
static void nvrmCopyFrameTraceCopy(NVRMCopyFrameTrace *destination, const NVRMCopyFrameTrace *source)
{
    if (!destination) return;
    *destination = {};
    if (!nvrmCopyFrameTraceVersionValid(source)) return;
    destination->version = source->version;
    destination->surfaceID = source->surfaceID;
    destination->writerToken = source->writerToken;
    destination->copied = source->copied;
    destination->head = source->head;
    destination->flip = source->flip;
    destination->copyTick = source->copyTick;
    if (nvrmCopyFrameTraceHasV2(source)) {
        destination->copyBegin = source->copyBegin;
        destination->copyOperation = source->copyOperation;
        destination->pipe = source->pipe;
    }
}
static const char *nvrmCopyFrameTraceOperationName(unsigned operation)
{
    switch (operation) {
    case NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY: return NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY_NAME;
    case NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY: return NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY_NAME;
    default: return "unknown";
    }
}
static void nvrmCopyFrameTraceBegin(NVRMCopyFrameTrace *trace, unsigned operation)
{
    if (!nvrmCopyFrameTraceHasV2(trace)) return;
    trace->copyBegin = mach_absolute_time();
    trace->copyOperation = operation;
}
static void nvrmFrameTraceEmitBufferedCopyBegin(const NVRMCopyFrameTrace *trace)
{
    if (!nvrmCopyFrameTraceHasV2(trace) || !trace->copyBegin || !trace->flip) return;
    const char *operation = nvrmCopyFrameTraceOperationName(trace->copyOperation);
    IOLog("NMFRAME event=copy_begin t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu route=buffered op=%s\n",
          (unsigned long long)trace->copyBegin, trace->surfaceID, trace->writerToken, trace->pipe,
          trace->head, (unsigned long long)trace->flip, operation);
    kprintf("NMFRAME event=copy_begin t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu route=buffered op=%s\n",
            (unsigned long long)trace->copyBegin, trace->surfaceID, trace->writerToken, trace->pipe,
            trace->head, (unsigned long long)trace->flip, operation);
}
static void nvrmFrameTraceEmitBufferedCopy(const NVRMCopyFrameTrace *trace)
{
    if (!nvrmCopyFrameTraceHasV2(trace) || !trace->copied || !trace->copyBegin || !trace->copyTick || !trace->flip) return;
    const char *operation = nvrmCopyFrameTraceOperationName(trace->copyOperation);
    IOLog("NMFRAME event=copy t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu route=buffered op=%s copy_begin=%llu copy_end=%llu\n",
          (unsigned long long)trace->copyTick, trace->surfaceID, trace->writerToken, trace->pipe,
          trace->head, (unsigned long long)trace->flip, operation,
          (unsigned long long)trace->copyBegin, (unsigned long long)trace->copyTick);
    kprintf("NMFRAME event=copy t=%llu sid=%u writer=%u pipe=%u head=%u head_space=kms flip=%llu route=buffered op=%s copy_begin=%llu copy_end=%llu\n",
            (unsigned long long)trace->copyTick, trace->surfaceID, trace->writerToken, trace->pipe,
            trace->head, (unsigned long long)trace->flip, operation,
            (unsigned long long)trace->copyBegin, (unsigned long long)trace->copyTick);
}
struct nvrm_dpy_rec {
    NvKmsKapiDisplay handle; NvKmsKapiConnector connector; NvU32 headMask; NvBool internal;
    NvU32 hdaConnectorType; NvBool mst, connected, vrr; NvU32 edidSize; NvU8 edid[NVKMS_KAPI_EDID_BUFFER_SIZE];
};
static NvU32 nvrmHdaConnectorType(const struct NvKmsKapiConnectorInfo *info)
{
    if (info->signalFormat == NVKMS_CONNECTOR_SIGNAL_FORMAT_DP) return 0x400;
    if (info->signalFormat == NVKMS_CONNECTOR_SIGNAL_FORMAT_TMDS && info->type == NVKMS_CONNECTOR_TYPE_HDMI)
        return 0x800;
    return 0;
}
static NvU32 nvrmQueryHdaConnectorType(struct NvKmsKapiFunctionsTable *kms, struct NvKmsKapiDevice *device,
                                       NvKmsKapiConnector connector)
{
    if (!kms || !kms->getConnectorInfo) return 0;
    struct NvKmsKapiConnectorInfo info = {};
    return kms->getConnectorInfo(device, connector, &info) ? nvrmHdaConnectorType(&info) : 0;
}
static struct NvKmsKapiDevice *gDev;
static struct nvrm_dpy_rec gDpy[NVKMS_KAPI_MAX_CONNECTORS * 2];
static int gNDpy = -1;
// How many displays the boot enumeration found. A framebuffer whose display index is >= this exists because a display
// appeared after boot (hotplugFire adds it to gDpy and re-registers the idle nub), and that instance is the one that
// has to tell the framework its connection is new -- see connectNotifyFire/enableController.
static int gNDpyBoot = -1;
static int gBootHead = -2;
static NvKmsKapiDisplay gBootDpy = 0;
static struct NvKmsKapiDisplayMode gBootMode;
static NvU32 gHeadsTaken;
static NvU32 gNumHeads;
static unsigned gBootRetry = kNvrmBootRetries;
static NvU32 gSurroundMask;
static NVRMHeadGateState gSurroundGate;
static bool gSurroundRecheck;

NVRMHeadGateState &NVRMNVDAFramebuffer::primaryGate()
{
    return fIndex < 4 && (gSurroundMask & (1u << fIndex)) ? gSurroundGate : fPrimaryGate;
}
// Flip-cache allocation epoch. The cache is keyed by the NvKmsKapiMemory pointer, and a buffer allocated after a free can
// land at the freed one's address; a cache hit then scanned out the old surface over freed memory, and after a refresh or
// resolution change on either monitor the other one strobed black every other frame. Every grant and release advances
// this epoch, and an entry only matches at the epoch it was made in, so a reused address always gets a new surface.
// No framebuffer touches another one's cache: a framebuffer that fails start (a card has more display nubs than
// connected monitors) is freed, and walking a list of framebuffers to purge their caches faulted on the freed one.
static volatile SInt64 gFlipEpoch = 1;
static const SInt64 kFlipEpochLimit = 0x7fffffffffffffffLL;
static UInt64 readFlipEpoch() { return (UInt64)OSAddAtomic64(0, &gFlipEpoch); }
static void advanceFlipEpoch()
{
    // Saturates instead of wrapping, so an old entry can never become current again; at the limit caching stops.
    for (;;) {
        const SInt64 old = OSAddAtomic64(0, &gFlipEpoch);
        if (old == kFlipEpochLimit) return;
        if (OSCompareAndSwap64((UInt64)old, (UInt64)(old + 1), (volatile UInt64 *)&gFlipEpoch)) return;
    }
}

class NVRMFBClaim : public IOService
{
    OSDeclareDefaultStructors(NVRMFBClaim)
public:
    bool start(IOService *provider) override
    {
        // With the driver off, leave the slot to IONDRVFramebuffer so the firmware's display stays lit while the
        // removal runs. WAS: the claim held it anyway and the screen stayed dark until the second restart.
        if (nvrm_driver_off()) return false;
        if (!IOService::start(provider)) return false;
        IOLog("NVRMFB: NVRMFBClaim holds the IOFramebuffer match category on %s - IONDRVFramebuffer blocked\n",
              provider ? provider->getName() : "?");
        return true;
    }
};
OSDefineMetaClassAndStructors(NVRMFBClaim, IOService)

// When the NVIDIA card has no connector in use, the AMD panel still needs
// the NVIDIA allocator and its KAPI device. Keep the probed head as a backend
// without publishing an IOFramebuffer for a display that does not exist.
class NVRMHeadlessResources : public IOService {
    OSDeclareDefaultStructors(NVRMHeadlessResources)
    IOService *fBackend = nullptr;
public:
    bool publish(IOService *nub, IOService *backend) {
        if (!init() || !attach(nub)) return false;
        backend->retain();
        fBackend = backend;
        registerService();
        return true;
    }
    void free() override {
        OSSafeReleaseNULL(fBackend);
        IOService::free();
    }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && (fn->isEqualTo(NVRM_VRAM_FN_ALLOC) || fn->isEqualTo(NVRM_VRAM_FN_FREE) ||
                   fn->isEqualTo(NVRM_GPUVA_FN_HANDLES)))
            return fBackend->callPlatformFunction(fn, wait, p1, p2, p3, p4);
        return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
};
OSDefineMetaClassAndStructors(NVRMHeadlessResources, IOService)

static bool waitingForGopPanel()
{
    if (!nvrm_gopfb_enabled()) return false;
    OSDictionary *matching = IOService::serviceMatching(NVRM_GOP_CLAIM);
    IOService *claim = matching ? IOService::copyMatchingService(matching) : nullptr;
    const bool ready = claim && !claim->isInactive();
    OSSafeReleaseNULL(claim);
    OSSafeReleaseNULL(matching);
    return ready;
}

// With the driver off ("Start once without NVIDIA driver", "Remove NVIDIA driver") the claim above steps aside, but the
// install excludes IONDRVSupport in OpenCore so Apple's firmware framebuffer never takes this display: nothing lit the
// screen and both driver-off starts came up black (1.14.0/1.14.1 reports). This is what IONDRVFramebuffer does for a card
// without an NDRV: one fixed mode on the firmware's (GOP) framebuffer, drawn by the CPU. It only matches with the driver
// off, and only when the firmware's framebuffer lies inside this card's BARs (a panel on the iGPU is not ours).
class NVRMBootFB : public IOFramebuffer
{
    OSDeclareDefaultStructors(NVRMBootFB)
    PE_Video fV;
    IODeviceMemory *fAp;
public:
    IOService *probe(IOService *provider, SInt32 *score) override
    {
        if (!nvrm_driver_off() || !provider) return NULL;
        PE_Video v; nvu_zero(&v, sizeof v);
        if (!getPlatform() || getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) return NULL;
        if (!v.v_baseAddr || !v.v_rowBytes || !v.v_width || !v.v_height || v.v_depth != 32) return NULL;
        const NvU64 base = (NvU64)v.v_baseAddr & ~3ull, bytes = (NvU64)v.v_rowBytes * v.v_height;
        for (IOItemCount i = 0; i < provider->getDeviceMemoryCount(); i++) {
            IOMemoryDescriptor *m = provider->getDeviceMemoryWithIndex(i);
            if (!m) continue;
            const NvU64 pa = (NvU64)m->getPhysicalSegment(0, 0, kIOMemoryMapperNone), len = m->getLength();
            if (base < pa || bytes > len || base - pa > len - bytes) continue;
            IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(m, (IOByteCount)(base - pa), (IOByteCount)bytes,
                                                                          kIODirectionNone);
            if (!sub) return NULL;
            OSSafeReleaseNULL(fAp);
            fAp = (IODeviceMemory *)sub; fV = v;
            IOLog("NVRMFB: driver off - firmware framebuffer %lux%lu rowbytes %lu in BAR%u lights the screen\n",
                  (unsigned long)v.v_width, (unsigned long)v.v_height, (unsigned long)v.v_rowBytes, (unsigned)i);
            return this;
        }
        // the addresses, so a screen that stays dark with the driver off can be traced: macOS can move the card's VRAM
        // window after the firmware drew into it (10-17: the firmware's window was gone on a Resizable BAR card)
        IOLog("NVRMFB: driver off - the firmware framebuffer 0x%llx (+%llu) is not in this card's windows, not starting\n", base, bytes);
        for (IOItemCount i = 0; i < provider->getDeviceMemoryCount(); i++)
            if (IOMemoryDescriptor *m = provider->getDeviceMemoryWithIndex(i))
                IOLog("NVRMFB:   window %u at 0x%llx (%llu B)\n", (unsigned)i,
                      (unsigned long long)m->getPhysicalSegment(0, 0, kIOMemoryMapperNone), (unsigned long long)m->getLength());
        return NULL;
    }
    void free() override { OSSafeReleaseNULL(fAp); IOFramebuffer::free(); }
    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return true; }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { return 1; }
    IOReturn getDisplayModes(IODisplayModeID *m) override { if (m) *m = 1; return kIOReturnSuccess; }
    IOReturn getCurrentDisplayMode(IODisplayModeID *m, IOIndex *d) override { if (m) *m = 1; if (d) *d = 0; return kIOReturnSuccess; }
    IOReturn getStartupDisplayMode(IODisplayModeID *m, IOIndex *d) override { return getCurrentDisplayMode(m, d); }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOItemCount getConnectionCount() override { return 1; }
    IODeviceMemory *getApertureRange(IOPixelAperture a) override
    {
        if (a != kIOFBSystemAperture || !fAp) return NULL;
        fAp->retain(); return fAp;
    }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override
    {
        if (!info || mode != 1) return kIOReturnBadArgument;
        nvu_zero(info, sizeof *info);
        info->nominalWidth = (UInt32)fV.v_width; info->nominalHeight = (UInt32)fV.v_height;
        info->refreshRate = 60u << 16; info->maxDepthIndex = 0;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture ap, IOPixelInformation *pi) override
    {
        if (!pi || mode != 1 || depth != 0 || ap != kIOFBSystemAperture) return kIOReturnBadArgument;
        nvu_zero(pi, sizeof *pi);
        pi->bytesPerRow = (UInt32)fV.v_rowBytes; pi->activeWidth = (UInt32)fV.v_width; pi->activeHeight = (UInt32)fV.v_height;
        pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels; pi->componentCount = 3; pi->bitsPerComponent = 8;
        pi->componentMasks[0] = 0x00ff0000; pi->componentMasks[1] = 0x0000ff00; pi->componentMasks[2] = 0x000000ff;
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof pi->pixelFormat);
        return kIOReturnSuccess;
    }
    IOReturn getAttributeForConnection(IOIndex ci, IOSelect attribute, uintptr_t *value) override
    {
        switch (attribute) {
        case kConnectionEnable: case kConnectionCheckEnable: if (value) *value = 1; return kIOReturnSuccess;
        case kConnectionFlags: if (value) *value = 0; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(ci, attribute, value);
        }
    }
};
OSDefineMetaClassAndStructors(NVRMBootFB, IOFramebuffer)

#define super IOFramebuffer

// The firmware can leave a display lit on a head we do not use (seen: HDMI-0 on head 2, while this driver drives it
// from head 1). A commit that names only our head leaves that head as the firmware set it, and NVKMS then shuts it down
// inside every one of our modesets ("TAKEOVER head 2 SHUTDOWN ... HDMI-0"): two heads on one connector, and the panel
// strobed or went black after a refresh change. NVIDIA's own driver commits the state of every head; so does this:
// each modeset also switches off the heads no framebuffer of ours owns.
static void nvrmUnownedHeadsOff(struct NvKmsKapiRequestedModeSetConfig *cfg)
{
    const NvU32 n = gNumHeads ? gNumHeads : 4;
    for (NvU32 h = 0; h < n && h < sizeof cfg->headRequestedConfig / sizeof cfg->headRequestedConfig[0]; h++) {
        if (gHeadsTaken & (1u << h)) continue;
        struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[h];
        cfg->headsMask |= 1u << h;
        hr->modeSetConfig.bActive = NV_FALSE;
        hr->modeSetConfig.numDisplays = 0;
        hr->flags.activeChanged = hr->flags.displaysChanged = NV_TRUE;
    }
}
// The output LUT the way nvidia-drm 615 sets a CRTC's gamma: a 1025-entry UNORM16 surface, no VSS segments.
static void nvrmHeadOlut(struct NvKmsKapiHeadRequestedConfig *hr, struct NvKmsKapiSurface *olut)
{
    hr->modeSetConfig.olut.enabled = olut ? NV_TRUE : NV_FALSE;
    hr->modeSetConfig.olut.lutSurface = olut;
    hr->modeSetConfig.olut.offset = 0;
    hr->modeSetConfig.olut.vssSegments = 0;
    hr->modeSetConfig.olut.lutEntries = olut ? NVKMS_LUT_ARRAY_SIZE + 1 : 0;
    hr->flags.olutChanged = NV_TRUE;
}
// NVIDIA 620 added NvKmsKapiHeadModeSetConfig::colorFormat and applies it on EVERY full mode set ("always specify the
// color format" in nvkms-kapi.c). Its zero is RGB, and a specified RGB never falls back: a mode that only fits the link
// as YCbCr (4K at high refresh over HDMI 2.0) would be refused, a black screen. Through 615 the format was never
// specified, so NVKMS tried RGB and fell back. UNKNOWN keeps that behaviour.
static const NvU32 kNvrmColorFormatAuto = 3;

static void nvrmSetColorRange(NvKmsKapiHeadRequestedConfig &head, NvU32 range)
{
    head.modeSetConfig.colorRange = range;
    head.flags.colorRangeChanged = NV_TRUE;
}

static void nvrmHeadConfigBaseline(struct NvKmsKapiHeadRequestedConfig *hr, struct NvKmsKapiSurface *olut = NULL)
{
    hr->modeSetConfig.colorFormat = kNvrmColorFormatAuto;
    hr->modeSetConfig.olutFpNormScale = NVKMS_OLUT_FP_NORM_SCALE_DEFAULT;
    hr->flags.olutFpNormScaleChanged = NV_TRUE;
    if (olut) nvrmHeadOlut(hr, olut);
    for (unsigned i = 0; i < NVKMS_KAPI_LAYER_MAX; i++) {
        struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[i];
        nvu_zero(&lr->config.csc, sizeof lr->config.csc);
        lr->config.csc.m[0][0] = 0x10000;
        lr->config.csc.m[1][1] = 0x10000;
        lr->config.csc.m[2][2] = 0x10000;
        lr->flags.cscChanged = NV_TRUE;
    }
}
void NVRMNVDAFramebuffer::surveyBar1()
{
    IOService *nub = pciNub();
    if (!nub) { FBLOG("BAR survey: no IOPCIDevice ancestor"); return; }
    IOMemoryDescriptor *bar = NULL; addr64_t barPa = 0;
    IOItemCount n = nub->getDeviceMemoryCount();
    for (IOItemCount i = 0; i < n; i++) {
        IOMemoryDescriptor *m = nub->getDeviceMemoryWithIndex(i);
        if (!m) continue;
        if (m->getLength() >= 0x10000000ull) { bar = m; barPa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone); break; }
    }
    if (!bar) { FBLOG("BAR survey: no BAR >= 256 MB"); return; }
    fBarLen = bar->getLength(); fBar1Base = (NvU64)barPa;
    FBLOG("BAR survey: mapping ALL of BAR1 pa 0x%llx len %llu MB", fBar1Base, fBarLen >> 20);
    fBarMem = IOSubMemoryDescriptor::withSubRange(bar, 0, (IOByteCount)fBarLen, kIODirectionNone);
    if (!fBarMem) { FBLOG("BAR survey: withSubRange failed"); return; }
    fBarMap = fBarMem->map(kIOMapInhibitCache);
    if (!fBarMap) { FBLOG("BAR survey: map failed"); return; }
    fBarKva = (void *)fBarMap->getVirtualAddress();
    const NvU64 kRegion = 1ull << 20, kStep = 4096;
    NvU64 regions = fBarLen / kRegion;
    unsigned shown = 0;
    for (NvU64 r = 0; r < regions; r++) {
        volatile uint32_t *base = (volatile uint32_t *)((uint8_t *)fBarKva + r * kRegion);
        uint32_t sum = 0, first = base[0], distinct = 0, prev = first;
        for (NvU64 o = 0; o < kRegion; o += kStep) {
            uint32_t v = base[o / 4];
            sum = sum * 33 + v;
            if (v != prev) { distinct++; prev = v; }
        }
        if (distinct >= 8 && shown < 12) {
            shown++;
            FBLOG("  BAR1+0x%llx (%llu MB): sum 0x%08x distinct %u first 0x%08x <-- STRUCTURED",
                  r * kRegion, r, sum, distinct, first);
        }
    }
    if (!shown) FBLOG("  BAR survey: NO structured region found in %llu MB", fBarLen >> 20);
    else        FBLOG("  BAR survey: %u structured region(s) listed above", shown);
}
bool NVRMNVDAFramebuffer::kapiInit()
{
    struct NvKmsKapiAllocateDeviceParams ap = {}; ap.gpuId = fGpuId; ap.privateData = this; ap.eventCallback = eventCallback;
    if (gDev) {
        fDev = gDev;
        FBLOG("index %u: reusing the shared NvKmsKapiDevice", fIndex);
    } else {
        fDev = fKms->allocateDevice(&ap);
        if (!fDev) { FBLOG("allocateDevice(gpu 0x%x) failed", fGpuId); return false; }
        gDev = fDev;
    }
    if (!fKms->grabOwnership(fDev)) { FBLOG("grabOwnership failed"); return false; }
    struct NvKmsKapiDeviceResourcesInfo *ri = (struct NvKmsKapiDeviceResourcesInfo *)IOMalloc(sizeof *ri);
    if (!ri) return false;
    nvu_zero(ri, sizeof *ri);
    if (!fKms->getDeviceResourcesInfo(fDev, ri)) { FBLOG("getDeviceResourcesInfo failed"); IOFree(ri, sizeof *ri); return false; }
    if (ri->numHeads && ri->numHeads <= 8) gNumHeads = ri->numHeads;
    FBLOG("device: heads %u connectors %u pitchAlignment %u hasVideoMemory %u max %ux%u", ri->numHeads, ri->numConnectors, ri->caps.pitchAlignment, ri->caps.hasVideoMemory, ri->caps.maxWidthInPixels, ri->caps.maxHeightInPixels);
    fNumHeads = ri->numHeads; fNumConnectors = ri->numConnectors;
    NvU32 pitchAlign = ri->caps.pitchAlignment ? ri->caps.pitchAlignment : 256;
    fVtFbBase = ri->vtFbBaseAddress; fVtFbSize = ri->vtFbSize;
    FBLOG("vtFb (NVKMS's view of the console fb): base 0x%llx size %llu", fVtFbBase, fVtFbSize);
    {
        fCurMaxPx     = ri->caps.maxCursorSizeInPixels;
        fCurCompModes = ri->caps.validCursorCompositionModes;
        NvU64 fmts = ri->supportedSurfaceMemoryFormats[NVKMS_KAPI_LAYER_PRIMARY_IDX];
        UInt32 l10rFlip = 0;
        fL10rFlipEnabled = (fmts & (1ull << NvKmsSurfaceMemoryFormatA2R10G10B10)) &&
            PE_parse_boot_argn("nvfbl10rflip", &l10rFlip, sizeof l10rFlip) && l10rFlip == 1;
        if (fL10rFlipEnabled) setProperty("NVRML10rFlipEnabled", kOSBooleanTrue);
        NvU64 want = ((NvU64)1) << (NvU64)NvKmsSurfaceMemoryFormatX8R8G8B8;
        FBLOG("primary layer: formats 0x%llx X8R8G8B8 %s | compModes 0x%x OPAQUE %s | contiguousPhysMappings %u",
              fmts, (fmts & want) ? "SUPPORTED" : "*** NOT SUPPORTED ***",
              ri->caps.layer[NVKMS_KAPI_LAYER_PRIMARY_IDX].validCompositionModes,
              (ri->caps.layer[NVKMS_KAPI_LAYER_PRIMARY_IDX].validCompositionModes
                 & (1u << NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE)) ? "ok" : "*** NOT VALID ***",
              (unsigned)ri->caps.contiguousPhysicalMappings);
    }
    IOFree(ri, sizeof *ri);
    if (!fKms->declareEventInterest(fDev,
            (1u << NVKMS_EVENT_TYPE_DPY_CHANGED) |
            (1u << NVKMS_EVENT_TYPE_DYNAMIC_DPY_CONNECTED) |
            (1u << NVKMS_EVENT_TYPE_FLIP_OCCURRED)))
        FBLOG("declareEventInterest FAILED");
    else
        FBLOG("declareEventInterest ok (dpy-changed | dynamic-dpy-connected | flip-occurred)");
    if (gNDpy < 0) {
        NvU32 n = 0; NvKmsKapiDisplay handles[NVKMS_KAPI_MAX_CONNECTORS * 2];
        if (!fKms->getDisplays(fDev, &n, NULL)) { FBLOG("getDisplays: query failed"); return false; }
        if (n > sizeof handles / sizeof handles[0]) n = sizeof handles / sizeof handles[0];
        if (n && !fKms->getDisplays(fDev, &n, handles)) return false;
        FBLOG("getDisplays: %u handle(s); this GPU has %u heads and %u connectors",
              n, fNumHeads, fNumConnectors);
        struct NvKmsKapiDynamicDisplayParams *dd = (struct NvKmsKapiDynamicDisplayParams *)IOMalloc(sizeof *dd);
        if (!dd) return false;
        gNDpy = 0;
        for (NvU32 i = 0; i < n; i++) {
            nvu_zero(dd, sizeof *dd); dd->handle = handles[i];
            if (!fKms->getDynamicDisplayInfo(fDev, dd)) {
                FBLOG("dpy %u/%u 0x%x: getDynamicDisplayInfo FAILED", i, n, handles[i]);
                continue;
            }
            struct NvKmsKapiStaticDisplayInfo si = {};
            NvBool gs = dd->connected ? fKms->getStaticDisplayInfo(fDev, handles[i], &si) : NV_FALSE;
            FBLOG("dpy %u/%u 0x%x: connected %u edid %u B connector 0x%x headMask 0x%x internal %u%s",
                  i, n, handles[i], dd->connected, dd->edid.bufferSize,
                  gs ? (unsigned)si.connectorHandle : 0u, gs ? (unsigned)si.headMask : 0u, gs ? (unsigned)si.internal : 0u,
                  (dd->connected && !gs) ? " STATIC INFO FAILED" : "");
            if (!dd->connected || !gs) continue;
            if (gNDpy >= (int)(sizeof gDpy / sizeof gDpy[0])) { FBLOG("dpy table full at %d", gNDpy); break; }
            struct nvrm_dpy_rec *r = &gDpy[gNDpy++];
            r->connected = dd->connected ? NV_TRUE : NV_FALSE; r->mst = si.isDpMST; r->vrr = dd->vrrSupported;
            r->handle = handles[i]; r->connector = si.connectorHandle; r->headMask = si.headMask; r->internal = si.internal;
            r->hdaConnectorType = si.internal ? 0 : nvrmQueryHdaConnectorType(fKms, fDev, si.connectorHandle);
            r->edidSize = dd->edid.bufferSize > sizeof r->edid ? (NvU32)sizeof r->edid : dd->edid.bufferSize;
            nvu_copy(r->edid, dd->edid.buffer, r->edidSize);
        }
        IOFree(dd, sizeof *dd);
        if (getProvider()) getProvider()->setProperty("connected-displays", (unsigned long long)gNDpy, 32);
        FBLOG("ENUMERATED: %d connected display(s) of %u handle(s), %u heads available",
              gNDpy, n, fNumHeads);
        // NVKMS answered and nothing is plugged into this card (its displays are on another GPU): the driver is up as
        // far as it will go, so this start counts as good for the boot guard (nvrm_off.h)
        if (gNDpy == 0) {
            UInt32 retry = 1;
            PE_parse_boot_argn("nvfbbootretry", &retry, sizeof retry);
            if (retry && n) { gBootRetry = 1; hotplugKick(nvrmBootRetryDelayMs(0)); }
            fGopResources = fIndex == 0 && nvrm_gopfb_enabled();
            if (n && !waitingForGopPanel()) fbGuardCleared("NVKMS lists this card's connectors and none has a display");
        }
    }

    if (gBootHead == -2) {
        gBootHead = -1;
        IOService *rm = getProvider();
        while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
        const OSSymbol *q = OSSymbol::withCString("NVRMBootRaster");
        uint32_t br[4] = { 0, 0, 0, 0 };
        IOReturn rr = (rm && q) ? rm->callPlatformFunction(q, false, br, NULL, NULL, NULL) : kIOReturnNotFound;
        if (q) q->release();
        int matches = 0; NvKmsKapiDisplay hit = 0;
        for (int pass = 0; pass < 2 && matches == 0 && rr == kIOReturnSuccess; pass++) {
            for (int k = 0; k < gNDpy; k++) {
                bool m1 = false;
                for (NvU32 i = 0; i < 256 && !m1; i++) {
                    struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
                    int r = fKms->getDisplayMode(fDev, gDpy[k].handle, i, &m, &valid, &pref);
                    if (r < 0) break;
                    if (r == 0 || !valid || (pass == 0 && !pref)) continue;
                    const NvU64 pc = m.timings.pixelClockHz, want = br[1];
                    const NvU64 diff = pc > want ? pc - want : want - pc;
                    if (m.timings.hTotal == br[2] && m.timings.vTotal == br[3] && diff * 500 <= want) m1 = true;
                }
                if (m1) { matches++; hit = gDpy[k].handle; if (!(gDpy[k].headMask & (1u << br[0]))) matches = 99; }
            }
            if (matches) FBLOG("boot pair: %s-mode pass found %d display(s)", pass == 0 ? "preferred" : "any", matches);
        }
        if (matches == 1) { gBootDpy = hit; gBootHead = (int)br[0]; }
        if (matches == 1) {
            for (int k = 1; k < gNDpy; k++) if (gDpy[k].handle == hit) {
                struct nvrm_dpy_rec t = gDpy[0]; gDpy[0] = gDpy[k]; gDpy[k] = t;
                FBLOG("boot order: display 0x%x moved to framebuffer index 0 (was %d)", (unsigned)hit, k);
                break;
            }
        }
        else {
            gBootDpy = 0;
        }
        if (matches == 1) {
            for (NvU32 i = 0; i < 256; i++) {
                struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
                int r = fKms->getDisplayMode(fDev, gBootDpy, i, &m, &valid, &pref);
                if (r < 0) break;
                if (r == 0 || !valid) continue;
                const NvU64 pc = m.timings.pixelClockHz, want = br[1]; const NvU64 diff = pc > want ? pc - want : want - pc;
                if (m.timings.hTotal == br[2] && m.timings.vTotal == br[3] && diff * 500 <= want) { gBootMode = m; break; }
            }
        }
        FBLOG("boot pair: NVRM says head %u %ux%u pclk %u (0x%x); %d display(s) match%s -> %s 0x%x head %d", br[0], br[2], br[3],
              br[1], rr, matches, matches == 99 ? " (head not in its mask)" : "",
              gBootHead >= 0 ? "RESERVED for display" : "no reservation, display", (unsigned)gBootDpy, gBootHead);
    }
    // The boot enumeration is done: remember its size. Any framebuffer that starts later (a display plugged in after
    // boot) has fIndex >= gNDpyBoot, which is how it knows it is the new one.
    if (gNDpyBoot < 0) gNDpyBoot = gNDpy;
    if (gNDpy <= 0 || fIndex >= (unsigned)gNDpy) {
        // Keep one offline framebuffer in the boot controller on Tahoe.
        // WindowServer must open it before that controller handles hot-plug.
        fStandby = version_major >= 25 && gNDpy > 0 && gNDpy == gNDpyBoot &&
                   fIndex == (unsigned)gNDpy && fIndex < fNumHeads;
        fSpareIndex = gNDpy > 0;
        if (!fStandby) return false;
        fDpyLost = true;
        // IOGraphics can map this aperture while it is offline. This timing
        // only sizes the allocation and is never submitted to a connector.
        auto &t = fMode.timings;
        t.hVisible = 3840; t.hSyncStart = 4016; t.hSyncEnd = 4104; t.hTotal = 4400;
        t.vVisible = 2160; t.vSyncStart = 2168; t.vSyncEnd = 2178; t.vTotal = 2250;
        t.refreshRate = 60000; t.pixelClockHz = 594000000;
    } else {
        fHotplugBorn = (int)fIndex >= gNDpyBoot;
        struct nvrm_dpy_rec *r = &gDpy[fIndex];
        fDisplay = r->handle; fConnector = r->connector; fInternal = r->internal;
        fVrrSupported = r->vrr && vrrAllowed();
        if (fInternal) FBLOG("fb%u: display 0x%x is internal -- reporting kIOConnectionBuiltIn", fIndex, fDisplay);
        takeEdid(r->edid, r->edidSize);
        FBLOG("fb%u: EDID %u B, panel %ux%u mm (imageWidth/imageHeight)", fIndex, (unsigned)fEdidSize,
              (unsigned)fEdidMmW, (unsigned)fEdidMmH);
        publishDisplayAudioProperties();
        NvU32 avail = r->headMask & ~gHeadsTaken;
        if (gBootHead >= 0) {
            if (fDisplay == gBootDpy && (avail & (1u << gBootHead))) avail = 1u << gBootHead;
            else if (fDisplay != gBootDpy && (avail & ~(1u << gBootHead))) avail &= ~(1u << gBootHead);
        }
        if (!avail) {
            FBLOG("index %u: display 0x%x headMask 0x%x, every head already taken (0x%x)",
                  fIndex, fDisplay, (unsigned)r->headMask, (unsigned)gHeadsTaken);
            return false;
        }
        fHead = 0; while (fHead < 32 && !(avail & (1u << fHead))) fHead++;
        gHeadsTaken |= (1u << fHead); fOwnsHead = true;
        if (!setProperty("NVRMKMSHead", (unsigned long long)fHead, 32))
            FBLOG("index %u -> NVKMS head %u mapping property unavailable; pipe-to-head copy attribution will be unknown",
                  fIndex, fHead);
        FBLOG("index %u -> display 0x%x connector 0x%x headMask 0x%x -> head %u (taken now 0x%x)",
              fIndex, fDisplay, (unsigned)fConnector, (unsigned)r->headMask, fHead,
              (unsigned)gHeadsTaken);
    }
    if (!fStandby && !selectInitialMode(fDisplay, 0, pitchAlign, fMode)) {
        FBLOG("no valid mode");
        return false;
    }
    if (gBootHead < 0 && fIndex == 0) fBootConsole = true;
    fKmsMode = fMode; fHaveKmsMode = !fStandby;
    if (!fStandby && gBootHead >= 0 && fDisplay == gBootDpy && (int)fHead == gBootHead &&
        nvrmKmsRasterValid(gBootMode.timings.hVisible, gBootMode.timings.vVisible)) {
        // the fallback for a refused firmware timing must be the same raster (it scans out the same surface): the
        // validated mode at the boot size whose refresh is closest to the firmware's
        bool same = false; NvU32 bestGap = 0;
        for (NvU32 i = 0; i < 256; i++) {
            struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, preferred = NV_FALSE;
            int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &preferred);
            if (r < 0) break;
            if (r == 0 || !valid || !nvrmKmsRasterValid(m.timings.hVisible, m.timings.vVisible) ||
                m.timings.hVisible != gBootMode.timings.hVisible ||
                m.timings.vVisible != gBootMode.timings.vVisible) continue;
            const NvU32 gap = m.timings.refreshRate > gBootMode.timings.refreshRate ?
                m.timings.refreshRate - gBootMode.timings.refreshRate : gBootMode.timings.refreshRate - m.timings.refreshRate;
            if (!same || gap < bestGap) { fKmsMode = m; bestGap = gap; same = true; }
        }
        fHaveKmsMode = same;
        fMode = gBootMode;
        fBootConsole = true;
        FBLOG("boot pair: display 0x%x keeps the firmware's mode %ux%u @%u on head %u", fDisplay,
              fMode.timings.hVisible, fMode.timings.vVisible, fMode.timings.refreshRate, fHead);
    } else if (!fStandby && gBootHead >= 0 && fDisplay == gBootDpy && (int)fHead == gBootHead) {
        fBootConsole = true;
        FBLOG("firmware boot raster %ux%u is outside the NVKMS layer range; using selected mode %ux%u",
              gBootMode.timings.hVisible, gBootMode.timings.vVisible,
              fMode.timings.hVisible, fMode.timings.vVisible);
    }
    {   // boot-arg nvfbhz=N: start on the preferred raster's highest NVKMS-validated refresh rate <= N instead of the
        // EDID-preferred one, so WindowServer's first modeset is already that rate (nvrmfb_start_rate.h, issue #93).
        UInt32 wantHz = 0;
        if (!fStandby && PE_parse_boot_argn("nvfbhz", &wantHz, sizeof wantHz) && wantHz >= 24) {
            const NvU64 pt = (NvU64)fMode.timings.hTotal * fMode.timings.vTotal;
            const NvU32 prefHz = pt ? (NvU32)((fMode.timings.pixelClockHz + pt / 2) / pt) : 0;
            // On the heap: 256 modes are ~20 KB, and as locals they would sit in kapiInit's frame on every start.
            // kapiInit runs on IOConfigThread's 16 KB kernel stack, where they overran it in the stack probe.
            unsigned *rates = (unsigned *)IOMallocZero(256 * sizeof *rates);
            struct NvKmsKapiDisplayMode *cand = (struct NvKmsKapiDisplayMode *)IOMallocZero(256 * sizeof *cand);
            if (!rates || !cand) {
                if (rates) IOFree(rates, 256 * sizeof *rates);
                if (cand) IOFree(cand, 256 * sizeof *cand);
                FBLOG("nvfbhz=%u: no memory for the mode list; keeping the EDID-preferred rate", (unsigned)wantHz);
            } else {
                for (NvU32 i = 0; i < 256; i++) {
                    struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, preferred = NV_FALSE;
                    int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &preferred);
                    if (r < 0) break;
                    if (r == 0 || !valid) continue;
                    const struct NvKmsKapiDisplayModeTimings &k = m.timings;
                    if (k.hVisible != fMode.timings.hVisible || k.vVisible != fMode.timings.vVisible) continue;
                    if (k.flags.interlaced || k.flags.doubleScan || !k.pixelClockHz || k.hTotal <= k.hVisible || k.vTotal <= k.vVisible) continue;
                    const NvU64 tot = (NvU64)k.hTotal * k.vTotal;
                    rates[i] = (unsigned)((k.pixelClockHz + tot / 2) / tot); cand[i] = m;
                }
                const unsigned pickHz = nvrmfb_start_rate(rates, 256, prefHz, wantHz);
                if (pickHz != prefHz)
                    for (unsigned i = 0; i < 256; i++) if (rates[i] == pickHz) { fMode = cand[i]; break; }
                FBLOG("nvfbhz=%u: display 0x%x starts at %ux%u @%u Hz (EDID-preferred %u Hz)", (unsigned)wantHz, fDisplay,
                      fMode.timings.hVisible, fMode.timings.vVisible, pickHz, (unsigned)prefHz);
                IOFree(rates, 256 * sizeof *rates); IOFree(cand, 256 * sizeof *cand);
            }
        }
    }
    if (!fStandby) validateInitialDviMode();
    fW = fMode.timings.hVisible; fH = fMode.timings.vVisible;
    {
        const struct NvKmsKapiDisplayModeTimings &k5t = fMode.timings;
        UInt32 k5[13] = { 0x4b350001u, k5t.pixelClockHz, k5t.hVisible, k5t.hSyncStart, k5t.hSyncEnd, k5t.hTotal, k5t.vVisible, k5t.vSyncStart,
                          k5t.vSyncEnd, k5t.vTotal, k5t.refreshRate, k5t.flags.hSyncNeg ? 0u : 1u, k5t.flags.vSyncNeg ? 0u : 1u };
        OSData *k5d = OSData::withBytes(k5, sizeof k5);
        if (k5d) { setProperty("NVRMTiming", k5d); k5d->release(); }
        else FBLOG("K5: NVRMTiming NOT published (no memory) — AGDC link queries will answer NotFound");
    }
    fPitch = (fW * 4 + pitchAlign - 1) & ~(pitchAlign - 1);
    fSize = ((NvU64)fPitch * fH + 0xffff) & ~0xffffull;
    {
        fBootMode = fMode; fBootW = fW; fBootH = fH; fBootPitch = fPitch; fRasterW = fW; fRasterH = fH; fPitchAlign = pitchAlign;
        if (fStandby) {
            fScalerMaxW = fRasterMaxW = fW;
            fScalerMaxH = fH;
            fModesAllocSize = fAllocSize = fSize;
        } else {
            computeScanoutCaps(pitchAlign);
        }
        FBLOG("fbmodes: boot raster %ux%u pitch %u; scanout allocation sized for %ux%u (%llu KB, boot needs %llu KB)",
              fW, fH, fPitch, fScalerMaxW, fScalerMaxH, fAllocSize / 1024, fSize / 1024);
    }
    FBLOG("display 0x%x head %u connector 0x%x mode %ux%u @%u pitch %u size %llu KB", fDisplay, fHead, fConnector, fW, fH, fMode.timings.refreshRate, fPitch, fSize / 1024);
    NvU64 consBase = 0, consEnd = 0;
    {
        PE_Video pv; nvu_zero(&pv, sizeof pv);
        if (getPlatform() && getPlatform()->getConsoleInfo(&pv) == kIOReturnSuccess
            && pv.v_baseAddr && pv.v_rowBytes && pv.v_height) {
            consBase = (NvU64)pv.v_baseAddr & ~3ull;
            consEnd  = consBase + (NvU64)pv.v_rowBytes * (NvU64)pv.v_height;
            FBLOG("console range BEFORE allocating: 0x%llx .. 0x%llx (%llu B, rowBytes %lu)",
                  consBase, consEnd, consEnd - consBase, (unsigned long)pv.v_rowBytes);
        } else {
            FBLOG("no console range from the platform -- can only silence it, not avoid it");
        }
    }
    bool consoleSilenced = false;
    const bool consolePaused = fIndex == 0 && bootConsoleCall(NVRM_CONSOLE_PAUSE);
    if (fIndex == 0 && getPlatform()) {
        if (!consolePaused) getPlatform()->setConsoleInfo(0, kPEDisableScreen);
        consoleSilenced = true;
        FBLOG("kernel console DISABLED (kPEDisableScreen) before allocating");
    }
    static const NvBool kTryOrder[2] = { NV_TRUE, NV_FALSE };
    int apertureRounds = 0;
    bool haveAperture = false;
    struct { struct NvKmsKapiMemory *m; void *k; void *u; } parked[8]; int nParked = 0;
    for (int round = 0; round < (fStandby ? 1 : 10) && !haveAperture; round++) {
     apertureRounds = round;
     if (round) {
        FBLOG("aperture retry round %d: BAR1 not CPU-writable yet -- waiting 5 s, then rolling again", round);
        IOSleep(5000);
     }
     for (int t = 0; t < 2 && !haveAperture; t++) {
      for (int attempt = 0; attempt < 4 && !haveAperture; attempt++) {
        const char *what = kTryOrder[t] ? "VIDMEM" : "SYSMEM";
        struct NvKmsKapiAllocateMemoryParams mp = {}; NvU8 compressible = 0;
        mp.layout = NvKmsSurfaceMemoryLayoutPitch;
        mp.type   = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
        mp.size   = fAllocSize > fSize ? fAllocSize : fSize;
        mp.useVideoMemory = kTryOrder[t];
        mp.compressible   = &compressible;
        fMem = fKms->allocateMemory(fDev, &mp);
        // the floor is extra: when it cannot be had, the size the mode list asks for is tried before the boot size
        if (!fMem && fModesAllocSize && fModesAllocSize < mp.size) {
            FBLOG("%s: allocateMemory(%llu) with the reserve floor failed -- trying the mode list's %llu", what,
                  (unsigned long long)mp.size, (unsigned long long)fModesAllocSize);
            fAllocSize = fModesAllocSize; mp.size = fModesAllocSize;
            fMem = fKms->allocateMemory(fDev, &mp);
        }
        if (!fMem && mp.size != fSize) {
            FBLOG("%s: allocateMemory(%llu) for scaled modes failed -- falling back to the boot size %llu (no mode above %ux%u)",
                  what, (unsigned long long)mp.size, fSize, fW, fH);
            fAllocSize = fSize; fScalerMaxW = fW; fScalerMaxH = fH; fRasterMaxW = fW; mp.size = fSize;
            fMem = fKms->allocateMemory(fDev, &mp);
        }
        if (!fMem) { FBLOG("%s: allocateMemory(%llu) failed", what, fSize); continue; }
        fMemBytes = mp.size;
        fKva = nullptr; fUserPhys = nullptr;
        if (!fKms->mapMemory(fDev, fMem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &fKva) || !fKva) {
            FBLOG("%s: mapMemory(KERNEL) failed", what);
            fKms->freeMemory(fDev, fMem); fMem = nullptr; continue;
        }
        NvBool contig = fKms->isContiguous ? fKms->isContiguous(fMem) : NV_FALSE;
        NvU64 kernelPhys = fPhysForVa ? fPhysForVa(fKva) : 0;
        NvU64 userPhys   = 0;
        if (fKms->mapMemory(fDev, fMem, NVKMS_KAPI_MAPPING_TYPE_USER, &fUserPhys) && fUserPhys)
            userPhys = (NvU64)(uintptr_t)fUserPhys;
        FBLOG("%s: kva %s contiguous %u kernelPhys <phys> userPhys <phys> %s",
              what, fKva ? "set" : "null", (unsigned)contig,
              (kernelPhys == userPhys) ? "(same)" : "(different)");
        bool onConsole = (consEnd > consBase) && kernelPhys
                         && (kernelPhys < consEnd) && ((kernelPhys + fMemBytes) > consBase);
        if (onConsole && nParked < 8) {
            FBLOG("%s attempt %d: 0x%llx+%llu OVERLAPS the console 0x%llx..0x%llx -- parking it "
                  "and re-rolling", what, attempt, kernelPhys, fSize, consBase, consEnd);
            parked[nParked].m = fMem; parked[nParked].k = fKva; parked[nParked].u = fUserPhys;
            nParked++;
            fMem = nullptr; fKva = nullptr; fUserPhys = nullptr;
            continue;
        }
        if (onConsole)
            FBLOG("%s: STILL on the console with %d parked -- taking it anyway; the console is "
                  "silenced, so nothing else writes there", what, nParked);
        if (!contig) {
            FBLOG("%s: NOT CONTIGUOUS -- refusing to publish it as one flat range", what);
        } else if (verifyAperture(kernelPhys, "kernelPhys")) {
            fPhys = kernelPhys; haveAperture = true;
        } else if (userPhys && userPhys != kernelPhys && verifyAperture(userPhys, "userPhys")) {
            fPhys = userPhys; haveAperture = true;
        }
        if (haveAperture) {
            // Count a video-memory scanout against the BAR1 the accel budget may hand out. A system-memory scanout
            // does not sit in BAR1, so it is not counted.
            if (kTryOrder[t] && !fScanoutBarBytes) {
                fScanoutBarBytes = fMemBytes;
                OSAddAtomic64((SInt64)fScanoutBarBytes, &gVramDisplayBytes);
            }
            FBLOG("%s ACCEPTED -- aperture 0x%llx", what, fPhys); break;
        }
        FBLOG("%s rejected -- no CPU-writable aperture; freeing and trying the other pool", what);
        if (fKva)      fKms->unmapMemory(fDev, fMem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, fKva);
        if (fUserPhys) fKms->unmapMemory(fDev, fMem, NVKMS_KAPI_MAPPING_TYPE_USER, fUserPhys);
        fKms->freeMemory(fDev, fMem);
        fMem = nullptr; fKva = nullptr; fUserPhys = nullptr;
      }
     }
    }
    if (haveAperture && apertureRounds)
        FBLOG("aperture won on retry round %d (~%d s of waiting) -- firing early is now survivable",
              apertureRounds, apertureRounds * 5);
    for (int i = 0; i < nParked; i++) {
        if (parked[i].k) fKms->unmapMemory(fDev, parked[i].m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, parked[i].k);
        if (parked[i].u) fKms->unmapMemory(fDev, parked[i].m, NVKMS_KAPI_MAPPING_TYPE_USER, parked[i].u);
        fKms->freeMemory(fDev, parked[i].m);
    }
    fParkedCount = (unsigned)nParked;
    cursorInit();
    if (nParked) FBLOG("released %d parked console-overlapping allocation(s)", nParked);
    if (!haveAperture) {
        FBLOG("NEITHER vidmem NOR sysmem gave a CPU-writable scanout aperture -- refusing to "
              "light a head at memory WindowServer cannot reach");
        if (consoleSilenced && !consolePaused && getPlatform()) getPlatform()->setConsoleInfo(0, kPEEnableScreen);
        return false;
    }
    if (!fStandby) {
        publishTimingCaps();
        publishStartupTiming();
    }
    struct NvKmsKapiCreateSurfaceParams sp = {};
    sp.planes[0].memory = fMem; sp.planes[0].offset = 0; sp.planes[0].pitch = fPitch;
    sp.width = fW; sp.height = fH; sp.format = NvKmsSurfaceMemoryFormatX8R8G8B8;
    fSurf = fKms->createSurface(fDev, &sp);
    if (!fSurf) {
        FBLOG("createSurface failed");
        if (fScanoutBarBytes) { OSAddAtomic64(-(SInt64)fScanoutBarBytes, &gVramDisplayBytes); fScanoutBarBytes = 0; }
        if (consoleSilenced && !consolePaused && getPlatform()) getPlatform()->setConsoleInfo(0, kPEEnableScreen);
        return false;
    }
    {
        PE_Video cons; nvu_zero(&cons, sizeof cons);
        if (getPlatform() && getPlatform()->getConsoleInfo(&cons) == kIOReturnSuccess
            && cons.v_baseAddr && cons.v_rowBytes && cons.v_width && cons.v_height) {
            FBLOG("console info: base 0x%lx rowBytes %lu %lux%lu depth %lu",
                  (unsigned long)cons.v_baseAddr, (unsigned long)cons.v_rowBytes,
                  (unsigned long)cons.v_width, (unsigned long)cons.v_height,
                  (unsigned long)cons.v_depth);
            fConsPhys  = (NvU64)cons.v_baseAddr & ~3ull;
            fConsPitch = (NvU32)cons.v_rowBytes;
            fConsSize  = (NvU64)cons.v_rowBytes * (NvU64)cons.v_height;
        } else {
            FBLOG("no console info from the platform; falling back to the BAR1 mask");
            fConsPhys  = fPhys & ~0x0FFFFFFFull;
            fConsPitch = 8192; fConsSize = (NvU64)fConsPitch * fH;
        }
    }
    { char sv[8] = { 0 };
      if (PE_parse_boot_argn("-nvfbsurvey", sv, sizeof(sv))) surveyBar1(); }
    if (IOService *nub = pciNub()) {
        IOItemCount nbar = nub->getDeviceMemoryCount();
        for (IOItemCount i = 0; i < nbar; i++) {
            IOMemoryDescriptor *m = nub->getDeviceMemoryWithIndex(i);
            if (!m) continue;
            addr64_t pa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
            FBLOG("BAR%u: pa 0x%llx len %llu", (unsigned)i, (unsigned long long)pa,
                  (unsigned long long)m->getLength());
            if (m->getLength() >= 0x10000000ull && !fBar1Base) fBar1Base = (NvU64)pa;
        }
    }
    if (fConsoleAperture && fBar1Base) {
        fConsPhys = fBar1Base; fConsPitch = 8192; fConsSize = (NvU64)fConsPitch * fH;
        fPitch = fConsPitch;
        FBLOG("CONSOLE APERTURE MODE: publishing BAR1+0 (0x%llx) pitch %u %ux%u -- no modeset",
              fConsPhys, fPitch, fW, fH);
    }
    if (fVtFbBase && fVtFbSize) {
        FBLOG("console probe: using NVKMS vtFb 0x%llx (%llu B) instead of the platform's 0x%llx",
              fVtFbBase, fVtFbSize, fConsPhys);
        fConsPhys = fVtFbBase; fConsSize = fVtFbSize;
        if (!fConsPitch) fConsPitch = 8192;
    }
    if (fConsSize) {
        IOMemoryDescriptor *cm = NULL;
        if (IOService *nub = pciNub()) {
            IOItemCount nb = nub->getDeviceMemoryCount();
            for (IOItemCount i = 0; i < nb && !cm; i++) {
                IOMemoryDescriptor *m = nub->getDeviceMemoryWithIndex(i);
                if (!m) continue;
                addr64_t pa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
                if (fConsPhys < (NvU64)pa || (fConsPhys + fConsSize) > ((NvU64)pa + m->getLength())) continue;
                cm = IOSubMemoryDescriptor::withSubRange(m, (IOByteCount)(fConsPhys - (NvU64)pa),
                                                        (IOByteCount)fConsSize, kIODirectionNone);
            }
        }
        // A console outside this card's windows belongs to another GPU (the Intel GPU on a laptop): it is not mapped,
        // so nothing here reads or writes that GPU's memory.
        if (!cm) FBLOG("console probe: 0x%llx (+%llu) is not in this card's windows (another GPU's console) - not mapped",
                       fConsPhys, fConsSize);
        fConsMem = (IODeviceMemory *)cm;
        if (fConsMem) { fConsMap = fConsMem->map(kIOMapInhibitCache); if (fConsMap) fConsKva = (void *)fConsMap->getVirtualAddress(); }
    }
    FBLOG("console probe phys <phys> pitch %u size %llu kva %s | SURFACE phys <phys> pitch %u size %llu",
          fConsPitch, fConsSize, fConsKva ? "set" : "null", fPitch, fSize);
    volatile uint32_t *px = (volatile uint32_t *)fKva;
    bool painted = false;
    if (gBootHead >= 0 ? (fDisplay == gBootDpy && (int)fHead == gBootHead) : (fIndex == 0)) {
        IOService *rm = getProvider();
        while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
        const OSSymbol *take = OSSymbol::withCString("NVRMBootScreen"), *done = OSSymbol::withCString("NVRMBootScreenDone");
        void *img = NULL; uint32_t dims[3] = { 0, 0, 0 };
        IOReturn r = (rm && take) ? rm->callPlatformFunction(take, false, &img, dims, NULL, NULL) : kIOReturnNotFound;
        // The copy read back as one flat value (0xFFFFFFFF everywhere: the console aperture
        // answered with all ones), and painting it turned the screen white until the login window. A real boot screen is
        // never one value at the corner, the centre and the quarter points, so such a copy is not painted (black instead).
        bool flat = false;
        if (r == kIOReturnSuccess && img && dims[0] && dims[1] && dims[2] >= dims[0] * 4) {
            const uint32_t *im = (const uint32_t *)img; const uint32_t pp = dims[2] / 4, w = dims[0], h = dims[1];
            const uint32_t v0 = im[0];
            flat = im[(size_t)(h / 2) * pp + w / 2] == v0 && im[(size_t)(h / 4) * pp + w / 4] == v0
                && im[(size_t)(3 * h / 4) * pp + 3 * w / 4] == v0 && im[(size_t)(h - 1) * pp + w - 1] == v0;
            if (flat) FBLOG("boot screen: NVRM's copy is one flat value 0x%08x (unreadable aperture) - not painted, black takeover", v0);
        }
        if (!flat && r == kIOReturnSuccess && img && dims[0] && dims[1] && dims[2] >= dims[0] * 4) {
            const uint32_t bg = ((const uint32_t *)img)[0];
            const uint32_t cw = dims[0] < fW ? dims[0] : fW, ch = dims[1] < fH ? dims[1] : fH;
            const uint32_t dx = (fW - cw) / 2, dy = (fH - ch) / 2, sx = (dims[0] - cw) / 2, sy = (dims[1] - ch) / 2;
            const uint32_t pitchPx = fPitch / 4;
            for (uint32_t y = 0; y < fH && (NvU64)(y + 1) * fPitch <= fSize; y++) {
                volatile uint32_t *row = px + (NvU64)y * pitchPx;
                if (y < dy || y >= dy + ch) { for (uint32_t x = 0; x < pitchPx; x++) row[x] = bg; continue; }
                const uint32_t *srow = (const uint32_t *)((const uint8_t *)img + (NvU64)(sy + y - dy) * dims[2]) + sx;
                for (uint32_t x = 0; x < dx; x++) row[x] = bg;
                for (uint32_t x = 0; x < cw; x++) row[dx + x] = srow[x];
                for (uint32_t x = dx + cw; x < pitchPx; x++) row[x] = bg;
            }
            painted = true;
            FBLOG("boot screen: head 0 painted the %ux%u boot image (pitch %u) centred on %ux%u", dims[0], dims[1], dims[2], fW, fH);
        } else {
            FBLOG("boot screen: NVRM had none (0x%x, provider NVRM %s) — black takeover", r, rm ? "found" : "NOT found");
        }
        if (rm && done) rm->callPlatformFunction(done, false, NULL, NULL, NULL, NULL);
        if (take) take->release(); if (done) done->release();
    }
    if (!painted) for (NvU64 i = 0; i < fSize / 4; i++) px[i] = 0x00000000;
    if (consolePaused && fBootConsole && !fConsoleAperture && fKva &&
        nvrmConsoleFits(fW, fH, fPitch, fMemBytes) && applyMode()) {
        NvrmConsoleScanout scanout = {fKva, fMemBytes, fW, fH, fPitch};
        fConsoleCopied = bootConsoleCall(NVRM_CONSOLE_SCANOUT, &scanout);
    }
    return true;
}

bool NVRMNVDAFramebuffer::bootConsoleCall(const char *name, NvrmConsoleScanout *target)
{
    IOService *nub = getProvider();
    IOService *rm = nub ? nub->getProvider() : nullptr;
    const OSSymbol *fn = OSSymbol::withCStringNoCopy(name);
    const bool ok = rm && fn && rm->callPlatformFunction(fn, false, target, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    OSSafeReleaseNULL(fn);
    return ok;
}

void NVRMNVDAFramebuffer::finishBootConsole()
{
    NVRMDisplayGate display;
    if (!display.valid() || !fConsoleCopied) return;
    bootConsoleCall(NVRM_CONSOLE_DONE);
    fConsoleCopied = false;
    if (gSurroundMask) { gSurroundRecheck = true; hotplugKick(); }
}

bool NVRMNVDAFramebuffer::selectInitialMode(NvKmsKapiDisplay display, NvU64 bytes, unsigned alignment,
                                           struct NvKmsKapiDisplayMode &mode)
{
    // Prefer the native timing, then the largest validated raster and rate.
    bool have = false; NvU64 bestArea = 0; NvU32 bestClock = 0;
    for (NvU32 i = 0; i < 256; i++) {
        struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, preferred = NV_FALSE;
        int r = fKms->getDisplayMode(fDev, display, i, &m, &valid, &preferred);
        if (r < 0) break;
        if (r == 0 || !valid) continue;
        if (!nvrmKmsRasterValid(m.timings.hVisible, m.timings.vVisible)) {
            FBLOG("skip mode %u with raster %ux%u outside NVKMS layer range", i,
                  m.timings.hVisible, m.timings.vVisible);
            continue;
        }
        if (bytes && !nvrmfb_scanout_fits(m.timings.hVisible, m.timings.vVisible, alignment, bytes))
            continue;
        if (preferred) { mode = m; have = true; break; }
        const NvU64 area = (NvU64)m.timings.hVisible * m.timings.vVisible;
        if (!have || area > bestArea || (area == bestArea && m.timings.pixelClockHz > bestClock)) {
            mode = m; bestArea = area; bestClock = m.timings.pixelClockHz; have = true;
        }
    }
    return have;
}

static NVRMNVDAFramebuffer *gFB = nullptr;
// Every started framebuffer, so hot-plug can find the one driving a display that went away and came back.
static NVRMNVDAFramebuffer *gFBs[16];
// Displays connected after boot. At boot every display NVKMS reports connected gets an index; the nubs past that count
// had nothing to drive and their framebuffers did not start, so a monitor switched on or plugged in later stayed dark
// until a restart (the event arrived and was only logged). Apple's drivers bring such a display up as a new
// framebuffer; this does the same: the display is added to the table and the idle nubs are matched again, so the next
// framebuffer starts exactly as it would have at boot with the monitor already on.
static thread_call_t gHotplug = nullptr;
static thread_call_t gHotplugPoll = nullptr;
static UInt32 gHotplugPollSec;
// Owned alongside the shared NVKMS device. A framebuffer that finds no
// monitor can detach from its nub before a later event asks us to match it.
static IOService *gNubParent;
static struct NvKmsKapiFunctionsTable *gHotplugKms;
// Tell the framework to re-sense this connection after its state changes. The per-framebuffer call uses the registered
// kIOFBConnectInterruptType handler; scheduleCall supplies its queued-work retain and stop-time cancellation.
void NVRMNVDAFramebuffer::notifyConnectionChanged(unsigned delayMs)
{
    if (fConnectNotify) {
        uint64_t deadline; clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
        scheduleCall(fConnectNotify, deadline);
    }
}
void NVRMNVDAFramebuffer::connectNotifyFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    if (!me) return;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fConnect.proc && me->fHotplugBorn && !me->fEnableAbs &&
        __atomic_load_n(&me->fHotplugStarted, __ATOMIC_ACQUIRE) && !me->fDpyLost &&
        me->getProperty("IOAccelIndex") && me->getProperty("IOAccelTypes")) {
        // Running WindowServer may not open a new framebuffer. Initialize
        // the graphics family after its accelerator publishes the binding.
        // The server still creates and owns its normal user client.
        const IOReturn result = me->IOFramebuffer::open();
        FBLOG("fb%u: opening late framebuffer through IOGraphics -> 0x%x", me->fIndex, result);
        if (result == kIOReturnSuccess && me->fConnect.proc) {
            NVRMNVDAFramebuffer *primary = nullptr;
            {
                NVRMDisplayGate gate;
                if (gate.valid() && gFBs[0] && gFBs[0] != me) {
                    primary = gFBs[0];
                    primary->retain();
                }
            }
            if (primary) {
                primary->notifyConnectionChanged(100);
                primary->release();
            }
            // enableController scheduled this framebuffer's notification
            // before open() installed the connect handler.
            return;
        }
    }
    if (!me->fConnect.proc) {
        // IOFramebuffer::open registers the connect handler after enableController, and on a display plugged in after
        // boot the open can take longer than the 1.5 s delay. Dropping the notification here left such a display dark
        // until a restart: nothing fired it again. Owe it instead; registerForInterruptType pays it.
        OSCompareAndSwap(0, 1, &me->fConnectOwed);
        if (me->fConnect.proc) me->notifyConnectionChanged(100);
        FBLOG("fb%u connect notify: nothing registered yet -- it fires when the framework registers its connect handler", me->fIndex);
        return;
    }
    OSCompareAndSwap(1, 0, &me->fConnectOwed);
    me->fConnectFired = true;
    FBLOG("fb%u -> connect interrupt (the framework's registered handler)", me->fIndex);
    me->fConnect.proc(me->fConnect.target, me->fConnect.ref);
}
// A different monitor on this framebuffer's connector: take its EDID (what getDDCBlock hands macOS), its physical size,
// its display-audio ELD, and the scaler/raster ceilings its own mode list allows. The scanout allocation made at start
// is kept: it backs the surface WindowServer is drawing into, and it cannot be replaced under it. A new monitor whose
// largest raster needs more than that allocation is offered what fits (the mode check refuses the rest as larger than
// the scanout allocation) and gets its full size at the next start; the log says so.
// The five AppleHDA association properties extend the approach in PR #284 by Hi-Jiajun.
static OSObject *copyGpuHdaGfx(IOService *provider)
{
    IORegistryEntry *entry = provider;
    while (entry) {
        if (entry->metaCast("IOPCIDevice")) {
            OSObject *value = entry->copyProperty("hda-gfx");
            if (!OSDynamicCast(OSData, value) && !OSDynamicCast(OSString, value)) OSSafeReleaseNULL(value);
            return value;
        }
        entry = entry->getParentEntry(gIOServicePlane);
    }
    return nullptr;
}

void NVRMNVDAFramebuffer::clearDisplayAudioProperties()
{
    NVRMDisplayGate gate;
    ++fAudioGeneration;
    fAudioValid = false;
    removeProperty("nvda-eld");
    removeProperty("hda-gfx");
    removeProperty("connector-type");
    removeProperty("port-number");
    removeProperty("av-signal-type");
    removeProperty("audio-codec-info");
    removeProperty("IODisplayEDID");
}

#include "nvrm-audio-auto.inc"

void NVRMNVDAFramebuffer::publishDisplayAudioPropertiesNow()
{
    if (!fAudioValid) { removeProperty("audio-codec-info"); return; }
    if (fInternal || fEdidSize < 128 || fIndex >= (unsigned)gNDpy) return;

    const NvU32 connectorType = gDpy[fIndex].hdaConnectorType;
    const int eldConnector = connectorType == 0x800 ? NVRM_ELD_CONN_HDMI : NVRM_ELD_CONN_DP;
    uint8_t eld[NVRM_ELD_MAX];
    size_t eldn = nvrm_build_eld(fEdid, fEdidSize, eldConnector, eld);
    if (!eldn) return;
    if (OSData *data = OSData::withBytes(eld, (unsigned)eldn)) {
        setProperty("nvda-eld", data);
        data->release();
    }

    OSObject *pairing = copyGpuHdaGfx(getProvider());
    const bool hasPairing = pairing != nullptr;
    if (pairing) { setProperty("hda-gfx", pairing); pairing->release(); }
    else setProperty("hda-gfx", "onboard-1");

    OSObject *codecInfoObject = OSData::withBytes(fAudioCodec, sizeof fAudioCodec);
    OSData *codecInfo = OSDynamicCast(OSData, codecInfoObject);
    if (!codecInfo) return;

    struct nvrm_cea_scan cea;
    nvrm_scan_cea(fEdid, fEdidSize, &cea);
    if (!cea.has_audio || !connectorType || !hasPairing) {
        OSSafeReleaseNULL(codecInfoObject);
        return;
    }

    NvU8 connector[4] = { (NvU8)connectorType, (NvU8)(connectorType >> 8),
                          (NvU8)(connectorType >> 16), (NvU8)(connectorType >> 24) };
    unsigned external = 0;
    for (int i = 0; i < gNDpy; ++i)
        if (gDpy[i].connected && !gDpy[i].internal) ++external;
    NvU8 port[4] = {};
    if (!nvrm_audio_port_number(fAudioCodec[2], external, &port[0])) {
        OSSafeReleaseNULL(codecInfoObject);
        return;
    }
    NvU8 signal[4] = { 8, 0, 0, 0 };
    bool published = setProperty("connector-type", connector, sizeof connector);
    if (published) published = setProperty("port-number", port, sizeof port);
    if (published) published = setProperty("av-signal-type", signal, sizeof signal);
    if (published) published = setProperty("audio-codec-info", codecInfo);
    if (published) published = setProperty("IODisplayEDID", fEdid, fEdidSize);
    OSSafeReleaseNULL(codecInfoObject);
    if (!published) {
        clearDisplayAudioProperties();
        FBLOG("fb%u: failed to publish display-audio association", fIndex);
    }
}

static bool nvrmEdidSerialString(const NvU8 *edid, char *out, unsigned outSize)
{
    for (unsigned k = 0; k < 4; k++) {
        const NvU8 *d = edid + 54 + 18 * k;
        if (d[0] || d[1] || d[2] || d[3] != 0xff) continue;
        unsigned len = 13;
        while (len && (d[5 + len - 1] == ' ' || d[5 + len - 1] == 0x0a || d[5 + len - 1] == 0)) len--;
        if (!len || len + 1 > outSize) return false;
        nvu_copy(out, d + 5, len); out[len] = 0;
        return true;
    }
    return false;
}
void NVRMNVDAFramebuffer::takeEdid(const NvU8 *src, NvU32 size)
{
    if (size != fEdidSize || (size && memcmp(fEdid, src, size)))
        removeProperty("NVRMLastModeLinkBpc");
    fEdidSize = (NvU16)(size > sizeof fEdid ? sizeof fEdid : size);
    nvu_copy(fEdid, src, fEdidSize);
    char name[14];
    if (nvrm_edid_product_name(fEdid, fEdidSize, &name)) setProperty("NVRMDisplayProductName", name);
    else removeProperty("NVRMDisplayProductName");
    // The physical sink is identifiable before IOGraphics opens an
    // AppleDisplay and independently of an AppleHDA association.
    const NvU8 header[] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    if (fEdidSize >= 128 && memcmp(fEdid, header, sizeof header) == 0) {
        const NvU32 vendor = (NvU32(fEdid[8]) << 8) | fEdid[9];
        const NvU32 product = (NvU32(fEdid[11]) << 8) | fEdid[10];
        setProperty("NVRMDisplayEDIDIdentity", (unsigned long long)((vendor << 16) | product), 32);
    } else {
        removeProperty("NVRMDisplayEDIDIdentity");
    }
    nvrm_cea_scan audio;
    nvrm_scan_cea(fEdid, fEdidSize, &audio);
    __atomic_store_n(&fDdcSinkHasAudio, audio.has_audio != 0, __ATOMIC_RELEASE);
    const bool fastBrightness = fIndex < (unsigned)gNDpy &&
        nvrmDdcFastBrightnessRead(fEdid, fEdidSize, gDpy[fIndex].hdaConnectorType);
    const UInt32 generation = fastBrightness ? __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED) : 0;
    __atomic_store_n(&fDdcFastReadGeneration, generation, __ATOMIC_RELEASE);
    // Re-evaluate on sink replacement. Do not override explicit link policy or HDR.
    fSdrRgbLimited = fTenBitEnabled && size == fEdidSize && !fHdrEnabled && !fOutputBpc && fOutputFormat == kNvrmColorFormatAuto &&
                     nvrmSdrRgbLimited(fEdid, fEdidSize);
    if (fTenBitEnabled && fSdrRgbLimited) {
        fScanWant30 = fScanDemoted = false;
        FBLOG("fb%u: sink does not advertise SDR RGB10, retaining automatic link depth", fIndex);
    }
    nvrmEdidPanelSizeMm(fEdid, fEdidSize, &fEdidMmW, &fEdidMmH);
    fHdrCapable = fHdrEnabled && nvrmEdidHdrPq(fEdid, fEdidSize);
    fVrrMinHz = fVrrMaxHz = 0;
    if (fVrrSupported)
        nvrmEdidVerticalRange(fEdid, fEdidSize, &fVrrMinHz, &fVrrMaxHz);
    if (fTimingCapsPublished) publishTimingCaps();   // the HDR 10 bpc and VRR offers depend on this EDID
    if (!fRotationEnabled || fEdidSize < 128) return;
    bool twin = false;
    for (int k = 0; k < gNDpy && !twin; k++) {
        const struct nvrm_dpy_rec *o = &gDpy[k];
        if (o->handle == fDisplay || o->edidSize < 128) continue;
        twin = memcmp(o->edid + 8, fEdid + 8, 8) == 0;
    }
    if (!twin) return;
    char str[14];
    const NvU32 was = (NvU32)fEdid[12] | ((NvU32)fEdid[13] << 8) | ((NvU32)fEdid[14] << 16) | ((NvU32)fEdid[15] << 24);
    if (!nvrmEdidSerialString(fEdid, str, sizeof str)) {
        FBLOG("fb%u: another display has this EDID identity (serial number %u) and no serial-number string tells them apart", fIndex, was);
        return;
    }
    NvU32 h = 2166136261u;
    for (const char *c = str; *c; c++) { h ^= (NvU8)*c; h *= 16777619u; }
    h &= 0x7fffffffu;
    if (!h) h = 1;
    fEdid[12] = (NvU8)h; fEdid[13] = (NvU8)(h >> 8); fEdid[14] = (NvU8)(h >> 16); fEdid[15] = (NvU8)(h >> 24);
    NvU8 sum = 0;
    for (unsigned i = 0; i < 127; i++) sum = (NvU8)(sum + fEdid[i]);
    fEdid[127] = (NvU8)(0u - sum);
    FBLOG("fb%u: EDID serial number %u is shared with another display; serial string %s gives %u", fIndex, was, str, h);
}
void NVRMNVDAFramebuffer::adoptSwappedDisplay()
{
    if (fIndex >= (unsigned)gNDpy) return;
    const struct nvrm_dpy_rec *r = &gDpy[fIndex];
    fVrrSupported = r->vrr && vrrAllowed();
    fVrrOn = false;
    takeEdid(r->edid, r->edidSize);
    publishDisplayAudioProperties();
    const NvU64 keepAlloc = fAllocSize;
    const NvU32 oldW = fScalerMaxW, oldH = fScalerMaxH;
    computeScanoutCaps(fPitchAlign);
    const bool short_ = !nvrmfb_scanout_fits(fScalerMaxW, fScalerMaxH, fPitchAlign, fMemBytes);
    fAllocSize = keepAlloc;
    // ceilings past the allocation would let a desktop scan out beyond the end of its memory: keep the ones that fit
    if (short_) { fScalerMaxW = oldW; fScalerMaxH = oldH; fRasterMaxW = oldW; }
    fEdidHits = 0;
    FBLOG("fb%u: adopted the new monitor's EDID (%u B, panel %ux%u mm); ceilings %ux%u -> %ux%u%s", fIndex,
          (unsigned)fEdidSize, (unsigned)fEdidMmW, (unsigned)fEdidMmH, (unsigned)oldW, (unsigned)oldH,
          (unsigned)fScalerMaxW, (unsigned)fScalerMaxH,
          short_ ? "; its largest modes need more scanout memory than this start reserved - full size after a restart" : "");
}
void NVRMNVDAFramebuffer::hotplugKick(unsigned delayMs)
{
    if (!gHotplug) return;
    uint64_t d; clock_interval_to_deadline(delayMs, kMillisecondScale, &d);
    thread_call_enter_delayed(gHotplug, d);
}
void NVRMNVDAFramebuffer::hotplugPollFire(thread_call_param_t, thread_call_param_t)
{
    NVRMDisplayGate gate;
    if (!gate.valid() || !gNubParent || gNubParent->isInactive()) return;
    thread_call_enter(gHotplug);
    uint64_t deadline;
    clock_interval_to_deadline(gHotplugPollSec, kSecondScale, &deadline);
    thread_call_enter_delayed(gHotplugPoll, deadline);
}
void NVRMNVDAFramebuffer::hotplugFire(thread_call_param_t, thread_call_param_t)
{
    IORecursiveLock *sl = startLock();
    if (!sl) return;
    IORecursiveLockLock(sl);
    IOService *gpu = gNubParent;
    IORecursiveLockUnlock(sl);
    if (!gpu || gpu->isInactive()) return;
    NvrmRuntimeDemand demand;
    if (!demand.acquire(gpu, kNvrmRuntimeTry)) return;
    const OSSymbol *ready = OSSymbol::withCStringNoCopy("NVRMGpuReady");
    const IOReturn power = ready ? gpu->callPlatformFunction(ready, false, nullptr, nullptr, nullptr, nullptr)
                                 : kIOReturnNotReady;
    OSSafeReleaseNULL(ready);
    if (power == kIOReturnNotReady) return;
    IORecursiveLockLock(sl);
    auto *kms = gHotplugKms;
    NvU32 n = 0; NvKmsKapiDisplay handles[NVKMS_KAPI_MAX_CONNECTORS * 2];
    if (gpu->isInactive() || !kms || !gDev || gNDpy < 0 ||
        !kms->getDisplays(gDev, &n, NULL)) {
        IORecursiveLockUnlock(sl);
        return;
    }
    if (n > sizeof handles / sizeof handles[0]) n = sizeof handles / sizeof handles[0];
    if (n && !kms->getDisplays(gDev, &n, handles)) {
        IORecursiveLockUnlock(sl);
        return;
    }
    struct NvKmsKapiDynamicDisplayParams *dd = (struct NvKmsKapiDynamicDisplayParams *)IOMalloc(sizeof *dd);
    if (!dd) { IORecursiveLockUnlock(sl); return; }
    int added = 0;
    NVRMNVDAFramebuffer *relight[16]; unsigned nrelight = 0;
    NVRMNVDAFramebuffer *notify[16]; unsigned nnotify = 0;
    for (NvU32 i = 0; i < n; i++) {
        bool known = false; int kdpy = -1;
        for (int k = 0; k < gNDpy; k++) if (gDpy[k].handle == handles[i]) { known = true; kdpy = k; break; }
        nvu_zero(dd, sizeof *dd); dd->handle = handles[i];
        bool dynOk = kms->getDynamicDisplayInfo(gDev, dd);
        if (known) {
            // 1401/driver issue #110: switching the monitor to another input and back left it with no picture. The link
            // drops, the head stops scanning out, and this path skipped every display it already knew. A known display
            // that was seen disconnected and is connected again gets its head lit with the same full mode set the
            // display-wake path uses (reflip). Only on that transition, so other display events cause no modeset.
            if (!dynOk) continue;
            gDpy[kdpy].connected = dd->connected ? NV_TRUE : NV_FALSE;
            bool audioTypeChanged = false;
            if (dd->connected && kdpy >= 0) {
                NvU32 connectorType = gDpy[kdpy].internal ? 0 :
                    nvrmQueryHdaConnectorType(kms, gDev, gDpy[kdpy].connector);
                audioTypeChanged = connectorType != gDpy[kdpy].hdaConnectorType;
                gDpy[kdpy].hdaConnectorType = connectorType;
            }
            // NVKMS names a display by its connector, so a DIFFERENT monitor plugged into the same port comes back as
            // the same handle. Its EDID is what tells them apart: the old EDID stayed published, and macOS kept the
            // previous monitor's name, size and modes (a new monitor still listed as the one it replaced).
            bool swapped = false;
            if (dd->connected && kdpy >= 0 && dd->edid.bufferSize >= 128) {
                const NvU32 sz = dd->edid.bufferSize > sizeof gDpy[kdpy].edid ? (NvU32)sizeof gDpy[kdpy].edid : dd->edid.bufferSize;
                if (sz != gDpy[kdpy].edidSize || memcmp(gDpy[kdpy].edid, dd->edid.buffer, sz) != 0) {
                    nvu_copy(gDpy[kdpy].edid, dd->edid.buffer, sz); gDpy[kdpy].edidSize = sz;
                    swapped = true;
                    FBLOG("hot-plug: display 0x%x has a different monitor now (EDID %u B, maker %02x%02x product %02x%02x)",
                          handles[i], (unsigned)sz, dd->edid.buffer[8], dd->edid.buffer[9], dd->edid.buffer[11], dd->edid.buffer[10]);
                }
            }
            for (unsigned f = 0; f < sizeof gFBs / sizeof gFBs[0]; f++) {
                NVRMNVDAFramebuffer *fb = gFBs[f];
                if (!fb || fb->fDisplay != handles[i]) continue;
                if (!dd->connected) {
                    if (!fb->fDpyLost) {
                        FBLOG("hot-plug: display 0x%x went away (fb %u)", handles[i], fb->fIndex);
                        {
                            NVRMDisplayGate sink(fb->fDdcSinkLock);
                            fb->fDpyLost = true;
                            fb->invalidateDdc();
                            __atomic_add_fetch(&fb->fDdcSinkGeneration, 1u, __ATOMIC_RELAXED);
                        }
                        fb->fEdidSize = 0;
                        fb->removeProperty("NVRMDisplayProductName");
                        fb->removeProperty("NVRMDisplayEDIDIdentity");
                        fb->fSdrRgbLimited = false;
                        fb->removeProperty("NVRMLastModeLinkBpc");
                        fb->clearDisplayAudioProperties();
                        if (nnotify < sizeof notify / sizeof notify[0]) { fb->retain(); notify[nnotify++] = fb; }
                    }
                } else if (fb->fDpyLost || swapped) {
                    fb->invalidateDdc();
                    if (fb->fDpyLost && kdpy >= 0) {
                        const struct nvrm_dpy_rec *r = &gDpy[kdpy];
                        fb->takeEdid(r->edid, r->edidSize);
                        { NVRMDisplayGate sink(fb->fDdcSinkLock); fb->fDpyLost = false; }
                        fb->fRelightAudioValid = dd->edid.bufferSize >= 128;
                        fb->fBlackLutDeadline = 0;
                        clock_interval_to_deadline(15000, kMillisecondScale, &fb->fBlackLutDeadline);
                    }
                    if (swapped) {
                        NVRMDisplayGate sink(fb->fDdcSinkLock);
                        fb->fEdidSwapped = true;
                        __atomic_add_fetch(&fb->fDdcSinkGeneration, 1u, __ATOMIC_RELAXED);
                    }
                    if (nrelight < sizeof relight / sizeof relight[0]) {
                        fb->retain(); relight[nrelight++] = fb;
                    }
                } else if (audioTypeChanged) fb->publishDisplayAudioProperties();
            }
            continue;
        }
        if (!dynOk || !dd->connected) continue;
        struct NvKmsKapiStaticDisplayInfo si = {};
        if (!kms->getStaticDisplayInfo(gDev, handles[i], &si)) continue;
        if (gNDpy >= (int)(sizeof gDpy / sizeof gDpy[0])) break;
        struct nvrm_dpy_rec *r = &gDpy[gNDpy];
        r->connected = dd->connected ? NV_TRUE : NV_FALSE; r->mst = si.isDpMST; r->vrr = dd->vrrSupported;
        r->handle = handles[i]; r->connector = si.connectorHandle; r->headMask = si.headMask; r->internal = si.internal;
        r->hdaConnectorType = si.internal ? 0 : nvrmQueryHdaConnectorType(kms, gDev, si.connectorHandle);
        r->edidSize = dd->edid.bufferSize > sizeof r->edid ? (NvU32)sizeof r->edid : dd->edid.bufferSize;
        nvu_copy(r->edid, dd->edid.buffer, r->edidSize);
        FBLOG("hot-plug: display 0x%x connector 0x%x headMask 0x%x connected after boot -> index %d",
              handles[i], (unsigned)si.connectorHandle, (unsigned)si.headMask, gNDpy);
        gNDpy++; added++;
    }
    for (int k = 0; k < gNDpy; k++) {
        bool listed = false;
        for (NvU32 i = 0; i < n; i++) if (gDpy[k].handle == handles[i]) { listed = true; break; }
        if (listed) continue;
        nvu_zero(dd, sizeof *dd); dd->handle = gDpy[k].handle;
        if (!kms->getDynamicDisplayInfo(gDev, dd) || dd->connected) continue;
        gDpy[k].connected = false;
        for (unsigned f = 0; f < sizeof gFBs / sizeof gFBs[0]; f++) {
            NVRMNVDAFramebuffer *fb = gFBs[f];
            if (!fb || fb->fDisplay != gDpy[k].handle || fb->fDpyLost) continue;
            FBLOG("hot-plug: known display 0x%x omitted from NVKMS list and confirmed disconnected (fb %u)",
                  gDpy[k].handle, fb->fIndex);
            {
                NVRMDisplayGate sink(fb->fDdcSinkLock);
                fb->fDpyLost = true;
                fb->invalidateDdc();
                __atomic_add_fetch(&fb->fDdcSinkGeneration, 1u, __ATOMIC_RELAXED);
            }
            fb->fEdidSize = 0;
            fb->removeProperty("NVRMDisplayProductName");
            fb->removeProperty("NVRMDisplayEDIDIdentity");
            fb->fSdrRgbLimited = false;
            fb->removeProperty("NVRMLastModeLinkBpc");
            fb->clearDisplayAudioProperties();
            if (nnotify < sizeof notify / sizeof notify[0]) { fb->retain(); notify[nnotify++] = fb; }
        }
    }
    NVRMNVDAFramebuffer *standby = nullptr;
    for (unsigned i = 0; i < sizeof gFBs / sizeof gFBs[0]; ++i) {
        auto *fb = gFBs[i];
        if (!fb) continue;
        if (!fb->fDpyLost) {
            if (added || nnotify || nrelight) fb->publishDisplayAudioProperties();
        }
        else if (fb->fStandby && i < (unsigned)gNDpy && gDpy[i].connected &&
                 __atomic_load_n(&fb->fHotplugStarted, __ATOMIC_ACQUIRE)) {
            standby = fb;
            standby->retain();
        }
    }
    const unsigned displayCount = (unsigned)gNDpy;
    const unsigned retryDelay = displayCount ? 0 : nvrmBootRetryDelayMs(gBootRetry);
    if (retryDelay) ++gBootRetry;
    const bool surroundChanged = gSurroundRecheck || added || nnotify || nrelight;
    gSurroundRecheck = false;
    IORecursiveLockUnlock(sl);
    IOFree(dd, sizeof *dd);
    if (surroundChanged) surroundCheck();
    if (standby) {
        if (standby->activateStandby()) standby->notifyConnectionChanged(100);
        standby->release();
    }
    for (unsigned f = 0; f < nnotify; f++) {
        notify[f]->notifyConnectionChanged(500);
        notify[f]->release();
    }
    for (unsigned f = 0; f < nrelight; f++) {
        NVRMNVDAFramebuffer *fb = relight[f];
        bool ok = !OSAddAtomic(0, &fb->fStopping) && !fb->fHeadSlept && fb->reflip();
        FBLOG("hot-plug: display 0x%x is back (fb %u): head %u lit again -> ok %u rc %d",
              fb->fDisplay, fb->fIndex, fb->fHead, (unsigned)ok, fb->fReflipRc);
        if (!OSAddAtomic(0, &fb->fStopping) && !fb->fDpyLost) {
            const bool swapped = fb->fEdidSwapped;
            if (swapped) {
                fb->adoptSwappedDisplay();
                NVRMDisplayGate sink(fb->fDdcSinkLock);
                fb->fEdidSwapped = false;
            }
            else if (fb->fRelightAudioValid) fb->publishDisplayAudioProperties();
            else {
                fb->clearDisplayAudioProperties();
                FBLOG("fb%u: reconnect has no readable EDID -- display-audio properties stay cleared", fb->fIndex);
            }
            fb->fRelightAudioValid = false;
            fb->notifyConnectionChanged(500);
        }
        fb->release();
    }
    if (nrelight) surroundCheck();
    if (!added) {
        if (retryDelay) {
            uint64_t deadline;
            clock_interval_to_deadline(retryDelay, kMillisecondScale, &deadline);
            thread_call_enter_delayed(gHotplug, deadline);
        }
        return;
    }
    OSIterator *it = gpu->getChildIterator(gIOServicePlane);
    unsigned matched = 0;
    if (it) {
        while (IOService *nub = OSDynamicCast(IOService, it->getNextObject())) {
            OSNumber *ix = OSDynamicCast(OSNumber, nub->getProperty("fb-index"));
            if (!ix || ix->unsigned32BitValue() >= 4 || ix->unsigned32BitValue() >= displayCount ||
                nub->getClient() || nub->getProperty("nm-intel-panel")) continue;
            nub->registerService(kIOServiceAsynchronous);   // matches NVRMFB again: the framebuffer starts on this index
            matched++;
        }
        it->release();
    }
    FBLOG("hot-plug: %d display(s) added, %u idle nub(s) matched again", added, matched);
}
bool NVRMNVDAFramebuffer::activateStandby()
{
    NVRMDisplayGate gate;
    if (!gate.valid() || !fStandby || fSubmissionFaulted || OSAddAtomic(0, &fStopping) ||
        fIndex >= (unsigned)gNDpy || !rmGpuReady()) return false;
    const auto &sink = gDpy[fIndex];
    if (!sink.connected) return false;
    const NvU32 available = sink.headMask & ~gHeadsTaken;
    NvKmsKapiDisplayMode mode = {};
    if (!available || !selectInitialMode(sink.handle, fMemBytes, fPitchAlign, mode)) {
        FBLOG("fb%u: standby has no compatible head or scanout mode", fIndex);
        return false;
    }

    fHead = (NvU32)__builtin_ctz(available);
    gHeadsTaken |= 1u << fHead;
    fOwnsHead = true;
    fDisplay = sink.handle;
    fConnector = sink.connector;
    const IOReturn result = switchMode(kModeId, mode, mode.timings.hVisible, mode.timings.vVisible, 0);
    if (result != kIOReturnSuccess) {
        // A rejected transaction hasn't bound the head. An accepted
        // transaction with a lost completion keeps its surfaces pinned.
        if (!fSubmissionFaulted) {
            gHeadsTaken &= ~(1u << fHead);
            fOwnsHead = false;
            fDisplay = 0;
            fConnector = 0;
        }
        FBLOG("fb%u: standby modeset failed (0x%x)", fIndex, result);
        return false;
    }

    fBootMode = fMode;
    fBootW = fW; fBootH = fH; fBootPitch = fPitch;
    fKmsMode = fMode; fHaveKmsMode = true;
    fBootInDT = false; fNDT = 0;
    fInternal = sink.internal;
    const NvU64 reserved = fAllocSize;
    computeScanoutCaps(fPitchAlign);
    fAllocSize = reserved;
    if (!nvrmfb_scanout_fits(fScalerMaxW, fScalerMaxH, fPitchAlign, fMemBytes)) {
        fRasterMaxW = fScalerMaxW = fW;
        fScalerMaxH = fH;
        fModesAllocSize = reserved;
    }
    // The standby framebuffer is about to become visible to WindowServer.
    clock_interval_to_deadline(15000, kMillisecondScale, &fBlackLutDeadline);
    takeEdid(sink.edid, sink.edidSize);
    {
        NVRMDisplayGate sinkGate(fDdcSinkLock);
        fDpyLost = false;
    }
    fStandby = false;
    publishTimingCaps();
    publishStartupTiming();
    publishDisplayAudioProperties();
    FBLOG("fb%u: standby online: display 0x%x, head %u, %ux%u", fIndex, fDisplay, fHead, fW, fH);
    return true;
}

static char gTrace[32768]; static volatile SInt32 gTraceLen = 0, gTraceN = 0, gTraceFull = 0;
// The trace was published as the registry property "NVRMTrace" on every log line. Registry properties
// carry no privilege, so `ioreg` handed any process the whole 32 KB - including the pointers logged in
// the boot path: the VBL IOFBInterruptProc (a kext text address, i.e. the KASLR slide), NVKMS heap
// pointers, and the kernel virtual and physical addresses of the console and VRAM mappings. Measured
// 2026-10-18 as an ordinary user: 440 lines, 2 text pointers, 3 kernel VAs, 6 physical addresses.
// Publishing is now opt-in, and the %p specifiers below are gone in their own right.
static int nvfbTracePublish(void)
{
    static int on = -1;
    if (on < 0) { uint32_t g = 0; on = PE_parse_boot_argn("nvfbtrace", &g, sizeof g) && g; }
    return on;
}
void NVRMNVDAFramebuffer::trace(const char *s)
{
    if (gTraceFull || gTraceN >= (SInt32)kTraceMax) return;
    size_t n = strlen(s);
    SInt32 off = OSAddAtomic((SInt32)(n + 1), &gTraceLen);
    if (off < 0 || (size_t)off + n + 2 >= sizeof gTrace) { gTraceFull = 1; return; }
    const size_t offset = (size_t)off;
    memcpy(gTrace + offset, s, n); gTrace[offset + n] = '\n';
    OSIncrementAtomic(&gTraceN);
    NVRMNVDAFramebuffer *me = gFB;
    if (!me || !nvfbTracePublish()) return;
    SInt32 len = OSAddAtomic(0, &gTraceLen);
    if (len < 0) return;
    if ((size_t)len >= sizeof gTrace) len = (SInt32)sizeof gTrace - 1;
    const size_t bytes = (size_t)len + 1;
    char *snapshot = (char *)IOMalloc(bytes);
    if (!snapshot) return;
    memcpy(snapshot, gTrace, (size_t)len);
    snapshot[len] = 0;
    OSString *value = OSString::withCString(snapshot);
    IOFree(snapshot, bytes);
    if (value) { me->setProperty("NVRMTrace", value); value->release(); }
    me->setProperty("NVRMTraceCount", (unsigned long long)gTraceN, 32);
}
static IORecursiveLock *startLock()
{
    static IORecursiveLock *volatile gL = nullptr;
    if (!gL) {
        IORecursiveLock *l = IORecursiveLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gL)) IORecursiveLockFree(l);
    }
    return gL;
}
// Waiting for a flip to complete. Polling NVKMS's pending flag with IOSleep(1) overslept each check by a millisecond or
// more, and a frame went through two such waits: harmless in a 16.7 ms frame, but at 144 Hz (6.9 ms) the flip landed a
// vblank late and the desktop ran near half the panel rate while the hardware cursor stayed smooth (1401 "Record
// flicker" on a 143 Hz panel: 56 flips/s median; 540 Hz: 192/s). The flip-occurred event wakes the waiter, and the
// pending flag (still the truth) is re-read at least every 250 us. The bound is the caller's, in microseconds: the
// frame path passes one refresh period and a quarter (flipWaitUs), the old 100 ms is kept only as the stuck limit.
static IORecursiveLock *sFlipWaitLock;
static volatile SInt32 sFlipWakeEv[8];
void NVRMNVDAFramebuffer::flipWake(unsigned head)
{
    if (head < 8 && sFlipWaitLock) IORecursiveLockWakeup(sFlipWaitLock, (event_t)&sFlipWakeEv[head], false);
}
bool NVRMNVDAFramebuffer::waitFlipDone(uint64_t limitUs)
{
    IORecursiveLock *lock = startLock();
    if (!lock || !IORecursiveLockHaveLock(lock) || !primaryGate().owned()) return false;
    if (!sFlipWaitLock) OSCompareAndSwapPtr(nullptr, lock, (void *volatile *)&sFlipWaitLock);
    uint64_t end = 0; clock_interval_to_deadline(limitUs > 0xffffffffull ? 0xffffffffu : (uint32_t)limitUs, kMicrosecondScale, &end);
    for (;;) {
        NvU32 remaining = fSubmissionHeads ? fSubmissionHeads : 1u << fHead;
        bool pending = false;
        while (remaining) {
            const unsigned head = (unsigned)__builtin_ctz(remaining);
            remaining &= remaining - 1;
            NvBool headPending = NV_TRUE;
            if (!fKms->getFlipPendingStatus(fDev, head, NVKMS_KAPI_LAYER_PRIMARY_IDX, &headPending))
                return false;
            if (headPending == NV_FALSE) {
                const UInt64 traceFlip = __atomic_load_n(&fNmFrameTraceSlots[head].flip, __ATOMIC_ACQUIRE);
                if (traceFlip && traceFlip != ~0ull)
                    nvrmFrameTraceLatch(fNmFrameTraceSlots, head, mach_absolute_time());
            }
            pending |= headPending != NV_FALSE;
        }
        if (!pending) return true;
        uint64_t now = mach_absolute_time();
        if (now >= end) return false;
        uint64_t next = 0; clock_interval_to_deadline(250, kMicrosecondScale, &next);
        if (next > end) next = end;
        // Retain this head's transaction while releasing the global lock,
        // including any recursive callers. Completion is still required before
        // the old scanout surface may retire; another head or cursor does not
        // need to wait for this display's refresh.
        IORecursiveLockSleepDeadline(lock, (event_t)&sFlipWakeEv[fHead < 8 ? fHead : 0], next, THREAD_UNINT);
    }
}
// Flip completion-wait controls, surfaced through the debug.nvrmfb_flip_latch* sysctls registered
// below. gFlipLatch gates the wait (default 1; 0 is a debug bypass that lets a surface retire before
// its flip latches, i.e. reintroduces the strobe). The counters report the real wait the compositor
// path takes, which is what an on-machine flicker check reads.
static int gFlipLatch = 1;
// 1 = at 143 Hz and above a latch setting of 1 is run as 2 (see nvrmFlipLatchMode); 0 keeps the synchronous wait at any rate.
static int gFlipLatchAuto = 1;
static int gFlipLatchWaits = 0, gFlipLatchTimeouts = 0, gFlipLatchMaxUs = 0, gFlipLatchLate = 0;
// gFlipLatch == 2 (opt in): priorFlipState() at the head of the next submit verifies the flip instead of this submit
// waiting for it. The wait costs half a refresh period on the present path (2.08 ms of a 4.17 ms 240 Hz frame, #300).
static int gFlipLatchDeferred = 0;
// A flip still pending this long after its submit is a display that is not flipping (the head is faulted, as before).
// Inside it, a pending flip is only late: the frame path skips one present and the mode-set path waits on.
static const uint64_t kFlipStuckUs = 100000;
// What the compositor's presents did over a window of activity, one line per head, so a "windows stutter, cursor smooth"
// report is decided by the log alone: flips per second against the panel rate, how many missed their vblank, how many
// presents were skipped for a flip still on its way, and the longest completion wait. A window opens at the first
// frame-path present after the previous one closed and closes after 10 s; quiet windows (an idle desktop) print
// nothing, and the number of lines is capped so a long session cannot flood the log. A pause of more than two seconds
// between presents starts the window over: five seconds of smooth dragging, a minute of nothing, then one present would
// otherwise close as "13 flips/s" and read as starvation.
struct NVPresentWindow { uint64_t t0Abs, lastAbs; uint32_t flips, over, late, maxUs; };
static NVPresentWindow gPresentWin[8];
static uint32_t gPresentLines[8];
static const uint64_t kPresentWindowNs = 10000000000ull;
static const uint64_t kPresentIdleNs = 2000000000ull;
static char gPresentMsg[240];
// True when the window closed with a line to print, in gPresentMsg. The caller prints it with IOLog and kprintf only: FBLOG's
// trace allocates, and this runs on the present path under the display gate.
#define PRESENT_STATS_LOG() do { IOLog("NVRM-fb: %s\n", gPresentMsg); kprintf("NVRM-fb: %s\n", gPresentMsg); } while (0)
static bool presentStatsNote(unsigned head, uint64_t boundUs, bool flipped, bool over, bool late, uint32_t waitUs)
{
    if (head >= 8) return false;
    NVPresentWindow &w = gPresentWin[head];
    const uint64_t now = mach_absolute_time();
    if (w.lastAbs) {
        uint64_t idle = 0; absolutetime_to_nanoseconds(now - w.lastAbs, &idle);
        if (idle > kPresentIdleNs) w = NVPresentWindow();
    }
    w.lastAbs = now;
    if (!w.t0Abs) w.t0Abs = now;
    if (flipped) w.flips++;
    if (over) w.over++;
    if (late) w.late++;
    if (waitUs > w.maxUs) w.maxUs = waitUs;
    uint64_t ns = 0; absolutetime_to_nanoseconds(now - w.t0Abs, &ns);
    if (ns < kPresentWindowNs) return false;
    const uint32_t perSec = (uint32_t)(((uint64_t)w.flips * 1000000000ull + ns / 2) / ns);
    // flipWaitUs() is one refresh period and a quarter, so the period is four fifths of the bound
    const uint64_t periodUs = boundUs * 4 / 5;
    const uint32_t panelHz = periodUs ? (uint32_t)((1000000ull + periodUs / 2) / periodUs) : 0;
    // 60 flips in a window is an animating desktop, whatever its rate; a few per window is the clock or a cursor blink
    const bool busy = w.flips >= 60 || w.over || w.late;
    const bool print = busy && (gPresentLines[head] < 40 || (gPresentLines[head] % 10) == 0);
    if (print)
        snprintf(gPresentMsg, sizeof gPresentMsg, "present stats head %u: %u flips in %llu ms (%u/s, panel %u Hz), %u not on the "
                 "panel within a refresh period and a quarter, %u presents skipped for a flip still pending, longest completion wait %u us",
                 head, w.flips, (unsigned long long)(ns / 1000000ull), perSec, panelHz, w.over, w.late, w.maxUs);
    if (busy) gPresentLines[head]++;
    w = NVPresentWindow();
    return print;
}
// How long a committed flip can take to reach the panel: it latches at the next vblank, so one refresh period from the
// mode's raster and pixel clock, plus a quarter period for the completion write and the 250 us re-read. A constant
// 100 ms here held WindowServer's frame for six 60 Hz periods, or sixteen at 165 Hz, whenever a flip ran late.
// The period comes from the raster directly: vblPeriodAbs floors it at 2 ms for the fallback timer, which would make a
// 540 Hz panel's bound eleven periods. Under 1 ms (over 1000 Hz) or over 50 ms the timings are not trusted.
uint64_t NVRMNVDAFramebuffer::flipWaitUs()
{
    const struct NvKmsKapiDisplayModeTimings &t = fMode.timings;
    uint64_t ns = 0;
    if (t.pixelClockHz && t.hTotal && t.vTotal) ns = (uint64_t)t.hTotal * t.vTotal * 1000000000ull / t.pixelClockHz;
    if (ns < 1000000ull || ns > 50000000ull) absolutetime_to_nanoseconds(vblPeriodAbs(), &ns);
    return (ns + ns / 4) / 1000;
}
// The flip before this one has to be on the panel before the surface it replaced may go away. One period covers a
// flip in flight; past kFlipStuckUs since its submit the display is stuck.
int NVRMNVDAFramebuffer::priorFlipState()
{
    if (!fSubmissionSeen) return kPriorDone;
    if (waitFlipDone(flipWaitUs())) return kPriorDone;
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - fFlipSubmitAbs, &ns);
    if (ns / 1000 >= kFlipStuckUs) return kPriorStuck;
    return kPriorLate;
}
// The accelerator bounds its own wait for a flip in flight by the same period (NVAccel reads this when it has to wait).
void NVRMNVDAFramebuffer::publishFlipWait()
{
    setProperty("NVRMFlipWaitUs", (unsigned long long)flipWaitUs(), 64);
}
// The line a head fault leaves in the kernel log: how long the flip had been pending and what the latch counters read,
// so a log that ends in a display failure says whether the head faulted and after how long.
void NVRMNVDAFramebuffer::flipFaultLog(const char *why)
{
    uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - fFlipSubmitAbs, &ns);
    FBLOG("presentation blocked: %s on head %u (%llu us since its submit; latch waits %d timeouts %d late %d max %d us)",
          why, fHead, (unsigned long long)(ns / 1000), gFlipLatchWaits, gFlipLatchTimeouts, gFlipLatchLate, gFlipLatchMaxUs);
}
NvBool NVRMNVDAFramebuffer::submitConfig(struct NvKmsKapiRequestedModeSetConfig *cfg,
                                            struct NvKmsKapiModeSetReplyConfig *rep, NvBool commit, bool bootstrap,
                                            bool cursorOnly, bool frame, int hdrMode, bool deferLatch, bool waitForLatch, IOIndex modeDepth,
                                            const NVRMFrameTraceInfo *frameTrace)
{
    if (!fKms || !fDev || !cfg || !rep || fHead >= 8 || fSubmissionFaulted || fHidden) return NV_FALSE;
    const bool surround = fSurActive || fSurBuilding;
    if (surround && cursorOnly) return NV_FALSE;
    auto &head = cfg->headRequestedConfig[fHead];
    const bool hdr = hdrMode < 0 ? fHdrActive : hdrMode != 0;
    const IOIndex depth = modeDepth < 0 ? fModeDepth : modeDepth;
    const bool modeset = head.modeSetConfig.bActive && (head.flags.modeChanged || head.flags.activeChanged);
    if (modeset && !fSdrRgbLimited && (depth || (modeDepth < 0 && fScan30))) {   // keep the 10-bit link on wake
        head.modeSetConfig.colorBpc = 10;
        head.flags.colorBpcChanged = NV_TRUE;
    }
    if (modeset && !fDviModeValidation) {
        if (fOutputBpc) head.modeSetConfig.colorBpc = fOutputBpc;
        if (fOutputFormat != kNvrmColorFormatAuto) head.modeSetConfig.colorFormat = fOutputFormat;
        if (fOutputRange) nvrmSetColorRange(head, fOutputRange);
    }
    if (head.modeSetConfig.bActive && (hdr || fHdrActive)) {
        auto &mode = head.modeSetConfig;
        if (hdr) {
            mode.hdrInfoFrame.enabled = NV_TRUE;
            mode.hdrInfoFrame.eotf = NVKMS_INFOFRAME_EOTF_ST2084;
            mode.colorimetry = NVKMS_OUTPUT_COLORIMETRY_BT2100;
            // Keep color passthrough off. NVKMS supports it on one display class only and, even there, refuses the
            // head's passthrough unless the layer's is on as well and no cursor is shown. The regular pipe carries PQ
            // code values as they are: no layer HDR metadata means no output transfer function, the default output
            // LUT is the identity, and full-range BT.2100 RGB needs no output matrix.
            mode.colorBpc = 10;
            nvrmHeadOlut(&head, nullptr);
            head.flags.olutChanged = modeset ? NV_TRUE : NV_FALSE;
        }
        if (modeset) {
            head.flags.hdrInfoFrameChanged = NV_TRUE;
            head.flags.colorimetryChanged = NV_TRUE;
            head.flags.colorBpcChanged = NV_TRUE;
        }
    }
    if (head.modeSetConfig.bActive && fVrrSupported && fVrrMinHz && !surround) {
        head.modeSetConfig.vrrEnabled = fVrrOn ? NV_TRUE : NV_FALSE;
        if (head.flags.modeChanged || head.flags.activeChanged) head.flags.vrrEnabledChanged = NV_TRUE;
    }
    if (surround) surroundReplicate(cfg);
    if (!commit) return fKms->applyModeSetConfig(fDev, cfg, rep, NV_FALSE);
    // A cursor-only request leaves the primary layer alone: KAPI does not advance the primary layer's completion slot
    // for it, so there is no primary flip to wait for and the primary tracking below stays as the last present left it.
    if (cursorOnly) {
        const NvBool ok = fKms->applyModeSetConfig(fDev, cfg, rep, NV_TRUE);
        return ok && rep->flipResult == NV_KMS_FLIP_RESULT_SUCCESS;
    }
    // A primary mode change supersedes work prepared for the old scanout.
    if (!deferLatch) fCopyQueued = nullptr;
    if (fSubmissionSeen) {
        // Initial console acceptance is asynchronous. A still-pending prior flip gets the same one-period wait as a
        // newly committed flip. On the frame path a flip that is merely late costs this present (IN_PROGRESS: the
        // caller keeps the frame on the panel and the next one follows); a mode set waits on until the stuck limit.
        int prior = priorFlipState();
        while (prior == kPriorLate && !frame) prior = priorFlipState();
        if (prior == kPriorStuck) {
            flipFaultLog("prior completion unavailable");
            fSubmissionFaulted = true; return NV_FALSE;
        }
        if (prior == kPriorLate) {
            OSIncrementAtomic((volatile SInt32 *)&gFlipLatchLate);
            if (frame && presentStatsNote(fHead, flipWaitUs(), false, false, true, 0)) PRESENT_STATS_LOG();
            rep->flipResult = NV_KMS_FLIP_RESULT_IN_PROGRESS; return NV_FALSE;
        }
    }
    if (!deferLatch && fCopyAwaitingLatch) (void)copyFlipPending();
    NvU32 submissionHeads = 0;
    if (surround) {
        for (unsigned k = 0; k < fSurN; ++k) {
            const unsigned h = fSur[k].head;
            const auto &request = cfg->headRequestedConfig[h];
            if (request.modeSetConfig.bActive && request.layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX].config.surface)
                submissionHeads |= 1u << h;
        }
    } else if (head.modeSetConfig.bActive && head.layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX].config.surface) {
        submissionHeads = 1u << fHead;
    }
    const bool tracked = submissionHeads != 0;
    NvU32 traceHeads = 0;
    if (tracked && frameTrace && frameTrace->flip && frameTrace->surface) {
        NvU32 heads = submissionHeads;
        while (heads) {
            const unsigned h = (unsigned)__builtin_ctz(heads);
            heads &= heads - 1;
            const auto *primary = &cfg->headRequestedConfig[h].layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
            if (primary->config.surface != frameTrace->surface) continue;
            if (nvrmFrameTracePrepare(fNmFrameTraceSlots, h, frameTrace->sid, frameTrace->writer,
                                      fIndex, frameTrace->flip))
                traceHeads |= 1u << h;
        }
    }
    const uint64_t submit0 = mach_absolute_time();
    const NvBool accepted = fKms->applyModeSetConfig(fDev, cfg, rep, NV_TRUE);
    if (!accepted || rep->flipResult != NV_KMS_FLIP_RESULT_SUCCESS) {
        if (traceHeads && frameTrace && frameTrace->flip) {
            NvU32 heads = traceHeads;
            while (heads) {
                const unsigned h = (unsigned)__builtin_ctz(heads);
                heads &= heads - 1;
                nvrmFrameTraceCancel(fNmFrameTraceSlots, h, frameTrace->flip);
            }
        }
        // A rejected request queued nothing (INVALID_PARAMS fails validation, IN_PROGRESS refuses before queuing), so
        // no surface is in flight and this call alone fails. Latching here turned one refused 8x8 cursor image at
        // login into no zero-copy flips and no mode or refresh changes on every head until reboot.
        // KAPI resets and advances the layer's completion-notifier slot before it submits (its own comment: "What if
        // commit fail?"), so after a rejection the current slot is one NVKMS will never write and reads NOT_BEGUN
        // forever. The previous flip was already proven complete above (or nothing was tracked), so forget it here;
        // the next accepted flip gets a fresh slot that NVKMS does write. A cursor-only request never advanced it.
        if (!cursorOnly) fSubmissionSeen = false;
        // Per head, first 8 then every 64th: the old global cap of 8 was used up by the login cursor rejections,
        // so later rejections (e.g. after a refresh change on the other head) left no trace.
        if (++fRejected <= 8 || (fRejected % 64) == 0) {
            const struct NvKmsKapiHeadRequestedConfig *h = &cfg->headRequestedConfig[fHead];
            const struct NvKmsKapiLayerRequestedConfig *p = &h->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
            FBLOG("commit rejected on head %u result %d accepted %u (#%u) | heads 0x%x active %u mode/act/dpy chg %u%u%u "
                  "primary surf %u chg %u src %ux%u dst %ux%u | cursor surf %u chg %u",
                  fHead, (int)rep->flipResult, (unsigned)accepted, fRejected, cfg->headsMask,
                  (unsigned)h->modeSetConfig.bActive, (unsigned)h->flags.modeChanged, (unsigned)h->flags.activeChanged,
                  (unsigned)h->flags.displaysChanged, p->config.surface ? 1u : 0u, (unsigned)p->flags.surfaceChanged,
                  (unsigned)p->config.srcWidth, (unsigned)p->config.srcHeight, (unsigned)p->config.dstWidth,
                  (unsigned)p->config.dstHeight, h->cursorRequestedConfig.surface ? 1u : 0u,
                  (unsigned)h->cursorRequestedConfig.flags.surfaceChanged);
        }
        // Until this head has shown one primary flip, every rejected primary is logged with the surface it carried:
        // the login window's first frame being refused is the one case the counters above cannot tell apart.
        if (!fFirstPrimaryLogged && tracked) {
            const struct NvKmsKapiLayerConfig *pc =
                &cfg->headRequestedConfig[fHead].layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX].config;
            FBLOG("primary rejected before the first shown flip on head %u: result %d src %ux%u+%u+%u dst %ux%u%+d%+d",
                  fHead, (int)rep->flipResult, (unsigned)pc->srcWidth, (unsigned)pc->srcHeight, (unsigned)pc->srcX,
                  (unsigned)pc->srcY, (unsigned)pc->dstWidth, (unsigned)pc->dstHeight, (int)pc->dstX,
                  (int)pc->dstY);
        }
        setProperty("NVRMRejectedCommits", (unsigned long long)fRejected, 32);
        return NV_FALSE;
    }
    if (cursorOnly) return NV_TRUE;
    if (modeset || head.flags.colorBpcChanged || head.flags.displaysChanged || head.flags.activeChanged) {
        // Query only successful mode commits. Neither requested bpc, EDID nor
        // the storage format describes the link NVKMS actually programmed.
        removeProperty("NVRMLastModeLinkBpc");
        if (!surround && head.modeSetConfig.bActive && head.modeSetConfig.numDisplays == 1 &&
            head.modeSetConfig.displays[0] == fDisplay) {
            IOService *rm = getProvider();
            while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
            const OSSymbol *fn = OSSymbol::withCString("nvReadLinkBpc");
            NvU32 bpc = 0;
            if (rm && fn && rm->callPlatformFunction(fn, false, fDev, &fDisplay, &fHead, &bpc)
                      == kIOReturnSuccess && bpc) {
                setProperty("NVRMLastModeLinkBpc", (unsigned long long)bpc, 32);
                FBLOG("link head %u display 0x%x: requested %u bpc, current %u bpc",
                      fHead, fDisplay, head.modeSetConfig.colorBpc, bpc);
            }
            if (fn) fn->release();
        }
    }
    fSubmissionHeads = submissionHeads;
    if (!tracked) { fSubmissionSeen = false; return NV_TRUE; }
    if (traceHeads && frameTrace && frameTrace->flip) {
        const UInt64 swapAbs = mach_absolute_time();
        NvU32 heads = traceHeads;
        while (heads) {
            const unsigned h = (unsigned)__builtin_ctz(heads);
            heads &= heads - 1;
            nvrmFrameTraceAccepted(fNmFrameTraceSlots, h, frameTrace->flip, swapAbs);
        }
    }
    if (!fFirstPrimaryLogged) {
        fFirstPrimaryLogged = true;
        uint64_t ns = 0;
        if (fEnableAbs) absolutetime_to_nanoseconds(submit0 - fEnableAbs, &ns);
        FBLOG("first accepted primary flip on head %u, %llu ms after enableController (%u rejected before it)%s",
              fHead, (unsigned long long)(ns / 1000000), fRejected, bootstrap ? " [bootstrap]" : "");
        setProperty("NVRMFirstPrimaryFlipMs", (unsigned long long)(ns / 1000000), 64);
    }
    fSubmissionSeen = true;
    fFlipSubmitAbs = submit0;
    // A buffered copy owns both scanouts until a subsequent poll confirms the latch.
    if (deferLatch) return NV_TRUE;
    // Initial acceptance permits console handoff, never surface retirement. The owned boot surface remains pinned.
    if (bootstrap || (!waitForLatch && !gFlipLatch && !surround)) return NV_TRUE;
    if (!waitForLatch && nvrmFlipLatchMode(gFlipLatch, gFlipLatchAuto, flipWaitUs() * 800ull) == 2 && !surround) {
        OSIncrementAtomic((volatile SInt32 *)&gFlipLatchDeferred);
        return NV_TRUE;
    }
    OSIncrementAtomic((volatile SInt32 *)&gFlipLatchWaits);
    const uint64_t latch0 = mach_absolute_time();
    if (waitFlipDone(flipWaitUs())) {
        uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - latch0, &ns);
        const int us = (int)(ns / 1000);
        if (us > gFlipLatchMaxUs) gFlipLatchMaxUs = us;
        if (frame && presentStatsNote(fHead, flipWaitUs(), true, false, false, (uint32_t)us)) PRESENT_STATS_LOG();
        return NV_TRUE;
    }
    OSIncrementAtomic((volatile SInt32 *)&gFlipLatchTimeouts);
    // Past one period the flip is late, not lost, and the wait goes on: until it lands the panel may still scan the
    // surface it replaces, and the caller completes the transaction (WindowServer then reuses that surface) as soon as
    // this returns. On the frame path the caller is the accelerator's swap worker, which WindowServer does not wait on
    // past its own one-period bound. Past the stuck limit both the old front and the submitted surface stay alive until
    // a proven recovery or reboot.
    if (frame && (++fLatchLateLogs <= 8 || (fLatchLateLogs % 64) == 0))
        FBLOG("flip on head %u not on the panel within %llu us (#%u) - waiting for it to land",
              fHead, (unsigned long long)flipWaitUs(), fLatchLateLogs);
    for (;;) {
        if (waitFlipDone(flipWaitUs())) {
            // a late flip is reported with the whole wait it took, not the period it first missed
            uint64_t late = 0; absolutetime_to_nanoseconds(mach_absolute_time() - latch0, &late);
            if (frame && presentStatsNote(fHead, flipWaitUs(), true, true, false, (uint32_t)(late / 1000))) PRESENT_STATS_LOG();
            return NV_TRUE;
        }
        uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time() - submit0, &ns);
        if (ns / 1000 >= kFlipStuckUs) break;
    }
    flipFaultLog("submitted completion unavailable");
    fSubmissionFaulted = true; return NV_FALSE;
}

void NVRMNVDAFramebuffer::sampleFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fKva) return;
    // Every read stays inside the mapping it uses: the console window is only as large as the firmware's screen, which
    // can be smaller than the current mode, and the fixed sample points can lie past a small mode.
    const bool onCons = me->fConsoleAperture && me->fConsKva;
    volatile uint32_t *px = (volatile uint32_t *)(onCons ? me->fConsKva : me->fKva);
    unsigned ppr = me->fPitch / 4;
    if (!ppr) return;
    const unsigned rows = (unsigned)((onCons ? me->fConsSize : me->fSize) / me->fPitch);
    unsigned w = me->fW < ppr ? me->fW : ppr, h = me->fH < rows ? me->fH : rows;
    auto at = [](volatile uint32_t *b, unsigned pp, unsigned bw, unsigned bh, unsigned x, unsigned y) -> uint32_t {
        return (x < bw && y < bh) ? b[(size_t)y * pp + x] : 0; };
    uint32_t sum = 0; unsigned notGrey = 0, n = 0;
    for (unsigned y = 0; y < h; y += 8) for (unsigned x = 0; x < w; x += 8) { uint32_t v = px[(size_t)y * ppr + x] & 0xffffff; sum = sum * 33 + v; if (v != 0x303030) notGrey++; n++; }
    FBLOG("sample %u: sum 0x%08x not-grey %u/%u px(100,100)=0x%08x px(960,540)=0x%08x px(1800,1000)=0x%08x modeset %u | phys 0x%llx size %llu pitch %u %ux%u ok %u flip %d | disp 0x%x head %u conn 0x%x heads %u conns %u reflips %u rc %d",
          me->fSamples, sum, notGrey, n,
          at(px, ppr, w, h, 100, 100), at(px, ppr, w, h, 960, 540), at(px, ppr, w, h, 1800, 1000), me->fModeSet,
          me->fPhys, me->fSize, me->fPitch, me->fW, me->fH, me->fLastOk, me->fFlipResult,
          me->fDisplay, me->fHead, me->fConnector, me->fNumHeads, me->fNumConnectors,
          me->fReflips, me->fReflipRc);
    FBLOG("  vblreg %u vblcalls %llu", me->fVblReg, me->fVblCalls);
    if (me->fConsKva && me->fConsPitch >= 4) {
        volatile uint32_t *cp = (volatile uint32_t *)me->fConsKva;
        const unsigned cppr = me->fConsPitch / 4, crows = (unsigned)(me->fConsSize / me->fConsPitch);
        const unsigned cw = me->fW < cppr ? me->fW : cppr, ch = me->fH < crows ? me->fH : crows;
        uint32_t csum = 0;
        for (unsigned y = 0; y < ch; y += 8) for (unsigned x = 0; x < cw; x += 8) csum = csum * 33 + (cp[(size_t)y * cppr + x] & 0xffffff);
        FBLOG("  cons@0x%llx: sum 0x%08x px(100,100)=0x%06x px(960,540)=0x%06x px(1800,1000)=0x%06x",
              me->fConsPhys, csum, at(cp, cppr, cw, ch, 100, 100) & 0xffffff,
              at(cp, cppr, cw, ch, 960, 540) & 0xffffff, at(cp, cppr, cw, ch, 1800, 1000) & 0xffffff);
    }
    me->fSamples++;
    uint64_t deadline; clock_interval_to_deadline(10, kSecondScale, &deadline); me->scheduleCall(me->fSampler, deadline);
}
bool NVRMNVDAFramebuffer::reflip()
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return false;
    if (!fKms || !fDev || !fSurf) return false;
    struct NvKmsKapiSurface *front = fFrontSurf ? fFrontSurf : fSurf;
    struct NvKmsKapiRequestedModeSetConfig *cfg =
        (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep =
        (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    nvrmHeadConfigBaseline(hr, fGammaOn && fGamma ? olutFromGamma() : NULL);
    hr->modeSetConfig.bActive = NV_TRUE;
    hr->modeSetConfig.numDisplays = 1;
    hr->modeSetConfig.displays[0] = fDisplay;
    hr->modeSetConfig.mode = fMode;
    hr->flags.activeChanged = hr->flags.displaysChanged = hr->flags.modeChanged = NV_TRUE;
    struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
    lr->config.surface = front;
    lr->config.srcWidth = (NvU16)fW; lr->config.srcHeight = (NvU16)fH;
    lr->config.dstWidth = (NvU16)fRasterW; lr->config.dstHeight = (NvU16)fRasterH;
    lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
    lr->config.minPresentInterval = 0;
    lr->flags.surfaceChanged = lr->flags.srcXYChanged = lr->flags.srcWHChanged =
        lr->flags.dstXYChanged = lr->flags.dstWHChanged = NV_TRUE;
    NvBool ok = submitConfig(cfg, rep, NV_TRUE);
    fReflipRc = ok ? (int)rep->flipResult : -1;
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    return ok ? true : false;
}
// A table whose every entry is zero would black the panel for as long as it stays applied. macOS sends one when a
// display is added again and does not follow it with the normal table, so the picture never returns.
static bool nvrmLutIsBlack(UInt32 channels, UInt32 count, UInt32 width, const void *data)
{
    for (unsigned c = 0; c < (channels == 3 ? 3u : 1u); c++)
        for (UInt32 i = 0; i < count; i++) {
            const UInt32 v = width <= 8 ? ((const UInt8 *)data)[c * count + i] : ((const UInt16 *)data)[c * count + i];
            if (v) return false;
        }
    return true;
}
// setGammaTable: WindowServer's CLUT (1 or 3 channels, planar, `count` entries of `width` bits; 8-bit entries are bytes,
// wider ones 16-bit words, as IOGraphics passes them) resampled to NVKMS's 1024-entry 16-bit ramps and committed as the
// head's output LUT on its own: no mode change and no flip wait, so Night Shift's gradual changes cannot blank or stall
// the screen. A failed commit keeps the previous LUT; -nvrmnogamma keeps the old behaviour (accepted, not applied).
// Builds the next output-LUT surface from fGamma, in nvidia-drm 615's layout (create_drm_olut_surface_vss, non-VSS):
// R16G16B16A16, one row; a VSS header of NVKMS_LUT_VSS_HEADER_SIZE bytes left zero, then NVKMS_LUT_ARRAY_SIZE + 1
// entries of UNORM16 red, green, blue (alpha 0), the last a copy of the one before it. Pitch-linear scanout memory,
// video memory first as nvidia-drm does on a GPU with VRAM, system memory if that fails. NULL when it cannot be made.
struct NvKmsKapiSurface *NVRMNVDAFramebuffer::olutFromGamma()
{
    if (!fGamma || !fKms || !fDev) return nullptr;
    const unsigned slot = fOlutNext & 1;
    const NvU32 hdr = NVKMS_LUT_VSS_HEADER_SIZE / NVKMS_LUT_CAPS_LUT_ENTRY_SIZE, n = NVKMS_LUT_ARRAY_SIZE + 1;
    const NvU64 bytes = (((NvU64)(hdr + n) * NVKMS_LUT_CAPS_LUT_ENTRY_SIZE) + 255) & ~(NvU64)255;
    if (!fOlutSurf[slot]) {
        for (int vid = 1; vid >= 0 && !fOlutSurf[slot]; vid--) {
            struct NvKmsKapiAllocateMemoryParams mp = {}; NvU8 compressible = 0;
            mp.layout = NvKmsSurfaceMemoryLayoutPitch;
            mp.type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
            mp.size = bytes;
            mp.useVideoMemory = vid ? NV_TRUE : NV_FALSE;
            mp.compressible = &compressible;
            struct NvKmsKapiMemory *m = fKms->allocateMemory(fDev, &mp);
            if (!m) continue;
            void *k = nullptr;
            if (!fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k) || !k) { fKms->freeMemory(fDev, m); continue; }
            struct NvKmsKapiCreateSurfaceParams sp = {};
            sp.format = NvKmsSurfaceMemoryFormatR16G16B16A16;
            sp.width = hdr + n; sp.height = 1;
            sp.planes[0].memory = m; sp.planes[0].offset = 0; sp.planes[0].pitch = (NvU32)bytes;
            struct NvKmsKapiSurface *surf = fKms->createSurface(fDev, &sp);
            if (!surf) { fKms->unmapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, k); fKms->freeMemory(fDev, m); continue; }
            fOlutMem[slot] = m; fOlutKva[slot] = k; fOlutSurf[slot] = surf;
            FBLOG("gamma: output-LUT surface %u in %s (%llu bytes)", slot, vid ? "video memory" : "system memory",
                  (unsigned long long)bytes);
        }
        if (!fOlutSurf[slot]) { FBLOG("gamma: could not make an output-LUT surface"); return nullptr; }
    }
    volatile NvU16 *lut = (volatile NvU16 *)fOlutKva[slot];
    for (NvU32 i = 0; i < hdr * 4; i++) lut[i] = 0;
    for (NvU32 i = 0; i < NVKMS_LUT_ARRAY_SIZE; i++) {
        volatile NvU16 *e = lut + (size_t)(hdr + i) * 4;
        e[0] = fGamma->red[i]; e[1] = fGamma->green[i]; e[2] = fGamma->blue[i]; e[3] = 0;
    }
    volatile NvU16 *last = lut + (size_t)(hdr + n - 1) * 4, *prev = last - 4;
    for (int c = 0; c < 4; c++) last[c] = prev[c];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   // the table is in memory before NVKMS is told to read it
    fOlutNext = slot ^ 1;
    return fOlutSurf[slot];
}
IOReturn NVRMNVDAFramebuffer::nvrmSetGamma(UInt32 channels, UInt32 count, UInt32 width, const void *data)
{
    char nb[8] = { 0 };
    if (PE_parse_boot_argn("-nvrmnogamma", nb, sizeof nb)) return kIOReturnSuccess;
    if (!data || (channels != 1 && channels != 3) || count < 2 || count > 4096 || width < 1 || width > 16) {
        FBLOG("gamma: refused a table (%u channels, %u entries, %u bits)", channels, count, width);
        return kIOReturnBadArgument;
    }
    NVRMDisplayGate gate; if (!gate.valid()) return kIOReturnNoMemory;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return kIOReturnNotReady;
    const bool black = nvrmLutIsBlack(channels, count, width, data);
    if (black && (fStandby || (fBlackLutDeadline && mach_absolute_time() < fBlackLutDeadline))) {
        FBLOG("fb%u: gamma: all-black table ignored while connecting (standby %u)", fIndex, (unsigned)fStandby);
        return kIOReturnSuccess;
    }
    if (!fGamma) {
        fGamma = (struct NvKmsLutRamps *)IOMalloc(sizeof *fGamma);
        if (!fGamma) return kIOReturnNoMemory;
    }
    const UInt32 maxIn = (1u << width) - 1, N = NVKMS_LUT_ARRAY_SIZE;
    NvU16 *out[3] = { fGamma->red, fGamma->green, fGamma->blue };
    for (unsigned c = 0; c < 3; c++) {
        const unsigned src = channels == 3 ? c : 0;
        for (UInt32 i = 0; i < N; i++) {
            const uint64_t pos = (uint64_t)i * (count - 1) * 65536 / (N - 1);   // 16.16 position in the source table
            const UInt32 k = (UInt32)(pos >> 16), f = (UInt32)(pos & 0xffff);
            const UInt32 k1 = k + 1 < count ? k + 1 : k;
            const UInt32 a = width <= 8 ? ((const UInt8 *)data)[src * count + k] : ((const UInt16 *)data)[src * count + k];
            const UInt32 b = width <= 8 ? ((const UInt8 *)data)[src * count + k1] : ((const UInt16 *)data)[src * count + k1];
            const uint64_t v = ((uint64_t)a * (65536 - f) + (uint64_t)b * f) >> 16;   // in the source's range
            out[c][i] = (NvU16)((v > maxIn ? maxIn : v) * 65535 / maxIn);
        }
    }
    fGammaOn = true;
    // Not lit yet (boot, display sleep, GPU in standby, console aperture): the next modeset carries the table.
    if (!fModeSet || !fSurf || fHeadSlept || fConsoleAperture || fHdrActive || !rmGpuReady()) return kIOReturnSuccess;
    if (!fKms || !fDev) return kIOReturnSuccess;
    struct NvKmsKapiRequestedModeSetConfig *cfg = (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep = (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return kIOReturnSuccess; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    // the head's current state with only the LUT flagged as changed (unflagged fields are not applied)
    hr->modeSetConfig.bActive = NV_TRUE; hr->modeSetConfig.numDisplays = 1; hr->modeSetConfig.displays[0] = fDisplay;
    hr->modeSetConfig.mode = fMode;
    hr->modeSetConfig.olutFpNormScale = NVKMS_OLUT_FP_NORM_SCALE_DEFAULT;
    struct NvKmsKapiSurface *olut = olutFromGamma();
    if (!olut) {
        FBLOG("gamma: no output-LUT surface on head %u; previous LUT kept", fHead);
        IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
        return kIOReturnSuccess;
    }
    nvrmHeadOlut(hr, olut);
    const NvBool ok = submitConfig(cfg, rep, NV_TRUE, false, true);
    if (ok) fGammaCommits++; else fGammaFails++;
    if (fGammaCommits + fGammaFails <= 3 || !ok)
        FBLOG("gamma: %u-channel %u x %u-bit %s table on head %u -> %s (flipResult %d; %u applied, %u failed)", channels, count,
              width, black ? "all-black" : "nonblack", fHead, ok ? "applied" : "NOT applied, previous LUT kept",
              (int)rep->flipResult, fGammaCommits, fGammaFails);
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::reflipFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fReflip) return;
    bool rok = me->reflip(); me->fReflips++;
    FBLOG("reflip %u -> ok %u rc %d (head %u display 0x%x surface %s)",
          me->fReflips, (unsigned)rok, me->fReflipRc, me->fHead, me->fDisplay, me->fSurf ? "set" : "null");
    static const unsigned kGap[8] = { 12, 12, 12, 12, 12, 15, 15, 30 };
    if (me->fReflips >= 8) { return; }
    uint64_t deadline; clock_interval_to_deadline(kGap[me->fReflips], kSecondScale, &deadline);
    me->scheduleCall(me->fReflip, deadline);
}
void NVRMNVDAFramebuffer::hudDraw()
{
    if (!fKva || !fPitch || fW < 1100 || fH < 400) return;
    volatile unsigned int *px = (volatile unsigned int *)fKva;
    unsigned ppr = fPitch / 4;
    const int S = 4, LH = 7 * S + 8, X0 = 28, Y0 = 24, BW = 1040, BH = 8 * LH + 24;
    hudFill(px, ppr, X0 - 10, Y0 - 10, BW, BH, 0xff000000);
    hudFill(px, ppr, X0 - 10, Y0 - 10, BW, 3, 0xff00ff00);
    hudFill(px, ppr, X0 - 10, Y0 - 10 + BH - 3, BW, 3, 0xff00ff00);
    char b[96]; int y = Y0;
    snprintf(b, sizeof b, "NVRM-FB LIVE  FRAME %u", fHudFrames);
    hudText(px, ppr, X0, y, S, 0xff00ff00, b); y += LH;
    snprintf(b, sizeof b, "SURF 0x%llX PITCH %u %uX%u", (unsigned long long)fPhys, fPitch, fW, fH);
    hudText(px, ppr, X0, y, S, 0xffffffff, b); y += LH;
    snprintf(b, sizeof b, "VTFB 0x%llX SZ %llu", (unsigned long long)fVtFbBase, (unsigned long long)fVtFbSize);
    hudText(px, ppr, X0, y, S, fVtFbSize ? 0xff00ff00 : 0xffff0000, b); y += LH;
    snprintf(b, sizeof b, "CONS 0x%llX PITCH %u SZ %llu",
             (unsigned long long)fConsPhys, fConsPitch, (unsigned long long)fConsSize);
    hudText(px, ppr, X0, y, S, 0xffffffff, b); y += LH;
    snprintf(b, sizeof b, "PARKED %u  MODESET %u OK %u FLIP %d",
             fParkedCount, (unsigned)fModeSet, fLastOk, fFlipResult);
    hudText(px, ppr, X0, y, S, fParkedCount ? 0xffff0000 : 0xff00ff00, b); y += LH;
    snprintf(b, sizeof b, "REFLIP %u RC %d  FMT X8R8G8B8 OPAQUE", fReflips, fReflipRc);
    hudText(px, ppr, X0, y, S, 0xffffffff, b); y += LH;
    snprintf(b, sizeof b, "HWCURSOR %s %uX%u APPLY %u RC %d",
             (fCurSurf && fCurKva) ? "ON" : "OFF", fCurDim, fCurDim, fCurApplies, fCurRc);
    hudText(px, ppr, X0, y, S, (fCurSurf && fCurKva) ? 0xff00ff00 : 0xffff0000, b); y += LH;
    snprintf(b, sizeof b, "VBL %llu CSC IDENT ILUT OFF OLUT OFF", (unsigned long long)fVblCalls);
    hudText(px, ppr, X0, y, S, 0xffffffff, b); y += LH;
    snprintf(b, sizeof b, "PX 0x%08X 0x%08X 0x%08X",
             px[100 * ppr + 100], px[540 * ppr + 960], px[1000 * ppr + 1800]);
    hudText(px, ppr, X0, y, S, 0xffffff00, b);
    fHudFrames++;
}
bool NVRMNVDAFramebuffer::cursorInit()
{
    if (!fKms || !fDev) return false;
    uint32_t gate = 1;
    PE_parse_boot_argn("nvcursor", &gate, sizeof gate);
    fCursorEnabled = gate != 0;
    if (!fCursorEnabled) { FBLOG("hardware cursor disabled by nvcursor=0"); return false; }
    if (fCurMaxPx < 32 || !(fCurCompModes & (1u << NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA))) {
        FBLOG("cursor unsupported caps: max %u composition 0x%x", fCurMaxPx, fCurCompModes);
        return false;
    }
    if (!fCurStateLock) fCurStateLock = IOSimpleLockAlloc();
    // cursorApply can sleep waiting for the display gate/NVKMS. ONCE coalesces moves received while it runs into
    // one later invocation; a plain thread call could start another blocked worker for every move and exhaust
    // the shared high-priority pool. Use normal kernel priority for this blocking work.
    if (!fCursorCall) fCursorCall = thread_call_allocate_with_options(
        cursorFire, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (!fCurStateLock || !fCursorCall) { FBLOG("cursor: lock or thread call allocation FAILED"); return false; }
    NvU32 dim = fCurMaxPx;
    if (dim > 256) dim = 256;
    NvU64 sz = (NvU64)dim * (NvU64)dim * 4ull;
    struct NvKmsKapiAllocateMemoryParams mp; nvu_zero(&mp, sizeof mp);
    NvU8 compressible = 0;
    mp.layout = NvKmsSurfaceMemoryLayoutPitch;
    mp.type   = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
    mp.size   = sz;
    mp.useVideoMemory = NV_TRUE;
    mp.compressible   = &compressible;
    fCurMem = fKms->allocateMemory(fDev, &mp);
    if (!fCurMem) { FBLOG("cursor: allocateMemory(%llu) FAILED", sz); return false; }
    if (!fKms->mapMemory(fDev, fCurMem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &fCurKva) || !fCurKva) {
        FBLOG("cursor: mapMemory(KERNEL) FAILED");
        fKms->freeMemory(fDev, fCurMem); fCurMem = nullptr; return false;
    }
    nvu_zero(fCurKva, (size_t)sz);
    struct NvKmsKapiCreateSurfaceParams sp; nvu_zero(&sp, sizeof sp);
    sp.planes[0].memory = fCurMem; sp.planes[0].offset = 0; sp.planes[0].pitch = dim * 4;
    sp.width = dim; sp.height = dim;
    sp.format = NvKmsSurfaceMemoryFormatA8R8G8B8;
    fCurSurf = fKms->createSurface(fDev, &sp);
    if (!fCurSurf) {
        FBLOG("cursor: createSurface %ux%u A8R8G8B8 FAILED", dim, dim);
        fKms->unmapMemory(fDev, fCurMem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, fCurKva);
        fKms->freeMemory(fDev, fCurMem); fCurMem = nullptr; fCurKva = nullptr; return false;
    }
    fCurDim = dim;
    // The cursor plane is video memory too, so it counts against the BAR1 the accel budget may use.
    if (!fCursorBarBytes) {
        fCursorBarBytes = sz;
        OSAddAtomic64((SInt64)fCursorBarBytes, &gVramDisplayBytes);
    }
    FBLOG("cursor plane READY: %ux%u A8R8G8B8 pitch %u (device maxCursorSizeInPixels %u, validCompModes 0x%x)",
          dim, dim, dim * 4, fCurMaxPx, fCurCompModes);
    return true;
}
bool NVRMNVDAFramebuffer::cursorApply(bool imageChanged)
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate::waitForCursor(startLock(), primaryGate());
    if (OSAddAtomic(0, &fStopping)) return false;
    if (!fKms || !fDev || !fCurSurf || !fModeSet) return false;
    struct NvKmsKapiRequestedModeSetConfig *cfg =
        (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep =
        (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    cfg->headRequestedConfig[fHead].modeSetConfig.bActive = NV_TRUE;
    cfg->headRequestedConfig[fHead].modeSetConfig.numDisplays = 1;
    cfg->headRequestedConfig[fHead].modeSetConfig.displays[0] = fDisplay;
    // Cursor only. This used to name the primary surface too (fFrontSurf, read here without the zero-copy flip path's
    // ordering), so every cursor move was also a primary flip: paced to vsync, and when a zero-copy flip latched a newer
    // frame between that read and this commit, the older frame went back on the panel until the next flip - the flash
    // users saw on mouse movement once zero-copy scan-out starts, gone with -nvrmnoflip. (Same finding as PR #40.)
    // The surface only when a new image arrived or whether one shows changes; a move sends the position alone. NVKMS
    // moves the cursor at once through its immediate channel (nvEvoMoveCursorInternal), while naming the surface
    // reprograms it through the core channel, an update that latches at the next vblank and holds back the compositor's
    // flips while the mouse moves.
    struct NvKmsKapiCursorRequestedConfig *cr = &cfg->headRequestedConfig[fHead].cursorRequestedConfig;
    SInt32 x, y; bool visible;
    {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
        x = fCurX; y = fCurY; visible = fCurVisible;
        IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
    }
    struct NvKmsKapiSurface *want = (visible && fCurHaveImage) ? fCurSurf : nullptr;
    const bool nameSurface = imageChanged || !fCurShownKnown || want != fCurShown;
    if (nameSurface) {
        cr->surface = want;
        cr->compParams.compMode    = NVKMS_COMPOSITION_BLENDING_MODE_PREMULT_ALPHA;
        cr->compParams.surfaceAlpha = 0;
        cr->flags.surfaceChanged = NV_TRUE;
    }
    cr->dstX = (NvS16)x; cr->dstY = (NvS16)y;
    cr->flags.dstXYChanged = NV_TRUE;
    NvBool ok = submitConfig(cfg, rep, NV_TRUE, false, true);
    const int cursorRc = ok ? (int)rep->flipResult : -1;
    {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
        fCurRc = cursorRc;
        IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
    }
    if (nameSurface) {
        fCurShownKnown = ok && rep->flipResult == NV_KMS_FLIP_RESULT_SUCCESS;
        fCurShown = want;
    }
    if (fCurApplies < 3 || (fCurApplies % 1000) == 0)
        FBLOG("cursor apply %u: ok %u rc %d at %d,%d visible %u",
              fCurApplies, (unsigned)ok, cursorRc, (int)x, (int)y, (unsigned)visible);
    fCurApplies++;
    bool success = ok && rep->flipResult == NV_KMS_FLIP_RESULT_SUCCESS;
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    return success;
}
static bool nvrmPackCursor(UInt32 *dst, unsigned dim, const UInt32 *src,
                           unsigned width, unsigned height)
{
    if (!dst || !src || !width || !height || width > dim || height > dim || dim > 256)
        return false;
    nvu_zero(dst, (size_t)dim * dim * sizeof(*dst));
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            UInt32 p = src[y * width + x], a = p >> 24;
            UInt32 r = (((p >> 16) & 255) * a + 127) / 255;
            UInt32 g = (((p >> 8) & 255) * a + 127) / 255;
            UInt32 b = ((p & 255) * a + 127) / 255;
            dst[y * dim + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return true;
}
IOReturn NVRMNVDAFramebuffer::setCursorImage(void *cursorImage)
{
    NVRMDisplayGate gate; if (!gate.valid()) return kIOReturnUnsupported;
    NVRMHeadGate::waitForCursor(startLock(), primaryGate());
    if (OSAddAtomic(0, &fStopping) || !fCurKva || !fCurSurf) return kIOReturnUnsupported;
    return setCursorImageLocked(cursorImage);
}
IOReturn NVRMNVDAFramebuffer::setCursorImageLocked(void *cursorImage)
{
    size_t bytes = (size_t)fCurDim * fCurDim * sizeof(UInt32);
    UInt32 *staging = (UInt32 *)IOMalloc(bytes);
    if (!staging) return kIOReturnNoMemory;
    nvu_zero(staging, bytes);
    IOHardwareCursorDescriptor d; nvu_zero(&d, sizeof d);
    d.majorVersion = kHardwareCursorDescriptorMajorVersion;
    d.minorVersion = kHardwareCursorDescriptorMinorVersion;
    d.width = fCurDim; d.height = fCurDim;
    d.bitDepth = 32;
    d.supportedSpecialEncodings = kTransparentEncodedPixel;
    IOHardwareCursorInfo ci; nvu_zero(&ci, sizeof ci);
    ci.majorVersion = kHardwareCursorInfoMajorVersion;
    ci.minorVersion = kHardwareCursorInfoMinorVersion;
    ci.hardwareCursorData = (UInt8 *)staging;
    bool converted = convertCursorImage(cursorImage, &d, &ci);
    UInt32 w = ci.cursorWidth, h = ci.cursorHeight; const UInt32 *img = staging; UInt32 *turned = nullptr;
    converted = converted && w && h && w <= fCurDim && h <= fCurDim;
    SInt32 hx = (SInt32)ci.cursorHotSpotX, hy = (SInt32)ci.cursorHotSpotY, thx = hx, thy = hy;
    if (converted && fCurTransform && w && h && (UInt64)w * h * sizeof(UInt32) <= bytes) {
        const bool swap = (fCurTransform & kIOScaleSwapAxes) != 0;
        const bool ix = (fCurTransform & kIOScaleInvertX) != 0, iy = (fCurTransform & kIOScaleInvertY) != 0;
        const UInt32 dw = swap ? h : w, dh = swap ? w : h;
        turned = (UInt32 *)IOMalloc(bytes);
        if (!turned) converted = false;
        if (turned) {
            for (UInt32 y = 0; y < dh; y++) for (UInt32 x = 0; x < dw; x++) {
                const UInt32 ux = iy ? dw - 1 - x : x, uy = ix ? dh - 1 - y : y;
                const UInt32 sx = swap ? uy : ux, sy = swap ? ux : uy;
                turned[y * dw + x] = staging[sy * w + sx];
            }
            thx = swap ? hy : hx; thy = swap ? hx : hy;
            if (iy) thx = (SInt32)dw - thx - 1;
            if (ix) thy = (SInt32)dh - thy - 1;
            img = turned; w = dw; h = dh;
        }
    }
    bool packed = converted && nvrmPackCursor((UInt32 *)fCurKva, fCurDim, img, w, h);
    if (packed) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
        fCurHotX = hx; fCurHotY = hy; fCurTurnedHotX = thx; fCurTurnedHotY = thy;
        IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
    }
    if (turned) IOFree(turned, bytes);
    IOFree(staging, bytes);
    if (!packed) {
        bool hadImage = fCurHaveImage;
        fCurHaveImage = false;
        if (hadImage) cursorApply();
        static unsigned refused;
        if (++refused <= 4) FBLOG("cursor conversion declined %u (discovery or unsupported image)", refused);
        return kIOReturnUnsupported;
    }
    __asm__ __volatile__("sfence" ::: "memory");
    fCurHaveImage = true;
    static unsigned images;
    if (++images <= 4) FBLOG("K8 cursor image %u: %ux%u hot %u,%u plane %u",
        images, (unsigned)ci.cursorWidth, (unsigned)ci.cursorHeight,
        (unsigned)ci.cursorHotSpotX, (unsigned)ci.cursorHotSpotY, fCurDim);
    if (!cursorApply(true)) { fCurHaveImage = false; cursorApply(); return kIOReturnUnsupported; }
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible)
{
    if (!fCurSurf || !fCursorCall || !fCurStateLock) return kIOReturnUnsupported;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
    {
        const UInt32 transform = fCurMapTransform;
        const bool swap = (transform & kIOScaleSwapAxes) != 0;
        const NvU32 tw = swap ? fCurRasterH : fCurRasterW, th = swap ? fCurRasterW : fCurRasterH;
        const NvU32 dw = fCurDesktopW, dh = fCurDesktopH;
        SInt64 px = (SInt64)x + fCurHotX, py = (SInt64)y + fCurHotY;
        if (dw && dh && (dw != tw || dh != th)) {
            px = px * tw / dw;
            py = py * th / dh;
        }
        if (transform) {
            if (swap) { const SInt64 t = px; px = py; py = t; }
            if (transform & kIOScaleInvertY) px = (SInt64)fCurRasterW - 1 - px;
            if (transform & kIOScaleInvertX) py = (SInt64)fCurRasterH - 1 - py;
            px -= fCurTurnedHotX; py -= fCurTurnedHotY;
        } else { px -= fCurHotX; py -= fCurHotY; }
        x = (SInt32)(px < INT32_MIN ? INT32_MIN : px > INT32_MAX ? INT32_MAX : px);
        y = (SInt32)(py < INT32_MIN ? INT32_MIN : py > INT32_MAX ? INT32_MAX : py);
    }
    const bool same = x == fCurX && y == fCurY && visible == fCurVisible && fCurRc == NV_KMS_FLIP_RESULT_SUCCESS;
    fCurX = x; fCurY = y; fCurVisible = visible;
    IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
    if (!same) scheduleCall(fCursorCall, 0);
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::cursorFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me, &me->fCursorOutstanding);
    if (OSAddAtomic(0, &me->fStopping)) return;
    me->cursorApply();   // takes the display gate
}
void NVRMNVDAFramebuffer::barsFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fBars || !me->fKva) return;
    if (me->fBarPaints < 3000) {
    static const uint32_t kCell[12] = {
        0xff0000, 0x00ff00, 0x0000ff, 0xffffff,
        0x808080, 0x272727, 0x000000, 0xffff00,
        0x00ffff, 0xff00ff, 0x804000, 0x0080ff,
    };
    volatile uint32_t *px = (volatile uint32_t *)me->fKva;
    unsigned ppr = me->fPitch / 4, w = me->fW, h = me->fH;
    unsigned cw = w / 4, ch = h / 3;
    for (unsigned y = 0; y < h; y++) {
        volatile uint32_t *row = px + (size_t)y * ppr;
        unsigned r = y / ch; if (r > 2) r = 2;
        unsigned yin = y - r * ch;
        NvBool bottom = (yin >= ch / 2);
        for (unsigned x = 0; x < w; x++) {
            unsigned c = x / cw; if (c > 3) c = 3;
            unsigned xin = x - c * cw;
            if (xin < 8 || yin < 8) { row[x] = 0xff000000; continue; }
            row[x] = kCell[r * 4 + c] | (bottom ? 0xff000000u : 0x00000000u);
        }
    }
    if (me->fBarPaints == 0)
        FBLOG("PROBE GRID: 12 known colours 4x3, top half X=0x00 / bottom half X=0xff, 10 Hz for 5 min");
    }
    me->fBarPaints++;
    me->hudDraw();
    if (me->fBarPaints == 3000)
        FBLOG("PROBE GRID done (%u paints); HUD keeps running, surface back to WindowServer", me->fBarPaints);
    unsigned gap = (me->fBarPaints < 3000) ? 100 : 200;
    uint64_t deadline; clock_interval_to_deadline(gap, kMillisecondScale, &deadline);
    me->scheduleCall(me->fBars, deadline);
}
uint64_t NVRMNVDAFramebuffer::vblPeriodAbs()
{
    const struct NvKmsKapiDisplayModeTimings &t = fMode.timings;
    uint64_t ns = 16666667ull;
    if (t.pixelClockHz && t.hTotal && t.vTotal) {
        const uint64_t q = (uint64_t)t.hTotal * t.vTotal * 1000000000ull / t.pixelClockHz;
        // 2 ms..50 ms is 500 Hz..20 Hz. When NVKMS refuses the hardware vblank this period paces the
        // software fallback that drives WindowServer, so the window has to reach the real panel rate:
        // a 4 ms floor (250 Hz) dropped 280/300/360 Hz panels back to the 60 Hz default and the frame
        // delivery beat against the scan-out. A sub-2 ms period only comes from an implausible pixel
        // clock, so it still falls back to 60 Hz rather than spinning the timer.
        if (q >= 2000000ull && q <= 50000000ull) ns = q;
    }
    uint64_t abs = 0; nanoseconds_to_absolutetime(ns, &abs); return abs;
}
// The hardware vblank registration is retried every kHwVblRetryTicks ticks of the fallback timer (5 s at 60 Hz, 2 s at
// 144 Hz), a dozen times per mode set; a refusal that holds that long is taken as final and the timer stays the VBL.
static const unsigned kHwVblRetryTicks = 300, kHwVblMaxTries = 12;
static bool hwVblRetryDue(unsigned tries, unsigned ticksSinceTry)
{
    return tries < kHwVblMaxTries && ticksSinceTry >= kHwVblRetryTicks;
}
void NVRMNVDAFramebuffer::hwVblIntr(NvU64 param, NvU64)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)(uintptr_t)param;
    // NVKMS supplies a second callback argument, but this fork has no ABI definition for its clock domain.
    // Use a local Mach tick only while a traced flip is live; it is callback observation time, not raster-edge time.
    const bool traceActive = nvrmFrameTraceSlotActive(me->fNmFrameTraceSlots, me->fHead);
    const UInt64 traceTick = traceActive ? mach_absolute_time() : 0;
    const UInt64 traceCount = traceActive
        ? __atomic_add_fetch(&me->fHwVblTraceCount, 1, __ATOMIC_RELAXED) : 0;
    uint64_t now = 0; clock_get_uptime(&now); me->fHwVblLast = now;
    me->scheduleCall(me->fHwVblCall, 0, traceActive, traceTick, traceCount);
}
void NVRMNVDAFramebuffer::hwVblDeliver(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    UInt64 traceTick = 0, traceCount = 0;
    bool tracePending = false;
    if (me->fFlipCacheLock) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(me->fFlipCacheLock);
        tracePending = me->fHwVblTracePending;
        if (tracePending) {
            traceTick = me->fHwVblTraceTick;
            traceCount = me->fHwVblTracePendingCount;
            me->fHwVblTracePending = false;
        }
        IOSimpleLockUnlockEnableInterrupt(me->fFlipCacheLock, state);
    }
    if (tracePending)
        nvrmFrameTraceVblankEmit(&me->fNmFrameTraceVblLines, traceTick, me->fGpuId,
                                 me->fHead, traceCount, me->fHwVblTraceEpoch,
                                 "hw", "interrupt_callback");
    if (!me->fHwVblCb) return;
    if (me->fVbl.proc) { me->fVbl.proc(me->fVbl.target, me->fVbl.ref); me->fVblCalls++; }
    if (++me->fHwVblCalls == 1) FBLOG("hw vblank: first VBL from head %u's real vblank (period %llu abs)", me->fHead, me->vblPeriodAbs());
}
void NVRMNVDAFramebuffer::vblFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fVblTimer) return;
    // With two monitors (75 Hz + 60 Hz), head 1 never latched a pure flip, so its hw vblank was never
    // registered and its VBL stayed this free-running timer - not locked to the panel's scan-out, so the second screen
    // jittered while head 0 (real vblank) was smooth. The latch was only a proxy for "this head has a mode": registering
    // with no mode divided by zero in SetupVBlankRgSemaphoreForApiHead (pixelClock 0). A committed modeset on this head
    // with a non-zero pixel clock, held for ~1 s of ticks, is that condition stated directly.
    if (me->fModeSet && !me->fConsoleAperture && me->fMode.timings.pixelClockHz) { if (me->fModeSetTicks < 1000) me->fModeSetTicks++; }
    else me->fModeSetTicks = 0;
    // A refused registration is tried again (hwVblRetryDue): one try at 60 mode ticks left a display whose head was
    // still settling on the free-running timer for the whole session, its frames beating against the real scan-out.
    // A new mode set starts the tries over.
    me->fVblTicks++;
    if (me->fModeSetTicks == 0) me->fHwVblTries = 0;
    // A published standby starts with head 0 as an unbound placeholder.
    // Require its own committed mode before using another head's latch count.
    if (!me->fStandby && me->fOwnsHead && me->fModeSet && !me->fDpyLost &&
        me->fHwVblWanted && !me->fHwVblCb && (sFlipLatched[me->fHead] > 0 || me->fModeSetTicks >= 60) &&
        (me->fHwVblTries == 0 || hwVblRetryDue(me->fHwVblTries, me->fVblTicks - me->fHwVblTickAtTry))) {
        me->fHwVblTries++; me->fHwVblTickAtTry = me->fVblTicks;
        me->fHwVblCb = me->fKms->registerVblankIntrCallback(me->fDev, me->fHead, hwVblIntr, (NvU64)(uintptr_t)me);
        if (me->fHwVblCb) me->fHwVblWanted = false;
        FBLOG("hw vblank on head %u: %s after %d latched flips, %u mode ticks (try %u)", me->fHead,
              me->fHwVblCb ? "REGISTERED" : hwVblRetryDue(me->fHwVblTries, kHwVblRetryTicks) ? "REFUSED by NVKMS - timer stays, trying again" : "REFUSED by NVKMS - timer stays",
              (int)sFlipLatched[me->fHead], me->fModeSetTicks, me->fHwVblTries);
    }
    {   uint64_t nowv = 0; clock_get_uptime(&nowv); const uint64_t per = me->vblPeriodAbs();
        const bool hwLive = me->fHwVblLast && nowv - me->fHwVblLast < 2 * per;
        if (!hwLive && me->fVbl.proc) {
            const bool traceActive = nvrmFrameTraceSlotActive(me->fNmFrameTraceSlots, me->fHead);
            const UInt64 traceTick = traceActive ? mach_absolute_time() : 0;
            const UInt64 traceCount = traceActive
                ? __atomic_add_fetch(&me->fVblFallbackTraceCount, 1, __ATOMIC_RELAXED) : 0;
            me->fVbl.proc(me->fVbl.target, me->fVbl.ref); me->fVblCalls++;
            if (traceActive)
                nvrmFrameTraceVblankEmit(&me->fNmFrameTraceVblLines, traceTick, me->fGpuId,
                                         me->fHead, traceCount, me->fHwVblTraceEpoch,
                                         "timer", "timer_callback");
        } }
    uint64_t period = 0, now = 0;
    period = me->vblPeriodAbs();
    clock_get_uptime(&now);
    if (me->fVblNext == 0) me->fVblNext = now;
    me->fVblNext += period;
    if (me->fVblNext <= now) me->fVblNext = now + period;
    me->scheduleCall(me->fVblTimer, me->fVblNext);
}
bool NVRMNVDAFramebuffer::setHeadActive(bool active)
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return false;
    if (!fKms || !fDev) return false;
    struct NvKmsKapiRequestedModeSetConfig *cfg = (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep = (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    nvrmHeadConfigBaseline(hr, active && fGammaOn && fGamma ? olutFromGamma() : NULL);
    hr->modeSetConfig.bActive = active ? NV_TRUE : NV_FALSE;
    hr->flags.activeChanged = NV_TRUE;
    if (active) {
        hr->modeSetConfig.numDisplays = 1; hr->modeSetConfig.displays[0] = fDisplay;
        hr->modeSetConfig.mode = fMode;
        hr->flags.displaysChanged = hr->flags.modeChanged = NV_TRUE;
        struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
        lr->config.surface = fSurf;
        lr->config.srcWidth = (NvU16)fW; lr->config.srcHeight = (NvU16)fH;
        lr->config.dstWidth = (NvU16)fRasterW; lr->config.dstHeight = (NvU16)fRasterH;
        lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
        lr->config.minPresentInterval = 1;
        lr->flags.surfaceChanged = lr->flags.srcXYChanged = lr->flags.srcWHChanged =
            lr->flags.dstXYChanged = lr->flags.dstWHChanged = NV_TRUE;
    }
    NvBool ok = submitConfig(cfg, rep, NV_TRUE);
    int rc = (int)rep->flipResult;
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    FBLOG("HEAD PROBE: setHeadActive(%u) on head %u -> ok %u rc %d", (unsigned)active, fHead, (unsigned)ok, rc);
    return ok ? true : false;
}
void NVRMNVDAFramebuffer::headProbeFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fHeadProbe) return;
    unsigned gap = 12;
    switch (me->fProbeStep) {
        case 0: FBLOG("HEAD PROBE step 0: BLANKING the head -- panel should go dark NOW");
                me->setHeadActive(false); break;
        case 1: FBLOG("HEAD PROBE step 1: RESTORING the head -- panel should come back NOW");
                me->setHeadActive(true); break;
        default: FBLOG("HEAD PROBE done; head left ACTIVE"); return;
    }
    me->fProbeStep++;
    uint64_t d; clock_interval_to_deadline(gap, kSecondScale, &d);
    me->scheduleCall(me->fHeadProbe, d);
}
void NVRMNVDAFramebuffer::validateInitialDviMode()
{
    if (!fKms || !fDev || !fKms->getConnectorInfo || !fKms->validateDisplayMode) return;
    struct NvKmsKapiConnectorInfo connector = {};
    if (!fKms->getConnectorInfo(fDev, fConnector, &connector)) return;
    fDviModeValidation = connector.signalFormat == NVKMS_CONNECTOR_SIGNAL_FORMAT_TMDS &&
        (connector.type == NVKMS_CONNECTOR_TYPE_DVI_D || connector.type == NVKMS_CONNECTOR_TYPE_DVI_I);
    if (!fDviModeValidation) return;

    setProperty("NVRMDviModeSelectionVersion", 1ull, 32);
    struct NvKmsKapiDisplayMode replacement = {}; NvU32 index = 0;
    const bool changed = nvrmDviSelectSameRasterMode(fKms, fDev, fDisplay, &fMode, &replacement, &index);
    setProperty("NVRMDviModeFallbackApplied", changed);
    if (!changed) return;
    FBLOG("fb%u DVI display 0x%x: initial %ux%u @%u pclk %u failed validation; using same-raster index %u @%u pclk %u",
          fIndex, fDisplay, fMode.timings.hVisible, fMode.timings.vVisible, fMode.timings.refreshRate,
          fMode.timings.pixelClockHz, index, replacement.timings.refreshRate, replacement.timings.pixelClockHz);
    fMode = replacement;
    fKmsMode = replacement;
    fHaveKmsMode = true;
    setProperty("NVRMDviReplacementModeIndex", (unsigned long long)index, 32);
}

bool NVRMNVDAFramebuffer::applyMode()
{
    if (fStandby) return false;
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return false;
    if (fHidden) return true;
    if (fConsoleAperture) {
        FBLOG("applyMode: skipped (console aperture mode -- the GOP drives this panel)");
        fModeSet = true; return true;
    }
    if (fModeSet) return true;
    struct NvKmsKapiRequestedModeSetConfig *cfg = (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep = (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    nvrmHeadConfigBaseline(hr, fGammaOn && fGamma ? olutFromGamma() : NULL);
    hr->modeSetConfig.bActive = NV_TRUE; hr->modeSetConfig.numDisplays = 1; hr->modeSetConfig.displays[0] = fDisplay; hr->modeSetConfig.mode = fMode;
    hr->flags.activeChanged = hr->flags.displaysChanged = hr->flags.modeChanged = NV_TRUE;
    struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
    lr->config.surface = fSurf; lr->config.srcWidth = (NvU16)fW; lr->config.srcHeight = (NvU16)fH;
    lr->config.dstWidth = (NvU16)fRasterW; lr->config.dstHeight = (NvU16)fRasterH;
    lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE; lr->config.minPresentInterval = 1;
    lr->flags.surfaceChanged = lr->flags.srcXYChanged = lr->flags.srcWHChanged = lr->flags.dstXYChanged = lr->flags.dstWHChanged = NV_TRUE;
    nvrmUnownedHeadsOff(cfg);
    NvBool ok = submitConfig(cfg, rep, NV_TRUE, true);
    // A refused first mode set leaves WindowServer asserting in CGXMappedDisplayStart and crash-looping (an RTX 3060 at
    // 1920x1080, 2.1.0 and 2.2.0). First retry with the mode NVKMS validated for the same raster, when it differs from the
    // firmware's timing (it scans out the same surface).
    if (!ok && fHaveKmsMode && memcmp(&fMode, &fKmsMode, sizeof fMode) != 0 &&
        fKmsMode.timings.hVisible == fRasterW && fKmsMode.timings.vVisible == fRasterH) {
        FBLOG("applyMode: firmware timing pclk %u %ux%u refused; retrying with NVKMS's validated mode pclk %u %ux%u @%u",
              fMode.timings.pixelClockHz, fMode.timings.hTotal, fMode.timings.vTotal, fKmsMode.timings.pixelClockHz,
              fKmsMode.timings.hTotal, fKmsMode.timings.vTotal, fKmsMode.timings.refreshRate);
        hr->modeSetConfig.mode = fKmsMode;
        nvu_zero(rep, sizeof *rep);
        ok = submitConfig(cfg, rep, NV_TRUE, true);
        if (ok) fMode = fKmsMode;
    }
    // Then keep the mode the firmware is already scanning out and only put our surface on the head: a flip, no mode set.
    // KAPI takes the flip path only when no head in the request changes mode, activity or displays, so the request holds
    // this head alone. The 2.2.0 log of that RTX 3060 shows the validated mode equals the firmware's, so the refusal is
    // not the timing; NVKMS now logs its reason codes ("[kapi] set mode refused").
    if (!ok) {
        nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
        cfg->headsMask = 1u << fHead;
        nvrmHeadConfigBaseline(hr, fGammaOn && fGamma ? olutFromGamma() : NULL);
        hr->modeSetConfig.bActive = NV_TRUE; hr->modeSetConfig.numDisplays = 1; hr->modeSetConfig.displays[0] = fDisplay;
        hr->modeSetConfig.mode = fMode;
        lr->config.surface = fSurf; lr->config.srcWidth = (NvU16)fW; lr->config.srcHeight = (NvU16)fH;
        lr->config.dstWidth = (NvU16)fRasterW; lr->config.dstHeight = (NvU16)fRasterH;
        lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE; lr->config.minPresentInterval = 1;
        lr->flags.surfaceChanged = lr->flags.srcXYChanged = lr->flags.srcWHChanged = lr->flags.dstXYChanged =
            lr->flags.dstWHChanged = NV_TRUE;
        ok = submitConfig(cfg, rep, NV_TRUE, true);
        FBLOG("applyMode: mode set refused; flip onto the firmware's running %ux%u mode on head %u -> %u (flipResult %d)",
              fRasterW, fRasterH, fHead, (unsigned)ok, (int)rep->flipResult);
    }
    fLastOk = (unsigned)ok; fFlipResult = (int)rep->flipResult;
    FBLOG("applyModeSetConfig -> %u (flipResult %d)", ok, (int)rep->flipResult);
    if (ok && fKms->framebufferConsoleDisabled) {
        fKms->framebufferConsoleDisabled(fDev);
        FBLOG("framebufferConsoleDisabled() sent -- NVKMS releases the old GOP console");
    }
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    fModeSet = ok;
    // Reusing the firmware mode may never call switchMode(). Arm the first
    // accelerated frame while leaving the boot console in BGRA.
    if (ok && maxDepth() && !fScanConsole && !fScan30) fScanWant30 = true;
    fCurShownKnown = false;   // the mode set named no cursor
    publishCursorGeometry(nullptr);
    publishFlipWait();
    fHwVblTries = 0;
    return ok;
}

static NvU64 propU64(IOService *s, const char *key)
{
    OSNumber *n = OSDynamicCast(OSNumber, s->getProperty(key));
    return n ? n->unsigned64BitValue() : 0;
}
static IOPMPowerState kFBPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
// Only publish the provider for opted-in buffered flips. Preserve explicit
// build overrides and require a positive PCI match for the generic build.
static bool nvrmCopyGpuProvider(IOService *provider)
{
    if (NVRM_COPY_GPU_DEFAULT != 2) return NVRM_COPY_GPU_DEFAULT == 1;
    for (IOService *nub = provider; nub; nub = nub->getProvider()) {
        if (!nub->metaCast("IOPCIDevice")) continue;
        OSData *vendor = OSDynamicCast(OSData, nub->getProperty("vendor-id"));
        OSData *device = OSDynamicCast(OSData, nub->getProperty("device-id"));
        if (!vendor || !device || vendor->getLength() != 4 || device->getLength() != 4) return false;
        NvU32 vid = 0, did = 0;
        nvu_copy(&vid, vendor->getBytesNoCopy(), 4);
        nvu_copy(&did, device->getBytesNoCopy(), 4);
        return vid == 0x10de && did == 0x2206; // RTX 3080
    }
    return false;
}
static void nvrmDiscoverBar1(IOService *provider, NvU64 *length, NvU64 *base)
{
    *length = 0; *base = 0;
    for (IOService *nub = provider; nub; nub = nub->getProvider()) {
        if (!nub->metaCast("IOPCIDevice")) continue;
        // BAR1 is the largest range after BAR0 (the registers). WAS: the first range of at least 256 MB, so a 64 or
        // 128 MB BAR1 read as 0 and got the budget and park ceiling of an unknown window.
        const IOItemCount count = nub->getDeviceMemoryCount();
        IOMemoryDescriptor *best = nullptr;
        for (IOItemCount i = 1; i < count; i++) {
            IOMemoryDescriptor *memory = nub->getDeviceMemoryWithIndex(i);
            if (memory && memory->getLength() >= (32ull << 20) && (!best || memory->getLength() > best->getLength())) best = memory;
        }
        if (best) {
            *length = best->getLength();
            *base = best->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
        }
        return;
    }
}
bool NVRMNVDAFramebuffer::start(IOService *provider)
{
    { if (nvrm_driver_off()) return false; }
    {
        int gate = 0;
        if (!PE_parse_boot_argn("nvfb", &gate, sizeof gate) || !gate) {
            IOLog("NVRMFB: boot-arg nvfb=1 absent: NOT starting (boot-loop guard)\n");
            return false;
        }
    }
    fFlipCacheLock = IOSimpleLockAlloc();
    if (!fFlipCacheLock) return false;
    fDdcSinkLock = IORecursiveLockAlloc();
    struct NVRMDisplayPointers displayPtrs = {};
    displayPtrs.version = NVRM_DISPLAY_PTRS_ABI_VERSION;
    {
        const OSSymbol *displayPtrsFn = OSSymbol::withCString(NVRM_DISPLAY_PTRS_FN);
        if (displayPtrsFn) { provider->callPlatformFunction(displayPtrsFn, false, &displayPtrs, NULL, NULL, NULL); displayPtrsFn->release(); }
    }
    fKms = (struct NvKmsKapiFunctionsTable *)displayPtrs.kapi;
    fGpuId = (NvU32)propU64(provider, "gpu-id");
    // Distinguish counter resets when this framebuffer object is restarted by hotplug or service teardown.
    fHwVblTraceEpoch = (UInt64)OSAddAtomic64(1, &gNmFrameTraceVblankEpoch);
    fIndex = (unsigned)propU64(provider, "fb-index");
    UInt32 hdrArg = 0, tenBitArg = 0;
    fHdrEnabled = PE_parse_boot_argn("nvfbhdr", &hdrArg, sizeof hdrArg) && hdrArg == 1;
    fTenBitEnabled = PE_parse_boot_argn("nvfb10bit", &tenBitArg, sizeof tenBitArg) && tenBitArg == 1;
    UInt32 preference = 0;
    if (PE_parse_boot_argn("nvfbbpc", &preference, sizeof preference) &&
        (preference == 6 || preference == 8 || preference == 10 || preference == 12))
        fOutputBpc = preference;
    if (PE_parse_boot_argn("nvfbformat", &preference, sizeof preference) && preference < kNvrmColorFormatAuto)
        fOutputFormat = preference;
    if (PE_parse_boot_argn("nvfbrange", &preference, sizeof preference) && preference <= 2)
        fOutputRange = preference;
    configureDisplayIdentity(provider);
    fRotationAttributesLock = IOLockAlloc();
    if (!fRotationAttributesLock) return false;
    configureRotation(); // Must precede kapiInit's first mode/scaler publication.
    fConnectNotify = nvrmfbCall(connectNotifyFire, this);
    if (!fConnectNotify) { FBLOG("fb%u: connect notification allocation failed -- refusing to start", fIndex); return false; }
    nvrmDiscoverBar1(provider, &fBarLen, &fBar1Base);
    FBLOG("BAR1 metadata: %llu MB at 0x%llx; normal surface budget %llu MB",
          (unsigned long long)(fBarLen >> 20), (unsigned long long)fBar1Base,
          (unsigned long long)(nvrmVramBudget(fBarLen) >> 20));
    if (fIndex == 0 && !gFB) { retain(); gFB = this; }
    // WhateverGreen (with Lilu) replaces IOFramebuffer::initFB. Unless boot-arg gfxrst=4 is set, the first initFB of any
    // framebuffer copies the boot console from the address WhateverGreen saved at boot. macOS frees that mapping when
    // the console moves (to a framebuffer, or to a new PCI window), and the copy then faults: a kernel panic in
    // WindowServer's IOFramebuffer::open (postOpen) as this display opens. This driver cannot repair the saved address;
    // gfxrst=4 turns the copy off, and this driver draws its own takeover screen.
    // Its class is looked up rather than its service: a Lilu plugin's service is started but never registered, so a
    // service match does not find it.
    if (fIndex == 0) {
        const OSSymbol *name = OSSymbol::withCStringNoCopy("WhateverGreen");
        const bool weg = name && OSMetaClass::getMetaClassWithName(name);
        OSSafeReleaseNULL(name);
        int gfxrst = -1;
        if (weg && !(PE_parse_boot_argn("gfxrst", &gfxrst, sizeof gfxrst) && gfxrst == 4))
            FBLOG("WhateverGreen is loaded without boot-arg gfxrst=4: its boot screen copy can read freed memory when "
                  "this display opens (kernel panic in IOFramebuffer::postOpen). Add gfxrst=4 to boot-args.");
    }
    fPhysForVa = (nvrm_phys_for_va_t)displayPtrs.physForVa;
    if (!fKms || !fPhysForVa || !fKms->getFlipPendingStatus || !fKms->dupMemory) { FBLOG("nub lacks nvkms-kapi/phys-for-va properties"); return false; }
    setProperty("IOFBMemorySize", (unsigned long long)(8ull << 30), 64);
    IORecursiveLock *sl = startLock();
    if (!sl) { FBLOG("start lock alloc failed -- refusing to start"); return false; }
    if (!fRuntimeDemand.acquire(provider->getProvider())) return false;
    IORecursiveLockLock(sl);
    if (!gNubParent && provider->getProvider()) {
        PE_parse_boot_argn("nvfbsurround", &gSurroundMask, sizeof gSurroundMask);
        gSurroundMask &= 0xf;
        gNubParent = provider->getProvider();
        gNubParent->retain();
        gHotplugKms = fKms;
        gHotplug = thread_call_allocate_with_options(hotplugFire, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                      THREAD_CALL_OPTIONS_ONCE);
        UInt32 seconds = 0;
        if (gHotplug && PE_parse_boot_argn("nvfbhotplugpoll", &seconds, sizeof seconds) &&
            nvrmHotplugPollValid(seconds)) {
            gHotplugPoll = thread_call_allocate_with_options(hotplugPollFire, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                              THREAD_CALL_OPTIONS_ONCE);
            if (gHotplugPoll) {
                gHotplugPollSec = seconds;
                uint64_t deadline;
                clock_interval_to_deadline(seconds, kSecondScale, &deadline);
                thread_call_enter_delayed(gHotplugPoll, deadline);
                FBLOG("hot-plug polling every %u s", seconds);
            }
        }
    }
    // A late framebuffer owes a connect interrupt when its mode is ready.
    fHotplugBorn = (gNDpyBoot >= 0 && (int)fIndex >= gNDpyBoot);
    if (fHotplugBorn) FBLOG("fb%u: late display; notifying after the first modeset", fIndex);
    const bool kapiOk = kapiInit() && configureControllerIdentity(provider);
    if (!kapiOk && fOwnsHead) { gHeadsTaken &= ~(1u << fHead); fOwnsHead = false; }
    IORecursiveLockUnlock(sl);
    if (!kapiOk) {
        if (fGopResources) {
            if (NVRMHeadlessResources *resources = OSTypeAlloc(NVRMHeadlessResources)) {
                if (resources->publish(provider, this)) FBLOG("NVIDIA resources available for the AMD panel");
                resources->release();
            }
        }
        // nvfbheads=4 starts four framebuffer instances; the ones past the connected displays have nothing to drive and
        // stop here on every healthy boot. Say so, so a log with one lit head is not read as a refused framebuffer.
        if (fSpareIndex)
            FBLOG("index %u: spare framebuffer instance (a display-less index) -- not started, expected", fIndex);
        else
            FBLOG("kapiInit failed -- refusing to start. super::start() was NOT called, so there is "
                  "nothing half-registered to unwind and the machine stays up without a display.");
        fRuntimeDemand.release();
        return false;
    }
    setName("NVRMFramebuffer");
    if (managesScanoutCopy()) setProperty("NVRMManagedScanoutCopy", kOSBooleanTrue);
    int copyPresent = 0;
    if (!fConsoleAperture && PE_parse_boot_argn("nvrmfbcopyflip", &copyPresent, sizeof copyPresent) && copyPresent == 1)
        fCopyPresent = setProperty(NVRM_COPY_PRESENT_PROPERTY, kOSBooleanTrue);
    if (fInternal) publishBacklight();   // before super::start(): IOFramebuffer::open looks for "backlight"
    publishDdcBus();
    if (fDdcOn) publishDdcBrightness();
    if (!super::start(provider)) {
        finishBootConsole();
        if (fDdcBrightness) { fDdcBrightness->detach(this); OSSafeReleaseNULL(fDdcBrightness); }
        if (fDdcBrightnessCall) { thread_call_free(fDdcBrightnessCall); fDdcBrightnessCall = nullptr; }
        if (fDdcProbeCall) { thread_call_free(fDdcProbeCall); fDdcProbeCall = nullptr; }
        if (fDdcCheckCall) { thread_call_free(fDdcCheckCall); fDdcCheckCall = nullptr; }
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        {
            NVRMDisplayGate gate;
            if (gate.valid() && fOwnsHead) { gHeadsTaken &= ~(1u << fHead); fOwnsHead = false; }
        }
        fRuntimeDemand.release();
        FBLOG("super::start failed after kapiInit succeeded"); return false;
    }
    if (fBacklight) publishDiskBacklight(fBacklight);
    if (fCopyPresent) {
        fCopyPresentCall = nvrmfbCall(copyPresentFire, this);
        if (nvrmCopyGpuProvider(provider)) setProperty(NVRM_COPY_PRESENT_VRAM_PROPERTY, kOSBooleanTrue);
    }
    fSleepTap = addFramebufferNotification(&NVRMNVDAFramebuffer::sleepTap, this, nullptr);
    if (!fSleepTap) FBLOG("sleep/wake notification tap not registered - a wake after dark wakes may leave the accelerator off");
    fVblTimer = nvrmfbCall(vblFire, this);
    if (fVblTimer) { uint64_t d; clock_interval_to_deadline(16667, kMicrosecondScale, &d); scheduleCall(fVblTimer, d); }
    FBLOG("vbl timer %s", fVblTimer ? "armed (fallback)" : "ALLOCATE FAILED");
    fHwVblCall = nvrmfbCall(hwVblDeliver, this);
    UInt32 hwvblArg = 1; PE_parse_boot_argn("nvhwvbl", &hwvblArg, sizeof hwvblArg);
    fHwVblWanted = hwvblArg && fHwVblCall && fKms && fDev && fKms->registerVblankIntrCallback && fHead < 8;
    FBLOG("hw vblank on head %u: %s", fHead, !hwvblArg ? "OFF (boot-arg nvhwvbl=0) - the timer is the VBL"
                                       : fHwVblWanted ? "deferred until NVKMS latches a flip on this head" : "not available - the timer stays the VBL");
    fReflip = nvrmfbCall(reflipFire, this);
    fPrezeroLock = IOLockAlloc();
    fPrezeroCall = nvrmfbCall(prezeroFire, this);
    fGpuWake = nvrmfbCall(gpuWakeFire, this);
    FBLOG("reflip keep-alive NOT armed: enableController's modeset owns the head, no boot-time re-syncs");
    fBars = nvrmfbCall(barsFire, this);
    uint32_t hudGate = 0;
    if (fBars && PE_parse_boot_argn("nvhud", &hudGate, sizeof hudGate) && hudGate) {
        uint64_t d; clock_interval_to_deadline(45, kSecondScale, &d);
        scheduleCall(fBars, d);
        FBLOG("PROBE GRID + HUD ARMED (boot-arg nvhud=1): fires at t+45 s");
    } else {
        FBLOG("probe grid + HUD OFF -- macOS only (add nvhud=1 to boot-args to show them)");
    }
    fHeadProbe = nvrmfbCall(headProbeFire, this);
    FBLOG("head probe retired (answered: we own head %u)", fHead);
    uint32_t sampleGate = 0;
    if (PE_parse_boot_argn("nvfbsample", &sampleGate, sizeof sampleGate) && sampleGate) {
        fSampler = nvrmfbCall(sampleFire, this);
        if (fSampler) { uint64_t deadline; clock_interval_to_deadline(10, kSecondScale, &deadline); scheduleCall(fSampler, deadline); }
        FBLOG("pixel sampler ARMED (boot-arg nvfbsample=1): every 10 s");
    } else {
        FBLOG("pixel sampler OFF -- add nvfbsample=1 to boot-args to arm it");
    }
    registerPowerDriver(this, kFBPowerStates, 2);
    if (fIndex < sizeof gFBs / sizeof gFBs[0]) {
        NVRMDisplayGate gate;
        retain();
        if (gFBs[fIndex]) gFBs[fIndex]->release();
        gFBs[fIndex] = this;
        if (gSurroundMask && fIndex < 4 && (gSurroundMask & (1u << fIndex))) {
            gSurroundRecheck = true;
            hotplugKick();
        }
    }
    FBLOG("registerPowerDriver(2 states) done");
    FBLOG("started on %s", provider->getName());
    fbGuardCleared("the framebuffer has its scanout memory and a display mode");
    if (fStandby || fHotplugBorn) {
        __atomic_store_n(&fHotplugStarted, true, __ATOMIC_RELEASE);
        if (fStandby) {
            FBLOG("fb%u: published as an offline boot framebuffer", fIndex);
            hotplugKick();
        } else {
            notifyConnectionChanged(100);
        }
    }
    return true;
}
void NVRMNVDAFramebuffer::scheduleCall(thread_call_t call, uint64_t deadline, bool hwVblTrace,
                                       UInt64 hwVblTraceTick, UInt64 hwVblTraceCount)
{
    if (!call || !fFlipCacheLock) return;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    if (!fStopping) {
        if (hwVblTrace) {
            fHwVblTraceTick = hwVblTraceTick;
            fHwVblTracePendingCount = hwVblTraceCount;
            fHwVblTracePending = true;
        }
        retain();
        const bool cursor = call == fCursorCall;
        if (cursor) OSAddAtomic(1, &fCursorOutstanding);
        const bool alreadyQueued = deadline ? thread_call_enter_delayed(call, deadline) : thread_call_enter(call);
        if (alreadyQueued) {
            if (cursor) OSAddAtomic(-1, &fCursorOutstanding);
            release();
        }
    }
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
}
void NVRMNVDAFramebuffer::stop(IOService *provider)
{
    finishBootConsole();
    if (fAudioReady) { fAudioReady->remove(); fAudioReady = nullptr; }
    if (fCodecReady) { fCodecReady->remove(); fCodecReady = nullptr; }
    if (fFlipCacheLock) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
        fStopping = 1;
        IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    }
    // No new primary transaction may start after fStopping. Wait for the
    // accepted one before removing completion callbacks or other head state.
    // Drop both guards before draining workers that can enter this same head.
    {
        NVRMDisplayGate gate;
        if (gate.valid()) {
            NVRMHeadGate primary(startLock(), primaryGate(), true);
            fCopyQueued = nullptr;
            if (primary.valid() && fCopyPresent &&
                rmGpuReady() && (!fSubmissionSeen || waitFlipDone(0))) {
                for (auto &slot : fCopyScanout) {
                    // This head may still be scanning the accepted front after IOService stops.
                    if (slot.surface != fFrontSurf && !slot.quarantinedSource) teardownCopyScanout(slot);
                }
            }
        }
    }
    if (gSurroundMask && fIndex < 4 && (gSurroundMask & (1u << fIndex))) surroundCheck();
    if (fHwVblCb && fKms && fDev) {
        fKms->unregisterVblankIntrCallback(fDev, fHead, fHwVblCb); fHwVblCb = nullptr;
    }
    if (fIndex < sizeof gFBs / sizeof gFBs[0]) {
        IORecursiveLock *sl = startLock();
        if (sl) IORecursiveLockLock(sl);
        bool mine = gFBs[fIndex] == this;
        if (mine) gFBs[fIndex] = nullptr;
        if (sl) IORecursiveLockUnlock(sl);
        if (mine) release();
    }
    // thread_call_cancel_wait is not exported to kexts. Cancel the queued ONCE invocation, then wait for
    // all accepted cursor work to leave the callback body. Hold no display/state lock while waiting.
    if (fCursorCall) {
        if (thread_call_cancel(fCursorCall)) {
            OSAddAtomic(-1, &fCursorOutstanding);
            release();
        }
        while (OSAddAtomic(0, &fCursorOutstanding)) IOSleep(1);
        thread_call_free(fCursorCall);
        fCursorCall = nullptr;
    }
    bool prezeroDrained = prezeroDrain(true);
    thread_call_t *calls[] = {&fCopyPresentCall, &fHwVblCall, &fReflip, &fGpuWake, &fBars, &fVblTimer, &fSampler, &fHeadProbe, &fConnectNotify, &fAudioCall, &fDdcBrightnessCall, &fDdcProbeCall, &fDdcCheckCall, &fPrezeroCall};
    for (unsigned i = 0; i < sizeof calls / sizeof calls[0]; ++i) {
        thread_call_t call = *calls[i];
        if (!call) continue;
        if (thread_call_cancel(call)) release();
        while (!thread_call_free(call)) {
            if (thread_call_cancel(call)) release();
            IOSleep(1);
        }
        *calls[i] = nullptr;
    }
    if (!prezeroDrained) {
        prezeroDrained = prezeroDrain(false);
        if (!prezeroDrained) FBLOG("prezero: drain still pending after stop worker teardown");
    }
    // vblFire retries a refused registration; one that passed its stopping check before fStopping was set can register
    // after the unregister above. The timer is drained now, so a callback registered that way is removed here.
    if (fHwVblCb && fKms && fDev) {
        fKms->unregisterVblankIntrCallback(fDev, fHead, fHwVblCb); fHwVblCb = nullptr;
    }
    if (fDdcBrightness) {
        fDdcBrightness->cancelProbe();
        fDdcBrightness->detach(this);
        OSSafeReleaseNULL(fDdcBrightness);
    }
    if (fDdcBrightnessGate) {
        if (IOWorkLoop *loop = getWorkLoop()) loop->removeEventSource(fDdcBrightnessGate);
        OSSafeReleaseNULL(fDdcBrightnessGate);
    }
    if (fBacklight) {
        clearDiskBacklight(fBacklight);
        fBacklight->detach(this);
        OSSafeReleaseNULL(fBacklight);
    }
    if (fGamma) { IOFree(fGamma, sizeof *fGamma); fGamma = nullptr; fGammaOn = false; }
    if (fWakeGate) { if (IOWorkLoop *wl = getWorkLoop()) wl->removeEventSource(fWakeGate); OSSafeReleaseNULL(fWakeGate); }
    if (fSleepTap) { fSleepTap->remove(); fSleepTap = nullptr; }
    super::stop(provider);
    fRuntimeDemand.release();
}

// The internal panel's brightness control, when NVKMS registered a backlight for it (needs the NBCI _DSM).
void NVRMNVDAFramebuffer::publishBacklight()
{
    IOService *rm = getProvider();
    while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
    const OSSymbol *fn = OSSymbol::withCString("NVRMBacklight");
    NvU32 level = 0;
    IOReturn r = (rm && fn) ? rm->callPlatformFunction(fn, false, &level, NULL, NULL, NULL) : kIOReturnNotFound;
    OSSafeReleaseNULL(fn);
    NVRMEdpBacklightRequest aux = {};
    UInt32 enabled = 0;
    if (r != kIOReturnSuccess && rm && fDisplay &&
        PE_parse_boot_argn("nvfbedpbl", &enabled, sizeof enabled) && (enabled == 1 || enabled == 2)) {
        const OSSymbol *auxFn = OSSymbol::withCStringNoCopy(NVRM_EDP_BACKLIGHT_FN);
        if (auxFn) {
            aux.gpuId = fGpuId;
            aux.displayId = (unsigned)fDisplay;
            r = rm->callPlatformFunction(auxFn, false, &aux, nullptr, nullptr, nullptr);
            auxFn->release();
            if (r == kIOReturnSuccess) level = aux.percent;
        }
    }
    if (r != kIOReturnSuccess) { FBLOG("fb%u: internal panel, but no backlight control (0x%x)", fIndex, r); return; }
    fBacklight = NVRMBacklightHandler::withRM(rm, level, aux.displayId ? &aux : nullptr);
    if (!fBacklight) { FBLOG("fb%u: backlight handler allocation failed", fIndex); return; }
    fBacklight->setName("backlight");
    if (!fBacklight->attach(this)) { OSSafeReleaseNULL(fBacklight); FBLOG("fb%u: backlight handler attach failed", fIndex); return; }
    fBacklight->registerService(kIOServiceSynchronous);
    FBLOG("fb%u: panel backlight at %u%% -- brightness keys and slider through AppleBacklightDisplay", fIndex, (unsigned)level);
}

// AppleBacklightDisplay::probe takes only an LCD connection. IODisplay itself never asks: NVRMFB answers
// kConnectionSupportsAppleSense with unsupported, so the display's identity still comes from the EDID.
IOReturn NVRMNVDAFramebuffer::getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType)
{
    if (connectIndex != 0 || !fInternal || !fBacklight) return kIOReturnUnsupported;
    if (senseType) *senseType = 0;
    if (primary) *primary = 0;
    if (extended) *extended = 0;
    if (displayType) *displayType = kGenericLCD;
    return kIOReturnSuccess;
}

void NVRMNVDAFramebuffer::free()
{
    // cursorInit runs before super::start; an unsuccessful start can go straight to free without stop.
    if (fCursorCall && thread_call_free(fCursorCall)) fCursorCall = nullptr;
    if (fConnectNotify && thread_call_free(fConnectNotify)) fConnectNotify = nullptr;
    if (fPrezeroCall && thread_call_free(fPrezeroCall)) fPrezeroCall = nullptr;
    if (fPrezeroLock) { IOLockFree(fPrezeroLock); fPrezeroLock = nullptr; }
    if (fFlipCacheLock) { IOSimpleLockFree(fFlipCacheLock); fFlipCacheLock = nullptr; }
    if (fCurStateLock) { IOSimpleLockFree(fCurStateLock); fCurStateLock = nullptr; }
    if (fDdcSinkLock) { IORecursiveLockFree(fDdcSinkLock); fDdcSinkLock = nullptr; }
    fConsKva = nullptr; OSSafeReleaseNULL(fConsMap); OSSafeReleaseNULL(fConsMem);
    OSSafeReleaseNULL(fRotationPublishedSizes);
    if (fRotationAttributesLock) { IOLockFree(fRotationAttributesLock); fRotationAttributesLock = nullptr; }
    super::free();
}

IOReturn NVRMNVDAFramebuffer::enableController()
{
    FBLOG("enableController");
    if (fDdcBrightness && !fDdcBrightnessGate) {
        if (IOWorkLoop *loop = getWorkLoop()) {
            IOCommandGate *gate = IOCommandGate::commandGate(this);
            if (gate && loop->addEventSource(gate) == kIOReturnSuccess) {
                fDdcBrightnessGate = gate;
                // An early display match may have queued a probe before this gate was ready.
                scheduleDdcProbe(kNVRMDdcProbeFirstDelayMs);
            } else {
                OSSafeReleaseNULL(gate);
            }
        }
    }
    fEnableAbs = mach_absolute_time();
    if (fDpyLost) return kIOReturnSuccess;
    const bool ok = applyMode();
    // IOFramebuffer marks the controller dead if this open fails. Keep it
    // available so WindowServer can retry the mode while fModeSet is false.
    if (!ok) FBLOG("fb%u: the boot mode set failed -- opening anyway so WindowServer can set a mode", fIndex);
    if (ok) refreshDisplayAudioProperties();
    // A display that appeared after boot: tell the framework, through the connect handler it registered (fConnect),
    // that this connection is new. It has to happen after the mode set -- WindowServer re-probes a framebuffer that
    // has a mode, and firing it earlier leaves the display undetected -- so it is a delayed call.
    if (ok && fHotplugBorn && !fConnectFired) {
        notifyConnectionChanged(1500);
        FBLOG("fb%u: connect interrupt scheduled (1.5 s after the mode set)", fIndex);
    }
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::configureDisplayIdentity(IOService *provider)
{
    // Different heads must round-trip through different IOService paths.
    char location[9];
    snprintf(location, sizeof location, "%x", fIndex);
    provider->setLocation(location, gIOServicePlane);
}
bool NVRMNVDAFramebuffer::configureControllerIdentity(IOService *provider)
{
    int requested = getProperty("NVRMIndependentControllers") == kOSBooleanTrue ? 1 : 0;
    PE_parse_boot_argn("nvfbcontrollers", &requested, sizeof requested);
    // A secondary framebuffer created after boot cannot join the controller
    // that IOGraphics already opened. Give it a new controller from its first
    // publication while keeping its original accelerator slot.
    const bool independent = (fHotplugBorn && fIndex != 0) ||
                             (!fStandby && fRotationEnabled && requested == 1);
    // Keep head zero's existing group for the optional NMIntelFB panel. Other
    // NVIDIA heads get their own group before IOFramebuffer caches a controller.
    const unsigned long long group = independent && fIndex != 0
        ? provider->getRegistryEntryID() : NVRM_LEGACY_CONTROLLER_ID;
    const unsigned local = independent ? 0 : fIndex;
    if (!group || !setProperty(NVRM_DISPLAY_INDEX_KEY, (unsigned long long)fIndex, 32) ||
        !setProperty("IOFBDependentID", group, 64) ||
        !setProperty("IOFBDependentIndex", (unsigned long long)local, 32)) return false;
    setProperty("NVRMIndependentControllers", independent ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("NVRMDisplayIdentityVersion", (unsigned long long)NVRM_DISPLAY_IDENTITY_VERSION, 32);
    FBLOG("fb%u: controller group 0x%llx local index %u, driver slot %u (independent %u)",
          fIndex, group, local, fIndex, (unsigned)independent);
    return true;
}
void NVRMNVDAFramebuffer::configureRotation()
{
    OSObject *configured = getProperty("NVRMRotationEnabled");
    int enabled = configured ? (configured == kOSBooleanTrue ? 1 : 0) : 1;
    PE_parse_boot_argn("nvrmrotation", &enabled, sizeof enabled);
    fRotationEnabled = nvrmRotationSupportedKernel(version_major) && enabled == 1;
    setProperty("NVRMRotationEnabled", fRotationEnabled ? kOSBooleanTrue : kOSBooleanFalse);
    if (!fRotationEnabled) return;
    UInt32 probes = kIOFBUserRequestProbe;
    if (OSNumber *old = OSDynamicCast(OSNumber, getProperty(kIOFBProbeOptionsKey))) probes |= old->unsigned32BitValue();
    setProperty(kIOFBProbeOptionsKey, (unsigned long long)(probes | kNVRMSetTransform), 32);
    setProperty("NVRMRotationImplementationVersion", (unsigned long long)NM_ROTATION_IMPLEMENTATION_VERSION, 32);
    setProperty("NVRMRotationPath", "CoreDisplay GPU rotation");
}
bool NVRMNVDAFramebuffer::setProperty(const OSSymbol *key, OSObject *value)
{
    const bool accepted = IOFramebuffer::setProperty(key, value);
    if (accepted && fHotplugBorn && key &&
        (key->isEqualTo("IOAccelIndex") || key->isEqualTo("IOAccelTypes"))) {
        notifyConnectionChanged(100);
    }
    if (accepted && fRotationEnabled && key && key->isEqualTo("IOFBTransform")) {
        OSNumber *number = OSDynamicCast(OSNumber, value);
        const UInt32 raw = number ? number->unsigned32BitValue() : 0;
        const UInt32 transform = (raw & kIOScaleRotateFlags) | ((raw & 0xf) << 4);
        if (transform != fTransform) { fTransform = transform; fNDT = 0; }
        publishRotatedSizes();
    }
    return accepted;
}
IOReturn NVRMNVDAFramebuffer::requestProbe(IOOptionBits options)
{
    if (!fRotationEnabled || !(options & kNVRMSetTransform)) return super::requestProbe(options);
    if (surroundActive() || fHidden) return kIOReturnUnsupported;
    uint32_t normalized = 0;
    if (!nvrmRotationNormalizeProbe(options, &normalized)) return kIOReturnBadArgument;
    if (OSAddAtomic(0, &fStopping)) return kIOReturnNotReady;
    if (normalized >> kNVRMTransformShift) {
        bool ready = false;
        OSDictionary *matching = serviceMatching("IOGraphicsAccelerator2");
        OSIterator *iter = matching ? getMatchingServices(matching) : nullptr;
        if (matching) matching->release();
        if (iter) {
            while (IOService *service = OSDynamicCast(IOService, iter->getNextObject())) {
                OSNumber *protocol = OSDynamicCast(OSNumber, service->getProperty("NVAccelNativeRotationProtocol"));
                if (service->getProvider() == pciNub() && protocol &&
                    protocol->unsigned32BitValue() == NM_NATIVE_ROTATION_PROTOCOL) ready = true;
            }
            iter->release();
        }
        if (!ready) return kIOReturnNotReady;
    }
    if (!OSCompareAndSwap(0, 1, &fRotationRequesting)) return kIOReturnBusy;
    // IOGraphics reconnects dependent heads here. Never hold the display gate.
    const IOReturn result = super::requestProbe(normalized);
    __atomic_store_n(&fRotationRequesting, 0, __ATOMIC_RELEASE);
    FBLOG("fb%u CoreDisplay rotation request %u degrees: result 0x%x", fIndex,
          nvrmRotationDegrees(normalized >> kNVRMTransformShift), result);
    return result;
}
void NVRMNVDAFramebuffer::publishCursorGeometry(const IODetailedTimingInformationV2 *d)
{
    if (!fCurStateLock) return;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
    fCurRasterW = fW; fCurRasterH = fH;
    fCurMapTransform = fCurTransform;
    const bool swap = (fCurTransform & kIOScaleSwapAxes) != 0;
    fCurDesktopW = d && d->horizontalScaled ? d->horizontalScaled : (swap ? fH : fW);
    fCurDesktopH = d && d->verticalScaled ? d->verticalScaled : (swap ? fW : fH);
    IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
}
IOReturn NVRMNVDAFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth)
{
    if (fStandby) return kIOReturnOffline;
    FBLOG("fb%u setDisplayMode 0x%x depth %d (current 0x%x)", fIndex, (unsigned)mode, (int)depth, (unsigned)fCurId);
    if (depth < 0 || depth > maxDepth()) return kIOReturnUnsupportedMode;
    if (mode != fCurId && fConsoleCopied) finishBootConsole();
    if (surroundActive() || fHidden)
        return inSurroundMode(mode) && applyMode() ? kIOReturnSuccess : kIOReturnUnsupportedMode;
    IOReturn result;
    if (mode == kModeId) {
        result = fCurId == kModeId && depth == fModeDepth
            ? (applyMode() ? kIOReturnSuccess : kIOReturnError)
            : switchMode(kModeId, fBootMode, fBootW, fBootH, 0, false, false, depth);
        if (result == kIOReturnSuccess) nvu_zero(&fCurDT, sizeof fCurDT);
    } else {
        int i = dtIndex(mode);
        if (i < 0) return kIOReturnUnsupportedMode;
        if (mode == fCurId && depth == fModeDepth && dtIsCurrent(fDT[i])) {
            result = fModeSet ? kIOReturnSuccess : (applyMode() ? kIOReturnSuccess : kIOReturnError);
        } else {
            struct NvKmsKapiDisplayMode m = {};
            if (!edidModeFor(&fDT[i], &m)) dtToKapi(&fDT[i], &m);
            NvU32 w = 0, h = 0; dtSurfaceSize(&fDT[i], &w, &h);
            const IODetailedTimingInformationV2 dt = fDT[i];
            result = switchMode(mode, m, w, h, dt.scalerFlags & kIOScaleRotateFlags, dt.dynamicRange == kIODynamicRangeHDR10, false, depth);
            if (result == kIOReturnSuccess) {
                fCurDT = dt;
                publishCursorGeometry(&dt);
            }
        }
    }
    if (result == kIOReturnSuccess) refreshDisplayAudioProperties();
    return result;
}
void NVRMNVDAFramebuffer::publishStartupTiming()
{
    if (!fRotationEnabled) return;
    IOTimingInformation ti; nvu_zero(&ti, sizeof ti);
    if (getTimingInfoForDisplayMode(fCurId, &ti) != kIOReturnSuccess || !(ti.flags & kIODetailedTimingValid)) return;
    OSData *d = OSData::withBytes(&ti, sizeof ti);
    if (d) { setProperty("startup-timing", d); d->release(); }   // kIOFBStartupTimingPrefsKey
}
IOReturn NVRMNVDAFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
    if (mode) *mode = fCurId;
    if (depth) *depth = fModeDepth;
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::publishRotatedSizes(bool force)
{
    NVRMRotationAttributesGuard guard(fRotationAttributesLock);
    if (!guard.valid() || !fRotationEnabled || OSAddAtomic(0, &fStopping)) return;
    IORegistryEntry *disp = nullptr;
    if (OSIterator *it = getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject()) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
            if (e && e->metaCast("IODisplayConnect")) {
                disp = e->copyChildEntry(gIOServicePlane); // retained result
                break;
            }
        }
        it->release();
    }
    if (!disp) { if (force) FBLOG("fb%u: no display nub to offer the rotated sizes to", fIndex); return; }
    NVRMCallReference displayReference(disp);
    OSObject *ao = disp->copyProperty("IODisplayAttributes");
    OSDictionary *attrs = OSDynamicCast(OSDictionary, ao);
    if (!attrs) {
        if (ao) ao->release();
        if (force) FBLOG("fb%u: the display nub has no attributes from WindowServer yet", fIndex);
        return;
    }
    const bool want = (fTransform & kIOScaleRotateFlags) && fBootW && fBootH;
    OSObject *existing = attrs->getObject("scale-resolutions");
    // Display overrides belong to the user/WindowServer. Only replace or remove
    // an array this instance published; never erase a pre-existing scale list.
    if ((existing && existing != fRotationPublishedSizes) ||
        (!want && !existing) || (want && existing && !force)) { attrs->release(); return; }
    OSDictionary *d = OSDictionary::withDictionary(attrs);
    attrs->release();
    if (!d) return;
    OSArray *published = nullptr;
    if (!want) d->removeObject("scale-resolutions");
    else {
        OSArray *a = OSArray::withCapacity(2);
        if (!a) { d->release(); return; }
        const NvU32 sizes[2][2] = { { fBootW, fBootH }, { fRasterW, fRasterH } };
        for (unsigned i = 0; i < 2; i++) {
            if (!sizes[i][0] || !sizes[i][1] || (i && sizes[i][0] == sizes[0][0] && sizes[i][1] == sizes[0][1])) continue;
            const UInt32 e[5] = { OSSwapHostToBigInt32(sizes[i][0]), OSSwapHostToBigInt32(sizes[i][1]), OSSwapHostToBigInt32(0x3),
                                  0, OSSwapHostToBigInt32(kDisplayModeValidForMirroringFlag) };
            OSData *od = OSData::withBytes(e, sizeof e);
            if (od) { a->setObject(od); od->release(); }
        }
        if (!a->getCount() || !d->setObject("scale-resolutions", a)) { a->release(); d->release(); return; }
        published = a;
    }
    if (disp->setProperty("IODisplayAttributes", d)) {
        OSSafeReleaseNULL(fRotationPublishedSizes);
        fRotationPublishedSizes = published;
    } else if (published) published->release();
    d->release();
    if (want) FBLOG("fb%u: scale-resolutions %ux%u%s offered to macOS for the rotated layout (transform 0x%x)", fIndex, fBootW, fBootH,
                    (fRasterW != fBootW || fRasterH != fBootH) ? " and the current raster" : "", (unsigned)fTransform);
    else FBLOG("fb%u: scale-resolutions withdrawn (transform 0x%x)", fIndex, (unsigned)fTransform);
}
bool NVRMNVDAFramebuffer::dtIsCurrent(const IODetailedTimingInformationV2 &d) const
{
    NvU32 w = 0, h = 0; dtSurfaceSize(&d, &w, &h);
    const auto &k = fMode.timings;
    const bool swap = (fCurTransform & kIOScaleSwapAxes) != 0;
    const NvU32 dw = d.horizontalScaled ? d.horizontalScaled : (swap ? fRasterH : fRasterW);
    const NvU32 dh = d.verticalScaled ? d.verticalScaled : (swap ? fRasterW : fRasterH);
    const NvU32 cw = fCurDT.horizontalScaled ? fCurDT.horizontalScaled : (swap ? fRasterH : fRasterW);
    const NvU32 ch = fCurDT.verticalScaled ? fCurDT.verticalScaled : (swap ? fRasterW : fRasterH);
    return fModeSet && w == fW && h == fH && d.horizontalActive == fRasterW && d.verticalActive == fRasterH
        && (d.scalerFlags & kIOScaleRotateFlags) == fCurTransform && dw == cw && dh == ch
        && d.pixelClock == k.pixelClockHz && d.horizontalActive + d.horizontalBlanking == k.hTotal
        && d.verticalActive + d.verticalBlanking == k.vTotal
        && d.horizontalActive + d.horizontalSyncOffset == k.hSyncStart
        && d.horizontalActive + d.horizontalSyncOffset + d.horizontalSyncPulseWidth == k.hSyncEnd
        && d.verticalActive + d.verticalSyncOffset == k.vSyncStart
        && d.verticalActive + d.verticalSyncOffset + d.verticalSyncPulseWidth == k.vSyncEnd
        && !!(d.horizontalSyncConfig & 1) == !!k.flags.hSyncPos
        && !!(d.verticalSyncConfig & 1) == !!k.flags.vSyncPos
        && (d.dynamicRange == kIODynamicRangeHDR10) == fHdrActive;
}
void NVRMNVDAFramebuffer::dtSurfaceSize(const IODetailedTimingInformationV2 *d, NvU32 *w, NvU32 *h) const
{
    // CoreDisplay produces the physical raster on the native rotation path.
    // Other macOS versions retain the original hardware-scaled desktop path.
    *w = !fRotationEnabled && d->horizontalScaled ? d->horizontalScaled : d->horizontalActive;
    *h = !fRotationEnabled && d->verticalScaled ? d->verticalScaled : d->verticalActive;
}
static void dtRasterTurned(const IODetailedTimingInformationV2 *d, NvU32 *w, NvU32 *h)
{
    const bool swap = (d->scalerFlags & kIOScaleSwapAxes) != 0;
    *w = swap ? d->verticalActive : d->horizontalActive; *h = swap ? d->horizontalActive : d->verticalActive;
}
bool NVRMNVDAFramebuffer::dtIsBootRaster(const IODetailedTimingInformationV2 &d) const
{
    if (d.horizontalScaled || d.verticalScaled || d.horizontalActive != fBootW || d.verticalActive != fBootH) return false;
    const UInt64 tot = (UInt64)(d.horizontalActive + d.horizontalBlanking) * (d.verticalActive + d.verticalBlanking);
    return tot && (NvU32)((d.pixelClock + tot / 2) / tot) == (fBootMode.timings.refreshRate + 500) / 1000;
}
void NVRMNVDAFramebuffer::dtToKapi(const IODetailedTimingInformationV2 *d, struct NvKmsKapiDisplayMode *m)
{
    nvu_zero(m, sizeof *m);
    struct NvKmsKapiDisplayModeTimings &k = m->timings;
    k.pixelClockHz = (NvU32)d->pixelClock;
    k.hVisible = d->horizontalActive; k.hSyncStart = d->horizontalActive + d->horizontalSyncOffset;
    k.hSyncEnd = k.hSyncStart + d->horizontalSyncPulseWidth; k.hTotal = d->horizontalActive + d->horizontalBlanking;
    k.vVisible = d->verticalActive; k.vSyncStart = d->verticalActive + d->verticalSyncOffset;
    k.vSyncEnd = k.vSyncStart + d->verticalSyncPulseWidth; k.vTotal = d->verticalActive + d->verticalBlanking;
    const NvU64 tot = (NvU64)k.hTotal * k.vTotal;
    k.refreshRate = tot ? (NvU32)((d->pixelClock * 1000ull + tot / 2) / tot) : 0;
    k.flags.hSyncPos = (d->horizontalSyncConfig & 1) ? 1 : 0; k.flags.hSyncNeg = k.flags.hSyncPos ? 0 : 1;
    k.flags.vSyncPos = (d->verticalSyncConfig & 1) ? 1 : 0;   k.flags.vSyncNeg = k.flags.vSyncPos ? 0 : 1;
}
bool NVRMNVDAFramebuffer::edidModeFor(const IODetailedTimingInformationV2 *d, struct NvKmsKapiDisplayMode *out)
{
    if (!fKms || !fDev || !fDisplay || !d->pixelClock) return false;
    const NvU32 ht = d->horizontalActive + d->horizontalBlanking, vt = d->verticalActive + d->verticalBlanking;
    for (NvU32 i = 0; i < 256; i++) {
        struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
        int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &pref);
        if (r < 0) break;
        if (r == 0 || !valid) continue;
        const struct NvKmsKapiDisplayModeTimings &k = m.timings;
        if (k.hVisible != d->horizontalActive || k.vVisible != d->verticalActive || k.hTotal != ht || k.vTotal != vt) continue;
        const NvU64 pc = k.pixelClockHz, want = d->pixelClock, diff = pc > want ? pc - want : want - pc;
        if (diff * 500 > want) continue;
        if (fDviModeValidation && !fKms->validateDisplayMode(fDev, fDisplay, &m)) continue;
        *out = m; fEdidHits++;
        return true;
    }
    return false;
}
// The scanout allocation, and the scaler and raster ceilings that gate which modes reach the user, have to cover the
// LARGEST raster this panel can drive -- a HiDPI desktop is backed by a surface the full size of the raster it sits on,
// and an unscaled native raster is scanned out of a surface its own size. Sizing those from the boot raster (the old
// 2x-boot, capped at 3840x2160 / 7680 wide) stranded every panel whose native raster was wider or taller than twice the
// mode the firmware happened to light: a 32:9 ultrawide (5120x1440, 7680x2160) that booted at 1920x1080 or 2560x1440 was
// capped at 3840 wide and offered only 16:9 rasters, and 5K/6K panels lost their native height. The ceilings now follow
// the panel's own NVKMS-validated mode list, bounded by the 8K scanout limit; the boot raster is the floor, and the
// 2x-boot heuristic is kept only as a fallback when the mode list reports nothing (so a panel with an unreadable mode
// list still gets one scaled step up). A size NVRAM/BAR cannot satisfy is retried smaller by the allocation loop.
void NVRMNVDAFramebuffer::computeScanoutCaps(NvU32 pitchAlign)
{
    NvU32 pmw = 0, pmh = 0;
    if (fKms && fDev && fDisplay) {
        for (NvU32 i = 0; i < 256; i++) {
            struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
            int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &pref);
            if (r < 0) break;
            if (r == 0 || !valid) continue;
            const struct NvKmsKapiDisplayModeTimings &k = m.timings;
            if (k.flags.interlaced || k.flags.doubleScan || !k.pixelClockHz) continue;
            if (k.hVisible > pmw) pmw = k.hVisible;
            if (k.vVisible > pmh) pmh = k.vVisible;
        }
    }
    NvU32 mw = pmw ? pmw : fW * 2;   // the panel's widest validated raster, or one step up when the list is empty
    NvU32 mh = pmh ? pmh : fH * 2;
    if (mw < fW) mw = fW;
    if (mh < fH) mh = fH;
    if (mw > 7680) mw = 7680;        // Blackwell/Ada scanout ceiling; above this NVKMS validates nothing anyway
    if (mh > 4320) mh = 4320;
    fScalerMaxW = mw; fScalerMaxH = mh; fRasterMaxW = mw; fPanelW = mw; fPanelH = mh;
    // nvfbhidpi=1 (opt-in, 2.0.5): HiDPI "looks like" modes are backed by a desktop up to twice the panel's raster
    // (2560x1600 panel, looks like 1440x900 -> 2880x1800 desktop) that NVKMS scales down to the raster, the way NVIDIA's
    // driver separates ViewportIn from ViewportOut. Capped at the largest raster, every such desktop was refused as
    // "larger than the scanout allocation" and custom HiDPI modes reverted (GH #221). It reserves more video memory for
    // scanout, so it stays opt-in until owners of HiDPI panels report it; a reserve that cannot be allocated falls back
    // to the boot size below.
    { uint32_t hidpi = 0;
      if (PE_parse_boot_argn("nvfbhidpi", &hidpi, sizeof hidpi) && hidpi) {
          fScalerMaxW = mw * 2 > 7680 ? 7680 : mw * 2;
          fScalerMaxH = mh * 2 > 4320 ? 4320 : mh * 2;
          FBLOG("nvfbhidpi: scaled desktops up to %ux%u on a %ux%u raster", fScalerMaxW, fScalerMaxH, mw, mh);
      } }
    const NvU64 mp_ = ((NvU64)fScalerMaxW * 4 + pitchAlign - 1) & ~((NvU64)pitchAlign - 1);
    fAllocSize = (mp_ * fScalerMaxH + 0xffff) & ~0xffffull;
    if (gSurroundMask && __builtin_popcount(gSurroundMask) >= 2 &&
        fIndex == (unsigned)__builtin_ctz(gSurroundMask)) {
        const NvU64 groupedPitch = (7680ull * 4 + pitchAlign - 1) & ~((NvU64)pitchAlign - 1);
        const NvU64 groupedBytes = (groupedPitch * fScalerMaxH + 0xffff) & ~0xffffull;
        if (groupedBytes > fAllocSize) fAllocSize = groupedBytes;
    }
    fModesAllocSize = fAllocSize > fSize ? fAllocSize : fSize;
    fAllocSize = nvrmfb_scanout_reserve_for(fAllocSize, fSize, pitchAlign, fBarLen, gNDpy > 0 ? (unsigned)gNDpy : 1u);
}
// Users on HDMI and DisplayPort (RTX 3050/3060/4060, 144-240 Hz panels) saw only 60 Hz: macOS's EDID parse handed
// validateDetailedTiming nothing above 60 Hz for those panels, while NVKMS parses the same EDID (CTA-861 and DisplayID
// blocks, link limits) into its own validated mode list. Every refresh rate NVKMS validated for a raster macOS already
// lists, and that macOS did not offer, is added here: unscaled (macOS builds the scaled
// HiDPI desktops on top of them itself). The timings are NVKMS's exactly, so setDisplayMode commits a mode NVKMS itself validated.
// IDs are 0x10000 | NVKMS mode index << 8 | copy (0 = unscaled): below Apple's reserved 0x80000000 range and stable
// across repeated setDetailedTimings calls for the same display.
unsigned NVRMNVDAFramebuffer::addKmsRefreshModes(unsigned n)
{
    if (!fKms || !fDev || !fDisplay) return n;
    const unsigned cap = sizeof fDT / sizeof fDT[0], fromMac = n;
    // Publish a desktop timing for the boot raster too; the basic boot mode
    // alone is not a desktop-capable detailed timing.
    unsigned added = 0;
    bool canDerive = false;
    for (NvU32 i = 0; i < 256 && n < cap; i++) {
        struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
        int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &pref);
        if (r < 0) break;
        const struct NvKmsKapiDisplayModeTimings &k = m.timings;
        const NvU64 tot = (NvU64)k.hTotal * k.vTotal;
        const NvU32 hz = tot ? (NvU32)((k.pixelClockHz + tot / 2) / tot) : 0;
        // The first pass (before macOS proposes anything) lists every mode NVKMS enumerated and what became of it, so
        // a report with one refresh rate shows whether the panel's EDID offered another or NVKMS dropped it.
        if (!fromMac && !fKmsModesLogged)
            FBLOG("fb%u NVKMS mode %u: %ux%u @%u Hz pclk %u valid %u preferred %u%s%s", fIndex, i, k.hVisible, k.vVisible, hz,
                  k.pixelClockHz, (unsigned)valid, (unsigned)pref, r == 0 ? " (empty slot)" : "",
                  (k.flags.interlaced || k.flags.doubleScan) ? " interlaced/doublescan" : "");
        if (r == 0 || !valid) continue;
        if (fDviModeValidation && !fKms->validateDisplayMode(fDev, fDisplay, &m)) continue;
        if (k.flags.interlaced || k.flags.doubleScan || !k.pixelClockHz || k.hTotal <= k.hVisible || k.vTotal <= k.vVisible ||
            k.hSyncStart < k.hVisible || k.hSyncEnd < k.hSyncStart || k.vSyncStart < k.vVisible || k.vSyncEnd < k.vSyncStart) continue;
        canDerive |= hz >= 240;
        int tmpl = -1; bool have = false, raster = false;
        for (unsigned j = 0; j < n; j++) {
            const IODetailedTimingInformationV2 &d = fDT[j];
            if (d.horizontalActive != k.hVisible || d.verticalActive != k.vVisible) continue;
            if (j < fromMac) raster = true;
            // only an unscaled entry is this refresh rate on the panel; macOS's scaled desktops built on a rate we
            // offered must not hide that rate's own mode (e.g. 1344x756@100 listed, 1920x1080@100 gone)
            if (d.horizontalScaled || d.verticalScaled) continue;
            const UInt64 dt = (UInt64)(d.horizontalActive + d.horizontalBlanking) * (d.verticalActive + d.verticalBlanking);
            const NvU32 dhz = dt ? (NvU32)((d.pixelClock + dt / 2) / dt) : 0;
            if (dhz + 1 >= hz && dhz <= hz + 1) { have = true; break; }
            if (tmpl < 0 && j < fromMac && !d.horizontalScaled && !d.verticalScaled) tmpl = (int)j;
        }
        // A raster macOS never proposed is offered too when NVKMS validated it for this display and it fits the scanout
        // memory and the scaler. Without this, rasters that exist only in the EDID's DisplayID extension (most 100-240 Hz
        // modes, issue #29) and every raster above a 1080p firmware raster (a 4K monitor stuck at 1920x1080, issue #49)
        // were never listed. switchMode re-checks the memory, and NVKMS validates the commit itself.
        // Only rasters LARGER than the boot raster: 1.14.0 offered every smaller NVKMS raster too (1280x1024, 1680x1050,
        // 720x576 ... on a 2560x1440 panel) and the login window came up black on a 2560x1440@180 DisplayPort monitor
        // until the user logged in blind; with this block removed it showed again on that machine. Smaller desktops still
        // come from macOS's own scaled modes on the native raster.
        const bool larger = fBootW && k.hVisible >= fBootW && k.vVisible >= fBootH && (k.hVisible > fBootW || k.vVisible > fBootH);
        const bool bootRaster = fBootW && k.hVisible == fBootW && k.vVisible == fBootH;
        if (!raster && !have && (bootRaster || larger) && fMemBytes && k.hVisible <= fRasterMaxW && k.vVisible <= fScalerMaxH) {
            NvU32 pitch = 0;
            if (nvrmCheckedPitch(k.hVisible, fPitchAlign, &pitch) && (NvU64)pitch * k.vVisible <= fMemBytes) raster = true;
        }
        if (have || !raster) {
            if (!fromMac && !fKmsModesLogged)
                FBLOG("fb%u NVKMS mode %u: not offered (%s)", fIndex, i, have ? "already listed at this rate"
                      : !fBootW ? "no boot raster yet" : (!bootRaster && !larger) ? "smaller than the boot raster (desktops that size come from macOS's scaled modes)"
                      : "does not fit the scanout memory or the scaler");
            continue;
        }
        IODetailedTimingInformationV2 b;
        if (tmpl >= 0) b = fDT[tmpl];
        else { nvu_zero(&b, sizeof b); b.horizontalActive = k.hVisible; b.verticalActive = k.vVisible; b.signalConfig = kIODigitalSignal; }
        b.pixelClock = b.minPixelClock = b.maxPixelClock = k.pixelClockHz;
        b.horizontalBlanking = k.hTotal - k.hVisible; b.horizontalSyncOffset = k.hSyncStart - k.hVisible;
        b.horizontalSyncPulseWidth = k.hSyncEnd - k.hSyncStart;
        b.verticalBlanking = k.vTotal - k.vVisible; b.verticalSyncOffset = k.vSyncStart - k.vVisible;
        b.verticalSyncPulseWidth = k.vSyncEnd - k.vSyncStart;
        b.horizontalSyncConfig = k.flags.hSyncPos ? 1 : 0; b.verticalSyncConfig = k.flags.vSyncPos ? 1 : 0;
        b.detailedTimingModeID = 0x10000u | (i << 8);
        // NVKMS validated this mode, so above DP 1.4's uncompressed limit (HBR3 x4 = 25.92 Gbit/s payload) it drives it
        // with DSC. Without DSC fields macOS judges the mode by its uncompressed bandwidth, declares the display offline and
        // the panel goes black (issue #77, RTX 5080 4K@120: 7 offline / 35 virtual framebuffers -> 0 / 0 with these
        // values). 257 = 16.06 bpp x16, what NVKMS itself picked there ("EVO-DSC bppX16 257 sliceCount 4"); the slices
        // follow its count for 4K, two below; the reporter's slice height (the full frame) is kept.
        if ((NvU64)k.pixelClockHz * 24 > 25920000000ull && !b.dscCompressedBitsPerPixel) {
            const UInt16 slices = k.hVisible >= 3840 ? 4 : 2;
            b.dscCompressedBitsPerPixel = 257;
            b.dscSliceWidth = (UInt16)((k.hVisible + slices - 1) / slices);
            b.dscSliceHeight = (UInt16)k.vVisible;
            FBLOG("fb%u %ux%u pclk %u needs DSC: %u slices of %u, 16.06 bpp", fIndex, k.hVisible, k.vVisible, k.pixelClockHz,
                  slices, b.dscSliceWidth);
        }
        fDT[n++] = b; added++;
        FBLOG("fb%u refresh rate from NVKMS: %ux%u @%u Hz (pclk %u) as dt 0x%x", fIndex, k.hVisible, k.vVisible, hz,
              k.pixelClockHz, b.detailedTimingModeID);
    }
    // Derived refresh rates: a 240/300 Hz panel is also driven at half and a quarter of its rate (same blanking, pixel
    // clock divided), so a desktop that does not need the rate can run at 120/60 Hz at lower power. Only for a native
    // NVKMS mode of 240 Hz and up whose raster is already listed unscaled, and only where the rate is not listed yet.
    // IDs use the copy byte: 1 = half, 2 = quarter.
    for (NvU32 i = 0; canDerive && i < 256 && n < cap; i++) {
        struct NvKmsKapiDisplayMode m = {}; NvBool valid = NV_FALSE, pref = NV_FALSE;
        int r = fKms->getDisplayMode(fDev, fDisplay, i, &m, &valid, &pref);
        if (r < 0) break;
        if (r == 0 || !valid) continue;
        const struct NvKmsKapiDisplayModeTimings &k = m.timings;
        if (k.flags.interlaced || k.flags.doubleScan || !k.pixelClockHz || k.hTotal <= k.hVisible || k.vTotal <= k.vVisible ||
            k.hSyncStart < k.hVisible || k.hSyncEnd < k.hSyncStart || k.vSyncStart < k.vVisible || k.vSyncEnd < k.vSyncStart) continue;
        const NvU64 tot = (NvU64)k.hTotal * k.vTotal;
        const NvU32 hz = (NvU32)((k.pixelClockHz + tot / 2) / tot);
        if (hz < 240) continue;
        for (unsigned copy = 1; copy <= 2 && n < cap; copy++) {
            const NvU32 div = copy == 1 ? 2 : 4, dhzWant = (hz + div / 2) / div;
            if (dhzWant < 48) continue;
            int tmpl = -1; bool listed = false;
            for (unsigned j = 0; j < n; j++) {
                const IODetailedTimingInformationV2 &d = fDT[j];
                if (d.horizontalActive != k.hVisible || d.verticalActive != k.vVisible || d.horizontalScaled || d.verticalScaled) continue;
                const UInt64 dt = (UInt64)(d.horizontalActive + d.horizontalBlanking) * (d.verticalActive + d.verticalBlanking);
                const NvU32 dhz = dt ? (NvU32)((d.pixelClock + dt / 2) / dt) : 0;
                if (dhz + 1 >= dhzWant && dhz <= dhzWant + 1) listed = true;
                if (tmpl < 0) tmpl = (int)j;
            }
            // the raster must already be offered (it passed the memory and scaler checks above), and the rate not
            if (listed || tmpl < 0) continue;
            IODetailedTimingInformationV2 b = fDT[tmpl];
            b.pixelClock = b.minPixelClock = b.maxPixelClock = k.pixelClockHz / div;
            b.horizontalBlanking = k.hTotal - k.hVisible; b.horizontalSyncOffset = k.hSyncStart - k.hVisible;
            b.horizontalSyncPulseWidth = k.hSyncEnd - k.hSyncStart;
            b.verticalBlanking = k.vTotal - k.vVisible; b.verticalSyncOffset = k.vSyncStart - k.vVisible;
            b.verticalSyncPulseWidth = k.vSyncEnd - k.vSyncStart;
            b.horizontalSyncConfig = k.flags.hSyncPos ? 1 : 0; b.verticalSyncConfig = k.flags.vSyncPos ? 1 : 0;
            b.dscCompressedBitsPerPixel = 0; b.dscSliceWidth = 0; b.dscSliceHeight = 0;
            b.detailedTimingModeID = 0x10000u | (i << 8) | copy;
            // A derived timing is not one of the display's own modes, so NVKMS decides at mode set whether the panel can
            // take it, and some cannot (eDP panels that accept only their EDID timings). The test pass of switchMode then
            // refuses it, and WindowServer still shows the rate as selected while the panel stays where it was. Ask
            // NVKMS the same question here (the timing setDisplayMode will submit) and offer only what it accepts.
            {
                struct NvKmsKapiDisplayMode dm = {};
                dtToKapi(&b, &dm);
                if (!fKms->validateDisplayMode || !fKms->validateDisplayMode(fDev, fDisplay, &dm)) {
                    FBLOG("fb%u derived refresh rate %ux%u @%u Hz (native %u Hz / %u): NVKMS refused the timing -- not offered",
                          fIndex, k.hVisible, k.vVisible, dhzWant, hz, div);
                    continue;
                }
            }
            fDT[n++] = b; added++;
            FBLOG("fb%u derived refresh rate: %ux%u @%u Hz (native %u Hz / %u) as dt 0x%x", fIndex, k.hVisible, k.vVisible,
                  dhzWant, hz, div, b.detailedTimingModeID);
        }
    }
    if (!fromMac) fKmsModesLogged = true;
    setProperty("NVRMRefreshModesAdded", (unsigned long long)added, 32);
    // A driver-added SDR timing may have been copied from an HDR template.
    for (unsigned i = fromMac; i < n; ++i) {
        if (fDT[i].dynamicRange == kIODynamicRangeHDR10) {
            fDT[i].dynamicRange = kIODynamicRangeSDR;
            fDT[i].bitsPerColorComponent = kIOBitsPerColorComponent8;
        }
    }
    return addHdrRefreshModes(fromMac, n);
}

unsigned NVRMNVDAFramebuffer::addHdrRefreshModes(unsigned first, unsigned count)
{
    NVRMDisplayGate display(hdrAllowed());
    if (!display.valid() || fIndex >= (unsigned)gNDpy || fDpyLost || fHeadSlept ||
        fSurActive || fHidden || !rmGpuReady() || gDpy[fIndex].mst || gDpy[fIndex].hdaConnectorType != 0x400)
        return count;

    const unsigned cap = sizeof fDT / sizeof fDT[0], end = count;
    for (unsigned i = first; i < end && count < cap; i++) {
        const auto &sdr = fDT[i];
        // Only native, uncompressed DisplayPort timings. The HBR2 ceiling
        // bounds the candidates, and NVKMS checks the actual link and resources.
        if (sdr.horizontalScaled || sdr.verticalScaled || sdr.scalerFlags ||
            sdr.horizontalActive != fBootW || sdr.verticalActive != fBootH ||
            sdr.dscCompressedBitsPerPixel || sdr.pixelClock > 576000000ull) continue;
        const UInt32 id = sdr.detailedTimingModeID | 0x80u;
        bool listed = false;
        for (unsigned j = 0; j < count && !listed; j++) {
            const auto &other = fDT[j];
            listed = other.detailedTimingModeID == id ||
                (other.dynamicRange == kIODynamicRangeHDR10 && !other.horizontalScaled && !other.verticalScaled &&
                 other.horizontalActive == sdr.horizontalActive && other.verticalActive == sdr.verticalActive &&
                 other.pixelClock == sdr.pixelClock && other.horizontalBlanking == sdr.horizontalBlanking &&
                 other.verticalBlanking == sdr.verticalBlanking);
        }
        if (listed) continue;
        IODetailedTimingInformationV2 hdr;
        nvu_copy(&hdr, &sdr, sizeof hdr);
        hdr.detailedTimingModeID = id;
        hdr.dynamicRange = kIODynamicRangeHDR10;
        hdr.pixelEncoding = kIOPixelEncodingRGB444;
        hdr.bitsPerColorComponent = kIOBitsPerColorComponent10;
        hdr.colorimetry = kIOColorimetryNativeRGB;

        struct NvKmsKapiDisplayMode mode = {};
        if (!edidModeFor(&hdr, &mode)) dtToKapi(&hdr, &mode);
        if (switchMode(static_cast<IODisplayModeID>(id), mode, hdr.horizontalActive, hdr.verticalActive,
                       0, true, true) != kIOReturnSuccess) continue;
        nvu_copy(&fDT[count++], &hdr, sizeof hdr);
    }
    return count;
}
int NVRMNVDAFramebuffer::dtIndex(IODisplayModeID id) const
{
    for (unsigned i = 0; i < fNDT; i++) if ((IODisplayModeID)fDT[i].detailedTimingModeID == id) return (int)i;
    return -1;
}
#include "nvrm-surround.inc"

// Keep the boot BGRA aperture in SDR until the accelerator presents. If macOS
// asked to restore HDR early, ask it to reconsider after the first frame.
// The display gate serializes both methods with modesets.
IOReturn NVRMNVDAFramebuffer::admitHdrMode()
{
    if (!hdrAllowed()) return kIOReturnUnsupportedMode;
    if (__atomic_load_n(&fHdrFrameReady, __ATOMIC_RELAXED)) return kIOReturnSuccess;
    fHdrModeDeferred = true;
    return kIOReturnNotReady;
}

void NVRMNVDAFramebuffer::noteHdrFrame()
{
    if (__atomic_load_n(&fHdrFrameReady, __ATOMIC_RELAXED) || !fModeSet ||
        fHeadSlept || fConsoleCopied || fConsoleAperture || fSurActive || fHidden || fScanConsole) return;
    __atomic_store_n(&fHdrFrameReady, true, __ATOMIC_RELEASE);
    if (fHdrModeDeferred) {
        fHdrModeDeferred = false;
        notifyConnectionChanged(1);
    }
}

IOReturn NVRMNVDAFramebuffer::switchMode(IODisplayModeID id, const struct NvKmsKapiDisplayMode &m, NvU32 w, NvU32 h,
                                         UInt32 transform, bool hdr, bool testOnly, IOIndex depth)
{
    NVRMDisplayGate gate; if (!gate.valid()) return kIOReturnNoMemory;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return kIOReturnNotReady;
    if (fSurActive || fHidden) return kIOReturnUnsupportedMode;
    if (fSubmissionFaulted) return kIOReturnNotReady;
    if (!fKms || !fDev || !fMem || fConsoleAperture) return kIOReturnNotReady;
    if (hdr && !testOnly) {
        const IOReturn status = admitHdrMode();
        if (status != kIOReturnSuccess) return status;
    }
    if (depth && !testOnly && !__atomic_load_n(&fHdrFrameReady, __ATOMIC_RELAXED)) {
        fHdrModeDeferred = true;   // macOS would draw 30-bit pixels into the boot screen's BGRA scanout
        return kIOReturnNotReady;
    }
    const bool want30 = hdr || (fTenBitEnabled && !fSdrRgbLimited && !fDviModeValidation && (depth || !fL10rFlipEnabled));
    // An SDR modeset must still be usable when the link cannot carry 10 bpc.
    // Try the implicit promotion separately on its first frame.
    const bool tenBit = want30 && (hdr || depth);
    NvU32 pitch = 0;
    if (!nvrmKmsRasterValid(w, h) || !nvrmKmsRasterValid(m.timings.hVisible, m.timings.vVisible) ||
        !nvrmCheckedPitch(w, fPitchAlign, &pitch)) return kIOReturnBadArgument;
    if ((NvU64)pitch * h > fMemBytes) {
        FBLOG("switchMode 0x%x: %ux%u pitch %u needs %llu B, the scanout holds %llu -- REFUSED",
              (unsigned)id, w, h, pitch, (unsigned long long)pitch * h, (unsigned long long)fMemBytes);
        return kIOReturnNoMemory;
    }
    struct NvKmsKapiCreateSurfaceParams sp = {};
    sp.planes[0].memory = fMem; sp.planes[0].offset = 0; sp.planes[0].pitch = pitch;
    sp.width = w; sp.height = h;
    sp.format = tenBit ? NvKmsSurfaceMemoryFormatX2B10G10R10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
    struct NvKmsKapiSurface *ns = fKms->createSurface(fDev, &sp);
    if (!ns) { FBLOG("switchMode 0x%x: createSurface %ux%u pitch %u FAILED", (unsigned)id, w, h, pitch); return kIOReturnNoMemory; }
    struct NvKmsKapiRequestedModeSetConfig *cfg = (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep = (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); fKms->destroySurface(fDev, ns); return kIOReturnNoMemory; }
    NvBool ok = NV_FALSE;
    for (int commit = 0; commit < (testOnly ? 1 : 2); commit++) {
        nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
        cfg->headsMask = 1u << fHead;
        struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
        nvrmHeadConfigBaseline(hr, !testOnly && fGammaOn && fGamma ? olutFromGamma() : NULL);
        hr->modeSetConfig.bActive = NV_TRUE; hr->modeSetConfig.numDisplays = 1; hr->modeSetConfig.displays[0] = fDisplay;
        hr->modeSetConfig.mode = m;
        hr->flags.activeChanged = hr->flags.displaysChanged = hr->flags.modeChanged = NV_TRUE;
        struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
        lr->config.surface = ns; lr->config.srcWidth = (NvU16)w; lr->config.srcHeight = (NvU16)h;
        lr->config.dstWidth = (NvU16)m.timings.hVisible; lr->config.dstHeight = (NvU16)m.timings.vVisible;
        lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE; lr->config.minPresentInterval = 1;
        lr->flags.surfaceChanged = lr->flags.srcXYChanged = lr->flags.srcWHChanged = lr->flags.dstXYChanged = lr->flags.dstWHChanged = NV_TRUE;
        nvrmUnownedHeadsOff(cfg);
        if (fModeDepth || fScan30) hr->flags.colorBpcChanged = NV_TRUE;   // reset an old 10-bpc link on an SDR mode
        ok = submitConfig(cfg, rep, commit ? NV_TRUE : NV_FALSE, false, false, false, hdr ? 1 : 0, false, false, depth);
        FBLOG("switchMode 0x%x: %s %ux%u -> raster %ux%u @%u mHz pclk %u rotation 0x%x -> %u (flipResult %d)", (unsigned)id,
              commit ? "COMMIT" : "test", w, h, m.timings.hVisible, m.timings.vVisible, m.timings.refreshRate,
              m.timings.pixelClockHz, (unsigned)transform, (unsigned)ok, (int)rep->flipResult);
        if (!ok) break;
    }
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    if (testOnly) {
        fKms->destroySurface(fDev, ns);
        return ok ? kIOReturnSuccess : kIOReturnUnsupportedMode;
    }
    if (!ok) { if (!fSubmissionFaulted) fKms->destroySurface(fDev, ns); return kIOReturnUnsupportedMode; }
    struct NvKmsKapiSurface *old = fSurf;
    fHdrActive = hdr;
    fScan30 = tenBit;
    fScanWant30 = want30 && !tenBit && !fScanConsole;
    fScanDemoted = want30 && fScanConsole;
    if (managesScanoutCopy()) ++fScanoutGeneration;
    fSurf = ns; fFrontSurf = ns; fMode = m; fW = w; fH = h; fPitch = pitch;
    fRasterW = m.timings.hVisible; fRasterH = m.timings.vVisible;
    fCurId = id; fModeDepth = depth; fModeSet = true; fModeSwitches++;
    fCurShownKnown = false;   // the mode set named no cursor
    publishFlipWait();
    fHwVblTries = 0;   // a new mode gets its own hardware-vblank tries (fModeSet stays set, so vblFire would not reset them)
    if (fCurStateLock) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCurStateLock);
        fCurTransform = fRotationEnabled ? transform : 0;
        IOSimpleLockUnlockEnableInterrupt(fCurStateLock, state);
    }
    publishCursorGeometry(nullptr);
    if (old && old != ns) fKms->destroySurface(fDev, old);
    if (fRetiredSurf) { fKms->destroySurface(fDev, fRetiredSurf); fRetiredSurf = nullptr; }
    {
        const struct NvKmsKapiDisplayModeTimings &k5t = fMode.timings;
        UInt32 k5[13] = { 0x4b350001u, k5t.pixelClockHz, k5t.hVisible, k5t.hSyncStart, k5t.hSyncEnd, k5t.hTotal, k5t.vVisible, k5t.vSyncStart,
                          k5t.vSyncEnd, k5t.vTotal, k5t.refreshRate, k5t.flags.hSyncNeg ? 0u : 1u, k5t.flags.vSyncNeg ? 0u : 1u };
        OSData *k5d = OSData::withBytes(k5, sizeof k5);
        if (k5d) { setProperty("NVRMTiming", k5d); k5d->release(); }
    }
    setProperty("NVRMModeSwitches", (unsigned long long)fModeSwitches, 32);
    setProperty("NVRMRotation", (unsigned long long)transform, 32);
    publishStartupTiming();
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::validateDetailedTiming(void *description, IOByteCount descripSize)
{
    if (!description) return kIOReturnBadArgument;
    void *destination = nullptr;
    if (descripSize == sizeof(IOFBDisplayModeDescription))
        destination = &((IOFBDisplayModeDescription *)description)->timingInfo.detailedInfo.v2;
    else if (descripSize == sizeof(IODetailedTimingInformationV2))
        destination = description;
    fValidateCalls++;
    if (!destination || !fKms || !fDev || !fDisplay) return kIOReturnBadArgument;
    // IOFBDisplayModeDescription packs its timing at four-byte alignment, but
    // the V2 timing contains eight-byte fields. Never dereference that subobject.
    IODetailedTimingInformationV2 aligned;
    nvu_copy(&aligned, destination, sizeof aligned);
    IODetailedTimingInformationV2 *d = &aligned;
    const bool grouped = surroundActive();
    if (grouped) {
        if (!inSurroundMode((IODisplayModeID)d->detailedTimingModeID) || d->scalerFlags ||
            d->horizontalScaled || d->verticalScaled ||
            d->horizontalActive != fSurTiming.horizontalActive || d->verticalActive != fSurTiming.verticalActive ||
            d->pixelClock != fSurTiming.pixelClock || d->dynamicRange == kIODynamicRangeHDR10)
            return kIOReturnUnsupportedMode;
        aligned = fSurTiming;
    }
    const char *why = nullptr;
    if (d->dynamicRange == kIODynamicRangeHDR10 && !hdrAllowed()) why = "HDR10 is unavailable";
    else if (d->horizontalScaledInset || d->verticalScaledInset) why = "inset (no kIOScaleCanSupportInset)";
    else if (d->scalerFlags & ~(UInt32)(kIOScaleStretchToFit | (fRotationEnabled ? kIOScaleRotateFlags : 0))) why = "unknown scaler flags";
    else if (d->horizontalBorderLeft | d->horizontalBorderRight | d->verticalBorderTop | d->verticalBorderBottom) why = "borders";
    else if (!d->pixelClock || !d->horizontalActive || !d->verticalActive) why = "empty timing";
    else if (fRotationEnabled && nvrmRotationDegrees(d->scalerFlags & kIOScaleRotateFlags) == UINT32_MAX) why = "unsupported reflection";
    else if ((d->scalerFlags & kIOScaleRotateFlags) && !(d->horizontalScaled && d->verticalScaled)) why = "rotation without a desktop size";
    else if ((d->scalerFlags & kIOScaleRotateFlags) && fBootW && (d->horizontalActive < fBootW || d->verticalActive < fBootH))
        why = "rotated raster smaller than the boot raster";
    else if (d->horizontalScaled || d->verticalScaled) {
        NvU32 rw = 0, rh = 0; dtRasterTurned(d, &rw, &rh);
        if (!d->horizontalScaled || !d->verticalScaled) why = "one scaled axis";
        else if (!fRotationEnabled && (d->horizontalScaled > fScalerMaxW || d->verticalScaled > fScalerMaxH)) why = "desktop larger than the scanout allocation";
        else if (!fRotationEnabled && (d->horizontalScaled > 2 * d->horizontalActive || d->verticalScaled > 2 * d->verticalActive)) why = "downscale beyond 2x";
        else if (fRotationEnabled && (d->scalerFlags & kIOScaleRotateFlags) && (d->horizontalScaled != rw || d->verticalScaled != rh)) why = "scaled rotated desktop";
        else if (fRotationEnabled && (d->horizontalScaled > rw || d->verticalScaled > rh) &&
                 !nvrmfb_scaled_desktop_raster_ok(d->horizontalActive, d->verticalActive, fBootW, fBootH, fPanelW, fPanelH))
            why = "desktop larger than a raster smaller than the panel";
        else if (d->horizontalActive > fScalerMaxW || d->verticalActive > fScalerMaxH) why = "raster larger than the scanout allocation";
    }
    if (!why && !grouped) {
        struct NvKmsKapiDisplayMode m = {};
        if (!edidModeFor(d, &m)) {
            dtToKapi(d, &m);
            if (!fKms->validateDisplayMode(fDev, fDisplay, &m)) why = "NVKMS validateDisplayMode refused the raster (not an EDID mode)";
        }
    }
    if (fValidateCalls <= 48 || why == nullptr)
        FBLOG("fb%u validateDetailedTiming #%u id 0x%x %ux%u%s%ux%u rotation 0x%x pclk %llu -> %s", fIndex, fValidateCalls, (unsigned)d->detailedTimingModeID,
              d->horizontalActive, d->verticalActive, d->horizontalScaled ? " desktop " : "", d->horizontalScaled, d->verticalScaled,
              (unsigned)(d->scalerFlags & kIOScaleRotateFlags), (unsigned long long)d->pixelClock, why ? why : "OK");
    if (why) return kIOReturnUnsupportedMode;
    fValidateOk++;
    if (!d->minPixelClock) d->minPixelClock = d->pixelClock;
    if (!d->maxPixelClock) d->maxPixelClock = d->pixelClock;
    nvu_copy(destination, d, sizeof *d);
    if (descripSize == sizeof(IOFBDisplayModeDescription)) {
        IODisplayModeInformation *info = &((IOFBDisplayModeDescription *)description)->info;
        const bool scaled = d->horizontalScaled && d->verticalScaled;
        const UInt64 tot = (UInt64)(d->horizontalActive + d->horizontalBlanking) * (d->verticalActive + d->verticalBlanking);
        info->maxDepthIndex = maxDepth();
        info->nominalWidth = scaled ? d->horizontalScaled : d->horizontalActive;
        info->nominalHeight = scaled ? d->verticalScaled : d->verticalActive;
        info->refreshRate = tot ? (UInt32)((d->pixelClock << 16) / tot) : 0;
        if (fRotationEnabled) info->flags |= kDisplayModeAcceleratorBackedFlag;
    }
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::setDetailedTimings(OSArray *array)
{
    if (surroundActive() || fHidden) return kIOReturnSuccess;
    if (!array) {
        fNDT = 0; fBootInDT = false; removeProperty(kIOFBDetailedTimingsKey);
        if (fCurId != kModeId) FBLOG("setDetailedTimings(NULL) while 0x%x is on the head -- it stays until the next setDisplayMode", (unsigned)fCurId);
        return kIOReturnSuccess;
    }
    unsigned n = 0, bad = 0;
    if (array->getCount() > kMaxMacTimings) FBLOG("fb%u setDetailedTimings: %u timings from macOS, only %u kept", fIndex, array->getCount(), kMaxMacTimings);
    for (unsigned i = 0; i < array->getCount() && n < kMaxMacTimings; i++) {
        OSData *data = OSDynamicCast(OSData, array->getObject(i));
        if (!data || data->getLength() < sizeof(IODetailedTimingInformationV2)) { bad++; continue; }
        nvu_copy(&fDT[n++], data->getBytesNoCopy(), sizeof(IODetailedTimingInformationV2));
    }
    const unsigned fromMac = n;
    publishRotatedSizes();
    n = addKmsRefreshModes(n);
    unsigned fromKms = n - fromMac;
    fNDT = n;
    setProperty(kIOFBDetailedTimingsKey, array);
    fBootInDT = false;
    if (fRotationEnabled && fCurId != kModeId && fModeSet) {
        const IODisplayModeID previousId = fCurId;
        const int previous = dtIndex(previousId);
        int found = previous >= 0 && dtIsCurrent(fDT[previous]) ? previous : -1;
        for (unsigned i = 0; i < n && found < 0; i++) if (dtIsCurrent(fDT[i])) found = (int)i;
        if (found >= 0) {
            // A timing-list rebuild can renumber the active mode without a
            // modeset. Every observer must see the same ID and timing record;
            // a query must never consume a one-time replacement ID.
            fCurId = (IODisplayModeID)fDT[found].detailedTimingModeID;
            fCurDT = fDT[found];
            if (fCurId != previousId) {
                FBLOG("fb%u setDetailedTimings: active timing ID 0x%x -> 0x%x (no modeset)",
                      fIndex, (unsigned)previousId, (unsigned)fCurId);
                // A caller may still refer to the previous list. Keep that ID
                // usable only if it has not been reassigned by the new list.
                if (previous < 0 && n < sizeof fDT / sizeof fDT[0]) {
                    fDT[n] = fCurDT; fDT[n].detailedTimingModeID = (UInt32)previousId; n++; fNDT = n;
                }
            }
        } else if (fCurDT.pixelClock) {
            UInt32 activeId = (UInt32)previousId;
            if (previous >= 0) {
                // The old ID now names another mode. Retain the actual active
                // timing under an unused driver ID, outside the NVKMS range
                // (0x10000..0x1ffff). At most 256 entries can be occupied.
                activeId = 0x20000u;
                while (dtIndex((IODisplayModeID)activeId) >= 0) ++activeId;
            }
            // macOS is capped at 224 entries. If NVKMS filled the remainder,
            // replace its last extra mode rather than lose the active timing.
            if (n == sizeof fDT / sizeof fDT[0]) { --n; --fromKms; }
            fDT[n] = fCurDT; fDT[n].detailedTimingModeID = activeId;
            fCurId = (IODisplayModeID)activeId; fCurDT = fDT[n]; n++; fNDT = n;
            FBLOG("fb%u setDetailedTimings: active timing absent from new list; retained as 0x%x (was 0x%x, no modeset)",
                  fIndex, (unsigned)fCurId, (unsigned)previousId);
        }
    }
    if (fCurId == kModeId || dtIndex(fCurId) < 0 || (fRotationEnabled && !dtIsCurrent(fDT[dtIndex(fCurId)]))) {
        for (unsigned i = 0; i < n; i++) {
            const IODetailedTimingInformationV2 &d = fDT[i];
            if (!dtIsBootRaster(d)) continue;
            FBLOG("setDetailedTimings: boot raster %ux%u@%u is dt 0x%x -- that is the current mode now (no modeset)",
                  fBootW, fBootH, (fBootMode.timings.refreshRate + 500) / 1000, d.detailedTimingModeID);
            fCurId = (IODisplayModeID)d.detailedTimingModeID; fBootInDT = true;
            break;
        }
    } else fBootInDT = true;
    FBLOG("fb%u setDetailedTimings: %u timing(s) installed (%u from macOS, %u refresh rates from NVKMS, %u mode aliases; %u malformed, %u offered), current 0x%x, EDID matches so far %u",
          fIndex, n, fromMac, fromKms, n - fromMac - fromKms, bad, array->getCount(), (unsigned)fCurId, fEdidHits);
    for (unsigned i = 0; i < n && i < 24; i++)
        FBLOG("  dt 0x%x raster %ux%u desktop %ux%u rotation 0x%x pclk %llu", fDT[i].detailedTimingModeID, fDT[i].horizontalActive, fDT[i].verticalActive,
              fDT[i].horizontalScaled, fDT[i].verticalScaled, (unsigned)(fDT[i].scalerFlags & kIOScaleRotateFlags), (unsigned long long)fDT[i].pixelClock);
    setProperty("NVRMDetailedTimings", (unsigned long long)n, 32);
    publishStartupTiming();
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::publishTimingCaps()
{
    fTimingCapsPublished = true;
    const bool grouped = surroundActive();
    IODisplayScalerInformation si; nvu_zero(&si, sizeof si);
    si.scalerFeatures = kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels | (fRotationEnabled ? kIOScaleCanRotate : 0);
    const NvU32 maxPx = fScalerMaxW > fScalerMaxH ? fScalerMaxW : fScalerMaxH;
    si.maxHorizontalPixels = fRotationEnabled ? maxPx : fScalerMaxW;
    si.maxVerticalPixels = fRotationEnabled ? maxPx : fScalerMaxH;
    if (grouped) {
        si.scalerFeatures = 0;
        si.maxHorizontalPixels = fSurTiming.horizontalActive;
        si.maxVerticalPixels = fSurTiming.verticalActive;
    }
    OSData *s = OSData::withBytes(&si, sizeof si);
    if (s) { setProperty(kIOFBScalerInfoKey, s); s->release(); }
    IODisplayTimingRangeV1 r; nvu_zero(&r, sizeof r);
    r.minPixelClock = 25000000ull; r.maxPixelClock = 1200000000ull; r.maxPixelError = 0;
    if (grouped && fSurTiming.pixelClock > r.maxPixelClock) r.maxPixelClock = fSurTiming.pixelClock;
    r.supportedSyncFlags = kIORangeSupportsSeparateSyncs |
        (!grouped && fVrrSupported && fVrrMinHz ? kIORangeSupportsVRR : 0);
    r.supportedSignalLevels = 0; r.supportedSignalConfigs = kIODigitalSignal;
    r.minFrameRate = 23; r.maxFrameRate = 500; r.minLineRate = 10000; r.maxLineRate = 1000000;
    r.maxHorizontalTotal = 16384; r.maxVerticalTotal = 16384;
    r.charSizeHorizontalActive = r.charSizeHorizontalBlanking = r.charSizeHorizontalSyncOffset = r.charSizeHorizontalSyncPulse = 1;
    r.charSizeVerticalActive = r.charSizeVerticalBlanking = r.charSizeVerticalSyncOffset = r.charSizeVerticalSyncPulse = 1;
    r.charSizeHorizontalBorderLeft = r.charSizeHorizontalBorderRight = r.charSizeVerticalBorderTop = r.charSizeVerticalBorderBottom = 1;
    r.charSizeHorizontalTotal = r.charSizeVerticalTotal = 1;
    r.minHorizontalActiveClocks = 320;  r.maxHorizontalActiveClocks = 8192;
    r.minHorizontalBlankingClocks = 0;  r.maxHorizontalBlankingClocks = 8192;
    r.minHorizontalSyncOffsetClocks = 0; r.maxHorizontalSyncOffsetClocks = 8192;
    r.minHorizontalPulseWidthClocks = 1; r.maxHorizontalPulseWidthClocks = 8192;
    r.minVerticalActiveClocks = 200;    r.maxVerticalActiveClocks = 8192;
    r.minVerticalBlankingClocks = 0;    r.maxVerticalBlankingClocks = 8192;
    r.minVerticalSyncOffsetClocks = 0;  r.maxVerticalSyncOffsetClocks = 8192;
    r.minVerticalPulseWidthClocks = 1;  r.maxVerticalPulseWidthClocks = 8192;
    r.maxNumLinks = 1; r.minLink0PixelClock = 25000; r.maxLink0PixelClock = 1200000;
    if (grouped) r.maxLink0PixelClock = (UInt32)(r.maxPixelClock / 1000);
    r.supportedPixelEncoding = kIORangePixelEncodingRGB444; r.supportedBitsPerColorComponent = kIORangeBitsPerColorComponent8;
    r.supportedColorimetryModes = kIORangeColorimetryNativeRGB | kIORangeColorimetrysRGB;
    r.supportedDynamicRangeModes = kIORangeDynamicRangeSDR;
    if (!grouped && hdrAllowed()) {
        r.supportedColorimetryModes |= kIORangeColorimetryBT2020 | kIORangeColorimetryBT2100;
        r.supportedDynamicRangeModes |= kIORangeDynamicRangeHDR10;
    }
    if (!grouped && !fDviModeValidation && ((fTenBitEnabled && !fSdrRgbLimited) || hdrAllowed()))
        r.supportedBitsPerColorComponent |= kIORangeBitsPerColorComponent10;
    OSData *g = OSData::withBytes(&r, sizeof r);
    if (g) { setProperty(kIOFBTimingRangeKey, g); g->release(); }
    FBLOG("fbmodes: published IOFBScalerInfo (features %#x, max %ux%u) + IOFBTimingRange (25 MHz..1.2 GHz, 23..500 Hz)",
          (unsigned)si.scalerFeatures, si.maxHorizontalPixels, si.maxVerticalPixels);
}
IOReturn NVRMNVDAFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    if (!info) return kIOReturnBadArgument;
    if (mode != kModeId) {
        const bool grouped = inSurroundMode(mode);
        int i = grouped ? -1 : dtIndex(mode);
        if (!grouped && i < 0) return kIOReturnBadArgument;
        const IODetailedTimingInformationV2 &d = grouped ? fSurTiming : fDT[i];
        const UInt64 tot = (UInt64)(d.horizontalActive + d.horizontalBlanking) * (d.verticalActive + d.verticalBlanking);
        nvu_zero(info, sizeof *info);
        info->nominalWidth = (d.horizontalScaled && d.verticalScaled) ? d.horizontalScaled : d.horizontalActive;
        info->nominalHeight = (d.horizontalScaled && d.verticalScaled) ? d.verticalScaled : d.verticalActive;
        NvU32 rw = 0, rh = 0; dtRasterTurned(&d, &rw, &rh);
        const bool scaled = d.horizontalScaled && d.verticalScaled &&
            (!fRotationEnabled || !(d.horizontalScaled == rw && d.verticalScaled == rh));
        info->refreshRate = tot ? (UInt32)((d.pixelClock << 16) / tot) : (60u << 16);
        info->maxDepthIndex = grouped ? 0 : maxDepth();
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (fRotationEnabled ? kDisplayModeAcceleratorBackedFlag : 0) | (scaled ? kDisplayModeNotPresetFlag | kDisplayModeValidForHiResFlag : 0);
        if (grouped) info->flags |= kDisplayModeDefaultFlag | kDisplayModeNativeFlag;
        if (!scaled && d.horizontalActive == fBootW && d.verticalActive == fBootH)
            info->flags |= (fTransform ? 0 : kDisplayModeNativeFlag) | (fRotationEnabled ? kDisplayModeDefaultFlag : 0);
        info->imageWidth = fEdidMmW; info->imageHeight = fEdidMmH;
        return kIOReturnSuccess;
    }
    nvu_zero(info, sizeof *info);
    info->nominalWidth = fBootW ? fBootW : fW; info->nominalHeight = fBootH ? fBootH : fH; info->maxDepthIndex = maxDepth();
    const NvU32 rr = fBootW ? fBootMode.timings.refreshRate : fMode.timings.refreshRate;
    info->refreshRate = rr ? (UInt32)(((UInt64)rr << 16) / 1000) : (60u << 16);
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag | (fRotationEnabled ? kDisplayModeAcceleratorBackedFlag : 0);
    info->imageWidth = fEdidMmW; info->imageHeight = fEdidMmH;
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info)
{
    if (!info) return kIOReturnUnsupportedMode;
    const bool rotated = fRotationEnabled && (fTransform & kIOScaleRotateFlags) != 0;
    if (mode != kModeId) {
        const bool grouped = inSurroundMode(mode);
        int i = grouped ? -1 : dtIndex(mode);
        if (!grouped && i < 0) return kIOReturnUnsupportedMode;
        nvu_zero(info, sizeof *info);
        info->appleTimingID = kIOTimingIDInvalid;
        IODetailedTimingInformationV2 d = grouped ? fSurTiming : fDT[i];
        if (!grouped && fVrrSupported && fVrrMinHz) {
            const UInt64 vTotal = (UInt64)d.verticalActive + d.verticalBlanking;
            const UInt64 total = ((UInt64)d.horizontalActive + d.horizontalBlanking) * vTotal;
            const unsigned hz = total ? (unsigned)((d.pixelClock + total / 2) / total) : 0;
            d.verticalBlankingExtension = nvrmVrrBlankExtension((unsigned)vTotal, hz, fVrrMinHz, fVrrMaxHz);
        }
        if (!grouped && rotated && !(d.detailedTimingModeID & 0x80000000u) && !d.horizontalScaled && !d.verticalScaled) {
            d.horizontalScaled = d.horizontalActive; d.verticalScaled = d.verticalActive;
        }
        info->flags = kIODetailedTimingValid | ((d.horizontalScaled && d.verticalScaled) ? kIOScalingInfoValid : 0);
        nvu_copy(&info->detailedInfo.v2, &d, sizeof d);
        return kIOReturnSuccess;
    }
    nvu_zero(info, sizeof *info);
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags = 0;
    {
        const struct NvKmsKapiDisplayModeTimings &t = (fBootW ? fBootMode : fMode).timings;
        if (t.pixelClockHz && t.hTotal > t.hVisible && t.vTotal > t.vVisible && t.hSyncStart >= t.hVisible && t.vSyncStart >= t.vVisible) {
            IODetailedTimingInformationV2 d = {};
            d.pixelClock = d.minPixelClock = d.maxPixelClock = t.pixelClockHz;
            d.horizontalActive = t.hVisible; d.horizontalBlanking = t.hTotal - t.hVisible;
            d.horizontalSyncOffset = t.hSyncStart - t.hVisible; d.horizontalSyncPulseWidth = t.hSyncEnd - t.hSyncStart;
            d.verticalActive = t.vVisible; d.verticalBlanking = t.vTotal - t.vVisible;
            d.verticalSyncOffset = t.vSyncStart - t.vVisible; d.verticalSyncPulseWidth = t.vSyncEnd - t.vSyncStart;
            d.horizontalSyncConfig = t.flags.hSyncPos ? 1 : 0; d.verticalSyncConfig = t.flags.vSyncPos ? 1 : 0;
            d.detailedTimingModeID = (UInt32)kModeId;
            info->flags = kIODetailedTimingValid;
            if (rotated) { d.horizontalScaled = d.horizontalActive; d.verticalScaled = d.verticalActive; info->flags |= kIOScalingInfoValid; }
            nvu_copy(&info->detailedInfo.v2, &d, sizeof d);
            FBLOG("getTimingInfoForDisplayMode(%d) -> detailed %ux%u pclk %u Hz total %ux%u (%u mHz)", (int)mode,
                  t.hVisible, t.vVisible, t.pixelClockHz, t.hTotal, t.vTotal, t.refreshRate);
            return kIOReturnSuccess;
        }
    }
    FBLOG("getTimingInfoForDisplayMode(%d) -> success", (int)mode);
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture, IOPixelInformation *pi)
{
    if (depth < 0 || depth > maxDepth() || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
    NvU32 pw = fBootW ? fBootW : fW, ph = fBootH ? fBootH : fH, pp = fBootPitch ? fBootPitch : fPitch;
    if (inSurroundMode(mode)) {
        pw = fW; ph = fH; pp = fPitch;
    } else if (mode != kModeId) {
        int i = dtIndex(mode); if (i < 0) return kIOReturnUnsupportedMode;
        pw = fDT[i].horizontalScaled ? fDT[i].horizontalScaled : fDT[i].horizontalActive;
        ph = fDT[i].verticalScaled ? fDT[i].verticalScaled : fDT[i].verticalActive;
        pp = (pw * 4 + fPitchAlign - 1) & ~(fPitchAlign - 1);
    }
    nvu_zero(pi, sizeof *pi);
    pi->activeWidth = pw; pi->activeHeight = ph; pi->bytesPerRow = pp; pi->bytesPerPlane = 0;
    pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels; pi->componentCount = 3; pi->bitsPerComponent = 8;
    pi->componentMasks[0] = 0x00ff0000; pi->componentMasks[1] = 0x0000ff00; pi->componentMasks[2] = 0x000000ff;
    strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof pi->pixelFormat);
    if (depth) {
        pi->bitsPerComponent = 10;
        pi->componentMasks[0] = 0x3ff00000; pi->componentMasks[1] = 0x000ffc00; pi->componentMasks[2] = 0x000003ff;
        strlcpy(pi->pixelFormat, kIO30BitDirectPixels, sizeof pi->pixelFormat);
    }
    pi->flags = 0;
    FBLOG("getPixelInformation 0x%x ap %d -> %ux%u bytesPerRow %u", (unsigned)mode, (int)aperture, pw, ph, pp);
    return kIOReturnSuccess;
}
IOService *NVRMNVDAFramebuffer::pciNub()
{
    if (fPciNub) return fPciNub;
    for (IOService *s = getProvider(); s; s = s->getProvider())
        if (s->metaCast("IOPCIDevice")) { fPciNub = s; break; }
    return fPciNub;
}
IODeviceMemory *NVRMNVDAFramebuffer::apertureFor(NvU64 target, IOByteCount bytes)
{
    if (!target) return NULL;
    IOService *nub = pciNub();
    if (nub) {
        IOItemCount n = nub->getDeviceMemoryCount();
        for (IOItemCount i = 0; i < n; i++) {
            IOMemoryDescriptor *m = nub->getDeviceMemoryWithIndex(i);
            if (!m) continue;
            addr64_t pa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
            IOByteCount len = m->getLength();
            if (target < (NvU64)pa || bytes > len || target - (NvU64)pa > len - bytes) continue;
            IOMemoryDescriptor *s = IOSubMemoryDescriptor::withSubRange(
                m, (IOByteCount)(target - (NvU64)pa), bytes, kIODirectionNone);
            if (s) return (IODeviceMemory *)s;
        }
    }
    return (IODeviceMemory *)IOMemoryDescriptor::withAddressRange(
        target, bytes, kIODirectionNone | kIOMemoryMapperNone, NULL);
}

bool NVRMNVDAFramebuffer::verifyAperture(NvU64 phys, const char *label)
{
    const UInt32 SIG1 = 0xC0DE1111, SIG2 = 0xC0DE2222;
    if (!phys || !fKva) return false;
    volatile UInt32 *k = (volatile UInt32 *)fKva;
    k[0x1000 / 4] = SIG1;
    k[0x2000 / 4] = SIG2;
    __asm__ volatile("mfence" ::: "memory");
    if (k[0x1000 / 4] != SIG1 || k[0x2000 / 4] != SIG2) {
        FBLOG("verifyAperture(%s): CONTROL FAILED -- the write never landed through fKva; "
              "the readback says nothing about the address", label);
        return false;
    }
    IODeviceMemory *dm = apertureFor(phys, 0x4000);
    if (!dm) { FBLOG("verifyAperture(%s) 0x%llx: no descriptor", label, phys); return false; }
    IOMemoryMap *mm = dm->map(kIOMapWriteCombineCache);
    bool ok = false;
    if (!mm) {
        FBLOG("verifyAperture(%s) 0x%llx: map failed", label, phys);
    } else {
        volatile UInt32 *v = (volatile UInt32 *)mm->getVirtualAddress();
        UInt32 a = v[0x1000 / 4], b = v[0x2000 / 4];
        bool blind = (a == b);
        ok = (a == SIG1 && b == SIG2) && !blind;
        FBLOG("verifyAperture(%s) 0x%llx: +0x1000=%08x +0x2000=%08x  %s%s",
              label, phys, a, b, ok ? "*** MATCH ***" : "no match",
              blind ? "   [BLIND: both offsets identical]" : "");
        mm->release();
    }
    dm->release();
    return ok;
}

static volatile SInt64 gVramMappedBytes = 0;
#include "nvrm-vram-holes.h"
// Grants and releases run under NVRMDisplayGate, which serialises access to this table.
static struct NvrmHoleTable gVramHoles;

// Parked = allocations NVKMS placed over the scanout or the boot console. WAS 24 MB / 24 slots: a 2560x1440 console is
// 25 MB, so the last MB could never be parked and every allocation landing there was refused, about once a second
// (issue #28). 64 MB / 64 slots covers a 5K console (59 MB).
#define NVRM_VRAM_PARK_CEILING (64ull * 1024ull * 1024ull)
// A 256 MB BAR1 cannot spare 64 MB of parked mappings (surfaces were refused and the screen stayed black with a cursor).
// 32 MB still covers a 2560x1440 console (25 MB, issue #28). Larger BAR1s keep 64 MB, enough for a 5K console.
static inline SInt64 nvrmParkCeiling(NvU64 barLen)
{
    if (barLen && barLen < (256ull << 20)) return (SInt64)(barLen / 4);   // 64 MB BAR1: 16 MB, not half the window
    return (SInt64)(barLen && barLen < (1ull << 30) ? 32ull * 1024ull * 1024ull : NVRM_VRAM_PARK_CEILING);
}
static struct { struct NvKmsKapiMemory *m; void *k; NvU64 n; } gParkedForever[64];
static int      gNParkedForever   = 0;
static volatile SInt64 gVramParkedBytes = 0;
static volatile SInt64 gCntGrant, gCntGrantBytes, gCntRelease, gCntReleaseBytes;
static SInt64 gCopyPresentLatched, gCopyPresentBusy, gCopyPresentFailed;
static SInt64 gCopyPresentQueued, gCopyPresentDeferred;
static SInt64 gCopyPresentLatchedHead[8];
// This path is independently selectable for a same-boot comparison.
static int gCopyPresentGpu = NVRM_COPY_GPU_DEFAULT != 0;
static bool gCopyPresentGpuFaulted;
static SInt64 gCopyPresentGpuCompleted, gCopyPresentGpuQuarantined;
static SInt64 gCopyPresentGpuUsec, gCopyPresentGpuHead[8];
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_copy_present_gpu, CTLFLAG_RW | CTLFLAG_LOCKED,
           &gCopyPresentGpu, 0, "copy pitch-matched compositor frames directly into the private scanout");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_gpu_completed, CTLFLAG_RD | CTLFLAG_LOCKED,
            &gCopyPresentGpuCompleted, "direct compositor copies completed by the copy engine");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_gpu_quarantined, CTLFLAG_RD | CTLFLAG_LOCKED,
            &gCopyPresentGpuQuarantined, "direct copies with uncertain completion; buffers remain pinned");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_gpu_us, CTLFLAG_RD | CTLFLAG_LOCKED,
            &gCopyPresentGpuUsec, "microseconds spent on successful direct compositor copies");
// Refusals by kind: the budget was spent; the kernel mapping failed with free bytes but no recorded hole that fits
// (fragmentation); the mapping failed although a recorded hole fits (RM's own mappings hold the rest).
static volatile SInt64 gCntRefusedBudget, gCntRefusedFrag, gCntRefusedRm;
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_grants,        CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntGrant,        "vramGrant successes");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_grant_bytes,   CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntGrantBytes,   "bytes granted");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_releases,      CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntRelease,      "vramRelease calls");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_release_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntReleaseBytes, "bytes released");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_refused_budget, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntRefusedBudget, "grants refused: BAR1 budget spent");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_refused_frag, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntRefusedFrag, "grants refused: free bytes but no hole fits");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_refused_rm, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntRefusedRm, "grants refused: a hole fits, RM mapping failed");
static volatile SInt64 gVramBudgetBytes = 0;
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_budget_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gVramBudgetBytes, "the BAR1 grant budget in force");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_mapped_bytes,  CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gVramMappedBytes,  "the BAR1 budget counter, live");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_display_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gVramDisplayBytes, "display memory the framebuffer itself maps into BAR1");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_latched, CTLFLAG_RD | CTLFLAG_LOCKED, &gCopyPresentLatched,
            "buffered copy flips with hardware completion observed");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_busy, CTLFLAG_RD | CTLFLAG_LOCKED, &gCopyPresentBusy,
            "buffered copies skipped because a prior flip was pending or could not be verified");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_failed, CTLFLAG_RD | CTLFLAG_LOCKED, &gCopyPresentFailed,
            "buffered copies refused for invalid geometry, unavailable buffers, or a failed commit");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_queued, CTLFLAG_RD | CTLFLAG_LOCKED, &gCopyPresentQueued,
            "frames copied while the previous scanout was still pending");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, &gCopyPresentDeferred,
            "buffered frames submitted by the retry after the previous scanout latched");
#define COPY_HEAD_COUNTERS(n) \
    SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_latched_h##n, CTLFLAG_RD | CTLFLAG_LOCKED, \
                &gCopyPresentLatchedHead[n], "buffered copy flips proven complete on this head"); \
    SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_copy_present_gpu_h##n, CTLFLAG_RD | CTLFLAG_LOCKED, \
                &gCopyPresentGpuHead[n], "direct compositor copies completed for this head")
COPY_HEAD_COUNTERS(0); COPY_HEAD_COUNTERS(1); COPY_HEAD_COUNTERS(2); COPY_HEAD_COUNTERS(3);
COPY_HEAD_COUNTERS(4); COPY_HEAD_COUNTERS(5); COPY_HEAD_COUNTERS(6); COPY_HEAD_COUNTERS(7);
#undef COPY_HEAD_COUNTERS
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_vram_display_aware, CTLFLAG_RW | CTLFLAG_LOCKED, &gVramDisplayAware, 0, "1 = the accel budget reserves the BAR1 the display holds; 0 = the old fixed fraction");
static struct NVRMVramRequest gVramTest[256]; static int gVramTestN; static int gVramTestMode;
static int nvrmfb_vramtest_sysctl SYSCTL_HANDLER_ARGS
{
    int v = gVramTestN; int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || req->newptr == 0) return err;
    if (!gFB) return ENXIO;
    if (v > 0) {
        while (gVramTestN < v && gVramTestN < 256) {
            struct NVRMVramRequest *r = &gVramTest[gVramTestN]; nvu_zero(r, sizeof *r);
            r->version = NVRM_VRAM_ABI_VERSION; r->size = 8323072ull;
            if (!gFB->vramGrant(r)) break;
            gVramTestN++;
        }
        kprintf("NVRM-fb: vramtest: holding %d x 8 MB\n", gVramTestN);
    } else {
        int n = gVramTestN;
        while (gVramTestN > 0) { struct NVRMVramRequest *r = &gVramTest[--gVramTestN]; if (gVramTestMode == 1) r->kva = nullptr; gFB->vramRelease(r); }
        kprintf("NVRM-fb: vramtest: released %d (mode %d)\n", n, gVramTestMode);
    }
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vramtest, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, nvrmfb_vramtest_sysctl, "I",
            "grant N x 8 MB of VRAM through vramGrant (0 = release all)");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_vramtest_mode, CTLFLAG_RW | CTLFLAG_LOCKED, &gVramTestMode, 0, "1 = release without the kernel unmap");
static int gFlipInterval = 1;
// gFlipLatch and the counters are defined above submitConfig, where the completion wait drives them.
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch, CTLFLAG_RW | CTLFLAG_LOCKED, &gFlipLatch, 0, "1 = a committed flip waits for its completion before a surface retires (0 = debug bypass, 2 = deferred: the next submit verifies it)");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_auto, CTLFLAG_RW | CTLFLAG_LOCKED, &gFlipLatchAuto, 0, "1 = at 143 Hz and above latch mode 1 runs as 2 (deferred); 0 = always wait");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, &gFlipLatchDeferred, 0, "flips verified by the next submit instead of waited for");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_waits, CTLFLAG_RD | CTLFLAG_LOCKED, &gFlipLatchWaits, 0, "flips that waited for completion");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_guard_cleared, CTLFLAG_RD | CTLFLAG_LOCKED, &gGuardCleared, 0, "1 once the boot guard was cleared this boot");
// Registered here and not with the other counters: those are registered from the first video-memory grant, which a
// card with no display to light never makes, and the headless clear is exactly the case NVRM has to be able to read.
static void fbGuardCleared(const char *why)
{
    static volatile SInt32 once;
    if (OSCompareAndSwap(0, 1, &once)) sysctl_register_oid(&sysctl__debug_nvrmfb_guard_cleared);
    nvrm_guard_display_up(why);
    gGuardCleared = 1;
}
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gFlipLatchTimeouts, 0, "flips not on the panel within a refresh period and a quarter of their submit (waited on to the stuck limit)");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_max_us, CTLFLAG_RD | CTLFLAG_LOCKED, &gFlipLatchMaxUs, 0, "longest submit-to-completion wait (us)");
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_latch_late, CTLFLAG_RD | CTLFLAG_LOCKED, &gFlipLatchLate, 0, "presents skipped because the previous flip was still on its way to the panel");
static int gFlipLean = 1;
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_lean, CTLFLAG_RW | CTLFLAG_LOCKED, &gFlipLean, 0, "1 = lean pure flip (surface only)");
static SInt64 gFlipUsSum, gFlipN, gFlipUsMax;
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_flip_interval, CTLFLAG_RW | CTLFLAG_LOCKED, &gFlipInterval, 0, "minPresentInterval of the pure (zero-copy) flip; tearing stays off");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_flip_us_sum, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gFlipUsSum, "microseconds spent in pure-flip applyModeSetConfig");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_flip_n, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gFlipN, "pure flips timed");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_flip_us_max, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gFlipUsMax, "the slowest pure flip, us");
static int gVramPrezero = 1;
static SInt64 gCntPrezeroHits, gCntPrezeroMisses, gCntPrezeroRefills, gCntPrezeroDrained, gCntPrezeroEvicted;
static SInt64 gCntPrezeroBlocked, gCntPrezeroBlockedZeroCold;
static SInt64 gLastPrezeroBlockedColdSlots, gLastPrezeroBlockedColdBytes;
static SInt64 gPrezeroPoolSlots, gPrezeroPoolBytes, gPrezeroMaxSlotsSeen, gPrezeroMaxBytesSeen;
SYSCTL_INT(_debug, OID_AUTO, nvrmfb_vram_prezero, CTLFLAG_RW | CTLFLAG_LOCKED, &gVramPrezero, 0, "1 = pre-zero fresh VRAM blocks off-lock for hot surface sizes (0 disables and drains)");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_hits, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroHits, "vramGrant hits served from fresh pre-zeroed supply");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_misses, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroMisses, "eligible vramGrant misses that ran foreground zeroing");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_refills, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroRefills, "fresh blocks pre-zeroed off-lock by background worker");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_drained, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroDrained, "unused pre-zeroed supply blocks freed on standby, stop, pressure, cold eviction, or disable");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_evicted, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroEvicted, "cold pre-zeroed supply blocks evicted by background worker to make room for hot sizes");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_blocked, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroBlocked, "times hot refill was blocked by the slot or byte cap");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_blocked_cold_slots, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gLastPrezeroBlockedColdSlots, "cold slots (sizes outside the 8 hot buckets) observed at the last blocked refill");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_blocked_cold_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gLastPrezeroBlockedColdBytes, "cold slot bytes observed at the last blocked refill");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_blocked_zero_cold, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gCntPrezeroBlockedZeroCold, "times hot refill was blocked with zero cold slots in the pool");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_pool_slots, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gPrezeroPoolSlots, "current pre-zeroed supply slots held in pool");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_pool_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gPrezeroPoolBytes, "current pre-zeroed supply bytes held in pool");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_max_slots, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gPrezeroMaxSlotsSeen, "high-water mark of pre-zeroed supply slots in a single framebuffer");
SYSCTL_QUAD(_debug, OID_AUTO, nvrmfb_vram_prezero_max_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gPrezeroMaxBytesSeen, "high-water mark of pre-zeroed supply bytes in a single framebuffer");
static bool gFbSysctl = false;
static void nvrmfbInstallSysctl(void)
{
    if (gFbSysctl) return; gFbSysctl = true;
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_grants);   sysctl_register_oid(&sysctl__debug_nvrmfb_vram_grant_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_releases); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_release_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_refused_budget); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_refused_frag);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_refused_rm);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_mapped_bytes); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_budget_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_display_bytes); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_display_aware);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_hits); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_misses);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_refills); sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_drained);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_evicted);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_blocked);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_blocked_cold_slots);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_blocked_cold_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_blocked_zero_cold);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_pool_slots);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_pool_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_max_slots);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vram_prezero_max_bytes);
    sysctl_register_oid(&sysctl__debug_nvrmfb_vramtest); sysctl_register_oid(&sysctl__debug_nvrmfb_vramtest_mode);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_interval); sysctl_register_oid(&sysctl__debug_nvrmfb_flip_us_sum);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_n); sysctl_register_oid(&sysctl__debug_nvrmfb_flip_us_max);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_lean);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch); sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_waits);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_timeouts); sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_max_us);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_late); sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_deferred);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_latched);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_busy);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_failed);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_queued);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_deferred);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_gpu);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_gpu_completed);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_gpu_quarantined);
    sysctl_register_oid(&sysctl__debug_nvrmfb_copy_present_gpu_us);
#define COPY_HEAD_OIDS(n) &sysctl__debug_nvrmfb_copy_present_latched_h##n, &sysctl__debug_nvrmfb_copy_present_gpu_h##n
    struct sysctl_oid *headCounters[] = {
        COPY_HEAD_OIDS(0), COPY_HEAD_OIDS(1), COPY_HEAD_OIDS(2), COPY_HEAD_OIDS(3),
        COPY_HEAD_OIDS(4), COPY_HEAD_OIDS(5), COPY_HEAD_OIDS(6), COPY_HEAD_OIDS(7),
    };
#undef COPY_HEAD_OIDS
    for (auto *oid : headCounters) sysctl_register_oid(oid);
    sysctl_register_oid(&sysctl__debug_nvrmfb_flip_latch_auto);
}

static inline void prezeroUpdateMax(SInt64 *slot, SInt64 val)
{
    SInt64 cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while (val > cur && !__atomic_compare_exchange_n(slot, &cur, val, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

bool NVRMNVDAFramebuffer::prezeroIsHotSizeLocked(NvU64 sz) const
{
    for (unsigned b = 0; b < kPrezeroMaxBuckets; b++) {
        if (fPrezeroBuckets[b].size == sz) return true;
    }
    return false;
}

void NVRMNVDAFramebuffer::prezeroCountColdLocked(unsigned *coldSlotsOut, NvU64 *coldBytesOut) const
{
    unsigned slots = 0;
    NvU64 bytes = 0;
    for (unsigned i = 0; i < fPrezeroCount; i++) {
        if (!prezeroIsHotSizeLocked(fPrezeroSlots[i].size)) {
            slots++;
            bytes += fPrezeroSlots[i].size;
        }
    }
    if (coldSlotsOut) *coldSlotsOut = slots;
    if (coldBytesOut) *coldBytesOut = bytes;
}

NvU64 NVRMNVDAFramebuffer::prezeroPickNextLocked(bool *needEvictOut, bool recordBlocked) const
{
    if (needEvictOut) *needEvictOut = false;
    if (fPrezeroSuspended || !gVramPrezero || OSAddAtomic(0, (volatile SInt32 *)&fStopping)) return 0;

    NvU64 hottestWant = 0;
    uint64_t hottestStamp = 0;
    NvU64 fitWant = 0;
    uint64_t fitStamp = 0;
    for (unsigned b = 0; b < kPrezeroMaxBuckets; b++) {
        const NvU64 sz = fPrezeroBuckets[b].size;
        if (!sz || sz > kPrezeroMaxBlock) continue;
        unsigned have = 0;
        for (unsigned i = 0; i < fPrezeroCount; i++) if (fPrezeroSlots[i].size == sz) have++;
        if (have >= kPrezeroPerBucket) continue;
        const uint64_t st = fPrezeroBuckets[b].stamp;
        if (!hottestWant || st > hottestStamp) {
            hottestWant = sz;
            hottestStamp = st;
        }
        if (fPrezeroCount < kPrezeroMaxSlots && fPrezeroBytes + sz <= kPrezeroMaxBytes) {
            if (!fitWant || st > fitStamp) {
                fitWant = sz;
                fitStamp = st;
            }
        }
    }

    if (!hottestWant) return 0;
    if (fPrezeroCount < kPrezeroMaxSlots && fPrezeroBytes + hottestWant <= kPrezeroMaxBytes) {
        return hottestWant;
    }

    unsigned coldSlots = 0;
    NvU64 coldBytes = 0;
    prezeroCountColdLocked(&coldSlots, &coldBytes);
    if (recordBlocked || !coldSlots) {
        OSAddAtomic64(1, &gCntPrezeroBlocked);
        __atomic_store_n(&gLastPrezeroBlockedColdSlots, (SInt64)coldSlots, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastPrezeroBlockedColdBytes, (SInt64)coldBytes, __ATOMIC_RELAXED);
        if (!coldSlots) OSAddAtomic64(1, &gCntPrezeroBlockedZeroCold);
    }
    if (!coldSlots || !needEvictOut) {
        return fitWant;
    }
    *needEvictOut = true;
    return 0;
}

bool NVRMNVDAFramebuffer::prezeroEvictOneLocked(NVPrezeroSlot *victimOut)
{
    if (!victimOut) return false;
    if (fPrezeroSuspended || !gVramPrezero || OSAddAtomic(0, (volatile SInt32 *)&fStopping)) return false;

    NvU64 hottestWant = 0;
    uint64_t hottestStamp = 0;
    for (unsigned b = 0; b < kPrezeroMaxBuckets; b++) {
        const NvU64 sz = fPrezeroBuckets[b].size;
        if (!sz || sz > kPrezeroMaxBlock) continue;
        unsigned have = 0;
        for (unsigned i = 0; i < fPrezeroCount; i++) if (fPrezeroSlots[i].size == sz) have++;
        if (have >= kPrezeroPerBucket) continue;
        if (!hottestWant || fPrezeroBuckets[b].stamp > hottestStamp) {
            hottestWant = sz;
            hottestStamp = fPrezeroBuckets[b].stamp;
        }
    }
    if (!hottestWant) return false;
    if (fPrezeroCount < kPrezeroMaxSlots && fPrezeroBytes + hottestWant <= kPrezeroMaxBytes) return false;

    for (unsigned i = 0; i < fPrezeroCount; i++) {
        if (!prezeroIsHotSizeLocked(fPrezeroSlots[i].size)) {
            const NVPrezeroSlot s = fPrezeroSlots[i];
            *victimOut = s;
            fPrezeroSlots[i] = fPrezeroSlots[--fPrezeroCount];
            fPrezeroBytes -= s.size;
            OSAddAtomic64(-1, &gPrezeroPoolSlots);
            OSAddAtomic64(-(SInt64)s.size, &gPrezeroPoolBytes);
            return true;
        }
    }
    return false;
}

bool NVRMNVDAFramebuffer::prezeroDrain(bool suspendAndWait)
{
    if (!fPrezeroLock) return true;
    IORecursiveLock *gateLock = nullptr;
    bool empty = false;
    IOLockLock(fPrezeroLock);
    if (suspendAndWait) {
        fPrezeroSuspended = true;
        while (fPrezeroWorking) IOLockSleep(fPrezeroLock, &fPrezeroWorking, THREAD_UNINT);
    }
    empty = (fPrezeroCount == 0);
    gateLock = fPrezeroGateLock;
    IOLockUnlock(fPrezeroLock);
    if (empty) return true;
    if (!gateLock) gateLock = startLock();
    if (!gateLock) return false;
    IORecursiveLockLock(gateLock);
    const bool ok = prezeroDrainUnderGate();
    IORecursiveLockUnlock(gateLock);
    return ok;
}

bool NVRMNVDAFramebuffer::prezeroDrainUnderGate(NvU64 minBytes)
{
    if (!fPrezeroLock) return true;
    NVPrezeroSlot gone[kPrezeroMaxSlots];
    unsigned n = 0;
    NvU64 drainedBytes = 0;
    IOLockLock(fPrezeroLock);
    if (minBytes == 0) {
        n = fPrezeroCount;
        drainedBytes = fPrezeroBytes;
        for (unsigned i = 0; i < n; i++) gone[i] = fPrezeroSlots[i];
        fPrezeroCount = 0;
        fPrezeroBytes = 0;
    } else if (minBytes > fPrezeroBytes) {
        IOLockUnlock(fPrezeroLock);
        return false;
    } else {
        unsigned i = 0;
        while (i < fPrezeroCount && drainedBytes < minBytes) {
            if (!prezeroIsHotSizeLocked(fPrezeroSlots[i].size)) {
                const NVPrezeroSlot s = fPrezeroSlots[i];
                gone[n++] = s;
                fPrezeroSlots[i] = fPrezeroSlots[--fPrezeroCount];
                fPrezeroBytes -= s.size;
                drainedBytes += s.size;
            } else {
                i++;
            }
        }
        while (fPrezeroCount > 0 && drainedBytes < minBytes) {
            const NVPrezeroSlot s = fPrezeroSlots[--fPrezeroCount];
            gone[n++] = s;
            fPrezeroBytes -= s.size;
            drainedBytes += s.size;
        }
    }
    if (n) {
        OSAddAtomic64(-(SInt64)n, &gPrezeroPoolSlots);
        OSAddAtomic64(-(SInt64)drainedBytes, &gPrezeroPoolBytes);
    }
    IOLockUnlock(fPrezeroLock);
    for (unsigned i = 0; i < n; i++) {
        if (gone[i].kva) gone[i].kms->unmapMemory(gone[i].dev, gone[i].mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, gone[i].kva);
        gone[i].kms->freeMemory(gone[i].dev, gone[i].mem);
        OSAddAtomic64(-(SInt64)gone[i].size, &gVramMappedBytes);
        OSAddAtomic64(1, &gCntPrezeroDrained);
    }
    return (minBytes == 0) || (drainedBytes >= minBytes);
}

void NVRMNVDAFramebuffer::prezeroFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    if (!me) return;
    NVRMCallReference callRef(me);
    if (!me->fPrezeroLock) return;

    bool needEvict = false;
    NvU64 want = 0;
    IORecursiveLock *gateLock = nullptr;

    IOLockLock(me->fPrezeroLock);
    if (me->fPrezeroWorking) { IOLockUnlock(me->fPrezeroLock); return; }
    want = me->prezeroPickNextLocked(&needEvict, true);
    if (!want && !needEvict) { IOLockUnlock(me->fPrezeroLock); return; }
    gateLock = me->fPrezeroGateLock;
    me->fPrezeroWorking = true;
    IOLockUnlock(me->fPrezeroLock);

    if (!gateLock) gateLock = startLock();
    if (!gateLock) {
        IOLockLock(me->fPrezeroLock);
        me->fPrezeroWorking = false;
        IOLockWakeup(me->fPrezeroLock, &me->fPrezeroWorking, false);
        IOLockUnlock(me->fPrezeroLock);
        return;
    }

    unsigned evictAttempts = 0;
    bool havePlan = true;
    bool blockedRecorded = needEvict;
    for (unsigned step = 0; step < kPrezeroMaxSlots; step++) {
        for (;;) {
            if (!havePlan) {
                needEvict = false;
                IOLockLock(me->fPrezeroLock);
                want = me->prezeroPickNextLocked(&needEvict, !blockedRecorded);
                IOLockUnlock(me->fPrezeroLock);
                if (needEvict) blockedRecorded = true;
            }
            havePlan = false;
            if (!needEvict) break;
            if (evictAttempts >= kPrezeroMaxSlots) {
                IOLockLock(me->fPrezeroLock);
                want = me->prezeroPickNextLocked(nullptr, false);
                IOLockUnlock(me->fPrezeroLock);
                break;
            }

            evictAttempts++;
            IORecursiveLockLock(gateLock);
            NVPrezeroSlot victim = {};
            bool gotVictim = false;
            IOLockLock(me->fPrezeroLock);
            gotVictim = me->prezeroEvictOneLocked(&victim);
            IOLockUnlock(me->fPrezeroLock);
            if (gotVictim) {
                if (victim.kva) victim.kms->unmapMemory(victim.dev, victim.mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, victim.kva);
                victim.kms->freeMemory(victim.dev, victim.mem);
                OSAddAtomic64(-(SInt64)victim.size, &gVramMappedBytes);
                OSAddAtomic64(1, &gCntPrezeroDrained);
                OSAddAtomic64(1, &gCntPrezeroEvicted);
            }
            IORecursiveLockUnlock(gateLock);
        }
        blockedRecorded = false;
        if (!want) break;

        const NvU64 allocSize = want;
        struct NvKmsKapiFunctionsTable *allocKms = nullptr;
        struct NvKmsKapiDevice *allocDev = nullptr;
        struct NvKmsKapiMemory *mem = nullptr;
        void *kva = nullptr;
        NvU64 phys = 0;
        {
            IORecursiveLockLock(gateLock);
            bool ok = false;
            if (!OSAddAtomic(0, &me->fStopping) && !me->fSysSlept && me->fKms && me->fDev
                && me->fBarLen >= kPrezeroMinBar1 && gVramPrezero) {
                const SInt64 budget = (SInt64)nvrmSurfaceBudget(me->fBarLen, gVramDisplayBytes);
                const SInt64 cap = (budget * 3) / 4;
                const SInt64 before = OSAddAtomic64((SInt64)allocSize, &gVramMappedBytes) + gVramParkedBytes;
                if (before + (SInt64)allocSize > cap) {
                    OSAddAtomic64(-(SInt64)allocSize, &gVramMappedBytes);
                } else {
                    struct NvKmsKapiAllocateMemoryParams mp; nvu_zero(&mp, sizeof mp);
                    NvU8 compressible = 0;
                    mp.layout = NvKmsSurfaceMemoryLayoutPitch;
                    mp.type   = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
                    mp.size   = allocSize;
                    mp.useVideoMemory = NV_TRUE;
                    mp.compressible   = &compressible;
                    struct NvKmsKapiMemory *m = me->fKms->allocateMemory(me->fDev, &mp);
                    if (!m) {
                        OSAddAtomic64(-(SInt64)allocSize, &gVramMappedBytes);
                    } else {
                        void *k = nullptr;
                        if (!me->fKms->mapMemory(me->fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k) || !k) {
                            me->fKms->freeMemory(me->fDev, m);
                            OSAddAtomic64(-(SInt64)allocSize, &gVramMappedBytes);
                        } else {
                            const NvU64 p = me->fPhysForVa ? me->fPhysForVa(k) : 0;
                            const bool onScanout = p && me->fPhys && me->fSize && p < (me->fPhys + me->fSize) && (p + allocSize) > me->fPhys;
                            const bool onConsole = p && me->fConsPhys && me->fConsSize && p < (me->fConsPhys + me->fConsSize) && (p + allocSize) > me->fConsPhys;
                            if (!p || onScanout || onConsole) {
                                me->fKms->unmapMemory(me->fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, k);
                                me->fKms->freeMemory(me->fDev, m);
                                OSAddAtomic64(-(SInt64)allocSize, &gVramMappedBytes);
                            } else {
                                allocKms = me->fKms; allocDev = me->fDev;
                                mem = m; kva = k; phys = p;
                                ok = true;
                            }
                        }
                    }
                }
            }
            IORecursiveLockUnlock(gateLock);
            if (!ok) break;
        }

        nvu_zero_wide(kva, (size_t)allocSize);
        volatile NvU64 *q = (volatile NvU64 *)kva;
        q[0] = 0x5A5AA5A5C0FFEE01ull;
        const NvU64 back = q[0];
        q[0] = 0;
        const bool live = (back == 0x5A5AA5A5C0FFEE01ull);

        bool stored = false;
        IOLockLock(me->fPrezeroLock);
        if (live && !me->fPrezeroSuspended && gVramPrezero && !OSAddAtomic(0, &me->fStopping)
            && me->fPrezeroCount < kPrezeroMaxSlots && me->fPrezeroBytes + allocSize <= kPrezeroMaxBytes) {
            me->fPrezeroGateLock = gateLock;
            me->fPrezeroSlots[me->fPrezeroCount++] = {allocKms, allocDev, mem, kva, phys, allocSize};
            me->fPrezeroBytes += allocSize;
            OSAddAtomic64(1, &gCntPrezeroRefills);
            OSAddAtomic64(1, &gPrezeroPoolSlots);
            OSAddAtomic64((SInt64)allocSize, &gPrezeroPoolBytes);
            prezeroUpdateMax(&gPrezeroMaxSlotsSeen, (SInt64)me->fPrezeroCount);
            prezeroUpdateMax(&gPrezeroMaxBytesSeen, (SInt64)me->fPrezeroBytes);
            stored = true;
        }
        IOLockUnlock(me->fPrezeroLock);

        if (!stored) {
            IORecursiveLockLock(gateLock);
            allocKms->unmapMemory(allocDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);
            allocKms->freeMemory(allocDev, mem);
            OSAddAtomic64(-(SInt64)allocSize, &gVramMappedBytes);
            IORecursiveLockUnlock(gateLock);
            break;
        }
    }

    IOLockLock(me->fPrezeroLock);
    me->fPrezeroWorking = false;
    IOLockWakeup(me->fPrezeroLock, &me->fPrezeroWorking, false);
    IOLockUnlock(me->fPrezeroLock);
}

bool NVRMNVDAFramebuffer::vramGrant(struct NVRMVramRequest *r)
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    nvrmfbInstallSysctl();
    r->phys = 0; r->kva = nullptr; r->handle = nullptr; r->actualSize = 0; r->mappedTotal = 0;
    if (!fKms || !fDev) { FBLOG("nvAllocVram: no NVKMS device yet"); return false; }
    NvU64 want = (r->size + 0xFFFFull) & ~0xFFFFull;
    if (!want) return false;

    if (!gVramPrezero) {
        prezeroDrainUnderGate();
    } else if (fBarLen >= kPrezeroMinBar1 && want <= kPrezeroMaxBlock && fPrezeroLock) {
        NVPrezeroSlot hit = {};
        bool gotHit = false;
        bool needRefill = false;
        IOLockLock(fPrezeroLock);
        if (!fPrezeroSuspended) {
            const uint64_t tick = ++fPrezeroTick;
            int bIdx = -1, emptyIdx = -1, oldestIdx = 0;
            for (unsigned b = 0; b < kPrezeroMaxBuckets; b++) {
                if (fPrezeroBuckets[b].size == want) { bIdx = (int)b; break; }
                if (!fPrezeroBuckets[b].size && emptyIdx < 0) emptyIdx = (int)b;
                if (fPrezeroBuckets[b].stamp < fPrezeroBuckets[oldestIdx].stamp) oldestIdx = (int)b;
            }
            const int useIdx = bIdx >= 0 ? bIdx : (emptyIdx >= 0 ? emptyIdx : oldestIdx);
            fPrezeroBuckets[useIdx].size = want;
            fPrezeroBuckets[useIdx].stamp = tick;

            unsigned sameAfter = 0;
            for (unsigned i = 0; i < fPrezeroCount; i++) {
                if (!gotHit && fPrezeroSlots[i].size == want) {
                    hit = fPrezeroSlots[i];
                    fPrezeroSlots[i] = fPrezeroSlots[--fPrezeroCount];
                    fPrezeroBytes -= hit.size;
                    OSAddAtomic64(-1, &gPrezeroPoolSlots);
                    OSAddAtomic64(-(SInt64)hit.size, &gPrezeroPoolBytes);
                    gotHit = true;
                    if (i < fPrezeroCount && fPrezeroSlots[i].size == want) sameAfter++;
                } else if (fPrezeroSlots[i].size == want) {
                    sameAfter++;
                }
            }
            if (!fPrezeroWorking && sameAfter < kPrezeroPerBucket) {
                if (fPrezeroCount < kPrezeroMaxSlots && fPrezeroBytes + want <= kPrezeroMaxBytes) {
                    needRefill = true;
                } else {
                    unsigned coldSlots = 0;
                    NvU64 coldBytes = 0;
                    prezeroCountColdLocked(&coldSlots, &coldBytes);
                    if (coldSlots > 0) {
                        needRefill = true;
                    } else {
                        OSAddAtomic64(1, &gCntPrezeroBlocked);
                        __atomic_store_n(&gLastPrezeroBlockedColdSlots, 0, __ATOMIC_RELAXED);
                        __atomic_store_n(&gLastPrezeroBlockedColdBytes, 0, __ATOMIC_RELAXED);
                        OSAddAtomic64(1, &gCntPrezeroBlockedZeroCold);
                    }
                }
            }
        }
        IOLockUnlock(fPrezeroLock);

        if (needRefill && fPrezeroCall && !OSAddAtomic(0, &fStopping)) scheduleCall(fPrezeroCall, 0);
        if (gotHit) {
            const bool onScanout = hit.phys && fPhys && fSize && hit.phys < (fPhys + fSize) && (hit.phys + hit.size) > fPhys;
            const bool onConsole = hit.phys && fConsPhys && fConsSize && hit.phys < (fConsPhys + fConsSize) && (hit.phys + hit.size) > fConsPhys;
            if (onScanout || onConsole) {
                fKms->unmapMemory(fDev, hit.mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, hit.kva);
                fKms->freeMemory(fDev, hit.mem);
                OSAddAtomic64(-(SInt64)hit.size, &gVramMappedBytes);
                OSAddAtomic64(1, &gCntPrezeroDrained);
            } else {
                const UInt64 allocationCookie = gAllocations.insert(hit.mem, hit.size);
                if (!allocationCookie) {
                    fKms->unmapMemory(fDev, hit.mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, hit.kva);
                    fKms->freeMemory(fDev, hit.mem);
                    OSAddAtomic64(-(SInt64)hit.size, &gVramMappedBytes);
                    OSAddAtomic64(1, &gCntPrezeroDrained);
                    return false;
                }
                r->allocationCookie = allocationCookie;
                if (fBar1Base && hit.phys >= fBar1Base) nvrmHolesAdd(&gVramHoles, hit.phys - fBar1Base, hit.size);
                advanceFlipEpoch();
                r->handle = hit.mem; r->kva = hit.kva; r->phys = (unsigned long long)hit.phys;
                r->actualSize = (unsigned long long)hit.size;
                r->mappedTotal = (unsigned long long)(OSAddAtomic64(0, &gVramMappedBytes) + gVramParkedBytes);
                fVramGrants++;
                OSAddAtomic64(1, &gCntGrant); OSAddAtomic64((SInt64)hit.size, &gCntGrantBytes);
                OSAddAtomic64(1, &gCntPrezeroHits);
                return true;
            }
        } else {
            OSAddAtomic64(1, &gCntPrezeroMisses);
        }
    }

    const SInt64 budget = (SInt64)nvrmSurfaceBudget(fBarLen, gVramDisplayBytes);
    gVramBudgetBytes = budget;
    // Parked blocks keep their BAR1 mapping (see below), so they count against the budget. On a 256 MB BAR1 (every
    // GTX 16, boards without Resizable BAR) the park ceiling is the smaller one, so surfaces keep most of the budget.
    SInt64 before = OSAddAtomic64((SInt64)want, &gVramMappedBytes) + gVramParkedBytes;
    if (before + (SInt64)want > budget) {
        OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);
        if (fPrezeroLock) {
            const NvU64 deficit = (NvU64)((before + (SInt64)want) - budget);
            if (prezeroDrainUnderGate(deficit)) {
                before = OSAddAtomic64((SInt64)want, &gVramMappedBytes) + gVramParkedBytes;
                if (before + (SInt64)want > budget) OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);
            }
        }
    }
    if (before + (SInt64)want > budget) {
        // A full 256 MB window is refused thousands of times in a session (one size, retried every frame: 1,413 lines in
        // one user log), and each line costs a kernel log write on the path that is already out of room. Log the first
        // eight, then every 256th with the running count, and say once who holds the window: grants against releases
        // tell a working set from a leak.
        static volatile SInt32 refused = 0;
        const SInt32 nRefused = OSIncrementAtomic(&refused) + 1;
        OSAddAtomic64(1, &gCntRefusedBudget);
        if (nRefused <= 8 || (nRefused & 255) == 0)
            FBLOG("nvAllocVram(%llu): REFUSED (#%d) — BAR1 budget spent (%lld of %llu bytes). "
                  "This is the resizable-BAR ceiling, not a VRAM shortage.",
                  (unsigned long long)want, (int)nRefused, (long long)before, (unsigned long long)budget);
        if (nRefused == 1)
            FBLOG("BAR1 full: %lld grants (%lld bytes) vs %lld releases (%lld bytes); live %lld, console parks %lld bytes "
                  "in %d slots, display %lld, budget %lld, BAR1 %llu",
                  (long long)gCntGrant, (long long)gCntGrantBytes, (long long)gCntRelease, (long long)gCntReleaseBytes,
                  (long long)gVramMappedBytes, (long long)gVramParkedBytes, gNParkedForever, (long long)gVramDisplayBytes,
                  (long long)budget, (unsigned long long)fBarLen);
        return false;
    }

    struct NvKmsKapiMemory *mem = nullptr; void *kva = nullptr; NvU64 phys = 0;

    for (int attempt = 0; attempt < 8 && !mem; attempt++) {
        struct NvKmsKapiAllocateMemoryParams mp; nvu_zero(&mp, sizeof mp);
        NvU8 compressible = 0;
        mp.layout = NvKmsSurfaceMemoryLayoutPitch;
        mp.type   = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
        mp.size   = want;
        mp.useVideoMemory = NV_TRUE;
        mp.compressible   = &compressible;
        struct NvKmsKapiMemory *m = fKms->allocateMemory(fDev, &mp);
        // Both failures print what the budget counted at that moment: the real BAR1 limit of a 256 MB window is
        // somewhere under the budget, and only these lines can show where.
        if (!m) { FBLOG("nvAllocVram(%llu): allocateMemory failed (mapped %lld + parked %lld of %lld budget, BAR1 %llu)",
                        (unsigned long long)want, (long long)gVramMappedBytes, (long long)gVramParkedBytes, (long long)budget,
                        (unsigned long long)fBarLen); break; }
        void *k = nullptr;
        if (!fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k) || !k) {
            // Bytes under the budget but no hole big enough is fragmentation, not a full window: say which, with the
            // largest hole of the ranges this driver was given (RM's own mappings are not in the table).
            const unsigned long long hole = nvrmHolesLargest(&gVramHoles, fBarLen);
            OSAddAtomic64(1, hole < want ? &gCntRefusedFrag : &gCntRefusedRm);
            FBLOG("nvAllocVram(%llu): mapMemory(KERNEL) failed (mapped %lld + parked %lld of %lld budget, BAR1 %llu) - "
                  "largest free hole %llu bytes over %d recorded ranges: %s",
                  (unsigned long long)want, (long long)gVramMappedBytes, (long long)gVramParkedBytes, (long long)budget,
                  (unsigned long long)fBarLen, hole, gVramHoles.n,
                  hole < want ? "FRAGMENTED (free bytes exist, no hole fits)" : "a hole fits, so RM's own mappings hold the rest");
            fKms->freeMemory(fDev, m); break;
        }
        NvU64 p = fPhysForVa ? fPhysForVa(k) : 0;
        bool onScanout = p && fPhys  && fSize     && p < (fPhys + fSize)         && (p + want) > fPhys;
        bool onConsole = p && fConsPhys && fConsSize && p < (fConsPhys + fConsSize) && (p + want) > fConsPhys;
        if (!p) {
            // No physical address means RM's mapping table could not record this mapping. Parking it would hold one
            // more mapping per attempt and the next attempt fails the same way: release it and refuse this request.
            FBLOG("nvAllocVram(%llu): attempt %d has no physical address — released, request refused (RM mapping table full?)",
                  (unsigned long long)want, attempt);
            fKms->unmapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, k); fKms->freeMemory(fDev, m);
            break;
        }
        if (onScanout || onConsole) {
            FBLOG("nvAllocVram: attempt %d phys 0x%llx %s — parking it and rolling again",
                  attempt, (unsigned long long)p,
                  !p ? "has no physical address" : onScanout ? "OVERLAPS THE SCANOUT" : "OVERLAPS THE CONSOLE");
            if (gNParkedForever < (int)(sizeof gParkedForever / sizeof gParkedForever[0]) &&
                gVramParkedBytes + (SInt64)want <= nvrmParkCeiling(fBarLen)) {
                // kept allocated AND mapped: the overlap is judged by the BAR1 address of this mapping, so unmapping
                // it hands that address straight back and the next allocation lands on the console again (one machine
                // logged the same address 600 times, every attempt refused: black screen with a cursor)
                gParkedForever[gNParkedForever].m = m;
                gParkedForever[gNParkedForever].k = k;
                gParkedForever[gNParkedForever].n = want;
                gNParkedForever++;
                OSAddAtomic64((SInt64)want, &gVramParkedBytes);
            } else {
                fKms->unmapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, k); fKms->freeMemory(fDev, m);
                // A surface larger than the park ceiling (a 3840x2560 desktop is 37.5 MB, the ceiling on a 256 MB BAR1
                // is 32 MB) was never parked, so the same address came back on every attempt. Hold only the part of
                // the range that overlaps instead: a guard block from this address to the end of the console or
                // scanout, which the allocator hands out at the address just freed.
                const NvU64 rEnd = onScanout ? fPhys + fSize : fConsPhys + fConsSize;
                const NvU64 g = (p && rEnd > p) ? ((rEnd - p) + 0x1FFFFFull) & ~0x1FFFFFull : 0;
                bool guarded = false;
                if (g && g < want && gNParkedForever < (int)(sizeof gParkedForever / sizeof gParkedForever[0]) &&
                    gVramParkedBytes + (SInt64)g <= nvrmParkCeiling(fBarLen)) {
                    struct NvKmsKapiAllocateMemoryParams gp; nvu_zero(&gp, sizeof gp);
                    NvU8 gc = 0;
                    gp.layout = NvKmsSurfaceMemoryLayoutPitch; gp.type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
                    gp.size = g; gp.useVideoMemory = NV_TRUE; gp.compressible = &gc;
                    struct NvKmsKapiMemory *gm = fKms->allocateMemory(fDev, &gp);
                    void *gk = nullptr;
                    if (gm && fKms->mapMemory(fDev, gm, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &gk) && gk) {
                        const NvU64 gpa = fPhysForVa ? fPhysForVa(gk) : 0;
                        const NvU64 rStart = onScanout ? fPhys : fConsPhys;
                        if (gpa && gpa < rEnd && gpa + g > rStart) {
                            gParkedForever[gNParkedForever].m = gm;
                            gParkedForever[gNParkedForever].k = gk;
                            gParkedForever[gNParkedForever].n = g;
                            gNParkedForever++;
                            OSAddAtomic64((SInt64)g, &gVramParkedBytes);
                            guarded = true;
                        } else {
                            fKms->unmapMemory(fDev, gm, NVKMS_KAPI_MAPPING_TYPE_KERNEL, gk); fKms->freeMemory(fDev, gm);
                        }
                    } else if (gm) {
                        fKms->freeMemory(fDev, gm);
                    }
                }
                FBLOG("nvAllocVram: %llu bytes cannot be parked (%lld bytes parked over %d slots) — %s",
                      (unsigned long long)want, (long long)gVramParkedBytes, gNParkedForever,
                      guarded ? "holding a guard block over the overlap instead" : "released, no guard block placed");
            }
            continue;
        }
        mem = m; kva = k; phys = p;
    }
    if (!mem) {
        OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);
        // Who holds the window, once per boot: a 256 MB BAR1 that fills up cannot be told apart from a leak by the
        // failure lines alone; grants against releases can.
        static volatile SInt32 said = 0;
        if (OSCompareAndSwap(0, 1, &said))
            FBLOG("BAR1 full: %lld grants (%lld bytes) vs %lld releases (%lld bytes); live %lld, console parks %lld bytes "
                  "in %d slots, display %lld, budget %lld, BAR1 %llu",
                  (long long)gCntGrant, (long long)gCntGrantBytes, (long long)gCntRelease, (long long)gCntReleaseBytes,
                  (long long)gVramMappedBytes, (long long)gVramParkedBytes, gNParkedForever, (long long)gVramDisplayBytes,
                  (long long)budget, (unsigned long long)fBarLen);
        return false;
    }

    nvu_zero_wide(kva, (size_t)want);
    volatile NvU64 *q = (volatile NvU64 *)kva;
    q[0] = 0x5A5AA5A5C0FFEE01ull;
    NvU64 back = q[0];
    q[0] = 0;
    if (back != 0x5A5AA5A5C0FFEE01ull) {
        FBLOG("nvAllocVram(%llu): kva %s phys <phys> WROTE 0x5A5AA5A5C0FFEE01 AND READ 0x%llx — "
              "the aperture is not live; refusing to hand this out",
              (unsigned long long)want, kva ? "set" : "null", (unsigned long long)back);
        fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);
        fKms->freeMemory(fDev, mem);
        OSAddAtomic64(-(SInt64)want, &gVramMappedBytes);
        return false;
    }

    const UInt64 allocationCookie = gAllocations.insert(mem, want);
    if (!allocationCookie) {
        fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);
        fKms->freeMemory(fDev, mem); OSAddAtomic64(-(SInt64)want, &gVramMappedBytes); return false;
    }
    r->allocationCookie = allocationCookie;
    if (fBar1Base && phys >= fBar1Base) nvrmHolesAdd(&gVramHoles, phys - fBar1Base, want);
    advanceFlipEpoch();   // before the caller can see this memory, so it can never match an entry made for a freed one
    r->handle = mem; r->kva = kva; r->phys = (unsigned long long)phys;
    r->actualSize = (unsigned long long)want;
    r->mappedTotal = (unsigned long long)(before + (SInt64)want);
    fVramGrants++;
    OSAddAtomic64(1, &gCntGrant); OSAddAtomic64((SInt64)want, &gCntGrantBytes);
    if (fVramGrantLogged < 16) { fVramGrantLogged++;
        FBLOG("nvAllocVram #%u: %llu bytes REAL VRAM — kva %s phys <phys>  [BAR1 %llu / %llu]",
              fVramGrants, (unsigned long long)want, kva ? "set" : "null",
              r->mappedTotal, (unsigned long long)budget); }
    return true;
}

bool NVRMNVDAFramebuffer::vramRelease(struct NVRMVramRequest *r)
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    struct NvKmsKapiMemory *mem = (struct NvKmsKapiMemory *)r->handle;
    if (!mem || !fKms || !fDev) return false;
    if (!gAllocations.remove(mem, r->allocationCookie)) return false;
    advanceFlipEpoch();   // every cached surface made before this free stops matching (see gFlipEpoch)
    if (r->kva) fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, r->kva);
    fKms->freeMemory(fDev, mem);
    if (fBar1Base && r->phys >= fBar1Base && r->actualSize) nvrmHolesRemove(&gVramHoles, r->phys - fBar1Base, r->actualSize);
    if (r->actualSize) OSAddAtomic64(-(SInt64)r->actualSize, &gVramMappedBytes);
    OSAddAtomic64(1, &gCntRelease); OSAddAtomic64((SInt64)r->actualSize, &gCntReleaseBytes);
    r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->allocationCookie = 0;
    return true;
}

IOReturn NVRMNVDAFramebuffer::mapScanoutGpuVa(struct NVRMScanoutGpuVaRequest *r)
{
    if (!r || r->map.version != NVRM_GPUVA_ABI_VERSION || !r->map.hVirt || !r->map.size)
        return kIOReturnBadArgument;
    NVRMDisplayGate gate;
    if (!gate.valid()) return kIOReturnNoMemory;
    if (OSAddAtomic(0, &fStopping) || !fMem || !fPhys || !fDev) return kIOReturnNotReady;
    const NvU64 scanoutBytes = (NvU64)fPitch * fH;
    if (r->map.kapiDevice != fDev || r->phys != fPhys || !scanoutBytes || r->bytes != scanoutBytes ||
        r->map.size > fMemBytes)
        return kIOReturnBadArgument;

    IOService *rm = getProvider();
    while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
    if (!rm) return kIOReturnNotAttached;
    const OSSymbol *fn = OSSymbol::withCStringNoCopy(NVRM_GPUVA_FN_MAP);
    if (!fn) return kIOReturnNoMemory;

    // Use the home allocation and its real memory kind while the display gate
    // serializes changes to the scanout. RM also checks that power permits the map.
    auto map = r->map;
    map.kapiMemory = fMem;
    map.hMemory = 0;
    map.isVidmem = fScanoutBarBytes != 0;
    const IOReturn ret = rm->callPlatformFunction(fn, false, &map, nullptr, nullptr, nullptr);
    fn->release();
    r->map.status = map.status;
    r->map.hMemory = map.hMemory;
    r->map.gpuva = map.gpuva;
    return ret;
}

IOReturn NVRMNVDAFramebuffer::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                               void *param1, void *param2, void *param3, void *param4)
{
    bool isAlloc = functionName && functionName->isEqualTo(NVRM_VRAM_FN_ALLOC);
    bool isFree  = functionName && functionName->isEqualTo(NVRM_VRAM_FN_FREE);
    if (functionName && functionName->isEqualTo(NVRM_GPUVA_FN_MAP_SCANOUT))
        return mapScanoutGpuVa(static_cast<struct NVRMScanoutGpuVaRequest *>(param1));
    if (functionName && functionName->isEqualTo(NVRM_COPY_PRESENT_FN)) {
        const auto *request = static_cast<const NVRMCopyPresentRequest *>(param1);
        if (!request || request->version != NVRM_COPY_PRESENT_ABI_VERSION) return kIOReturnBadArgument;
        return presentCopiedFrame(*request, nullptr, 0,
                                  static_cast<NVRMCopyFrameTrace *>(param2));
    }
    if (functionName && functionName->isEqualTo(NVRM_COPY_PRESENT_VRAM_FN)) {
        const auto *vram = static_cast<const NVRMCopyVramPresentRequest *>(param1);
        if (!vram || vram->version != NVRM_COPY_PRESENT_ABI_VERSION || !vram->sourceMemory)
            return kIOReturnBadArgument;
        const NVRMCopyPresentRequest request = {vram->version, NV_IOP_FMT_BGRA, vram->width,
                                               vram->height, vram->pitch, nullptr};
        return presentCopiedFrame(request, static_cast<struct NvKmsKapiMemory *>(vram->sourceMemory),
                                  vram->allocationCookie, static_cast<NVRMCopyFrameTrace *>(param2));
    }
    if (functionName && functionName->isEqualTo("NVRMGpuPower")) {   // from NVRM: 0 standby, 1 resumed, 2 lost
        invalidateDdc();
        const uintptr_t st = (uintptr_t)param1;
        if (st == 0) {
            prezeroDrain(true);
            // RM publishes its suspended state and then waits here. Drain
            // a managed copy before NVKMS suspend and the BAR1 transition.
            if (managesScanoutCopy()) {
                NVRMDisplayGate gate;
                if (gate.valid()) {
                    NVRMHeadGate primary(startLock(), primaryGate(), true);
                    ++fScanoutGeneration;
                }
            }
            removeProperty("NVRMLastModeLinkBpc");
            if (fModeSet && fSurf) fHeadSlept = true;   // nvKmsSuspend shuts every head down
            fSysSlept = true;                            // the next power-on is a system wake (familyDidWake)
            FBLOG("GPU going to standby: head %u off with it", fHead);
        } else if (st == 1) {
            if (fPrezeroLock && !OSAddAtomic(0, &fStopping)) {
                if (prezeroDrain(false)) {
                    IOLockLock(fPrezeroLock);
                    if (!OSAddAtomic(0, &fStopping) && fPrezeroCount == 0) {
                        fPrezeroSuspended = false;
                    }
                    IOLockUnlock(fPrezeroLock);
                }
            }
            if (fGpuWake) scheduleCall(fGpuWake, 0);
        } else {
            prezeroDrain(true);
            FBLOG("GPU lost on wake: head %u stays dark (restart needed)", fHead);
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(NVRM_VRAM_FN_SCANOUT)) {
        struct NVRMVramRequest *r = (struct NVRMVramRequest *)param1;
        if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        const bool managed = managesScanoutCopy();
        NVRMDisplayGate gate(managed);
        if (managed && (!gate.valid() || fScanConsole || OSAddAtomic(0, &fStopping))) return kIOReturnNotReady;
        if (!fPhys || !fKva || !fPitch || !fH) { FBLOG("nvScanoutInfo: no scanout yet"); return kIOReturnNotReady; }
        r->phys       = fPhys;
        r->kva        = fKva;
        r->actualSize = (unsigned long long)fPitch * fH;
        r->width = fW; r->height = fH; r->pitch = fPitch;
        r->handle = fMem;
        r->flags = (fScan30 ? NVRM_VRAM_SCANOUT_30BIT : 0u) |
                   (fHeadSlept ? NVRM_VRAM_SCANOUT_ASLEEP : 0u);
        if (requiresScanoutCopy() && !fSurActive && !fHidden && !fConsoleAperture) {
            r->flags |= NVRM_VRAM_SCANOUT_MANAGED_COPY;
            if (fScan30 || fScanWant30) r->flags |= NVRM_VRAM_SCANOUT_COPY_ONLY;
            if (canFlipL10r()) r->flags |= NVRM_VRAM_SCANOUT_L10R_FLIP;
            r->allocationCookie = fScanoutGeneration;
        }
        if (managesScanoutCopy() && !__atomic_load_n(&fHdrFrameReady, __ATOMIC_ACQUIRE))
            r->flags |= NVRM_VRAM_SCANOUT_REPORT_FRAME;
        // Asked once per frame: logging every answer was 92% of a 512 KiB Send-logs kernel log (1401 issue #16), about
        // 67 s of history. Log only when the answer changes.
        if (fPhys != fScanLogPhys || fW != fScanLogW || fH != fScanLogH || fPitch != fScanLogPitch) {
            fScanLogPhys = fPhys; fScanLogW = fW; fScanLogH = fH; fScanLogPitch = fPitch;
            FBLOG("nvScanoutInfo -> phys 0x%llx %ux%u pitch %u (%llu bytes)",
                  (unsigned long long)fPhys, fW, fH, fPitch, (unsigned long long)r->actualSize);
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(NVRM_VRAM_FN_COPY_SCANOUT)) {
        const auto *frame = static_cast<const NVRMScanoutCopy *>(param1);
        if (!frame || frame->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        auto *trace = static_cast<NVRMScanoutCopyTrace *>(param2);
        if (trace && (trace->version != NVRM_VRAM_COPY_TRACE_VERSION || trace->size < sizeof(*trace)))
            trace = nullptr; // Tracing is optional; an invalid sidecar must not alter copy behavior.
        return copyScanout(*frame, trace);
    }
    if (functionName && functionName->isEqualTo(NVRM_VRAM_FN_FRAME_READY)) {
        const auto *frame = static_cast<const NVRMVramRequest *>(param1);
        if (!frame || frame->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        NVRMDisplayGate gate;
        if (!gate.valid() || OSAddAtomic(0, &fStopping) || fSubmissionFaulted ||
            frame->handle != fMem || frame->width != fW || frame->height != fH || frame->pitch != fPitch)
            return kIOReturnNotReady;
        if (managesScanoutCopy()) noteHdrFrame();
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(NVRM_GPUVA_FN_HANDLES)) {
        struct NVRMRmHandles *h = (struct NVRMRmHandles *)param1;
        if (!h || h->version != NVRM_GPUVA_ABI_VERSION) return kIOReturnBadArgument;
        if (!fDev) { FBLOG("nvRmHandles: no kapi device yet"); return kIOReturnNotReady; }
        h->kapiDevice = fDev;
        h->hClient = 0; h->hDevice = 0; h->hSubDevice = 0;
        FBLOG("nvRmHandles -> kapiDevice %s", fDev ? "set" : "null");
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(NVRM_FLIP_L10R_FN))
        return presentFlipRequest(static_cast<NVRMFlipRequest *>(param1), true, true);
    if (functionName && functionName->isEqualTo("nvFlipToSurfacePure"))
        return presentFlipRequest(static_cast<NVRMFlipRequest *>(param1), true);
    if (functionName && functionName->isEqualTo(NVRM_FLIP_FN))
        return presentFlipRequest(static_cast<NVRMFlipRequest *>(param1), false);
    const char *name = functionName ? functionName->getCStringNoCopy() : "(null)";
    if (!isAlloc && !isFree)
        return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);

    struct NVRMVramRequest *r = (struct NVRMVramRequest *)param1;
    if (!r) return kIOReturnBadArgument;
    if (r->version != NVRM_VRAM_ABI_VERSION) {
        FBLOG("%s: ABI mismatch — caller says %u, we speak %u. REBUILD BOTH KEXTS.",
              name, r->version, NVRM_VRAM_ABI_VERSION);
        return kIOReturnUnsupported;
    }
    if (isAlloc) return vramGrant(r)   ? kIOReturnSuccess : kIOReturnNoMemory;
    return              vramRelease(r) ? kIOReturnSuccess : kIOReturnBadArgument;
}

void NVRMNVDAFramebuffer::teardownCopyScanout(CopyScanout &slot)
{
    if (!slot.memory) return;
    fKms->destroySurface(fDev, slot.surface);
    fKms->unmapMemory(fDev, slot.memory, NVKMS_KAPI_MAPPING_TYPE_KERNEL, slot.kva);
    fKms->freeMemory(fDev, slot.memory);
    if (slot.barBytes) OSAddAtomic64(-(SInt64)slot.barBytes, &gVramDisplayBytes);
    slot = {};
}

bool NVRMNVDAFramebuffer::prepareCopyScanout(CopyScanout &slot)
{
    if (slot.surface && slot.width == fW && slot.height == fH && slot.pitch == fPitch) return true;
    teardownCopyScanout(slot);
    const NvU64 size = ((NvU64)fPitch * fH + 0xffffull) & ~0xffffull;
    if (!size || size > (128ull << 20)) return false;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const bool video = attempt == 0;
        // Do not use aperture space already committed to compositor surfaces.
        if (video && fBarLen && gVramMappedBytes + gVramParkedBytes >
            (SInt64)nvrmSurfaceBudget(fBarLen, gVramDisplayBytes + (SInt64)size))
            continue;
        NvU8 compressible = 0;
        struct NvKmsKapiAllocateMemoryParams allocation = {};
        allocation.layout = NvKmsSurfaceMemoryLayoutPitch;
        allocation.type = NVKMS_KAPI_ALLOCATION_TYPE_SCANOUT;
        allocation.size = size;
        allocation.useVideoMemory = video ? NV_TRUE : NV_FALSE;
        allocation.compressible = &compressible;
        auto *memory = fKms->allocateMemory(fDev, &allocation);
        if (!memory) continue;
        void *kva = nullptr;
        if (fKms->mapMemory(fDev, memory, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &kva) && kva) {
            struct NvKmsKapiCreateSurfaceParams params = {};
            params.planes[0].memory = memory;
            params.planes[0].pitch = fPitch;
            params.width = fW;
            params.height = fH;
            params.format = NvKmsSurfaceMemoryFormatX8R8G8B8;
            if (auto *surface = fKms->createSurface(fDev, &params)) {
                slot = {memory, surface, kva, fW, fH, fPitch, video ? size : 0, nullptr};
                if (slot.barBytes) OSAddAtomic64((SInt64)slot.barBytes, &gVramDisplayBytes);
                FBLOG("buffered copy head %u: %ux%u pitch %u scanout allocated in %s memory",
                      fHead, fW, fH, fPitch, video ? "video" : "system");
                return true;
            }
            fKms->unmapMemory(fDev, memory, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);
        }
        fKms->freeMemory(fDev, memory);
    }
    return false;
}

bool NVRMNVDAFramebuffer::copyPresentSupported() const
{
    // The buffered scanouts are X8R8G8B8 surfaces for one ordinary display head.
    return fCopyPresent && !fHidden && !fSurActive && !fSurBuilding &&
        !fSurQuarantined && !requiresScanoutCopy() && !fHdrActive && !fScan30;
}

bool NVRMNVDAFramebuffer::copyPresentReady()
{
    return copyPresentSupported() && !OSAddAtomic(0, &fStopping) && !fSubmissionFaulted &&
        fKms && fDev && fSurf && fModeSet && !fConsoleAperture && fPowerOn &&
        !fHeadSlept && !fDpyLost && fHead < 8 && rmGpuReady();
}

bool NVRMNVDAFramebuffer::copyFlipPending()
{
    if (fSubmissionSeen && !waitFlipDone(0)) return true;
    if (fCopyAwaitingLatch) {
        OSAddAtomic64(1, &gCopyPresentLatched);
        OSAddAtomic64(1, &gCopyPresentLatchedHead[fHead]);
        fCopyAwaitingLatch = false;
    }
    fCopyRetiring = nullptr;
    return false;
}

IOReturn NVRMNVDAFramebuffer::submitCopiedScanout(CopyScanout &back,
                                                 const NVRMCopyFrameTrace *copyTrace)
{
    auto *cfg = static_cast<struct NvKmsKapiRequestedModeSetConfig *>(IOMalloc(sizeof(NvKmsKapiRequestedModeSetConfig)));
    auto *rep = static_cast<struct NvKmsKapiModeSetReplyConfig *>(IOMalloc(sizeof(NvKmsKapiModeSetReplyConfig)));
    if (!cfg || !rep) {
        if (cfg) IOFree(cfg, sizeof *cfg);
        if (rep) IOFree(rep, sizeof *rep);
        OSAddAtomic64(1, &gCopyPresentFailed);
        return kIOReturnNoMemory;
    }
    nvu_zero(cfg, sizeof *cfg);
    nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    auto &head = cfg->headRequestedConfig[fHead];
    head.modeSetConfig.bActive = NV_TRUE;
    head.modeSetConfig.numDisplays = 1;
    head.modeSetConfig.displays[0] = fDisplay;
    head.modeSetConfig.mode = fMode;
    auto &layer = head.layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
    layer.config.surface = back.surface;
    layer.config.srcWidth = (NvU16)fW;
    layer.config.srcHeight = (NvU16)fH;
    layer.config.dstWidth = (NvU16)fRasterW;
    layer.config.dstHeight = (NvU16)fRasterH;
    layer.config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
    layer.config.minPresentInterval = 1;
    layer.config.tearing = NV_FALSE;
    layer.flags.surfaceChanged = NV_TRUE;
    NVRMFrameTraceInfo frameTrace = {};
    const NVRMFrameTraceInfo *frameTracePtr = nullptr;
    if (nvrmCopyFrameTraceVersionValid(copyTrace) && copyTrace->copied && copyTrace->flip) {
        frameTrace.flip = copyTrace->flip;
        frameTrace.sid = copyTrace->surfaceID;
        frameTrace.writer = copyTrace->writerToken;
        frameTrace.surface = back.surface;
        frameTracePtr = &frameTrace;
    }
    const bool accepted = submitConfig(cfg, rep, NV_TRUE, false, false, true, -1, true, false, -1, frameTracePtr);
    const bool busy = rep->flipResult == NV_KMS_FLIP_RESULT_IN_PROGRESS;
    IOFree(cfg, sizeof *cfg);
    IOFree(rep, sizeof *rep);
    if (!accepted) {
        OSAddAtomic64(1, busy ? &gCopyPresentBusy : &gCopyPresentFailed);
        return busy ? kIOReturnBusy : kIOReturnIOError;
    }

    fCopyRetiring = fFrontSurf;
    fFrontSurf = back.surface;
    fCopyAwaitingLatch = true;
    if (++fCopyPresents == 1)
        FBLOG("buffered copy head %u (fb%u): first vblank-synchronized flip accepted", fHead, fIndex);
    if (OSCompareAndSwap(1, 0, &fServerFresh) && (fTransform || fCurTransform) && fConnect.proc)
        notifyConnectionChanged(1);
    return kIOReturnSuccess;
}

void NVRMNVDAFramebuffer::copyPresentFire(thread_call_param_t p0, thread_call_param_t)
{
    auto *me = static_cast<NVRMNVDAFramebuffer *>(p0);
    NVRMCallReference reference(me);
    NVRMDisplayGate gate;
    if (!gate.valid()) return;
    NVRMHeadGate primary(startLock(), me->primaryGate(), false);
    if (!primary.valid() || !me->fCopyQueued) return;
    CopyScanout &back = *me->fCopyQueued;
    if (!me->copyPresentReady() ||
        back.width != me->fW || back.height != me->fH || back.pitch != me->fPitch) {
        me->fCopyQueued = nullptr;
        back.trace = {};
        OSAddAtomic64(1, &gCopyPresentBusy);
        return;
    }
    // Poll without holding up WindowServer or keeping the head reserved over vblank.
    if (me->copyFlipPending()) {
        if (mach_absolute_time() >= me->fCopyQueuedDeadline) {
            me->fCopyQueued = nullptr;
            back.trace = {};
            OSAddAtomic64(1, &gCopyPresentBusy);
            return;
        }
        uint64_t next;
        clock_interval_to_deadline(500, kMicrosecondScale, &next);
        me->scheduleCall(me->fCopyPresentCall, next);
        return;
    }
    me->fCopyQueued = nullptr;
    const IOReturn result = me->submitCopiedScanout(back, back.trace.copied ? &back.trace : nullptr);
    back.trace = {};
    if (result == kIOReturnSuccess)
        OSAddAtomic64(1, &gCopyPresentDeferred);
}

IOReturn NVRMNVDAFramebuffer::copyVramToScanout(CopyScanout &back, struct NvKmsKapiMemory *source,
                                                    UInt64 length, NVRMCopyFrameTrace *copyTrace)
{
    const uint64_t begin = mach_absolute_time();
    IOService *rm = getProvider();
    while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
    const OSSymbol *fn = OSSymbol::withCStringNoCopy(NVRM_SS_FN_COPY_MEMORY);
    if (!rm || !fn) { OSSafeReleaseNULL(fn); return kIOReturnUnsupported; }
    // The source cookie was checked under the same gate that serializes its
    // release. Keep a separate RM reference if completion is uncertain.
    auto *pin = fKms->dupMemory(fDev, fDev, source);
    if (!pin) { OSSafeReleaseNULL(fn); return kIOReturnUnsupported; }
    NVRMSurfCopyMemory request = {NVRM_SS_RM_VERSION, NVRM_SS_COPY_UNAVAILABLE, fDev, pin, back.memory, length};
    nvrmCopyFrameTraceBegin(copyTrace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_GPU_VRAM_COPY);
    const IOReturn status = rm->callPlatformFunction(fn, false, &request, nullptr, nullptr, nullptr);
    OSSafeReleaseNULL(fn);
    if (request.result == NVRM_SS_COPY_UNCERTAIN) {
        // No CPU fallback or scanout may touch this destination. Keep both
        // references through reboot and stop attempting further engine copies.
        back.quarantinedSource = pin;
        gCopyPresentGpuFaulted = true;
        OSAddAtomic64(1, &gCopyPresentGpuQuarantined);
        FBLOG("direct present copy completion unknown on head %u; source and scanout retained", fHead);
        return kIOReturnIOError;
    }
    fKms->freeMemory(fDev, pin);
    if (request.result != NVRM_SS_COPY_COMPLETE)
        return status == kIOReturnNotReady ? status : kIOReturnUnsupported;
    uint64_t elapsed = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - begin, &elapsed);
    OSAddAtomic64(static_cast<SInt64>(elapsed / 1000), &gCopyPresentGpuUsec);
    OSAddAtomic64(1, &gCopyPresentGpuHead[fHead]);
    OSAddAtomic64(1, &gCopyPresentGpuCompleted);
    return kIOReturnSuccess;
}

IOReturn NVRMNVDAFramebuffer::presentCopiedFrame(const NVRMCopyPresentRequest &request,
                                                struct NvKmsKapiMemory *source, UInt64 cookie,
                                                NVRMCopyFrameTrace *trace)
{
    NVRMCopyFrameTrace *frameTrace = nvrmCopyFrameTraceVersionValid(trace) &&
        trace->flip && trace->surfaceID ? trace : nullptr;
    if (frameTrace) {
        frameTrace->copied = 0;
        frameTrace->copyTick = 0;
        frameTrace->head = fHead;
        if (nvrmCopyFrameTraceHasV2(frameTrace)) {
            frameTrace->copyBegin = 0;
            frameTrace->copyOperation = NVRM_COPY_FRAME_TRACE_OP_NONE;
            frameTrace->pipe = fIndex;
        }
    }
    if (!fCopyPresent) return kIOReturnUnsupported;
    NVRMDisplayGate gate;
    if (!gate.valid()) return kIOReturnNotReady;
    NVRMHeadGate primary(startLock(), primaryGate(), false);
    if (!primary.valid()) return kIOReturnNotReady;
    if (!copyPresentSupported()) return kIOReturnUnsupported;
    if (!copyPresentReady()) return kIOReturnNotReady;
    nvrmfbInstallSysctl();
    if ((!source && (!request.pixels || (reinterpret_cast<uintptr_t>(request.pixels) & 3))) ||
        (request.format != NV_IOP_FMT_BGRA && request.format != NV_IOP_FMT_L10R) ||
        !request.width || !request.height || request.width != fW || request.height != fH ||
        fW > 16384 || fH > 16384 || !fRasterW || !fRasterH ||
        request.pitch < fW * 4 || request.pitch > 16384u * 8 || (request.pitch & 3) ||
        fPitch < fW * 4 || (fPitch & 3)) {
        OSAddAtomic64(1, &gCopyPresentFailed);
        return kIOReturnBadArgument;
    }
    const UInt64 length = (UInt64)request.pitch * request.height;
    if (source && (!__atomic_load_n(&gCopyPresentGpu, __ATOMIC_RELAXED) || gCopyPresentGpuFaulted ||
                   request.pitch != fPitch || length > gAllocations.size(source, cookie)))
        return kIOReturnUnsupported;
    const bool pending = copyFlipPending();
    if (pending && (!fCopyPresentCall || !fCopyAwaitingLatch)) {
        OSAddAtomic64(1, &gCopyPresentBusy);
        return kIOReturnBusy;
    }
    // Keep both surfaces named by the pending primary flip pinned. A third,
    // private slot is allocated only when neither of the usual slots is free.
    CopyScanout *back = fCopyQueued;
    if (!back) {
        for (auto &slot : fCopyScanout) {
            if (slot.quarantinedSource) continue;
            if (slot.surface && (slot.surface == fFrontSurf || slot.surface == fCopyRetiring)) continue;
            back = &slot;
            break;
        }
    }
    if (!back || !prepareCopyScanout(*back)) {
        if (back == fCopyQueued) fCopyQueued = nullptr;
        OSAddAtomic64(1, &gCopyPresentFailed);
        return kIOReturnNoMemory;
    }
    if (source) {
        const IOReturn copied = copyVramToScanout(*back, source, length, frameTrace);
        if (copied != kIOReturnSuccess) {
            if (back == fCopyQueued && back->quarantinedSource) {
                fCopyQueued = nullptr;
                back->trace = {};
            }
            return copied;
        }
    } else {
        copyPixelsToScanout(*back, request, frameTrace);
    }
    if (frameTrace) {
        frameTrace->copyTick = mach_absolute_time();
        frameTrace->copied = 1;
        frameTrace->head = fHead;
        if (nvrmCopyFrameTraceHasV2(frameTrace)) {
            nvrmFrameTraceEmitBufferedCopyBegin(frameTrace);
            nvrmFrameTraceEmitBufferedCopy(frameTrace);
        } else {
            nvrmFrameTraceEmit("copy", frameTrace->copyTick, frameTrace->surfaceID,
                               frameTrace->writerToken, fHead, fIndex, frameTrace->flip);
        }
        nvrmCopyFrameTraceCopy(&back->trace, frameTrace);
    } else {
        back->trace = {};
    }
    if (source && !copyPresentReady()) {
        if (back == fCopyQueued) fCopyQueued = nullptr;
        back->trace = {};
        return kIOReturnNotReady;
    }
    if (fCopyQueued) OSAddAtomic64(1, &gCopyPresentBusy);
    if (pending && copyFlipPending()) {
        // Only the private scanout is retained after the caller returns.
        fCopyQueued = back;
        nvrmCopyFrameTraceCopy(&back->trace, frameTrace);
        fCopyQueuedDeadline = mach_absolute_time() + vblPeriodAbs();
        scheduleCall(fCopyPresentCall, 0);
        OSAddAtomic64(1, &gCopyPresentQueued);
        return kIOReturnBusy;
    }
    fCopyQueued = nullptr;
    const IOReturn result = submitCopiedScanout(*back, frameTrace);
    back->trace = {};
    return result;
}

void NVRMNVDAFramebuffer::copyPixelsToScanout(CopyScanout &back,
                                               const NVRMCopyPresentRequest &request,
                                               NVRMCopyFrameTrace *copyTrace)
{
    auto *destination = static_cast<volatile unsigned *>(back.kva);
    const size_t rowBytes = (size_t)request.width * sizeof(unsigned);
    const bool contiguous = request.format == NV_IOP_FMT_BGRA &&
        request.pitch == rowBytes && back.pitch == rowBytes;
    if (contiguous) {
        nvrmCopyFrameTraceBegin(copyTrace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY);
        nvu_copy(const_cast<unsigned *>(destination), const_cast<const unsigned *>(request.pixels),
                 rowBytes * request.height);
    } else {
        for (unsigned y = 0; y < request.height; ++y) {
            auto *dst = destination + (size_t)y * (back.pitch / 4);
            const auto *src = request.pixels + (size_t)y * (request.pitch / 4);
            if (!y) nvrmCopyFrameTraceBegin(copyTrace, NVRM_COPY_FRAME_TRACE_OP_PRIVATE_CPU_MAPPED_COPY);
            if (request.format == NV_IOP_FMT_BGRA)
                nvu_copy(const_cast<unsigned *>(dst), const_cast<const unsigned *>(src), rowBytes);
            else
                nv_iop_convert_row(dst, src, request.width, request.format, 0);
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
}

// Scans the home memory out in the other format. Called with the head's primary gate held.
bool NVRMNVDAFramebuffer::setScanout30(bool on, int *rc)
{
    if (fScan30 == on) return true;
    if (!fRetiredSurf) {
        struct NvKmsKapiCreateSurfaceParams sp = {};
        sp.planes[0].memory = fMem; sp.planes[0].offset = 0; sp.planes[0].pitch = fPitch;
        sp.width = fW; sp.height = fH;
        sp.format = on ? NvKmsSurfaceMemoryFormatX2B10G10R10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
        fRetiredSurf = fKms->createSurface(fDev, &sp);
        if (!fRetiredSurf) { FBLOG("%u-bit scanout: createSurface FAILED on head %u", on ? 30 : 8, fHead); return false; }
    }
    auto *old = fSurf;
    fSurf = fRetiredSurf;
    const int bpc = on || fHdrActive ? 10 : 0;
    const bool ok = flipToMemory(nullptr, 0, 0, 0, rc, true, 0, 0, 0, 0, true, bpc);
    if (ok) {
        fScan30 = on;
        fRetiredSurf = old;
    } else {
        fSurf = old; // Keep both surfaces alive if the new one was submitted but completion was lost.
    }
    FBLOG("%u-bit scanout: head %u -> %u (rc %d)", on ? 30 : 8, fHead, (unsigned)ok, *rc);
    return ok;
}

// Moves the home scanout from 8 to 30 bits once the accelerator presents, when nothing draws 8-bit pixels into it any
// more. Called with the head's primary gate held. A refusal leaves the head on its 8-bit scanout until the next mode set.
bool NVRMNVDAFramebuffer::promoteScanout()
{
    fScanWant30 = false;
    int rc = -1;
    const bool ok = setScanout30(true, &rc);
    if (!ok) fScanWant30 = !fSubmissionFaulted && rc == (int)NV_KMS_FLIP_RESULT_IN_PROGRESS;
    return ok;
}

IOReturn NVRMNVDAFramebuffer::copyScanout(const NVRMScanoutCopy &frame, NVRMScanoutCopyTrace *trace)
{
    if (trace) trace->begin = trace->end = 0;
    NVRMDisplayGate display;
    if (!display.valid()) return kIOReturnNoMemory;
    auto *lock = startLock();
    NVRMHeadGate primary(lock, primaryGate(), false);
    if (!primary.valid() || OSAddAtomic(0, &fStopping) || fSubmissionFaulted || !managesScanoutCopy() ||
        fScanConsole || fConsoleCopied || fConsoleAperture || fSurActive || fHidden || fHeadSlept || fDpyLost ||
        !fKms || !fDev || !fMem || !fKva || !fSurf || !fModeSet || !rmGpuReady() ||
        frame.generation != fScanoutGeneration) return kIOReturnNotReady;
    if (!frame.pixels || frame.width != fW || frame.height != fH ||
        (frame.pitch & 3u) || frame.pitch < 4ull * fW || (fPitch & 3u) || fPitch < 4ull * fW ||
        (NvU64)fPitch * fH > fMemBytes) return kIOReturnBadArgument;
    if (frame.format != NV_IOP_FMT_BGRA && frame.format != NV_IOP_FMT_L10R) return kIOReturnUnsupported;
    // The primary-head reservation prevents modesets until this copy finishes.
    if (trace) {
        trace->fbIndex = fIndex;
        trace->kmsHead = (int)fHead;
    }

    if (fScanWant30 && !promoteScanout() && (fScanWant30 || fSubmissionFaulted)) return kIOReturnBusy;
    if (fFrontSurf != fSurf && !flipToMemory(nullptr, 0, 0, 0, nullptr, true)) return kIOReturnBusy;

    // The head reservation keeps modesets and close() out until the copy finishes.
    // Other heads can present while these rows are written.
    auto *destination = static_cast<volatile unsigned *>(fKva);
    const unsigned sourceWords = frame.pitch / 4, destinationWords = fPitch / 4;
    const unsigned words = !fScan30 && frame.format == NV_IOP_FMT_BGRA
        ? (sourceWords < destinationWords ? sourceWords : destinationWords) : fW;
    const bool scan30 = fScan30;
    IORecursiveLockUnlock(lock);
    if (trace) trace->begin = mach_absolute_time();
    for (unsigned y = 0; y < frame.height; ++y)
        nv_iop_convert_row(destination + (size_t)y * destinationWords,
                           frame.pixels + (size_t)y * sourceWords, words, frame.format, scan30);
    __asm__ __volatile__("sfence" ::: "memory");
    if (trace) trace->end = mach_absolute_time();
    IORecursiveLockLock(lock);
    noteHdrFrame();
    return kIOReturnSuccess;
}

void NVRMNVDAFramebuffer::demoteScanout()
{
    NVRMDisplayGate display;
    if (!display.valid() || OSAddAtomic(0, &fStopping) || fSurActive || fHidden) return;
    // Close admission before waiting for the head so no new copy can get ahead of the console.
    fScanConsole = true;
    ++fScanoutGeneration;
    __atomic_store_n(&fHdrFrameReady, false, __ATOMIC_RELEASE);
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping) || fSurActive || fHidden) return;
    fScanDemoted = fScanDemoted || fScan30 || fScanWant30;
    fScanWant30 = false;
    if (!fScan30 || !fKms || !fDev || !fMem || !fKva || !fSurf || !fModeSet ||
        fHeadSlept || fConsoleAperture || fSubmissionFaulted || !rmGpuReady()) return;
    int rc = -1;
    setScanout30(false, &rc);
}

// The WindowServer went away. super::close() gives the scanout to the kernel's text console, which draws 8-bit BGRA: its
// white, 0x00ffffff, is yellow in X2B10G10R10 (red and green 1023, blue 15 of 1023).
void NVRMNVDAFramebuffer::close()
{
    if (managesScanoutCopy()) demoteScanout();
    super::close();
}

void NVRMNVDAFramebuffer::restorePromotion()
{
    if (!managesScanoutCopy()) return;
    NVRMDisplayGate display;
    if (!display.valid()) return;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping) || !fScanConsole) return;
    fScanConsole = false;
    ++fScanoutGeneration;
    fScanWant30 = fScanDemoted && !fScan30 && !fSdrRgbLimited;
    fScanDemoted = false;
}

IOReturn NVRMNVDAFramebuffer::presentFlipRequest(NVRMFlipRequest *f, bool pureRequest, bool l10r)
{
    if (!f || f->version != NVRM_FLIP_ABI_VERSION) return kIOReturnBadArgument;
    if (l10r) {
        const UInt32 required = NVRM_FLIP_FLAG_L10R | (f->flags & NVRM_FLIP_FLAG_FRAME_TRACE);
        if (!f->kapiMemory || f->flags != required) return kIOReturnBadArgument;
    } else if (f->flags & NVRM_FLIP_FLAG_L10R) {
        return kIOReturnBadArgument;
    }
    f->flipResult = -1;
    NVRMDisplayGate gate;
    if (!gate.valid()) return kIOReturnIOError;
    if (fHeadSlept) return kIOReturnNotReady;

    const bool home = pureRequest && (f->flags & NVRM_FLIP_FLAG_HOME);
    const bool pureHome = home && fModeSet;
    if (pureHome) { fHomePure++; if (fHomePure <= 4) FBLOG("home flip #%u: pure (head %u already lit, no modeset)", fHomePure, fHead); }
    const NVRMFrameTraceInfo frameTraceRequest = nvrmFrameTraceRequest(f, !home);
    const bool ok = flipToMemory(home ? nullptr : static_cast<NvKmsKapiMemory *>(f->kapiMemory),
                                 f->width, f->height, f->pitch, &f->flipResult,
                                 pureRequest && (!home || pureHome), f->allocationCookie,
                                 frameTraceRequest.sid, frameTraceRequest.writer, frameTraceRequest.flip, l10r, -1, l10r);
    if (ok) return kIOReturnSuccess;
    if (fHeadSlept) return kIOReturnNotReady;  // power may have changed while waiting for the head
    if (f->flipResult == (int)NV_KMS_FLIP_RESULT_IN_PROGRESS) return kIOReturnBusy;
    // Query RM only on failure. An awake display's normal present needs no power-status round trip.
    return rmGpuReady() ? kIOReturnIOError : kIOReturnNotReady;
}

bool NVRMNVDAFramebuffer::flipToMemory(struct NvKmsKapiMemory *mem, unsigned w, unsigned h,
                                   unsigned pitch, int *rcOut, bool pure, UInt64 cookie,
                                   UInt32 sid, UInt32 writer, UInt64 traceFlip, bool waitForLatch, int scanoutBpc, bool l10r)
{
    // presentFlipRequest holds the display gate through submission and result classification.
    if (fStandby || fSubmissionFaulted) return false;
    retain();
    NVRMCallReference callReference(this);
    NVRMHeadGate primary(startLock(), primaryGate(), !pure);
    if (!primary.valid() || OSAddAtomic(0, &fStopping) || fSubmissionFaulted || fHidden || fHeadSlept) return false;
    if (mem) {
        if (l10r ? !canFlipL10r() : (fScan30 || fScanWant30 || fScanConsole)) return false;
        const UInt64 bytes = gAllocations.size(mem, cookie);
        if (!bytes || !w || !h || w > 65535 || h > 65535 || (pitch & 3) || (UInt64)w * 4 > pitch || (UInt64)pitch * h > bytes) return false;
    }
    if (rcOut) *rcOut = -1;
    if (!fKms || !fDev || (!mem && !fSurf)) return false;
    if (!mem) { w = fW; h = fH; pitch = fPitch; }
    if (w != fW || h != fH || !pitch) {
        if (fFlipRejects < 8) { fFlipRejects++;
            FBLOG("flipToMemory REFUSED %ux%u pitch %u -- the mode is %ux%u pitch %u",
                  w, h, pitch, fW, fH, fPitch); }
        return false;
    }
    struct NvKmsKapiSurface *surf = mem ? nullptr : fSurf;
    // Sampled before the lookup and stored with a new entry: an entry made across a grant/release keeps the older epoch
    // and so can never look current. Flips on one framebuffer come from its own display pipe; no other one reads this cache.
    const UInt64 epoch = readFlipEpoch();
    const bool cacheable = mem && epoch != (UInt64)kFlipEpochLimit;
    if (cacheable) {
        IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
        // The epoch is part of the match. The key is the NvKmsKapiMemory pointer, which a buffer allocated after a free
        // can reuse at the same address; matching an entry recorded in an older epoch would scan out its stale surface
        // over the reallocated memory, which strobes the panel black every other frame after a refresh or resolution
        // change. Requiring the current epoch makes a reused address always take a fresh surface.
        for (unsigned i = 0; i < fFlipCacheN; i++)
            if (fFlipCache[i].epoch == epoch && fFlipCache[i].cookie == cookie && fFlipCache[i].mem == mem &&
                fFlipCache[i].pitch == pitch && fFlipCache[i].w == w && fFlipCache[i].h == h && fFlipCache[i].l10r == l10r) { surf = fFlipCache[i].surf; break; }
        IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    }
    if (!surf) {
        // Prior accepted submissions complete before returning; no non-front cache entry is in flight.
        unsigned slot = 16;
        for (unsigned i = 0; i < 16; ++i) if (!fFlipCache[i].surf) { slot = i; break; }
        if (slot == 16) for (unsigned i = 0; i < 16; ++i)
            if (fFlipCache[i].surf != fFrontSurf) { slot = i; break; }
        if (slot == 16 || !cacheable) return false;
        NVFlipEntry &entry = fFlipCache[slot];
        if (entry.surf) {
            // Until the latest flip has landed, the panel may still be scanning the front before it, which is one of
            // these non-front slots. A late flip costs this present (the caller keeps the frame); a stuck one faults.
            const int prior = priorFlipState();
            if (prior != kPriorDone) {
                if (prior == kPriorStuck) {
                    flipFaultLog("prior completion unavailable (surface reuse)");
                    fSubmissionFaulted = true;
                }
                if (prior == kPriorLate) OSIncrementAtomic((volatile SInt32 *)&gFlipLatchLate);
                if (rcOut) *rcOut = prior == kPriorLate ? (int)NV_KMS_FLIP_RESULT_IN_PROGRESS : -1;
                return false;
            }
            fKms->destroySurface(fDev, entry.surf);
            if (entry.pin) fKms->freeMemory(fDev, entry.pin);
            entry = {};
        }
        struct NvKmsKapiMemory *pin = fKms->dupMemory(fDev, fDev, mem);
        if (!pin) return false;
        struct NvKmsKapiCreateSurfaceParams sp = {};
        sp.planes[0].memory = pin; sp.planes[0].offset = 0; sp.planes[0].pitch = pitch;
        sp.width = w; sp.height = h;
        sp.format = l10r ? NvKmsSurfaceMemoryFormatA2R10G10B10 : NvKmsSurfaceMemoryFormatX8R8G8B8;
        surf = fKms->createSurface(fDev, &sp);
        if (!surf) { fKms->freeMemory(fDev, pin); return false; }
        entry.mem = mem; entry.surf = surf; entry.pin = pin; entry.cookie = cookie; entry.epoch = epoch;
        entry.w = w; entry.h = h; entry.pitch = pitch; entry.l10r = l10r;
        if (slot >= fFlipCacheN) fFlipCacheN = slot + 1;
    }
    struct NvKmsKapiRequestedModeSetConfig *cfg =
        (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep =
        (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    const bool transition = scanoutBpc >= 0;
    nvrmHeadConfigBaseline(hr, transition && !fHdrActive && fGammaOn && fGamma ? olutFromGamma() : nullptr);
    hr->modeSetConfig.bActive = NV_TRUE;
    hr->modeSetConfig.numDisplays = 1;
    hr->modeSetConfig.displays[0] = fDisplay;
    hr->modeSetConfig.mode = fMode;
    if (!pure || transition) hr->flags.activeChanged = hr->flags.displaysChanged = hr->flags.modeChanged = NV_TRUE;
    if (transition) {
        hr->modeSetConfig.colorBpc = fOutputBpc ? fOutputBpc : (NvU32)scanoutBpc;
        hr->flags.colorBpcChanged = NV_TRUE;
    }
    const bool lean = pure && !transition && gFlipLean;
    if (lean) {
        hr->flags.olutFpNormScaleChanged = NV_FALSE;
        for (unsigned i = 0; i < NVKMS_KAPI_LAYER_MAX; i++) hr->layerRequestedConfig[i].flags.cscChanged = NV_FALSE;
    }
    struct NvKmsKapiLayerRequestedConfig *lr = &hr->layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX];
    lr->config.surface = surf;
    lr->config.srcWidth = (NvU16)w; lr->config.srcHeight = (NvU16)h;
    lr->config.dstWidth = (NvU16)fRasterW; lr->config.dstHeight = (NvU16)fRasterH;
    lr->config.compParams.compMode = NVKMS_COMPOSITION_BLENDING_MODE_OPAQUE;
    lr->config.minPresentInterval = l10r ? 1 : pure ? (NvU8)(gFlipInterval < 0 ? 0 : gFlipInterval > 4 ? 4 : gFlipInterval) : 0;
    lr->config.tearing = NV_FALSE;
    lr->flags.surfaceChanged = NV_TRUE;
    if (!lean)
        lr->flags.srcXYChanged = lr->flags.srcWHChanged = lr->flags.dstXYChanged = lr->flags.dstWHChanged = NV_TRUE;
    const uint64_t ft0 = mach_absolute_time();
    NVRMFrameTraceInfo frameTrace = {};
    const NVRMFrameTraceInfo *frameTracePtr = nullptr;
    if (traceFlip) {
        frameTrace.flip = traceFlip;
        frameTrace.sid = sid;
        frameTrace.writer = writer;
        frameTrace.surface = surf;
        frameTracePtr = &frameTrace;
    }
    NvBool ok = NV_TRUE;
    if (transition) {
        // Validate link depth and surface together before touching the visible
        // aperture. Zero is black in both layouts while the new format latches.
        ok = submitConfig(cfg, rep, NV_FALSE, false, false, false, -1, false, true, 0);
        if (ok) {
            nvu_zero_wide(fKva, (size_t)fPitch * fH);
            __asm__ __volatile__("sfence" ::: "memory");
            nvu_zero(rep, sizeof *rep);
        }
    }
    if (ok) ok = submitConfig(cfg, rep, NV_TRUE, false, false, !waitForLatch, -1, false, waitForLatch,
                              transition ? 0 : -1, frameTracePtr);
    if (pure) { const SInt64 us = (SInt64)((mach_absolute_time() - ft0) / 1000);
        OSAddAtomic64(us, &gFlipUsSum); OSAddAtomic64(1, &gFlipN); if (us > gFlipUsMax) gFlipUsMax = us; }
    // IN_PROGRESS on a refusal is the previous flip still on its way (submitConfig's late path, or NVKMS's own answer
    // to a flip over an outstanding one): the caller keeps its frame and presents the next.
    int rc = ok ? (int)rep->flipResult : rep->flipResult == NV_KMS_FLIP_RESULT_IN_PROGRESS ? (int)NV_KMS_FLIP_RESULT_IN_PROGRESS : -1;
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    if (rcOut) *rcOut = rc;
    const bool accepted = ok && rc == NV_KMS_FLIP_RESULT_SUCCESS;
    if (accepted) fFrontSurf = surf;
    if (accepted && mem && (fHdrEnabled || fTenBitEnabled)) noteHdrFrame();
    fFlipCount++;
    if (fFlipCount <= 8 || (fFlipCount % 600) == 0)
        FBLOG("flipToMemory #%u -> ok %u rc %d (surface %s memory %s)",
              fFlipCount, (unsigned)ok, rc, surf ? "set" : "null", mem ? "set" : "null");
    if (accepted && mem && OSCompareAndSwap(1, 0, &fServerFresh) && (fTransform || fCurTransform) && fConnect.proc) {
        FBLOG("fb%u first WindowServer frame on a rotated head (0x%x): connect change", fIndex, (unsigned)fCurTransform);
        // The family callback may acquire locks held by a presentation caller.
        // Defer it through the retained, drained connection worker instead.
        notifyConnectionChanged(1);
    }
    return accepted;
}

IOReturn NVRMNVDAFramebuffer::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    const IOReturn rc = super::newUserClient(owningTask, securityID, type, handler);
    if (rc == kIOReturnSuccess && type == kIOFBServerConnectType) {
        if (fRotationEnabled) fServerFresh = 1;
        if (fConsoleCopied) finishBootConsole();
        restorePromotion();
    }
    return rc;
}

// IOFramebufferSharedUserClient hands getVRAMRange() to any process of the console user (kIOFBVRAMMemory, checked
// only for kIOClientPrivilegeLocalUser), and it runs on that caller's thread. The whole BAR is every client's
// CPU-mapped video memory, not just the screen, so only root and the window server get it; anyone else gets the
// scanout aperture, which is what IOFramebuffer itself returns by default.
static bool nvrmFbVramCallerPrivileged(void)
{
    const uid_t uid = kauth_getuid();
    return uid == 0 || uid == 88;   // 88: _windowserver on stock macOS (kNvWindowServerUid in nvrm_caller_policy.h)
}
IODeviceMemory *NVRMNVDAFramebuffer::getVRAMRange()
{
    NvU64 target = fPhys ? fPhys : fConsPhys;
    UInt32 useWindow = 0;
    PE_parse_boot_argn("nvfbvramwindow", &useWindow, sizeof useWindow);
    IOService *nub = pciNub();
    if (!nvrmFbVramCallerPrivileged()) {
        static unsigned refusedLogged;
        if (refusedLogged < 4) { refusedLogged++;
            FBLOG("getVRAMRange: uid %u is not root or the window server -- scanout aperture only", (unsigned)kauth_getuid()); }
        return getApertureRange(kIOFBSystemAperture);
    }
    if (nub && target) {
        IOItemCount n = nub->getDeviceMemoryCount();
        for (IOItemCount i = 0; i < n; i++) {
            IODeviceMemory *m = (IODeviceMemory *)nub->getDeviceMemoryWithIndex(i);
            if (!m) continue;
            addr64_t pa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
            IOByteCount len = m->getLength();
            if (target < (NvU64)pa || target - (NvU64)pa >= len) continue;
            constexpr IOByteCount window = 256ull << 20;
            if (useWindow == 1 && len > window) {
                const IOByteCount offset = (IOByteCount)(target - (NvU64)pa);
                const IOByteCount start = offset & ~(window - 1);
                const NvU64 visible = nvrmApertureBytes(fPitch, fH, len - offset);
                if (!visible || visible > len - offset) break;
                const IOByteCount need = (offset - start) + (IOByteCount)visible;
                const IOByteCount available = len - start;
                IOByteCount bytes = need > window ? need : window;
                if (bytes > available) bytes = available;
                if (bytes > UINT32_MAX) break;
                IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(m, start, bytes, kIODirectionNone);
                if (!sub) break;
                if (fVramLogged++ < 3) FBLOG("getVRAMRange: returning %llu bytes of BAR%u at offset 0x%llx",
                    (unsigned long long)bytes, (unsigned)i, (unsigned long long)start);
                return (IODeviceMemory *)sub;
            }
            m->retain();
            if (fVramLogged < 3) { fVramLogged++;
                FBLOG("getVRAMRange -> WHOLE BAR%u pa 0x%llx len %llu (was the %llu-byte scanout subrange)",
                      (unsigned)i, (unsigned long long)pa, (unsigned long long)len,
                      (unsigned long long)((NvU64)fPitch * fH + 128)); }
            return m;
        }
    }
    if (fVramLogged < 3) { fVramLogged++;
        FBLOG("getVRAMRange: no BAR contains phys 0x%llx — falling back to the scanout aperture",
              (unsigned long long)target); }
    return getApertureRange(kIOFBSystemAperture);
}

IODeviceMemory *NVRMNVDAFramebuffer::getApertureRange(IOPixelAperture aperture)
{
    if (aperture != kIOFBSystemAperture) return NULL;
    NvU64 target = (fConsoleAperture && fConsPhys) ? fConsPhys : fPhys;
    if (!target) return NULL;
    const NvU64 owned = fConsoleAperture ? fConsSize : fMemBytes;
    IOByteCount bytes = (IOByteCount)nvrmApertureBytes(fPitch, fH, owned);
    if (!bytes) return NULL;
    IOService *nub = pciNub();
    if (nub) {
        IOItemCount n = nub->getDeviceMemoryCount();
        for (IOItemCount i = 0; i < n; i++) {
            IOMemoryDescriptor *m = nub->getDeviceMemoryWithIndex(i);
            if (!m) continue;
            addr64_t pa = m->getPhysicalSegment(0, 0, kIOMemoryMapperNone);
            IOByteCount len = m->getLength();
            if (target < (NvU64)pa || bytes > len || target - (NvU64)pa > len - bytes) continue;
            IOMemoryDescriptor *sub = IOSubMemoryDescriptor::withSubRange(
                m, (IOByteCount)(target - (NvU64)pa), bytes, kIODirectionNone);
            if (sub) {
                if (fApertureLogged < 3) { fApertureLogged++;
                    FBLOG("getApertureRange -> SUBRANGE of BAR%u (pa 0x%llx len %llu) off 0x%llx size %llu",
                          (unsigned)i, (unsigned long long)pa, (unsigned long long)len,
                          target - (NvU64)pa, (unsigned long long)bytes); }
                return (IODeviceMemory *)sub;
            }
        }
        if (fApertureLogged < 3)
            FBLOG("getApertureRange: no BAR of %u contains phys 0x%llx (+%llu)",
                  (unsigned)n, target, (unsigned long long)bytes);
    } else if (fApertureLogged < 3) {
        FBLOG("getApertureRange: no IOPCIDevice ancestor found");
    }
    if (fApertureLogged < 3) { fApertureLogged++;
        FBLOG("getApertureRange -> FALLBACK withAddressRange 0x%llx size %llu (MapperNone)",
              target, (unsigned long long)bytes); }
    return (IODeviceMemory *)IOMemoryDescriptor::withAddressRange(
        target, bytes, kIODirectionNone | kIOMemoryMapperNone, NULL);
}
bool NVRMNVDAFramebuffer::vrrAllowed()
{
    UInt32 enabled = 0;
    return PE_parse_boot_argn("nvfbvrr", &enabled, sizeof enabled) && enabled == 1;
}

IOReturn NVRMNVDAFramebuffer::setVrr(bool on)
{
    NVRMDisplayGate display;
    if (!display.valid()) return kIOReturnNoMemory;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return kIOReturnNotReady;
    if (!fVrrSupported || !fVrrMinHz || fDviModeValidation || fDpyLost) return kIOReturnUnsupported;
    if (on == fVrrOn) return kIOReturnSuccess;
    if (!rmGpuReady() || fHeadSlept || !fModeSet || !fSurf || fConsoleAperture) {
        fVrrOn = on;
        return kIOReturnSuccess;
    }
    auto *cfg = static_cast<NvKmsKapiRequestedModeSetConfig *>(IOMallocZero(sizeof(NvKmsKapiRequestedModeSetConfig)));
    auto *rep = static_cast<NvKmsKapiModeSetReplyConfig *>(IOMallocZero(sizeof(NvKmsKapiModeSetReplyConfig)));
    if (!cfg || !rep) {
        if (cfg) IOFree(cfg, sizeof *cfg);
        if (rep) IOFree(rep, sizeof *rep);
        return kIOReturnNoMemory;
    }
    cfg->headsMask = 1u << fHead;
    auto &head = cfg->headRequestedConfig[fHead];
    head.modeSetConfig.bActive = NV_TRUE;
    head.modeSetConfig.numDisplays = 1;
    head.modeSetConfig.displays[0] = fDisplay;
    head.modeSetConfig.mode = fMode;
    head.flags.vrrEnabledChanged = NV_TRUE;
    const bool previous = fVrrOn;
    fVrrOn = on;
    const bool accepted = submitConfig(cfg, rep, NV_TRUE, false, false);
    if (!accepted) fVrrOn = previous;
    IOFree(rep, sizeof *rep);
    IOFree(cfg, sizeof *cfg);
    return accepted ? kIOReturnSuccess : kIOReturnError;
}

IOReturn NVRMNVDAFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
    if (attribute == kIOFBVariableRefreshRate) {
        NVRMDisplayGate display;
        if (!display.valid() || !fVrrSupported || !fVrrMinHz || fDviModeValidation) return kIOReturnUnsupported;
        if (value) *value = fVrrOn ? 1 : 0;
        return kIOReturnSuccess;
    }
    FBSEL(attribute);
    if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; FBLOG("getAttribute 'wsrv' -> 1"); return kIOReturnSuccess; }
    if (attribute == kIOHardwareCursorAttribute) {
        uintptr_t v = (fCursorEnabled && fCurSurf && fCurKva && !surroundActive() && !fHidden) ? 1 : 0;
        if (value) *value = v;
        FBLOG("getAttribute '%s' -> %lu (hardware cursor)", _s, (unsigned long)v);
        return kIOReturnSuccess;
    }
    IOReturn r = super::getAttribute(attribute, value);
    // WindowServer polls some attributes many times a second ('hdcs', HDCP state: 2,019 of 2,703 framebuffer lines in
    // one report, issue #216), which buried every real error. An attribute is logged again only when its answer changes.
    static struct { IOSelect a; IOReturn r; uintptr_t v; } seen[16];
    static unsigned nseen;
    const uintptr_t v = value ? *value : 0;
    unsigned i = 0;
    while (i < nseen && seen[i].a != attribute) i++;
    if (i == nseen || seen[i].r != r || seen[i].v != v) {
        FBLOG("getAttribute '%s' -> 0x%x val %lu", _s, r, (unsigned long)v);
        if (i == nseen && nseen < 16) nseen++;
        if (i < 16) { seen[i].a = attribute; seen[i].r = r; seen[i].v = v; }
    }
    return r;
}
IOReturn NVRMNVDAFramebuffer::getAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t *value)
{
    FBSEL(attribute);
    switch (attribute) {
    case kConnectionEnable: case kConnectionCheckEnable:
        if (value) *value = (fDpyLost || fHidden) ? 0 : 1;
        return kIOReturnSuccess;
    case kConnectionFlags:  if (value) *value = fInternal ? kIOConnectionBuiltIn : 0; return kIOReturnSuccess;
    case kConnectionColorModesSupported:       if (value) *value = 0x00000001; return kIOReturnSuccess;
    case kConnectionColorDepthsSupported:
    case kConnectionControllerDepthsSupported:
        if (value) *value = kIOBitsPerColorComponent8 |
            ((maxDepth() || hdrAllowed()) ? kIOBitsPerColorComponent10 : 0);
        return kIOReturnSuccess;
    case kConnectionControllerColorDepth:
        if (value) *value = fScan30 ? kIOBitsPerColorComponent10 : kIOBitsPerColorComponent8;
        return kIOReturnSuccess;
    case kConnectionColorMode:                 if (value) *value = 0x00000001; return kIOReturnSuccess;
    case kConnectionDisplayFlags:              if (value) *value = 0; return kIOReturnSuccess;
    case kConnectionSupportsHLDDCSense:
        FBLOG("fb%u getAFC HLDDCSense -> %s (EDID %u B)", fIndex, fEdidSize >= 128 ? "YES" : "no", (unsigned)fEdidSize);
        return fEdidSize >= 128 ? kIOReturnSuccess : kIOReturnUnsupported;
    case kConnectionDisplayParameterCount:
        if (!fRotationEnabled) return kIOReturnUnsupported;
        if (value) *value = 0;
        return kIOReturnSuccess;
    case kConnectionDisplayParameters: return fRotationEnabled ? kIOReturnSuccess : kIOReturnUnsupported;
    case kConnectionSupportsAppleSense: case kConnectionSupportsLLDDCSense:
        return kIOReturnUnsupported;
    default: {
        IOReturn r = super::getAttributeForConnection(connectIndex, attribute, value);
        FBLOG("getAFC '%s' -> super 0x%x val %lu", _s, r, value ? (unsigned long)*value : 0ul);
        return r;
    }
    }
}
// Display sleep turns the head off through NVKMS and wake commits the mode and the front surface again, as NVIDIA's
// Linux driver does for DPMS. WAS: both were only logged, so a sleeping display kept showing its last frame, frozen,
// and never went to standby (issue #90). -nvrmnodpms restores the old behaviour.
bool NVRMNVDAFramebuffer::headOff()
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &fStopping)) return false;
    if (!fKms || !fDev) return false;
    struct NvKmsKapiRequestedModeSetConfig *cfg = (struct NvKmsKapiRequestedModeSetConfig *)IOMalloc(sizeof *cfg);
    struct NvKmsKapiModeSetReplyConfig *rep = (struct NvKmsKapiModeSetReplyConfig *)IOMalloc(sizeof *rep);
    if (!cfg || !rep) { if (cfg) IOFree(cfg, sizeof *cfg); if (rep) IOFree(rep, sizeof *rep); return false; }
    nvu_zero(cfg, sizeof *cfg); nvu_zero(rep, sizeof *rep);
    cfg->headsMask = 1u << fHead;
    struct NvKmsKapiHeadRequestedConfig *hr = &cfg->headRequestedConfig[fHead];
    nvrmHeadConfigBaseline(hr);
    hr->modeSetConfig.bActive = NV_FALSE;
    hr->modeSetConfig.numDisplays = 0;
    hr->flags.activeChanged = hr->flags.displaysChanged = NV_TRUE;
    NvBool ok = submitConfig(cfg, rep, NV_TRUE);
    IOFree(cfg, sizeof *cfg); IOFree(rep, sizeof *rep);
    return ok ? true : false;
}
bool NVRMNVDAFramebuffer::setHeadPower(bool awake)
{
    NVRMDisplayGate gate; if (!gate.valid()) return false;
    NVRMHeadGate primary(startLock(), primaryGate(), true);
    if (!primary.valid()) return false;
    if (fHidden) return true;
    char nb[8] = { 0 };
    const bool dpms = !PE_parse_boot_argn("-nvrmnodpms", nb, sizeof nb);
    if (OSAddAtomic(0, &fStopping)) return false;
    if (awake) {
        // fHeadSlept is set by display sleep (DPMS) and by a GPU standby, so it is honoured with -nvrmnodpms too.
        if (!fHeadSlept) return true;
        // On a system wake this framebuffer and NVRM are both power children of the GPU's PCI device and macOS may
        // wake either first: while NVRM has not resumed the GPU, never push to NVKMS here.
        // NVRM's "NVRMGpuPower" 1 lights the head once the GPU is back.
        if (!rmGpuReady()) {
            FBLOG("display wake: GPU not resumed yet - head %u is lit when NVRM resumes it", fHead);
            return true;
        }
        const bool ok = reflip();
        // A rejected wake must remain retryable on the next power request.
        if (ok) { fHeadSlept = false; fWakeRetries = 0; publishDisplayAudioProperties(); }
        FBLOG("display wake: head %u mode and surface committed again -> %s (rc %d)", fHead, ok ? "ok" : "FAILED", fReflipRc);
        return ok;
    }
    if (!dpms || !fModeSet || !fSurf || fHeadSlept) return true;
    if (!rmGpuReady()) {   // NVRM already put the GPU in standby, and NVKMS turned every head off with it
        fHeadSlept = true;
        removeProperty("NVRMLastModeLinkBpc");
        FBLOG("display sleep: GPU already in standby - NVKMS turned head %u off", fHead);
        return true;
    }
    const bool ok = headOff();
    if (ok) { fHeadSlept = true; removeProperty("NVRMLastModeLinkBpc"); }
    FBLOG("display sleep: head %u off -> %s", fHead, ok ? "ok (monitor goes to standby)" : "FAILED (last frame stays)");
    return ok;
}
IOReturn NVRMNVDAFramebuffer::setPowerState(unsigned long ordinal, IOService *device)
{
    FBLOG("setPowerState %lu", (unsigned long)ordinal);
    ddcSetPowered(ordinal != 0);
    if (ordinal) {
        fPowerOn = true;
        // a failed wake stays retryable (fHeadSlept kept) but WindowServer is still told the display is on, as 1.14.7 did:
        // without the notification it never redraws, and the head can sit black with nothing left to retry it (review)
        // NVKMS refuses a commit while its own resume is still running ("pm running"); a refused wake is tried again.
        if (!setHeadPower(true)) wakeRetry();
        // A system sleep cleared pagingState (IOGraphics' system work, with kIOFBNotifyWillSleep to every client).
        // This override replaces IOFramebuffer::setPowerState, so the family's wake work never runs, and
        // handleEvent() does nothing off the controller's power thread - so no client ever saw kIOFBNotifyDidWake,
        // and WindowServer's wake acknowledgement waited for pagingState forever (spindump + iogdiagnose:
        // PS 0, every client's last event 3 = WillSleep). Do the family's wake work here instead; it delivers
        // DidPowerOn too. Only after a real system sleep: at start pagingState is still clear too, and the wake work
        // then sent every client a DidWake at boot.
        if (!pagingState && fSysSlept) { fSysSlept = false; familyDidWake(); }
        else handleEvent(kIOFBNotifyDidPowerOn);
    } else {
        handleEvent(kIOFBNotifyWillPowerOff);
        fPowerOn = false;
        fWakeRetries = 0;   // each sleep gets its own wake retries
        (void)setHeadPower(false);
    }
    return kIOPMAckImplied;
}
IOReturn NVRMNVDAFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
{
    if (attribute == kIOFBVariableRefreshRate) return setVrr(value != 0);
    char c[5] = { (char)(attribute >> 24), (char)(attribute >> 16), (char)(attribute >> 8), (char)attribute, 0 };
    if (attribute == kIOWindowServerActiveAttribute) {
        FBLOG("setAttribute 'wsrv' %lu -> success", (unsigned long)value);
        return kIOReturnSuccess; }
    if (attribute == kIOPowerAttribute) {
        FBLOG("setAttribute POWER '%s' -> %lu", c, (unsigned long)value);
        if (value) {
            IOReturn r = super::setAttribute(attribute, value);
            handleEvent(kIOFBNotifyDidPowerOn);
            return (r == kIOReturnUnsupported) ? kIOReturnSuccess : r;
        }
        handleEvent(kIOFBNotifyWillPowerOff);
        IOReturn r = super::setAttribute(attribute, value);
        return (r == kIOReturnUnsupported) ? kIOReturnSuccess : r;
    }
    IOReturn r = super::setAttribute(attribute, value);
    FBLOG("setAttribute '%s' value %lu -> 0x%x", c, (unsigned long)value, r);
    return r;
}
// What IOGraphics does when a framebuffer powers on after system sleep (IOFBController::computeState, then
// IOFramebuffer::handleEvent(kIOFBNotifyDidWake) in IOGraphics-599): tell the clients (NVAccel's NVDisplayPipe,
// AppleDisplay, ...) the framebuffer woke, set pagingState and wake WindowServer, which sleeps in _extEntry on
// fServerConnect until pagingState is set. Under the framebuffer gate, so WindowServer cannot miss the wakeup.
void NVRMNVDAFramebuffer::familyDidWake()
{
    IOWorkLoop *wl = getWorkLoop();
    if (!fWakeGate && wl) {   // a command gate on the framebuffer's own IOGraphics workloop (the one WindowServer sleeps on)
        fWakeGate = IOCommandGate::commandGate(this);
        if (fWakeGate && wl->addEventSource(fWakeGate) != kIOReturnSuccess) OSSafeReleaseNULL(fWakeGate);
    }
    if (!fWakeGate) {
        FBLOG("system wake: no command gate on the framebuffer workloop - WindowServer stays waiting for paging");
        return;
    }
    IOReturn r = fWakeGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &NVRMNVDAFramebuffer::familyDidWakeGated));
    FBLOG("system wake: family wake work -> 0x%x", r);
}
IOReturn NVRMNVDAFramebuffer::sleepTap(OSObject *self, void *, IOFramebuffer *, IOIndex event, void *info)
{
    NVRMNVDAFramebuffer *fb = OSDynamicCast(NVRMNVDAFramebuffer, self);
    if (!fb || info) return kIOReturnSuccess;
    if (event == kIOFBNotifyWillSleep) OSIncrementAtomic(&fb->fWillSleepOff);
    else if (event == kIOFBNotifyDidWake && fb->fWillSleepOff > 0) OSDecrementAtomic(&fb->fWillSleepOff);
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::familyDidWakeGated(void *, void *, void *, void *)
{
    // handleEvent(kIOFBNotifyDidWake, true) delivers DidWake twice: info true from its case, then info false at its
    // end. The second one re-enables the accelerators that WillSleep(0) disabled at sleep: without it
    // IOGraphicsAccelerator2 stayed disabled (no displayModeDidChange after wake), so every IOSurface lock/purge waited
    // in acceleratorWaitEnabled - Terminal hung, moved windows left black areas, restart stalled.
    // IOGraphicsAccelerator2 counts WillSleep(false) as a mode change in progress, and a sleep that starts from a dark
    // wake sends another one without a DidWake in between: after four maintenance dark wakes one DidWake(false) left
    // the count at 4 and the accelerator off. Send as many DidWake(false) as WillSleep(false) arrived.
    const SInt32 owed = fWillSleepOff;
    IOReturn r1 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)true);
    IOReturn r2 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
    for (SInt32 i = 1; i < owed; ++i)
        r2 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
    IOReturn r3 = deliverFramebufferNotification(kIOFBNotifyDidPowerOn, (void *)false);
    pagingState = true;
    fWakeGate->commandWakeup(&fServerConnect, false);   // IOGraphicsWorkLoop::wakeupGate, as handleEvent(DidWake) does
    FBLOG("system wake: clients told DidWake true and %d x false (0x%x/0x%x) for %d sleep(s), DidPowerOn (0x%x), "
          "paging on, WindowServer woken", owed > 1 ? (int)owed : 1, r1, r2, (int)owed, r3);
    fWillSleepOff = 0;
    return kIOReturnSuccess;
}
// NVRM answers "NVRMGpuReady" with NotReady while the GPU is in system sleep or lost. An NVRM without power
// management does not know the call: treat that as ready, the behaviour before.
bool NVRMNVDAFramebuffer::rmGpuReady()
{
    IOService *rm = getProvider();
    while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
    const OSSymbol *fn = OSSymbol::withCString("NVRMGpuReady");
    IOReturn r = (rm && fn) ? rm->callPlatformFunction(fn, false, NULL, NULL, NULL, NULL) : kIOReturnUnsupported;
    OSSafeReleaseNULL(fn);
    return r != kIOReturnNotReady;
}
// After NVRM resumed the GPU: commit the mode and the front surface again (NVKMS shut every head down for the
// standby), unless the display itself is still asleep - then setPowerState(1) does it.
void NVRMNVDAFramebuffer::gpuWakeFire(thread_call_param_t p0, thread_call_param_t)
{
    NVRMNVDAFramebuffer *me = (NVRMNVDAFramebuffer *)p0;
    NVRMCallReference callReference(me);
    if (OSAddAtomic(0, &me->fStopping)) return;
    NVRMDisplayGate gate; if (!gate.valid()) return;
    NVRMHeadGate primary(startLock(), me->primaryGate(), true);
    if (!primary.valid() || OSAddAtomic(0, &me->fStopping)) return;
    if (!me->fHeadSlept || !me->fPowerOn || !me->fModeSet || !me->fSurf) {
        FBLOG("GPU back: head %u left as is (slept %u, power %u)", me->fHead, (unsigned)me->fHeadSlept, (unsigned)me->fPowerOn);
        return;
    }
    const bool ok = me->setHeadPower(true);   // a rejected wake is retried by wakeRetry, then on the next power request
    FBLOG("GPU back: head %u re-lit -> %s", me->fHead, ok ? "ok" : "FAILED");
    if (!ok) me->wakeRetry();
}
// A refused wake commit is tried again 250, 500, 1000, 2000, 2000 ... ms later, at most 8 times per sleep, through the same
// path as the GPU-back callback (it only acts while the head is still marked asleep and the display is powered).
void NVRMNVDAFramebuffer::wakeRetry()
{
    if (!fGpuWake || !fHeadSlept || OSAddAtomic(0, &fStopping) || fWakeRetries >= 8) {
        if (fHeadSlept && fWakeRetries >= 8) FBLOG("display wake: head %u still refused after %u tries - left for the next power request", fHead, fWakeRetries);
        return;
    }
    const unsigned ms = 250u << (fWakeRetries < 3 ? fWakeRetries : 3);
    fWakeRetries++;
    uint64_t deadline; clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    FBLOG("display wake: head %u refused, try %u in %u ms", fHead, fWakeRetries, ms);
    scheduleCall(fGpuWake, deadline);
}
IOReturn NVRMNVDAFramebuffer::setAttributeForConnection(IOIndex connectIndex, IOSelect attribute, uintptr_t value)
{
    FBSEL(attribute);
    publishRotatedSizes(false);
    // Head power follows setPowerState only, the one path that has shipped; a second path here was new on every monitor
    // with no report asking for it, and its errors were new to callers that always got success (1.15 review).
    if (attribute == kConnectionPower) { FBLOG("setAFC '%s' POWER %lu -> success", _s, (unsigned long)value); return kIOReturnSuccess; }
    switch (attribute) {
    case kConnectionColorModesSupported:
    case kConnectionColorDepthsSupported:
    case kConnectionControllerColorDepth:
    case kConnectionControllerDepthsSupported:
    case kConnectionColorMode:
    case kConnectionDisplayFlags:
    case kConnectionFlags:
        FBLOG("setAFC '%s' value %lu -> ACCEPTED", _s, (unsigned long)value);
        return kIOReturnSuccess;
    default: break;
    }
    IOReturn r = super::setAttributeForConnection(connectIndex, attribute, value);
    FBLOG("setAFC '%s' value %lu -> 0x%x", _s, (unsigned long)value, r);
    return r;
}
// ---- DDC/CI ----------------------------------------------------------------------------------------------------
// IOGraphics creates an IOFramebufferI2CInterface in IOFramebuffer::open() from the IOFBI2CInterfaceInfo property, so the
// property has to exist before super::start(). Publishing makes no RM call; the resource manager is reached on the first
// request. Off unless boot-arg nvrmfbddc=1 (NVRM reads the same switch before it registers its I2C adapters).
void NVRMNVDAFramebuffer::publishDdcBus()
{
    UInt32 on = 0;
    fDdcOn = false;
    if (fInternal || !PE_parse_boot_argn("nvrmfbddc", &on, sizeof on) || on != 1) return;
    OSArray *buses = OSArray::withCapacity(1);
    OSDictionary *bus = OSDictionary::withCapacity(4);
    // IOGraphics starts the interface only when this framebuffer publishes a bus ID.
    OSNumber *id = OSNumber::withNumber((UInt64)0, 32);
    OSNumber *type = OSNumber::withNumber((UInt64)kIOI2CBusTypeI2C, 32);
    OSNumber *tx = OSNumber::withNumber((UInt64)((1u << kIOI2CNoTransactionType) | (1u << kIOI2CSimpleTransactionType) |
                                                 (1u << kIOI2CDDCciReplyTransactionType)), 32);
    OSNumber *flags = OSNumber::withNumber((UInt64)0, 32);
    if (buses && bus && id && type && tx && flags && bus->setObject(kIOI2CInterfaceIDKey, id)) {
        bus->setObject(kIOI2CBusTypeKey, type); bus->setObject(kIOI2CTransactionTypesKey, tx);
        bus->setObject(kIOI2CSupportedCommFlagsKey, flags);
        buses->setObject(bus);
        setProperty(kIOFBI2CInterfaceInfoKey, buses);
        fDdcOn = true;
        FBLOG("fb%u: DDC/CI bus published (nvrmfbddc=1)", fIndex);
    }
    OSSafeReleaseNULL(flags); OSSafeReleaseNULL(tx); OSSafeReleaseNULL(type); OSSafeReleaseNULL(id); OSSafeReleaseNULL(bus); OSSafeReleaseNULL(buses);
}
void NVRMExternalBrightness::setFramebuffer(NVRMNVDAFramebuffer *framebuffer)
{
    fFramebuffer = framebuffer;
    fFramebuffer->retain();
    fVolumeKey = OSSymbol::withCStringNoCopy(kIODisplaySpeakerVolumeKey);
}

void NVRMExternalBrightness::free()
{
    OSSafeReleaseNULL(fRetryDisplay);
    OSSafeReleaseNULL(fParameters);
    OSSafeReleaseNULL(fVolumeKey);
    OSSafeReleaseNULL(fFramebuffer);
    IODisplayParameterHandler::free();
}

bool NVRMExternalBrightness::setDisplay(IODisplay *display)
{
    fBrightnessDisplayID = 0;
    OSSafeReleaseNULL(fRetryDisplay);
    OSSafeReleaseNULL(fParameters);
    fGeneration = fVolumeGeneration = 0;
    fVolumeUnsupported = false;
    if (!display || OSDynamicCast(IOBacklightDisplay, display) || OSAddAtomic(0, &fFramebuffer->fStopping)) return false;
    bool retry = false;
    const bool published = publishParameters(display, false, retry);
    if (!retry) return published;
    fRetryDisplay = display;
    fRetryDisplay->retain();
    fRetryGeneration = __atomic_load_n(&fFramebuffer->fDdcSinkGeneration, __ATOMIC_RELAXED);
    fRetriesLeft = kNVRMDdcProbeMaxRetries;
    fRetryDelayMs = kNVRMDdcProbeFirstDelayMs;
    fFramebuffer->scheduleDdcProbe(fRetryDelayMs);
    return true;
}

void NVRMExternalBrightness::retryProbe()
{
    if (!fRetryDisplay) return;
    if (fRetryDisplay->isInactive() || !fRetryDisplay->getConnection() ||
        fRetryGeneration != __atomic_load_n(&fFramebuffer->fDdcSinkGeneration, __ATOMIC_RELAXED)) {
        OSSafeReleaseNULL(fRetryDisplay);
        return;
    }
    bool retry = true;
    IODisplay *display = fRetryDisplay;
    display->retain();
    if (publishParameters(display, true, retry))
        display->messageClients(kIOMessageServicePropertyChange);
    const bool sameDisplay = fRetryDisplay == display;
    display->release();
    if (!sameDisplay) return;
    if (!retry || !--fRetriesLeft) { OSSafeReleaseNULL(fRetryDisplay); return; }
    // Back off so a slow sink gets progressively more time without hammering the bus early on.
    if (fRetryDelayMs < kNVRMDdcProbeMaxDelayMs) {
        fRetryDelayMs *= 2;
        if (fRetryDelayMs > kNVRMDdcProbeMaxDelayMs) fRetryDelayMs = kNVRMDdcProbeMaxDelayMs;
    }
    fFramebuffer->scheduleDdcProbe(fRetryDelayMs);
}

void NVRMExternalBrightness::probeBeforeDisplayMatch()
{
    UInt32 generation = 0;
    if (fFramebuffer->readDdcControl(kNvrmVcpBrightness, fAttachBrightness, fAttachMaximum,
                                     generation, kNVRMDdcProbeReplyMs) == NVRMVcpReply::valid) {
        clock_interval_to_deadline(5, kSecondScale, &fAttachDeadline);
        fAttachGeneration = generation;
        BLLOG("fb%u: external brightness sampled before display match at %u/%u",
              fFramebuffer->fIndex, fAttachBrightness, fAttachMaximum);
    }
}

bool NVRMExternalBrightness::readBrightness(UInt32 &value, UInt32 &maximum, UInt32 &generation, unsigned delayMs)
{
    const UInt32 cached = fAttachGeneration;
    fAttachGeneration = 0;
    if (cached && cached == __atomic_load_n(&fFramebuffer->fDdcSinkGeneration, __ATOMIC_ACQUIRE) &&
        mach_absolute_time() <= fAttachDeadline) {
        value = fAttachBrightness;
        maximum = fAttachMaximum;
        generation = cached;
        return true;
    }
    return fFramebuffer->readDdcControl(kNvrmVcpBrightness, value, maximum, generation, delayMs) == NVRMVcpReply::valid;
}

bool NVRMExternalBrightness::publishParameters(IODisplay *display, bool probeVolume, bool &retry)
{
    retry = false;
    OSObject *old = display->copyProperty(gIODisplayParametersKey);
    OSDictionary *current = OSDynamicCast(OSDictionary, old);
    OSDictionary *params = current ? OSDictionary::withDictionary(current) : OSDictionary::withCapacity(4);
    OSSafeReleaseNULL(old);
    if (!params) return false;
    if (fParameters && params->getObject(gIODisplayBrightnessKey) != fParameters->getObject(gIODisplayBrightnessKey))
        fGeneration = 0;
    if (fParameters && fVolumeKey && params->getObject(fVolumeKey) != fParameters->getObject(fVolumeKey))
        fVolumeGeneration = 0;
    // A sink that is still coming up answers late, so the retry window grows with the retry delay.
    unsigned replyMs = kNVRMDdcProbeAttachReplyMs;
    if (fRetryDisplay) {
        replyMs = fRetryDelayMs > kNVRMDdcProbeReplyMs ? fRetryDelayMs : kNVRMDdcProbeReplyMs;
        if (replyMs > kNVRMDdcProbeMaxReplyMs) replyMs = kNVRMDdcProbeMaxReplyMs;
    }
    UInt32 brightness = 0, brightnessMax = 0, brightnessGeneration = 0;
    const bool missingBrightness = !params->getObject(gIODisplayBrightnessKey);
    const bool addBrightness = missingBrightness &&
        readBrightness(brightness, brightnessMax, brightnessGeneration, replyMs) &&
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, static_cast<SInt32>(brightnessMax)) &&
        IODisplay::setParameter(params, gIODisplayBrightnessKey, static_cast<SInt32>(brightness));
    retry = missingBrightness && !addBrightness;
    if (retry) params->removeObject(gIODisplayBrightnessKey);

    // Use the external display brightness route with the verified VCP range.
    // Leave capabilities already published by an Apple or MCCS handler in place.
    OSData *capability = nullptr;
    if (addBrightness && !display->getProperty(kIODisplayCapabilityStringKey)) {
        static constexpr char externalModel[] = "model(EDM)";
        capability = OSData::withBytes(externalModel, sizeof(externalModel) - 1);
        if (!capability || !display->setProperty(kIODisplayCapabilityStringKey, capability)) {
            OSSafeReleaseNULL(capability);
            params->release();
            return false;
        }
    }

    UInt32 volume = 0, volumeMax = 0, volumeGeneration = 0;
    bool addVolume = false;
    if (fVolumeKey && !fVolumeUnsupported && !params->getObject(fVolumeKey) &&
        __atomic_load_n(&fFramebuffer->fDdcSinkHasAudio, __ATOMIC_ACQUIRE)) {
        const auto result = probeVolume
            ? fFramebuffer->readDdcControl(kNvrmVcpSpeakerVolume, volume, volumeMax, volumeGeneration, replyMs)
            : NVRMVcpReply::retry;
        fVolumeUnsupported = result == NVRMVcpReply::unsupported;
        addVolume = (result == NVRMVcpReply::valid || result == NVRMVcpReply::muted) &&
            IODisplay::addParameter(params, fVolumeKey, 1, static_cast<SInt32>(volumeMax)) &&
            IODisplay::setParameter(params, fVolumeKey, static_cast<SInt32>(volume));
        if (!addVolume) params->removeObject(fVolumeKey);
        retry |= !addVolume && !fVolumeUnsupported;
    }
    if ((addBrightness || addVolume) && display->setProperty(gIODisplayParametersKey, params)) {
        OSSafeReleaseNULL(capability);
        OSSafeReleaseNULL(fParameters);
        fParameters = params;
        if (addBrightness) {
            fMaximum = brightnessMax;
            fGeneration = brightnessGeneration;
            fBrightnessDisplayID = display->getRegistryEntryID();
            BLLOG("external brightness: published for %s at %u/%u", display->getName(), brightness, brightnessMax);
        }
        if (addVolume) {
            fVolumeMaximum = volumeMax;
            fVolumeGeneration = volumeGeneration;
            fFramebuffer->setProperty("NVRMExternalSpeakerVolumeMaximum", volumeMax, 32);
            BLLOG("external speaker volume: published for %s at %u/%u", display->getName(), volume, volumeMax);
        }
        return true;
    }
    if (capability && display->getProperty(kIODisplayCapabilityStringKey) == capability)
        display->removeProperty(kIODisplayCapabilityStringKey);
    OSSafeReleaseNULL(capability);
    params->release();
    retry |= addVolume || addBrightness;
    return false;
}

void NVRMExternalBrightness::reconcileBrightness(UInt64 serial, UInt32 actual)
{
    if (!fParameters || !fBrightnessDisplayID || actual > fMaximum) return;
    OSDictionary *range = OSDynamicCast(OSDictionary, fParameters->getObject(gIODisplayBrightnessKey));
    OSNumber *level = range ? OSDynamicCast(OSNumber, range->getObject(gIODisplayValueKey)) : nullptr;
    if (!level) return;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFramebuffer->fFlipCacheLock);
    const auto &check = fFramebuffer->fDdcCheck;
    const bool update = fFramebuffer->currentDdcBrightnessCheck(serial) && fGeneration == (check.request >> 32) &&
                        level->unsigned32BitValue() == static_cast<UInt32>(check.request) - 1;
    if (update) level->setValue(actual);
    IOSimpleLockUnlockEnableInterrupt(fFramebuffer->fFlipCacheLock, state);
    if (update) {
        OSDictionary *matching = IOService::registryEntryIDMatching(fBrightnessDisplayID);
        IOService *display = matching ? IOService::copyMatchingService(matching) : nullptr;
        OSSafeReleaseNULL(matching);
        if (display) display->messageClients(kIOMessageServicePropertyChange);
        OSSafeReleaseNULL(display);
    }
}

bool NVRMExternalBrightness::doIntegerSet(OSDictionary *params, const OSSymbol *key, UInt32 value)
{
    const bool volume = key && key == fVolumeKey;
    const UInt32 generation = volume ? fVolumeGeneration : fGeneration;
    if ((!volume && key != gIODisplayBrightnessKey) || !params || !fParameters ||
        !generation || (volume && !value) || value > (volume ? fVolumeMaximum : fMaximum)) return false;
    OSObject *range = fParameters->getObject(key);
    if (!range || (params != range && params->getObject(key) != range)) return false;
    return fFramebuffer->queueDdcControl(volume ? kNvrmVcpSpeakerVolume : kNvrmVcpBrightness,
                                         value, generation);
}

void NVRMNVDAFramebuffer::publishDdcBrightness()
{
    if (!fDdcSinkLock) return;
    fDdcBrightness = OSTypeAlloc(NVRMExternalBrightness);
    if (!fDdcBrightness) return;
    if (!fDdcBrightness->init() || !fDdcBrightness->attach(this)) {
        OSSafeReleaseNULL(fDdcBrightness);
        return;
    }
    fDdcBrightness->setFramebuffer(this);
    fDdcBrightnessCall = nvrmfbCall(ddcBrightnessFire, this);
    fDdcProbeCall = nvrmfbCall(ddcProbeFire, this);
    fDdcCheckCall = nvrmfbCall(ddcCheckFire, this);
    if (!fDdcBrightnessCall || !fDdcProbeCall || !fDdcCheckCall) {
        if (fDdcBrightnessCall) { thread_call_free(fDdcBrightnessCall); fDdcBrightnessCall = nullptr; }
        if (fDdcProbeCall) { thread_call_free(fDdcProbeCall); fDdcProbeCall = nullptr; }
        if (fDdcCheckCall) { thread_call_free(fDdcCheckCall); fDdcCheckCall = nullptr; }
        fDdcBrightness->detach(this);
        OSSafeReleaseNULL(fDdcBrightness);
        return;
    }
    if (fDisplay && !fDpyLost && !fHidden && fEdidSize >= 128)
        fDdcBrightness->probeBeforeDisplayMatch();
    fDdcBrightness->registerService(kIOServiceSynchronous);
}

void NVRMNVDAFramebuffer::scheduleDdcProbe(unsigned delayMs)
{
    uint64_t deadline;
    clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
    scheduleCall(fDdcProbeCall, deadline);
}

void NVRMNVDAFramebuffer::ddcProbeFire(thread_call_param_t p0, thread_call_param_t)
{
    auto *fb = static_cast<NVRMNVDAFramebuffer *>(p0);
    NVRMCallReference callReference(fb);
    if (OSAddAtomic(0, &fb->fStopping) || !fb->fDdcBrightnessGate) return;
    const IOReturn r = fb->fDdcBrightnessGate->attemptAction(
        OSMemberFunctionCast(IOCommandGate::Action, fb, &NVRMNVDAFramebuffer::ddcProbeGated));
    if (r == kIOReturnCannotLock) fb->scheduleDdcProbe(kNVRMDdcProbeFirstDelayMs);
}

IOReturn NVRMNVDAFramebuffer::ddcProbeGated(void *, void *, void *, void *)
{
    if (OSAddAtomic(0, &fStopping)) return kIOReturnOffline;
    fDdcBrightness->retryProbe();
    return kIOReturnSuccess;
}

NVRMVcpReply NVRMNVDAFramebuffer::readDdcControl(uint8_t code, UInt32 &value, UInt32 &maximum,
                                                UInt32 &generation, unsigned delayMs)
{
    if (OSAddAtomic(0, &fStopping)) return NVRMVcpReply::retry;
    generation = __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED);
    unsigned char query[5];
    nvrmVcpGet(code, query);
    unsigned char reply[11] = {};
    IOI2CRequest rq = {};
    rq.sendAddress = 0x6e;
    rq.sendTransactionType = kIOI2CSimpleTransactionType;
    rq.sendBytes = sizeof query;
    rq.sendBuffer = (uintptr_t)query;
    rq.replyAddress = 0x6f;
    rq.replyTransactionType = kIOI2CDDCciReplyTransactionType;
    rq.replyBytes = sizeof reply;
    rq.replyBuffer = (uintptr_t)reply;
    nanoseconds_to_absolutetime(uint64_t(delayMs) * 1000000, &rq.minReplyDelay);
    const IOReturn result = doI2CRequest(0, nullptr, &rq);
    if (result != kIOReturnSuccess || rq.result != kIOReturnSuccess ||
        generation != __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED))
        return NVRMVcpReply::retry;
    return nvrmVcpParse(code, reply, rq.replyBytes, value, maximum);
}

bool NVRMNVDAFramebuffer::queueDdcControl(uint8_t code, UInt32 value, UInt32 generation)
{
    if (!fFlipCacheLock || OSAddAtomic(0, &fStopping) ||
        generation != __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED))
        return false;
    const bool volume = code == kNvrmVcpSpeakerVolume;
    const UInt64 request = (UInt64(generation) << 32) | (UInt64(value) + 1);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    UInt64 deadline = 0;
    if (!volume) {
        if (!__atomic_load_n(&fDdcPending, __ATOMIC_RELAXED))
            clock_interval_to_deadline(kNvrmBrightnessBurstMs, kMillisecondScale, &fDdcBatchUntil);
        if (!__atomic_load_n(&fDdcVolumePending, __ATOMIC_RELAXED)) deadline = fDdcBatchUntil;
        fDdcCheck.begin(request, __atomic_load_n(&fDdcGeneration, __ATOMIC_ACQUIRE));
    }
    (volume ? fDdcVolumePendingAt : fDdcPendingAt) = mach_absolute_time();
    __atomic_store_n(volume ? &fDdcVolumePending : &fDdcPending, request, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    setProperty(volume ? "NVRMExternalSpeakerVolumeRequested" : "NVRMExternalBrightnessRequested", value, 32);
    scheduleCall(fDdcBrightnessCall, deadline);
    return true;
}

void NVRMNVDAFramebuffer::ddcBrightnessFire(thread_call_param_t p0, thread_call_param_t)
{
    auto *fb = static_cast<NVRMNVDAFramebuffer *>(p0);
    NVRMCallReference callReference(fb);
    if (OSAddAtomic(0, &fb->fStopping) ||
        (!__atomic_load_n(&fb->fDdcPending, __ATOMIC_ACQUIRE) &&
         !__atomic_load_n(&fb->fDdcVolumePending, __ATOMIC_ACQUIRE)))
        return;
    const IOReturn r = fb->writeDdcBrightness();
    if (r == kIOReturnCannotLock) {
        uint64_t deadline;
        clock_interval_to_deadline(20, kMillisecondScale, &deadline);
        fb->scheduleCall(fb->fDdcBrightnessCall, deadline);
    }
}

IOReturn NVRMNVDAFramebuffer::writeDdcBrightness()
{
    NVRMDdcTransaction transaction(&fDdcInFlight);
    if (!transaction.held()) {
        ++fDdcBusyRetries;
        return kIOReturnCannotLock;
    }
    if (OSAddAtomic(0, &fStopping)) return kIOReturnOffline;
    if (mach_absolute_time() < fDdcWriteAfter) {
        scheduleCall(fDdcBrightnessCall, fDdcWriteAfter);
        return kIOReturnSuccess;
    }

    // RM serializes AUX/I2C itself. Only exclude changes to this sink, so a continuous
    // stream of flips on either head cannot starve a pending brightness write.
    NVRMDisplayGate sink(fDdcSinkLock);
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    const bool brightnessPending = __atomic_load_n(&fDdcPending, __ATOMIC_ACQUIRE) != 0;
    const bool volumePending = __atomic_load_n(&fDdcVolumePending, __ATOMIC_ACQUIRE) != 0;
    const bool brightnessWaiting = brightnessPending && mach_absolute_time() < fDdcBatchUntil;
    const bool volume = volumePending && (!brightnessPending || brightnessWaiting || fDdcVolumePendingAt < fDdcPendingAt);
    if (!volume && brightnessWaiting) {
        const UInt64 deadline = fDdcBatchUntil;
        IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
        scheduleCall(fDdcBrightnessCall, deadline);
        return kIOReturnSuccess;
    }
    const UInt64 serial = fDdcCheck.serial;
    const UInt64 link = fDdcCheck.link;
    const UInt64 request = __atomic_exchange_n(volume ? &fDdcVolumePending : &fDdcPending, 0, __ATOMIC_ACQ_REL);
    const UInt64 queuedAt = volume ? fDdcVolumePendingAt : fDdcPendingAt;
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    if (brightnessPending && volumePending) scheduleCall(fDdcBrightnessCall, 0);
    const UInt32 busyRetries = fDdcBusyRetries;
    fDdcBusyRetries = 0;
    if (!sink.valid() || !request || OSAddAtomic(0, &fStopping) ||
        (!volume && link != __atomic_load_n(&fDdcGeneration, __ATOMIC_ACQUIRE)) ||
        (request >> 32) != __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED) ||
        fDpyLost || fEdidSwapped || !__atomic_load_n(&fDdcPowered, __ATOMIC_ACQUIRE) || !rmGpuReady())
        return kIOReturnOffline;

    const UInt32 value = static_cast<UInt32>(request) - 1;
    unsigned char msg[7];
    nvrmVcpSet(volume ? kNvrmVcpSpeakerVolume : kNvrmVcpBrightness, static_cast<uint16_t>(value), msg);
    const UInt64 started = mach_absolute_time();
    const IOReturn r = ddcTransfer(kNvrmDdcWrite, 0x37, msg, sizeof msg);
    const UInt64 finished = mach_absolute_time();
    UInt64 queueNs, transferNs, settleNs;
    absolutetime_to_nanoseconds(started - queuedAt, &queueNs);
    absolutetime_to_nanoseconds(finished - started, &transferNs);
    absolutetime_to_nanoseconds(fDdcWriteAfter > queuedAt ? fDdcWriteAfter - queuedAt : 0, &settleNs);
    // Queue, transfer and settle time in microseconds, I2C retries, and the retired display-lock retry slot.
    UInt32 timing[] = { (UInt32)(queueNs / 1000), (UInt32)(transferNs / 1000),
                       (UInt32)(settleNs / 1000), busyRetries, 0 };
    if (!volume) setProperty("NVRMExternalBrightnessWriteTiming", timing, sizeof timing);
    setProperty(volume ? "NVRMExternalSpeakerVolumeWriteStatus" : "NVRMExternalBrightnessWriteStatus", (UInt32)r, 32);
    if (r == kIOReturnSuccess)
        setProperty(volume ? "NVRMExternalSpeakerVolumeWritten" : "NVRMExternalBrightnessWritten", value, 32);
    clock_interval_to_deadline(40, kMillisecondScale, &fDdcWriteAfter);
    if (!volume) armDdcBrightnessCheck(serial);
    return r;
}

bool NVRMNVDAFramebuffer::currentDdcBrightnessCheck(UInt64 serial) const
{
    return !fStopping && __atomic_load_n(&fDdcPowered, __ATOMIC_ACQUIRE) &&
           fDdcCheck.current(serial, __atomic_load_n(&fDdcGeneration, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_ACQUIRE));
}

void NVRMNVDAFramebuffer::armDdcBrightnessCheck(UInt64 serial)
{
    UInt64 deadline = 0;
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    if (currentDdcBrightnessCheck(serial)) {
        clock_interval_to_deadline(kNvrmBrightnessCheckMs, kMillisecondScale, &deadline);
        fDdcCheck.deadline = deadline;
    }
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    if (deadline) scheduleCall(fDdcCheckCall, deadline);
}

void NVRMNVDAFramebuffer::ddcCheckFire(thread_call_param_t p0, thread_call_param_t)
{
    auto *fb = static_cast<NVRMNVDAFramebuffer *>(p0);
    NVRMCallReference callReference(fb);
    if (!OSAddAtomic(0, &fb->fStopping)) fb->checkDdcBrightness();
}

IOReturn NVRMNVDAFramebuffer::reconcileBrightnessGated(void *serial, void *actual, void *, void *)
{
    if (fDdcBrightness && !OSAddAtomic(0, &fStopping))
        fDdcBrightness->reconcileBrightness(*static_cast<UInt64 *>(serial), *static_cast<UInt32 *>(actual));
    return kIOReturnSuccess;
}

void NVRMNVDAFramebuffer::checkDdcBrightness()
{
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    UInt64 serial = fDdcCheck.serial;
    const UInt64 deadline = currentDdcBrightnessCheck(serial) ? fDdcCheck.deadline : 0;
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
    if (!deadline) return;
    if (mach_absolute_time() < deadline) {
        scheduleCall(fDdcCheckCall, deadline);
        return;
    }

    UInt32 actual = 0, maximum = 0, generation = 0;
    const bool valid = readDdcControl(kNvrmVcpBrightness, actual, maximum, generation, kNVRMDdcProbeReplyMs) == NVRMVcpReply::valid;
    state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
    if (!currentDdcBrightnessCheck(serial) || fDdcCheck.deadline != deadline) {
        IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
        return;
    }
    const auto result = fDdcCheck.observe(valid && generation == (fDdcCheck.request >> 32), actual, maximum);
    fDdcCheck.deadline = 0;
    if (result == NVRMBrightnessCheck::resend) {
        fDdcPendingAt = mach_absolute_time();
        fDdcBatchUntil = 0;
        __atomic_store_n(&fDdcPending, fDdcCheck.request, __ATOMIC_RELEASE);
    }
    IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);

    if (valid) setProperty("NVRMExternalBrightnessReadback", actual, 32);
    if (result == NVRMBrightnessCheck::resend) {
        scheduleCall(fDdcBrightnessCall, 0);
    } else if (result == NVRMBrightnessCheck::readAgain) {
        armDdcBrightnessCheck(serial);
    } else {
        const IOReturn status = result == NVRMBrightnessCheck::complete ? kIOReturnSuccess :
                                result == NVRMBrightnessCheck::mismatch ? kIOReturnIOError : kIOReturnNotResponding;
        setProperty("NVRMExternalBrightnessVerifyStatus", (UInt32)status, 32);
        if (result == NVRMBrightnessCheck::mismatch && fDdcBrightnessGate &&
            fDdcBrightnessGate->attemptAction(OSMemberFunctionCast(IOCommandGate::Action, this,
                &NVRMNVDAFramebuffer::reconcileBrightnessGated), &serial, &actual) == kIOReturnCannotLock) {
            state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
            const bool retry = currentDdcBrightnessCheck(serial) && ++fDdcCheck.failedReads < 3;
            IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
            if (retry) armDdcBrightnessCheck(serial);
        }
    }
}

// IOFramebufferI2CInterface::startIO refuses a request while !isPowered() (pendingPowerState == 0). This class replaces
// setPowerState, which is what sets it in the family, so it stayed 0 and every request was answered "offline" before it
// reached doI2CRequest. Set it from the framebuffer's own gate: 1 = on, 0 = off, never 2 (restoreFramebuffer's branch),
// and pendingPowerChange is left alone so no power work starts.
IOReturn NVRMNVDAFramebuffer::ddcPowerGated(void *on, void *, void *, void *)
{
    NVRMDisplayGate sink(fDdcSinkLock);

    __atomic_store_n(&fDdcPowered, on != nullptr, __ATOMIC_RELEASE);
    const UInt32 state = on ? 1 : 0;
    if (pendingPowerState != state) invalidateDdc();
    pendingPowerState = state;
    return kIOReturnSuccess;
}
void NVRMNVDAFramebuffer::ddcSetPowered(bool on)
{
    if (!fDdcOn) return;
    IOWorkLoop *wl = getWorkLoop();
    if (!fWakeGate && wl) {
        fWakeGate = IOCommandGate::commandGate(this);
        if (fWakeGate && wl->addEventSource(fWakeGate) != kIOReturnSuccess) OSSafeReleaseNULL(fWakeGate);
    }
    if (fWakeGate) fWakeGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &NVRMNVDAFramebuffer::ddcPowerGated),
                                        on ? (void *)1 : (void *)0);
}
IOReturn NVRMNVDAFramebuffer::ddcTransfer(unsigned op, unsigned addr7, unsigned char *data, unsigned len)
{
    IOService *rm = getProvider();
    while (rm && strcmp(rm->getMetaClass()->getClassName(), "NVRM") != 0) rm = rm->getProvider();
    const OSSymbol *fn = OSSymbol::withCString(NVRM_DDC_FN);
    if (!rm || !fn) { OSSafeReleaseNULL(fn); return kIOReturnNotFound; }
    struct NVRMDdcRequest *q = (struct NVRMDdcRequest *)IOMalloc(sizeof *q);
    if (!q) { fn->release(); return kIOReturnNoMemory; }
    nvu_zero(q, sizeof *q);
    q->gpuId = fGpuId; q->displayId = (unsigned)fDisplay; q->op = op; q->addr7 = addr7; q->len = len;
    if (op == kNvrmDdcWrite) nvu_copy(q->data, data, len);
    IOReturn r = rm->callPlatformFunction(fn, false, q, NULL, NULL, NULL);
    if (r == kIOReturnSuccess && op == kNvrmDdcRead) nvu_copy(data, q->data, len);
    if (r != kIOReturnSuccess) FBLOG("fb%u: DDC %s 0x%02x len %u failed: rc 0x%x, RM status 0x%x", fIndex, op == kNvrmDdcWrite ? "write" : "read",
                                     addr7, len, (unsigned)r, q->status);
    IOFree(q, sizeof *q);
    fn->release();
    return r;
}
IOReturn NVRMNVDAFramebuffer::ddcRequest(UInt32 bus, struct IOI2CRequest &rq)
{
    if (!fDdcOn || fInternal || bus != 0) return kIOReturnUnsupported;
    if (rq.commFlags & kIOI2CUseSubAddressCommFlag) return kIOReturnUnsupportedMode;

    const bool send = rq.sendTransactionType != kIOI2CNoTransactionType && rq.sendBytes;
    const bool reply = rq.replyTransactionType != kIOI2CNoTransactionType && rq.replyBytes;
    const bool sendTypeOk = rq.sendTransactionType == kIOI2CSimpleTransactionType;
    const bool replyTypeOk = rq.replyTransactionType == kIOI2CSimpleTransactionType ||
                             rq.replyTransactionType == kIOI2CDDCciReplyTransactionType;
    if ((!send && !reply) || (send && !sendTypeOk) || (reply && !replyTypeOk)) return kIOReturnUnsupportedMode;
    if ((send && (rq.sendBytes > kNvrmDdcMax || !rq.sendBuffer)) || (reply && !rq.replyBuffer)) return kIOReturnBadArgument;

    const unsigned sendAddress = send ? nvrmDdcAddr7(rq.sendAddress, false) : 0;
    const unsigned replyAddress = reply ? nvrmDdcAddr7(rq.replyAddress ? rq.replyAddress : (rq.sendAddress | 1), true) : 0;
    if ((send && (!sendAddress || !nvrmDdcWriteLenAllowed(sendAddress, rq.sendBytes))) ||
        (reply && !replyAddress)) return kIOReturnBadArgument;

    const UInt32 sinkGeneration = __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED);
    UInt64 generation = 0;
    auto transfer = [this, &generation](unsigned op, unsigned address, uintptr_t buffer, unsigned len) -> IOReturn {
        // Keep the sink stable only while accessing RM. The monitor's reply wait must leave the flip gate free.
        NVRMDisplayGate display;
        if (!display.valid() || OSAddAtomic(0, &fStopping) || !rmGpuReady()) return kIOReturnNotReady;
        const UInt64 current = __atomic_load_n(&fDdcGeneration, __ATOMIC_ACQUIRE);
        if (generation && generation != current) return kIOReturnNoDevice;
        if (fDpyLost || !fKms) return kIOReturnUnsupported;
        generation = current;
        const IOReturn result = ddcTransfer(op, address, (unsigned char *)buffer, len);
        return result == kIOReturnSuccess || result == kIOReturnBadArgument ? result : kIOReturnNoDevice;
    };

    if (send) {
        const bool rawBrightness = fFlipCacheLock && sendAddress == 0x37 &&
            nvrmDdcSetsBrightness((const uint8_t *)(uintptr_t)rq.sendBuffer, rq.sendBytes);
        UInt64 serial = 0;
        if (rawBrightness) {
            IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
            serial = fDdcCheck.serial;
            IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
        }
        const IOReturn result = transfer(kNvrmDdcWrite, sendAddress, (uintptr_t)rq.sendBuffer, rq.sendBytes);
        if (rawBrightness && result == kIOReturnSuccess) {
            IOInterruptState state = IOSimpleLockLockDisableInterrupt(fFlipCacheLock);
            if (serial == fDdcCheck.serial) {
                fDdcCheck.begin(0, 0);
                __atomic_store_n(&fDdcPending, 0, __ATOMIC_RELEASE);
            }
            IOSimpleLockUnlockEnableInterrupt(fFlipCacheLock, state);
        }
        if (result != kIOReturnSuccess || !reply) return result;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(rq.minReplyDelay, &ns);
        IOSleep(nvrmDdcReplyDelayMs(ns));
    }

    const unsigned want = rq.replyBytes > kNvrmDdcMax ? kNvrmDdcMax : rq.replyBytes;
    const IOReturn result = transfer(kNvrmDdcRead, replyAddress, (uintptr_t)rq.replyBuffer, want);
    if (result == kIOReturnSuccess) {
        rq.replyBytes = rq.replyTransactionType == kIOI2CDDCciReplyTransactionType
            ? nvrmDdcReplyLength((const unsigned char *)(uintptr_t)rq.replyBuffer, want) : want;
        if (replyAddress == 0x37) {
            static const unsigned char getBrightness[] = {0x51, 0x82, 0x01, 0x10, 0xac};
            const bool fast = sinkGeneration == __atomic_load_n(&fDdcFastReadGeneration, __ATOMIC_ACQUIRE) &&
                sinkGeneration == __atomic_load_n(&fDdcSinkGeneration, __ATOMIC_RELAXED) &&
                send && rq.sendAddress == 0x6e && rq.sendBytes == sizeof getBrightness &&
                memcmp((const void *)(uintptr_t)rq.sendBuffer, getBrightness, sizeof getBrightness) == 0;
            UInt64 deadline;
            clock_interval_to_deadline(fast ? 40 : 140, kMillisecondScale, &deadline);
            if (deadline > fDdcWriteAfter) fDdcWriteAfter = deadline;
        }
    }
    return result;
}
IOReturn NVRMNVDAFramebuffer::doI2CRequest(UInt32 bus, struct IOI2CBusTiming *, struct IOI2CRequest *rq)
{
    if (!rq) return kIOReturnBadArgument;
    IOReturn result = kIOReturnBusy;
    // Serialize a write and its reply per framebuffer, including the interval with the display gate released.
    if (!__atomic_exchange_n(&fDdcInFlight, true, __ATOMIC_ACQUIRE)) {
        result = ddcRequest(bus, *rq);
        __atomic_store_n(&fDdcInFlight, false, __ATOMIC_RELEASE);
    }
    // IOGraphics completes a request itself when doI2CRequest returns an error.
    rq->result = result;
    if (rq->completion) (*rq->completion)(rq);
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::getDDCBlock(IOIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits, UInt8 *data, IOByteCount *length)
{
    if (fDpyLost || fHidden || blockType != kIODDCBlockTypeEDID || blockNumber == 0 ||
        blockNumber > fEdidSize / 128u) return kIOReturnUnsupported;
    if (*length < 128) return kIOReturnBadArgument;
    nvu_copy(data, fEdid + (blockNumber - 1) * 128, 128); *length = 128;
    return kIOReturnSuccess;
}
IOReturn NVRMNVDAFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef)
{
    char t[5] = { (char)(type >> 24), (char)(type >> 16), (char)(type >> 8), (char)type, 0 };
    if (type == kIOFBVBLInterruptType) {
        fVbl = { proc, target, ref }; if (interruptRef) *interruptRef = &fVbl; fVblReg++;
        FBLOG("registerForInterruptType '%s' -> VBL REGISTERED (proc %s)", t, proc ? "set" : "null");
        return kIOReturnSuccess;
    }
    if (type == kIOFBConnectInterruptType) {
        fConnect = { proc, target, ref }; if (interruptRef) *interruptRef = &fConnect;
        FBLOG("registerForInterruptType '%s' -> CONNECT REGISTERED", t);
        // A connect notification that came due before this registration (connectNotifyFire found no handler). It runs
        // from the thread call, not here: the framework is inside its own open path while it registers.
        if (proc && OSAddAtomic(0, &fConnectOwed)) {
            FBLOG("fb%u: the connect interrupt owed since the mode set fires now that the handler is registered", fIndex);
            notifyConnectionChanged(100);
        }
        return kIOReturnSuccess;
    }
    FBLOG("registerForInterruptType '%s' -> REFUSED (unsupported)", t);
    return kIOReturnUnsupported;
}
