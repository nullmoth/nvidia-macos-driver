// HookTable.cpp - the hook table (patches.tsv / DESIGN.md section 4). Routing lives in LiluHooks.cpp.
#include "HookTable.hpp"
#include "Replacements.hpp"

namespace nmvega {

const char kBundleX5000[]      = "com.apple.kext.AMDRadeonX5000";
const char kBundleHWServices[] = "com.apple.kext.AMDRadeonX5000HWServices";
const char kBundleHWLibs[]     = "com.apple.kext.AMDRadeonX5000HWLibs";

#define B16(...) {__VA_ARGS__}

HookSpec gHooks[] = {
    // ---- AMDRadeonX5000 ---------------------------------------------------------------------------------------
    // Route: Vega10 builds GFX + 2 SDMA + UVD7 + VCE4 (dis AMDRadeonX5000.s, allocateHWEngines @0x438d820,
    // slots +0x3b8/+0x3c0/+0x3c8/+0x3e0/+0x3f0). Raven/Renoir have 1 SDMA (Linux discovery.c:3521) and VCN, not
    // UVD/VCE (discovery.c:3540/3557). Build GFX + SDMA0 only. Full replacement, the original is never called.
    {kBundleX5000, "__ZN32AMDRadeonX5000_AMDVega10Hardware17allocateHWEnginesEv", 0x438d820,
     B16(0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x48,0x89,0xfb,0xbf,0x40,0x03,0x00,0x00,0xe8),
     HookKind::Route, (void *)&rep_allocateHWEngines, nullptr,
     "APU has one SDMA and VCN; do not create SDMA1/UVD7/VCE4"},

    // Route: reads a board throttling GPIO through the HW interface (vfunc 0x148 with 0x7300000007, then a register
    // read via vfunc 0x118, mask 0x70) and returns true when throttled. That pad is a discrete-board signal; an APU
    // board has no such line. Return false (not throttled), leave *status untouched.
    {kBundleX5000,
     "__ZN32AMDRadeonX5000_AMDVega10Hardware18readThrottlingGPIOEPN26AMDRadeonX5000_AMDHardware10GPIOStatusE", 0x438d9bc,
     B16(0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x48,0x89,0xf3,0x4c,0x8b,0xb7,0x70,0x03,0x00),
     HookKind::Route, (void *)&rep_readThrottlingGPIO, nullptr,
     "no board throttling GPIO on an APU"},

    // Observe: the VRAM record the accelerator gets back from HWLibs (CAIL). On an APU this must describe the UMA
    // carve-out (Linux gmc_v9_0.c:1700-1738). First 14 bytes are whole, non-relative instructions (push, mov,
    // push, push, sub rsp,0x50, mov rbx,rdi), so Lilu's trampoline copy is position-independent.
    {kBundleX5000, "__ZN26AMDRadeonX5000_AMDHWMemory12initVRAMInfoEv", 0x4371332,
     B16(0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x48,0x83,0xec,0x50,0x48,0x89,0xfb,0x48,0x8b),
     HookKind::Observe, (void *)&obs_initVRAMInfo, &orig_initVRAMInfo,
     "log the VRAM record the stack computes"},

    // Observe: calls vfunc +0x7f0 and compares with 1; meaning UNKNOWN. First 15 bytes: push, mov, mov rax,[rdi],
    // call [rax+0x7f0], xor ecx,ecx - no rip-relative instruction.
    {kBundleX5000, "__ZN32AMDRadeonX5000_AMDVega10Hardware23readChipRevFromRegisterEv", 0x438d740,
     B16(0x55,0x48,0x89,0xe5,0x48,0x8b,0x07,0xff,0x90,0xf0,0x07,0x00,0x00,0x31,0xc9,0x83),
     HookKind::Observe, (void *)&obs_readChipRevFromRegister, &orig_readChipRevFromRegister,
     "log the chip revision the accelerator derives"},

    // Verify: reads ATY,bin_image from the PCI nub. NMVegaAPU publishes it from ACPI VFCT.
    {kBundleX5000, "__ZN26AMDRadeonX5000_AMDHardware9setupCAILEv", 0x4392162,
     B16(0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x54,0x53,0x48,0x83,0xec,0x60,0x48),
     HookKind::Verify, nullptr, nullptr, "VBIOS comes from our ATY,bin_image property"},

    // Verify: unknown device -> type 0 (table @0x4416860, 10 discrete rows).
    {kBundleX5000, "__ZN43AMDRadeonX5000_AMDVega10GraphicsAccelerator13getDeviceTypeEP11IOPCIDevice", 0x4359460,
     B16(0x48,0x85,0xf6,0x0f,0x84,0xc4,0x00,0x00,0x00,0x55,0x48,0x89,0xe5,0x41,0x57,0x41),
     HookKind::Verify, nullptr, nullptr, "default type 0 is acceptable"},

    // Verify (parked): hard-codes family 0x8d (141) at +0x308; APUs are 142. Flip to Route (rep_initializeFamilyType)
    // only if test 4 shows a reader that matters.
    {kBundleX5000, "__ZN30AMDRadeonX5000_AMDGFX9Hardware20initializeFamilyTypeEv", 0x438144c,
     B16(0x55,0x48,0x89,0xe5,0xc7,0x87,0x08,0x03,0x00,0x00,0x8d,0x00,0x00,0x00,0x5d,0xc3),
     HookKind::Verify, nullptr, nullptr, "family 141 -> 142 parked"},

    // Failsafe: AMDGraphicsAccelerator::start (inherited by the Vega10 accelerator; no override in nm). Prologue is
    // push x6 + sub rsp - no relative instruction in the first 17 bytes.
    {kBundleX5000, "__ZN37AMDRadeonX5000_AMDGraphicsAccelerator5startEP9IOService", 0x431edc2,
     B16(0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec),
     HookKind::Failsafe, (void *)&fs_acceleratorStart, &orig_acceleratorStart,
     "refuse accelerator start on an APU when the X5000 set did not verify"},

    // ---- AMDRadeonX5000HWServices ----------------------------------------------------------------------------
    // Verify: no EFI project name -> "Load5000" (ProjectNameTable @0x4580730).
    {kBundleHWServices, "__ZN38AMDRadeonX5000_AMDRadeonHWServicesVega16getMatchPropertyEv", 0x457bbe0,
     B16(0x55,0x48,0x89,0xe5,0x48,0x83,0xec,0x30,0x48,0x89,0x7d,0xf0,0x48,0x8b,0x45,0xf0),
     HookKind::Verify, nullptr, nullptr, "X5000HWLibs is the default plug-in"},

    // ---- AMDRadeonX5000HWLibs --------------------------------------------------------------------------------
    {kBundleHWLibs, "_CAILAsicCapsInitTable", 0x60aa640,
     B16(0x6e,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x98,0x67,0x00,0x00,0x00,0x00,0x00,0x00),
     HookKind::Verify, nullptr, nullptr, "caps table already lists all six APU ids"},

    {kBundleHWLibs, "_psp_asic_type_init", 0x45cbd44,
     B16(0x55,0x48,0x89,0xe5,0x41,0x56,0x53,0x49,0x89,0xf6,0x48,0x89,0xfb,0x48,0x83,0xc7),
     HookKind::Verify, nullptr, nullptr, "PSP 10.0.0/10.0.1/12.0.1 known"},

    // Verify, NOT observed: bytes 13-14 are `jne rel8` (75 52). A 14-byte long jump would copy that short branch
    // into Lilu's trampoline, where its target is wrong. The same information is logged one level up by the
    // initVRAMInfo observer, so this site is left alone.
    {kBundleHWLibs, "_Cail_Raven_MemoryConfigAndSize", 0x480d209,
     B16(0x55,0x48,0x89,0xe5,0x53,0x50,0xf6,0x87,0x35,0x0e,0x00,0x00,0x04,0x75,0x52,0x48),
     HookKind::Verify, nullptr, nullptr, "CAIL Raven UMA sizing present"},

    {kBundleHWLibs, "_Cail_Raven_CheckSmuVersion", 0x480cda7,
     B16(0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x50,0xf6,0x87),
     HookKind::Verify, nullptr, nullptr, "SMU10 version query present"},
};
const size_t gHookCount = sizeof(gHooks) / sizeof(gHooks[0]);

} // namespace nmvega
