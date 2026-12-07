// Replacements.hpp - bodies that stand in for Apple functions on an APU (see HookTable.cpp for each reason).
#pragma once
#include <stdint.h>

class IOService;

namespace nmvega {

// Offsets inside AMDRadeonX5000_AMDVega10Hardware, measured from allocateHWEngines @0x438d820 (26.7.1).
static constexpr uint32_t kSlotPM4   = 0x3b8;
static constexpr uint32_t kSlotSDMA0 = 0x3c0;
static constexpr uint32_t kSlotSDMA1 = 0x3c8;
static constexpr uint32_t kSlotUVD   = 0x3e0;
static constexpr uint32_t kSlotVCE   = 0x3f0;
// Object sizes passed to operator new in the same function.
static constexpr uint32_t kSizePM4   = 0x340;
static constexpr uint32_t kSizeSDMA  = 0x250;
// AMDGFX9Hardware family field, initializeFamilyType @0x438144c writes 0x8d there.
static constexpr uint32_t kFamilyOff = 0x308;
static constexpr uint32_t kFamilyRV  = 142;   // AMDGPU_FAMILY_RV

// Apple constructors our allocateHWEngines calls (resolved through Lilu before anything is routed).
struct AppleCtors {
    void *(*pm4New)(unsigned long);   // __ZN31AMDRadeonX5000_AMDGFX9PM4EnginenwEm   @0x4386e3e
    void  (*pm4Ctor)(void *);         // __ZN31AMDRadeonX5000_AMDGFX9PM4EngineC1Ev   @0x4386e52
    void *(*sdmaNew)(unsigned long);  // __ZN32AMDRadeonX5000_AMDGFX9SDMAEnginenwEm  @0x438a868
    void  (*sdmaCtor)(void *);        // __ZN32AMDRadeonX5000_AMDGFX9SDMAEngineC1Ev  @0x438a87c
};
extern AppleCtors gCtors;

// Trampolines filled by Lilu (KernelPatcher::RouteRequest org storage).
extern uint64_t orig_initVRAMInfo;
extern uint64_t orig_readChipRevFromRegister;
extern uint64_t orig_acceleratorStart;

bool     rep_allocateHWEngines(void *self);
void     rep_initializeFamilyType(void *self);
bool     rep_readThrottlingGPIO(void *self, void *status);
bool     obs_initVRAMInfo(void *self);
uint64_t obs_readChipRevFromRegister(void *self);
bool     fs_acceleratorStart(void *self, IOService *provider);

// True for the six APU device ids (ChipTable.hpp).
bool isApuProvider(IOService *provider);

} // namespace nmvega
