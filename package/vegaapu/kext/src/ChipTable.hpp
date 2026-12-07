// ChipTable.hpp - the six Vega-based Ryzen APUs this adaptation targets, and how to tell them apart.
//
// Every rule below is taken from Linux amdgpu (cited) and cross-checked against the Tahoe 26.7.1
// AMDRadeonX5000HWLibs CAIL caps table (capstable_fam142_X5000.txt in the design folder).
#pragma once
#include <stdint.h>

namespace nmvega {

enum class Chip : uint8_t { Unknown, Raven, Raven2, Picasso, Renoir, GreenSardine };

enum class Display : uint8_t { DCN10, DCN21 };

struct ChipInfo {
    Chip        chip;
    const char *name;          // linux-firmware file prefix (amdgpu/<prefix>_*.bin)
    uint8_t     gcMajor, gcMinor, gcRev;      // GC_HWIP
    uint8_t     mp0Major, mp0Minor, mp0Rev;   // MP0_HWIP (PSP)
    uint8_t     smu;                          // 10 or 12 (SMU firmware lives in the system BIOS on APUs)
    Display     dcn;
    uint8_t     sdmaInstances;
    const char *appleCaps;     // the _CAIL_DDI_CAPS_* row Apple's CAILAsicCapsInitTable uses for this id
};

// Linux amdgpu_device.c:1538-1551 (apu_flags), soc15.c:1026-1027 (rev_id >= 0x8 -> Raven2),
// amdgpu_discovery.c:3514-3554 (hard-coded Raven/Raven2 IP versions, num_instances = 1 at :3521),
// psp_v12_0.c:37-40 (Renoir and Green Sardine are both MP0 12.0.x).
static inline ChipInfo classify(uint16_t device, uint8_t pciRev)
{
    switch (device) {
    case 0x15DD:
        if (pciRev >= 0x8)
            return {Chip::Raven2, "raven2", 9, 2, 2, 10, 0, 1, 10, Display::DCN10, 1, "_CAIL_DDI_CAPS_RAVEN2_A0"};
        return {Chip::Raven, "raven", 9, 1, 0, 10, 0, 0, 10, Display::DCN10, 1, "_CAIL_DDI_CAPS_RAVEN_A0"};
    case 0x15D8:
        // Apple maps 0x15D8 to PICASSO_A0 for most revisions and RAVEN2_A0 for rev 0x9..0x81 with pci rev 0xcd
        // (capstable rows 680-692). Linux: soc15.c Picasso path, picasso_* firmware.
        return {Chip::Picasso, "picasso", 9, 1, 0, 10, 0, 0, 10, Display::DCN10, 1, "_CAIL_DDI_CAPS_PICASSO_A0"};
    case 0x1636: case 0x164C:   // Renoir, Lucienne
        return {Chip::Renoir, "renoir", 9, 3, 0, 12, 0, 1, 12, Display::DCN21, 1, "_CAIL_DDI_CAPS_RENOIR_A0"};
    case 0x1638: case 0x15E7:   // Cezanne, Barcelo: Linux calls these Green Sardine and loads green_sardine_*.bin,
                                // but Apple's caps table maps both to RENOIR_A0 (capstable rows for 0x1638/0x15e7).
        return {Chip::GreenSardine, "green_sardine", 9, 3, 0, 12, 0, 1, 12, Display::DCN21, 1, "_CAIL_DDI_CAPS_RENOIR_A0"};
    default:
        return {Chip::Unknown, "unknown", 0, 0, 0, 0, 0, 0, 0, Display::DCN10, 0, nullptr};
    }
}

// Register-BAR (BAR5, Linux amdgpu_device.c:3940-3942) byte offset of RCC_CONFIG_MEMSIZE (UMA carve-out in MB).
// nbio_7_0_offset.h:4250-4251 (0x00c3, BASE_IDX 2) + vega10_ip_offset.h:245 (NBIO seg2 = 0x0D20; soc15.c:697-699
// uses the vega10 bases for Raven and Renoir) -> dword 0x0DE3 -> byte 0x378C. Linux reads it the same way
// (nbio_v7_0.c:62-65) for gmc_v9_0.c:1700-1701.
static constexpr uint32_t kRccConfigMemsizeByte = (0x0D20u + 0x00C3u) * 4u;

} // namespace nmvega
