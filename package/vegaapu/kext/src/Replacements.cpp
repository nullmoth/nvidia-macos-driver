// Replacements.cpp - see HookTable.cpp for why each exists.
#include "Replacements.hpp"
#include "ChipTable.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>

namespace nmvega {

AppleCtors gCtors = {};
uint64_t orig_initVRAMInfo = 0;
uint64_t orig_readChipRevFromRegister = 0;
uint64_t orig_acceleratorStart = 0;

template <typename T> static inline T &field(void *obj, uint32_t off)
{
    return *reinterpret_cast<T *>(reinterpret_cast<uint8_t *>(obj) + off);
}

bool isApuProvider(IOService *provider)
{
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    if (pci->configRead16(kIOPCIConfigVendorID) != 0x1002) return false;
    return classify(pci->configRead16(kIOPCIConfigDeviceID), pci->configRead8(kIOPCIConfigRevisionID)).chip
           != Chip::Unknown;
}

// Same sequence as Apple's Vega10 version (dis/AMDRadeonX5000.s, 0x438d820..0x438d8dc) minus SDMA1/UVD7/VCE4.
// The three missing slots stay nullptr. Whether every consumer of those slots tolerates nullptr is UNKNOWN
// (DESIGN.md "open risks"); test 3/4 are built to find out. Only routed on a machine whose only X5000-family
// GPU is an APU (LiluHooks.cpp gate), so a discrete Vega in the same box never reaches this code.
bool rep_allocateHWEngines(void *self)
{
    if (!gCtors.pm4New || !gCtors.pm4Ctor || !gCtors.sdmaNew || !gCtors.sdmaCtor) {
        IOLog("NMVegaAPU: allocateHWEngines - Apple constructors not resolved, refusing\n");
        return false;
    }
    void *pm4 = gCtors.pm4New(kSizePM4);
    if (!pm4) return false;
    gCtors.pm4Ctor(pm4);
    field<void *>(self, kSlotPM4) = pm4;

    void *sdma0 = gCtors.sdmaNew(kSizeSDMA);
    if (!sdma0) return false;
    gCtors.sdmaCtor(sdma0);
    field<void *>(self, kSlotSDMA0) = sdma0;

    field<void *>(self, kSlotSDMA1) = nullptr;
    field<void *>(self, kSlotUVD)   = nullptr;
    field<void *>(self, kSlotVCE)   = nullptr;
    IOLog("NMVegaAPU: engines = GFX + SDMA0 (SDMA1/UVD/VCE not created: APU)\n");
    return true;
}

void rep_initializeFamilyType(void *self)
{
    field<uint32_t>(self, kFamilyOff) = kFamilyRV;
}

bool rep_readThrottlingGPIO(void *, void *)
{
    return false;   // not throttled; status left as the caller initialised it
}

// Observe only. Apple's initVRAMInfo (0x4371332..0x43713d5) stores the queried values at +0x40, +0x48, +0x50,
// +0x58 and (+0x50 - +0x58) at +0x60. Their meaning (base/size/visible) is UNKNOWN until logged on hardware.
bool obs_initVRAMInfo(void *self)
{
    bool ok = reinterpret_cast<bool (*)(void *)>(orig_initVRAMInfo)(self);
    IOLog("NMVegaAPU: initVRAMInfo ok=%d +40=%#llx +48=%#llx +50=%#llx +58=%#llx +60=%#llx\n", ok,
          field<uint64_t>(self, 0x40), field<uint64_t>(self, 0x48), field<uint64_t>(self, 0x50),
          field<uint64_t>(self, 0x58), field<uint64_t>(self, 0x60));
    return ok;
}

// Observe only: return type is not known; the caller compares eax, so pass the full rax back untouched.
uint64_t obs_readChipRevFromRegister(void *self)
{
    uint64_t r = reinterpret_cast<uint64_t (*)(void *)>(orig_readChipRevFromRegister)(self);
    IOLog("NMVegaAPU: readChipRevFromRegister -> %#llx\n", r);
    return r;
}

// Failsafe: only routed when the X5000 Route/Observe set did not verify. Refuses on an APU, passes through
// for every other device so a discrete Vega in the same machine keeps working.
bool fs_acceleratorStart(void *self, IOService *provider)
{
    if (isApuProvider(provider)) {
        IOLog("NMVegaAPU: FAILSAFE - X5000 hook set did not verify, accelerator refused on the APU\n");
        return false;
    }
    return reinterpret_cast<bool (*)(void *, IOService *)>(orig_acceleratorStart)(self, provider);
}

} // namespace nmvega
