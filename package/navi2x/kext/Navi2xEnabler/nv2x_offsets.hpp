// nv2x_offsets.hpp - every site this kext touches in Apple's X6000 kexts, as measured offline from the
// Tahoe SystemKernelExtensions.kc with sha256 c29d75fc8d22cfa880675fa181917d2159aefda336df665169977a259bea56c8.
// Each site is (symbol, offset-in-symbol, expected original bytes). The patcher resolves the symbol at
// runtime, compares the original bytes, and REFUSES the whole patch set on any mismatch - a different macOS
// build must be re-measured, never patched blind. Source lines: DESIGN.md section 4 (patch table).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace nv2x {

struct Site {
	const char *symbol;     // local symbol in the kext (Lilu solves locals from the KC symtab)
	uint32_t    offset;     // bytes from the symbol
	uint8_t     orig[12];   // expected bytes at symbol+offset
	uint8_t     origLen;
};

// --- AMDRadeonX6000HWLibs ------------------------------------------------------------------------
// H3: gc_set_fw_entry_info accepts only GC 0xA0300 (Navi21) and 0xA0304 (Navi23); any other GC version
// returns 0 = "no firmware" (measured c27c33a..c27c346). The 0xA0304 compare is retargeted to the card's
// own GC version, so the gc_10_3_4_* descriptors (rewritten by H4) are used for it.
static const Site kGcFwSwitch = {"_gc_set_fw_entry_info", 0xe0, {0x3d, 0x04, 0x03, 0x0a, 0x00}, 5};

// H3b (OFF by default): gc_init_fcn_ptr_list picks the 10.3.4-only backdoor/rlc-toc helpers for 0xA0304
// (measured c27b5d0). Navi22/24 then take the generic 10.3 helpers. Flip only if test T2 shows RLC
// autoload failing with the generic ones.
static const Site kGcInitSwitch = {"_gc_init_fcn_ptr_list", 0x547, {0x41, 0x81, 0xfe, 0x04, 0x03, 0x0a, 0x00}, 7};

// H5: PSP loaders call psp_get_external_fw(psp, dst, name) BEFORE the per-ASIC switch; success (0) skips
// the embedded copy. psp_get_external_fw itself is code-folded ("mov eax,2; ret" shared by 41 call sites,
// incl. SiBuffer/Gfx10Buffer size helpers) so it must NOT be routed; only these 5 call sites are retargeted
// (each is E8 rel32 to 0xc28a3b2).
static const Site kPspCalls[] = {
	{"_psp_bootloader_load_11_0",       0xa5, {0xe8, 0xec, 0xff, 0xfb, 0xff}, 5},  // psp_keydb.bin
	{"_psp_bootloader_load_11_0",       0xdb, {0xe8, 0xb6, 0xff, 0xfb, 0xff}, 5},  // psp_keydb.bin
	{"_psp_bootloader_load_spl_11_0",   0x3b, {0xe8, 0xf2, 0xfc, 0xfb, 0xff}, 5},  // tos_spl_table.sbin
	{"_psp_bootloader_load_sysdrv_11_0",0x6e, {0xe8, 0xe0, 0xfa, 0xfb, 0xff}, 5},  // psp_sysdrv.sbin
	{"_psp_bootloader_load_sos_11_0",   0xac, {0xe8, 0x19, 0xf8, 0xfb, 0xff}, 5},  // psp_sos.sbin
};
// Code cave for the 12-byte absolute jump the 5 calls are pointed at: Iceland (GCN 1.2) power code,
// referenced only from _PhwIceland_EnableDPMList (measured xref c7ca948); the X6000 stack never runs it.
static const Site kCave = {"_TF_PhwIceland_UploadFirmware", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0xbf}, 12};

// Data symbols (no byte check: contents are verified field by field in nv2x.cpp)
static const char *kSymDevCapTbl    = "_DeviceCapabilityTbl";       // 0x50-byte rows, family 0x8f = NV
static const char *kSymDevTypeTbl   = "__ZL15deviceTypeTable";      // {u16 dev, u16 pad, u32 type} x 0x54
static const char *kSymSwipNavi23   = "_swipInfoNavi23";
static const char *kSymSwipNavi21   = "_swipInfoNavi21";
static const char *kSymSwipVega10   = "_swipInfoVega10";            // rows with this swip are reused
static const char *kSymSmuUcode7    = "_smu_11_0_7_get_ucode_consts";
static const char *kSymFwDirPopulate= "__ZN35AMDRadeonX6000_AMDRadeonHWLibsX600025populateFirmwareDirectoryEv";
static const char *kSymFwCreate5    = "__ZN11AMDFirmware14createFirmwareEPhjjPKcS2_";
static const char *kSymFwCreate4    = "__ZN11AMDFirmware14createFirmwareEPhjjPKc";
static const char *kSymFwPut        = "__ZN20AMDFirmwareDirectory11putFirmwareE16_AMD_DEVICE_TYPEP11AMDFirmware";
static const char *kSymVcn3Blob     = "__ZL18aucVcn3v0_Firmware";   // 0x85980 bytes, shared by Navi21/23

// gc_10_3_4_* descriptors (56 bytes each). Field map measured against linux gfx_firmware_header_v1_0:
// +0x0c size, +0x10 jt_offset (dwords), +0x14 jt_size (dwords), +0x20 data pointer, +0x28 checksum used
// only by gc_validate_ucode_checksum (backdoor autoload; expected==0 short-circuits to "ok").
struct GcDesc { const char *symbol; const char *comp; };
static const GcDesc kGcDescs[] = {
	{"_gc_10_3_4_ce_ucode",             "ce"},
	{"_gc_10_3_4_pfp_ucode",            "pfp"},
	{"_gc_10_3_4_me_ucode",             "me"},
	{"_gc_10_3_4_mec_ucode",            "mec"},
	{"_gc_10_3_4_mec_jt_ucode",         "mec_jt"},
	{"_gc_10_3_4_rlc_ucode",            "rlc"},
	{"_gc_10_3_4_rlc_srlist_cntl",      "rlc_srlist_cntl"},
	{"_gc_10_3_4_rlc_srlist_gpm_mem",   "rlc_srlist_gpm"},
	{"_gc_10_3_4_rlc_srlist_srm_mem",   "rlc_srlist_srm"},
	{"_gc_10_3_4_rlc_lx6_iram_ucode",   "rlc_lx6_iram"},
	{"_gc_10_3_4_rlc_lx6_dram_ucode",   "rlc_lx6_dram"},
	{"_gc_10_3_4_rlc_toc",              "sos_toc"},      // Apple Navi23 rlc_toc == linux SOS toc (sha256 cf960a07..)
	{"_gc_10_3_4_global_tap_delays",    "rlc_global_tap"},
	{"_gc_10_3_4_se0_tap_delays",       "rlc_se0_tap"},
	{"_gc_10_3_4_se1_tap_delays",       "rlc_se1_tap"},  // Navi24 has none (1 SE) -> descriptor pointer nulled
	// _gc_10_3_4_rlcp_ucode: linux ships NO rlcp for navy_flounder/beige_goby/dimgrey_cavefish (measured);
	// Apple's Navi21/23 rlcp differ (sha 1e7be275 vs 79012af1). Policy in nv2x.cpp: kRlcpPolicy.
};

// --- AMDRadeonX6000 (accelerator) ------------------------------------------------------------------
// Navi21Hardware::readChipRevFromRegister returns 0x28|(x==1) and Navi23Hardware's returns 0x3c (measured).
// Kept as-is: Navi22 reports Navi21's rev, Navi24 Navi23's. No accelerator patch in v0.1.

} // namespace nv2x
