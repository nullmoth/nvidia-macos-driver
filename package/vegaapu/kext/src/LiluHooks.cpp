// LiluHooks.cpp - the router: Lilu (acidanthera, BSD-3-Clause) resolves symbols inside Apple's prelinked
// AMDRadeonX5000 / HWServices / HWLibs kexts and routes them. Every site is byte-verified first (HookTable.cpp).
//
// Order of events on a box booted with -nmvegaapu:
//   1. kern_start -> nmvegaPluginStart(): register kext-load callbacks for the three Apple kexts, scan PCI.
//   2. NMVegaAPU (PCI service) publishes ATY,bin_image and, only if nmvegaRouterArmed(), sets NMVegaAPU-Ready.
//   3. Apple's HWServices / accelerator personalities (injected, gated on NMVegaAPU-Ready) match, so their kexts
//      load; Lilu calls onApple() for each one BEFORE any of its classes start.
//   4. onApple(): verify every site of that kext. X5000: all verified -> route Route+Observe sites;
//      anything wrong -> route only the Failsafe (accelerator refuses on the APU, passes through elsewhere).
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/libkern.h>
#include "HookTable.hpp"
#include "Replacements.hpp"
#include "ChipTable.hpp"

using namespace nmvega;

namespace {

enum class X5000State : uint8_t { Pending, Routed, Failsafe, Failed };

struct State {
    bool       started {false};
    bool       mixed   {false};     // a discrete X5000-family Vega is present too
    bool       apu     {false};
    X5000State x5000   {X5000State::Pending};
} st;

// Discrete ids Apple's X5000 accelerators claim (plist_personalities.txt: Vega10, Vega12, Vega20 IOPCIMatch).
bool isAppleDiscreteVega(uint16_t id)
{
    return (id >= 0x6860 && id <= 0x687F) || (id >= 0x69A0 && id <= 0x69AF) || (id >= 0x66A0 && id <= 0x66AF);
}

void scanPci()
{
    st.apu = st.mixed = false;
    auto *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return;
    auto *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return;
    while (auto *dev = OSDynamicCast(IOPCIDevice, it->getNextObject())) {
        uint32_t vd = dev->configRead32(0);
        if ((vd & 0xffff) != 0x1002) continue;
        uint16_t id = vd >> 16;
        if (isAppleDiscreteVega(id)) st.mixed = true;
        if (classify(id, dev->configRead8(kIOPCIConfigRevisionID)).chip != Chip::Unknown) st.apu = true;
    }
    it->release();
    SYSLOG("nmvega", "PCI scan: apu=%d discrete-X5000-vega=%d", st.apu, st.mixed);
}

const HookSpec *findHook(const char *needle)
{
    const HookSpec *hit = nullptr;
    for (size_t i = 0; i < gHookCount; i++)
        if (strstr(gHooks[i].symbol, needle)) {
            if (hit) return nullptr;   // ambiguous needle = refuse
            hit = &gHooks[i];
        }
    return hit;
}

// Resolve + byte-check every site of `bundle`. Fills addr[i] for matching rows. All-or-nothing.
bool verifyBundle(KernelPatcher &p, size_t idx, const char *bundle, mach_vm_address_t *addr)
{
    bool ok = true;
    for (size_t i = 0; i < gHookCount; i++) {
        const HookSpec &h = gHooks[i];
        if (strcmp(h.bundle, bundle)) continue;
        auto a = p.solveSymbol(idx, h.symbol);
        if (!a) {
            SYSLOG("nmvega", "REFUSE %s: symbol %s not found (err %d)", bundle, h.symbol, p.getError());
            p.clearError();
            ok = false;
            continue;   // keep going so the log names every bad site in one boot
        }
        if (memcmp(reinterpret_cast<const void *>(a), h.expect, sizeof(h.expect)) != 0) {
            const uint8_t *g = reinterpret_cast<const uint8_t *>(a);
            SYSLOG("nmvega", "REFUSE %s: %s bytes differ from 26.7.1 (got %02x%02x%02x%02x%02x%02x%02x%02x)",
                   bundle, h.symbol, g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
            ok = false;
            continue;
        }
        addr[i] = a;
    }
    return ok;
}

bool solveCtors(KernelPatcher &p, size_t idx)
{
    gCtors.pm4New   = reinterpret_cast<void *(*)(unsigned long)>(p.solveSymbol(idx, "__ZN31AMDRadeonX5000_AMDGFX9PM4EnginenwEm"));
    gCtors.pm4Ctor  = reinterpret_cast<void (*)(void *)>(p.solveSymbol(idx, "__ZN31AMDRadeonX5000_AMDGFX9PM4EngineC1Ev"));
    gCtors.sdmaNew  = reinterpret_cast<void *(*)(unsigned long)>(p.solveSymbol(idx, "__ZN32AMDRadeonX5000_AMDGFX9SDMAEnginenwEm"));
    gCtors.sdmaCtor = reinterpret_cast<void (*)(void *)>(p.solveSymbol(idx, "__ZN32AMDRadeonX5000_AMDGFX9SDMAEngineC1Ev"));
    bool ok = gCtors.pm4New && gCtors.pm4Ctor && gCtors.sdmaNew && gCtors.sdmaCtor;
    if (!ok) { SYSLOG("nmvega", "REFUSE X5000: engine constructors not all resolved"); p.clearError(); }
    return ok;
}

void routeFailsafe(KernelPatcher &p, size_t idx)
{
    for (size_t i = 0; i < gHookCount; i++) {
        HookSpec &h = gHooks[i];
        if (h.kind != HookKind::Failsafe) continue;
        KernelPatcher::RouteRequest req[] {{h.symbol, h.replacement, *h.orig}};
        if (p.routeMultiple(idx, req, arrsize(req))) {
            st.x5000 = X5000State::Failsafe;
            SYSLOG("nmvega", "X5000: failsafe routed - accelerator will refuse on the APU");
        } else {
            st.x5000 = X5000State::Failed;
            SYSLOG("nmvega", "X5000: FAILSAFE ROUTE FAILED (err %d) - do not use the APU accelerator this boot",
                   p.getError());
            p.clearError();
        }
        return;
    }
}

void onX5000(KernelPatcher &p, size_t idx)
{
    mach_vm_address_t addr[64] {};
    if (gHookCount > arrsize(addr)) { SYSLOG("nmvega", "hook table too large"); routeFailsafe(p, idx); return; }

    bool ok = verifyBundle(p, idx, kBundleX5000, addr) && solveCtors(p, idx);
    if (!ok || st.mixed || !st.apu) {
        SYSLOG("nmvega", "X5000 not patched (verified=%d mixed=%d apu=%d)", ok, st.mixed, st.apu);
        routeFailsafe(p, idx);
        return;
    }

    // The request list is spelled out (RouteRequest has a const member, so it cannot be filled in a loop);
    // the count check below refuses if the table and this list ever drift apart.
    const HookSpec *alloc = findHook("allocateHWEngines"), *gpio = findHook("readThrottlingGPIO"),
                   *vram = findHook("initVRAMInfo"), *crev = findHook("readChipRevFromRegister");
    size_t tableRoutes = 0;
    for (size_t i = 0; i < gHookCount; i++)
        if (!strcmp(gHooks[i].bundle, kBundleX5000) &&
            (gHooks[i].kind == HookKind::Route || gHooks[i].kind == HookKind::Observe)) tableRoutes++;
    if (!alloc || !gpio || !vram || !crev || tableRoutes != 4 ||
        alloc->kind != HookKind::Route || gpio->kind != HookKind::Route ||
        vram->kind != HookKind::Observe || crev->kind != HookKind::Observe) {
        SYSLOG("nmvega", "X5000: hook table and route list disagree (%lu table routes) - failsafe", tableRoutes);
        routeFailsafe(p, idx);
        return;
    }
    KernelPatcher::RouteRequest req[] {
        {alloc->symbol, rep_allocateHWEngines},
        {gpio->symbol, rep_readThrottlingGPIO},
        {vram->symbol, obs_initVRAMInfo, orig_initVRAMInfo},
        {crev->symbol, obs_readChipRevFromRegister, orig_readChipRevFromRegister},
    };
    const size_t n = arrsize(req);
    if (p.routeMultiple(idx, req, n)) {
        st.x5000 = X5000State::Routed;
        SYSLOG("nmvega", "X5000: %lu sites routed (GFX+SDMA0 engines, no GPIO throttle, observers on)", n);
        return;
    }
    // Lilu routes request by request; a failure part-way can leave earlier ones in place. Treat the stack as
    // unsafe for the APU from here on.
    SYSLOG("nmvega", "X5000: route failed part-way (err %d) - falling back to failsafe", p.getError());
    p.clearError();
    routeFailsafe(p, idx);
}

void onVerifyOnly(KernelPatcher &p, size_t idx, const char *bundle)
{
    mach_vm_address_t addr[64] {};
    bool ok = verifyBundle(p, idx, bundle, addr);
    SYSLOG("nmvega", "%s: verify %s (no routes in this kext)", bundle, ok ? "OK" : "FAILED");
}

// Prelinked in the system KC on Tahoe (paths = _PrelinkBundlePath from the KC's prelink info); Lilu only reads
// them when the KC is not usable as a symbol source.
const char *pathX5000[]   {"/System/Library/Extensions/AMDRadeonX5000.kext/Contents/MacOS/AMDRadeonX5000"};
const char *pathHWS[]     {"/System/Library/Extensions/AMDRadeonX5000HWServices.kext/Contents/MacOS/AMDRadeonX5000HWServices"};
const char *pathHWLibs[]  {"/System/Library/Extensions/AMDRadeonX5000HWServices.kext/Contents/PlugIns/AMDRadeonX5000HWLibs.kext/Contents/MacOS/AMDRadeonX5000HWLibs"};

KernelPatcher::KextInfo kexts[] {
    {kBundleX5000,      pathX5000,  arrsize(pathX5000),  {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {kBundleHWServices, pathHWS,    arrsize(pathHWS),    {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {kBundleHWLibs,     pathHWLibs, arrsize(pathHWLibs), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};

} // namespace

// Read by NMVegaAPU before it sets NMVegaAPU-Ready. Rescans PCI: the plugin can start before PCI is
// enumerated, but NMVegaAPU only runs once the APU's PCI nub exists, so this scan sees the real system.
bool nmvegaRouterArmed()
{
    if (st.started) scanPci();
    return st.started && st.apu && !st.mixed && st.x5000 == X5000State::Pending;
}

void nmvegaPluginStart()
{
    if (!checkKernelArgument("-nmvegaapu")) {
        SYSLOG("nmvega", "-nmvegaapu not set: router stays off");
        return;
    }
    scanPci();
    lilu.onKextLoadForce(kexts, arrsize(kexts),
        [](void *, KernelPatcher &p, size_t idx, mach_vm_address_t, size_t) {
            if (idx == kexts[0].loadIndex)      onX5000(p, idx);
            else if (idx == kexts[1].loadIndex) onVerifyOnly(p, idx, kBundleHWServices);
            else if (idx == kexts[2].loadIndex) onVerifyOnly(p, idx, kBundleHWLibs);
        });
    st.started = true;
    SYSLOG("nmvega", "router armed=%d", nmvegaRouterArmed());
}
