// NMVegaAPU.hpp - prepares a Vega-based Ryzen APU (Raven .. Barcelo) so Apple's own Tahoe 26.7.1
// AMDRadeonX5000 accelerator + HWServices + HWLibs can drive it headless (no AMD display; see DESIGN.md).
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "ChipTable.hpp"

class NMVegaAPU : public IOService {
    OSDeclareDefaultStructors(NMVegaAPU)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

private:
    IOPCIDevice       *pci_ = nullptr;
    nmvega::ChipInfo   info_ = {};

    bool     optedIn() const;
    uint32_t readUmaMB();                 // RCC_CONFIG_MEMSIZE through BAR5, read-only
    OSData  *vbiosFromVFCT();             // ACPI VFCT -> ATOM image for THIS device, nullptr if none/invalid
    static bool checkAtom(const uint8_t *p, uint32_t len);
};
