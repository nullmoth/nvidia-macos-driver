// NMVegaAPU.cpp
//
// What start() does, in order, and why:
//   1. Opt-in gate (boot-arg -nmvegaapu). Off by default: Apple's code must never touch an APU by accident.
//   2. Classify the chip (ChipTable.hpp, Linux rules).
//   3. Read the UMA carve-out size (RCC_CONFIG_MEMSIZE) and BAR0 size - logged, used for the test record.
//   4. Publish ATY,bin_image from the ACPI VFCT table. Apple's X5000 setupCAIL (0x4392162) reads ATY,bin_image
//      from the PCI device; on a discrete Vega AMDSupport/AMD10000Controller provide it, but on an APU there is
//      no PCI option ROM and no AMD controller (AMD10000Controller is DCE 12 only) - Linux reads the image from
//      VFCT first for the same reason (amdgpu_bios.c:522-526).
//   5. Check the Lilu router is armed (it byte-verifies and routes when Apple's kexts load, all or nothing,
//      with a failsafe that makes the accelerator refuse the APU if verification fails).
//   6. Only then set NMVegaAPU-Ready, which is the IOPropertyMatch of the injected Apple personalities, and
//      re-register the PCI nub so Apple's HWServices/accelerator match.
#include "NMVegaAPU.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(NMVegaAPU, IOService)

bool nmvegaRouterArmed();   // LiluHooks.cpp: Lilu plugin started, -nmvegaapu set, APU present, no discrete X5000 Vega

bool NMVegaAPU::optedIn() const
{
    char dummy[8];
    return PE_parse_boot_argn("-nmvegaapu", dummy, sizeof(dummy));
}

bool NMVegaAPU::start(IOService *provider)
{
    if (!super::start(provider)) return false;
    pci_ = OSDynamicCast(IOPCIDevice, provider);
    if (!pci_) return false;

    const uint16_t ven = pci_->configRead16(kIOPCIConfigVendorID);
    const uint16_t dev = pci_->configRead16(kIOPCIConfigDeviceID);
    const uint8_t  rev = pci_->configRead8(kIOPCIConfigRevisionID);
    info_ = nmvega::classify(dev, rev);
    IOLog("NMVegaAPU: %04x:%04x rev %02x -> %s (GC %u.%u.%u, MP0 %u.%u.%u, SMU%u, %s, Apple caps %s)\n",
          ven, dev, rev, info_.name, info_.gcMajor, info_.gcMinor, info_.gcRev, info_.mp0Major, info_.mp0Minor,
          info_.mp0Rev, info_.smu, info_.dcn == nmvega::Display::DCN10 ? "DCN1.0" : "DCN2.1",
          info_.appleCaps ? info_.appleCaps : "none");
    setProperty("nm-chip", info_.name);

    if (ven != 0x1002 || info_.chip == nmvega::Chip::Unknown) {
        IOLog("NMVegaAPU: not a supported APU, staying out\n");
        return false;
    }
    if (!optedIn()) {
        IOLog("NMVegaAPU: -nmvegaapu not set, identification only\n");
        registerService();
        return true;
    }

    pci_->setMemoryEnable(true);
    const uint32_t umaMB = readUmaMB();
    IOLog("NMVegaAPU: UMA carve-out (RCC_CONFIG_MEMSIZE) = %u MB\n", umaMB);
    setProperty("nm-uma-mb", umaMB, 32);

    if (!pci_->getProperty("ATY,bin_image")) {
        OSData *rom = vbiosFromVFCT();
        if (!rom) {
            IOLog("NMVegaAPU: no VBIOS image for this device in ACPI VFCT - Apple CAIL cannot init, stopping\n");
            registerService();
            return true;
        }
        pci_->setProperty("ATY,bin_image", rom);
        IOLog("NMVegaAPU: published ATY,bin_image (%u bytes) from VFCT\n", rom->getLength());
        rom->release();
    }

    // The byte checks run when Apple's kexts load (LiluHooks.cpp onX5000); if they fail there, the failsafe
    // route makes the accelerator refuse this APU. Here we only check that the router is up at all.
    if (!nmvegaRouterArmed()) {
        IOLog("NMVegaAPU: router not armed (Lilu plugin off, mixed APU + discrete Vega, or X5000 already seen) - "
              "Apple stack NOT released\n");
        registerService();
        return true;
    }
    pci_->setProperty("NMVegaAPU-Ready", kOSBooleanTrue);
    pci_->registerService();     // re-run matching so the injected Apple personalities can attach
    IOLog("NMVegaAPU: Apple X5000 stack released for %s\n", info_.name);
    registerService();
    return true;
}

void NMVegaAPU::stop(IOService *provider)
{
    super::stop(provider);
}

uint32_t NMVegaAPU::readUmaMB()
{
    IOMemoryMap *m = pci_->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
    if (!m) {
        IOLog("NMVegaAPU: BAR5 (registers) not mappable - UMA size UNKNOWN\n");
        return 0;
    }
    uint32_t v = 0;
    if (m->getLength() > nmvega::kRccConfigMemsizeByte + 4)
        v = *reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress() + nmvega::kRccConfigMemsizeByte);
    else
        IOLog("NMVegaAPU: BAR5 shorter than expected (%llu bytes) - UMA size UNKNOWN\n", (uint64_t)m->getLength());
    m->release();
    return v;
}

// check_atom_bios equivalent: 0x55AA signature, then "ATOM" (or "MOTA") 4 bytes after the ROM header pointer
// stored at 0x48 (Linux amdgpu_bios.c check_atom_bios).
bool NMVegaAPU::checkAtom(const uint8_t *p, uint32_t len)
{
    if (len < 0x4a || p[0] != 0x55 || p[1] != 0xAA) return false;
    const uint32_t hdr = (uint32_t)p[0x48] | ((uint32_t)p[0x49] << 8);
    if (hdr + 8 > len) return false;
    return !memcmp(p + hdr + 4, "ATOM", 4) || !memcmp(p + hdr + 4, "MOTA", 4);
}

// Layout: include/atombios.h:9272-9296 (UEFI_ACPI_VFCT, VFCT_IMAGE_HEADER 0x1C bytes, GOP_VBIOS_CONTENT).
// Walk: Linux amdgpu_bios.c:458-512.
OSData *NMVegaAPU::vbiosFromVFCT()
{
    IOService *plat = getPlatform();
    OSDictionary *tables = plat ? OSDynamicCast(OSDictionary, plat->getProperty("ACPI Tables")) : nullptr;
    OSData *vfct = tables ? OSDynamicCast(OSData, tables->getObject("VFCT")) : nullptr;
    if (!vfct) { IOLog("NMVegaAPU: no ACPI VFCT table\n"); return nullptr; }

    const uint8_t *t = static_cast<const uint8_t *>(vfct->getBytesNoCopy());
    const uint32_t tlen = vfct->getLength();
    if (tlen < 0x4C) { IOLog("NMVegaAPU: VFCT too short (%u)\n", tlen); return nullptr; }
    uint32_t off;
    memcpy(&off, t + 0x34, 4);                              // VBIOSImageOffset

    const uint32_t bus = pci_->getBusNumber(), devn = pci_->getDeviceNumber(), fn = pci_->getFunctionNumber();
    const uint16_t did = pci_->configRead16(kIOPCIConfigDeviceID);
    while (off + 0x1C <= tlen) {
        uint32_t hb, hd, hf, ilen; uint16_t hv, hdid;
        memcpy(&hb, t + off + 0x00, 4); memcpy(&hd, t + off + 0x04, 4); memcpy(&hf, t + off + 0x08, 4);
        memcpy(&hv, t + off + 0x0C, 2); memcpy(&hdid, t + off + 0x0E, 2); memcpy(&ilen, t + off + 0x18, 4);
        const uint32_t img = off + 0x1C;
        if (ilen == 0 || img + ilen > tlen) { IOLog("NMVegaAPU: VFCT image truncated\n"); return nullptr; }
        // Linux also matches the upstream bridge's firmware bus number; we match our own bus and log both.
        if (hv == 0x1002 && hdid == did && hb == bus && hd == devn && hf == fn) {
            if (!checkAtom(t + img, ilen)) { IOLog("NMVegaAPU: VFCT image is not an ATOM BIOS\n"); return nullptr; }
            return OSData::withBytes(t + img, ilen);
        }
        IOLog("NMVegaAPU: VFCT entry %04x:%04x at %u:%u.%u skipped (we are %u:%u.%u)\n",
              hv, hdid, hb, hd, hf, bus, devn, fn);
        off = img + ilen;
    }
    return nullptr;
}
