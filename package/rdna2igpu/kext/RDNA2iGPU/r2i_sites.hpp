// r2i_sites.hpp - every site RDNA2iGPU touches in Apple's X6000 kexts, measured offline from the Tahoe
// SystemKernelExtensions.kc, sha256 c29d75fc8d22cfa880675fa181917d2159aefda336df665169977a259bea56c8
// (AMDRadeonX6000 / HWLibs CFBundleVersion 7.0.1). Each code site = (symbol, offset, original bytes). The
// patcher solves the symbol at run time, compares the bytes, and REFUSES THE WHOLE SET on any mismatch.
// A different macOS build must be re-measured, never patched blind. Table with addresses: PATCH_TABLE.tsv.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace r2i {

struct Site {
	const char *symbol;
	uint32_t    offset;
	uint8_t     orig[16];
	uint8_t     origLen;
};

// ---------------------------------------------------------------------------------------------------
// AMDRadeonX6000HWLibs (bundle com.apple.kext.AMDRadeonX6000HWLibs)
// ---------------------------------------------------------------------------------------------------

// G1: gc_init_fcn_ptr_list first gate: `lea eax,[r14-0xA0300]; cmp eax,6; jb` admits GC 10.3.0..10.3.5 into the
// 10_1 base function set (0xc27b119..0xc27b123). GC 10.3.6/10.3.7 fall to the error print (line 0x261) and
// return 2. Patch: cmp eax,8 -> admits 10.3.6 and 10.3.7.
static const Site kGcGateBase   = {"_gc_init_fcn_ptr_list", 0x97,  {0x83, 0xf8, 0x06, 0x72}, 4};
// G2: second gate picks the 10_3 overlay set: `cmp eax,5; ja err` then `mov edx,0x35; bt edx,eax` (0xc27b444,
// 0xc27b44d). 0x35 = minors {0,2,4,5}; 10.3.3 (bit 3) and 10.3.6/7 go to the error print (line 0x25b).
// Patch: bound 5 -> 7, mask 0x35 -> 0xfd (adds 3, 6, 7; 10.3.1 Van Gogh stays out).
static const Site kGcGateBound  = {"_gc_init_fcn_ptr_list", 0x3bb, {0x83, 0xf8, 0x05, 0x0f}, 4};
static const Site kGcGateMask   = {"_gc_init_fcn_ptr_list", 0x3c4, {0xba, 0x35, 0x00, 0x00, 0x00}, 5};
// F1: gc_set_fw_entry_info gives firmware to GC 0xA0300 and 0xA0304 only (0xc27c33a..0xc27c346). The 0xA0304
// compare is retargeted to the APU's own GC version; the gc_10_3_4_* descriptors are rewritten (F2).
static const Site kGcFwSwitch   = {"_gc_set_fw_entry_info", 0xe0, {0x3d, 0x04, 0x03, 0x0a, 0x00}, 5};

// Routed functions: the first bytes are checked before Lilu routes them (Lilu itself does not check).
static const Site kSdmaInit     = {"_sdma_init_function_pointer_list", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x4c, 0x8d, 0x87, 0xc8, 0x02, 0x00, 0x00, 0xc1, 0xe6, 0x10, 0x09, 0xd6}, 16};
static const Site kPspTypeInit  = {"_psp_asic_type_init", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x49, 0x89, 0xf6, 0x48, 0x89, 0xfb, 0x48, 0x83, 0xc7}, 16};
static const Site kPspPfnInit   = {"_psp_init_pfn_ptr", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x8b, 0x8f, 0x94, 0x7d, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x83}, 16};
static const Site kSmuHwVer     = {"_smu_get_hw_version", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0xb8, 0xff, 0x00, 0x00, 0x00, 0x89, 0xf9, 0x21, 0xc1, 0xc1, 0xe1, 0x10}, 16};

static const char *const kSymRouteSdma = "_sdma_init_function_pointer_list";
static const char *const kSymRoutePspT = "_psp_asic_type_init";
static const char *const kSymRoutePspP = "_psp_init_pfn_ptr";
static const char *const kSymRouteSmuV = "_smu_get_hw_version";

// Offsets inside Apple's structures (measured):
static const uint32_t kPspAsicTypeOff   = 0x7d94; // psp_asic_type_init writes the enum here (0xc2bbb65..)
static const uint32_t kPspTypeYC        = 0x13;   // MP0 13.0.1 / 13.0.3 (jump table 0xc2bbd10)
static const uint32_t kPspTypeNavi23    = 0xe;    // MP0 11.0.12; in psp_init_pfn_ptr mask 0xff60 -> psp_*_11_0
static const uint32_t kSdmaFwConstsOff  = 0x2c8;  // sdma ctx slot for get_fw_constants (0xc2cc65f/0xc2cc67d)
static const uint32_t kSmuEnumYC        = 0x10;   // smu_get_hw_version: MP1 13.0.3 -> 0x10 (table 0xc2dfd9c)

// Data symbols (contents verified field by field in r2i.cpp, never blind):
static const char *const kSymDevCapTbl   = "_DeviceCapabilityTbl";   // 0x50-byte rows (devcaptbl, 269 rows)
static const char *const kSymDevTypeTbl  = "__ZL15deviceTypeTable";  // {u16 dev,u16 pad,u32 type} x 0x54
static const char *const kSymSwipNavi23  = "_swipInfoNavi23";        // 0x110 bytes, SDMA (type 2) count 2
static const char *const kSymSwipVega20  = "_swipInfoVega20";        // rows with this swip are re-used (X5000 owns Vega20)
static const char *const kSymN21Attr     = "_navi21DevAttrFlags";
static const char *const kSymVmMap       = "_vm_ip_version_mapping"; // 20 rows x 40 bytes (gvm_get_ip_function r9=0x14)
static const char *const kSymVm1033Sw    = "_vm_10_3_3_sw_init";
static const char *const kSymVm1033Hw    = "_vm_10_3_3_hw_init";
static const char *const kSymVm101SwExit = "_vm_10_1_sw_exit";
static const char *const kSymVm101HwExit = "_vm_10_1_hw_exit";
static const char *const kSymVm94[4]     = {"_vm_9_4_sw_init", "_vm_9_4_hw_init", "_vm_9_4_sw_exit", "_vm_9_4_hw_exit"};
static const char *const kSymVm921[4]    = {"_vm_9_2_1_sw_init", "_vm_9_2_1_hw_init", "_vm_9_2_1_sw_exit", "_vm_9_2_1_hw_exit"};
static const char *const kSymSdma523Desc = "_sdma_5_2_3_ucode";      // {char *ver, u32 size, u32, u8 *data, u32 ver, u32}

// gc_10_3_4_* descriptors (56 bytes apart, measured 0xcfd9b68..0xcfd9eb0). Field map = linux gfx header:
// +0x0c size, +0x10 jt_offset (dwords), +0x14 jt_size (dwords), +0x20 data pointer, +0x28 checksum
// (gc_validate_ucode_checksum: expected 0 = ok, 0xc27c923 - Navi 22/24 kit measurement).
struct GcDesc { const char *symbol; const char *comp; };
static const GcDesc kGcDescs[] = {
	{"_gc_10_3_4_ce_ucode",           "ce"},
	{"_gc_10_3_4_pfp_ucode",          "pfp"},
	{"_gc_10_3_4_me_ucode",           "me"},
	{"_gc_10_3_4_mec_ucode",          "mec"},
	{"_gc_10_3_4_mec_jt_ucode",       "mec_jt"},
	{"_gc_10_3_4_rlc_ucode",          "rlc"},
	{"_gc_10_3_4_rlc_srlist_cntl",    "rlc_srlist_cntl"},
	{"_gc_10_3_4_rlc_srlist_gpm_mem", "rlc_srlist_gpm"},
	{"_gc_10_3_4_rlc_srlist_srm_mem", "rlc_srlist_srm"},
	{"_gc_10_3_4_rlc_lx6_iram_ucode", "rlc_lx6_iram"},
	{"_gc_10_3_4_rlc_lx6_dram_ucode", "rlc_lx6_dram"},
	{"_gc_10_3_4_rlc_toc",            "toc"},            // Apple's Navi23 rlc_toc == the PSP TOC (Navi kit)
	// RLC v2.2 files carry none of these (fwpack.py): descriptor size+pointer are zeroed.
	{"_gc_10_3_4_rlcp_ucode",         nullptr},
	{"_gc_10_3_4_global_tap_delays",  nullptr},
	{"_gc_10_3_4_se0_tap_delays",     nullptr},
	{"_gc_10_3_4_se1_tap_delays",     nullptr},
};

// ---------------------------------------------------------------------------------------------------
// Stage 3 only: SMU 13 APU function list (r2i_smu13.cpp). PATCH_TABLE rows S1-S19 (21 byte checks), DESIGN.md section 9.
// Checked and routed only with nmrdna2igpu-stage=3, so stages 1 and 2 see exactly the v0.1 site set.
// ---------------------------------------------------------------------------------------------------
// S1: the route. smu_init_function_pointer_list(ctx, u64 {major,minor}, rev) (0xc2e00a7) asserts line 0x17f and
// returns 2 for every SMU enum > 0xa (0xc2e00ef..0xc2e0188).
static const Site kSmuInitList   = {"_smu_init_function_pointer_list", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0x89, 0xf7}, 16};
// S2-S4: the context layout our builder mirrors: `mov [rbx+0x2c8],eax; lea rsi,[rbx+0x6c0]; mov edx,0xf0`
// (enum + 30-slot list, 0xc2e00c2), `movzx eax,word [rbx+0x2d8]; test al,1` (SR-IOV -> no list, 0xc2e00e4),
// `cmp dword [rbx+0x338],1` (dummy pointers, 0xc2e012a).
static const Site kSmuInitLayout = {"_smu_init_function_pointer_list", 0x1b,
	{0x89, 0x83, 0xc8, 0x02, 0x00, 0x00, 0x48, 0x8d, 0xb3, 0xc0, 0x06, 0x00, 0x00, 0xba, 0xf0, 0x00}, 16};
static const Site kSmuInitSriov  = {"_smu_init_function_pointer_list", 0x3d, {0x0f, 0xb7, 0x83, 0xd8, 0x02, 0x00, 0x00, 0xa8, 0x01}, 9};
static const Site kSmuInitUpdate = {"_smu_init_function_pointer_list", 0x83, {0x83, 0xbb, 0x38, 0x03, 0x00, 0x00, 0x01}, 7};
// S5-S14: each slot the table fills (or leaves NULL on purpose) is read by Apple's generic dispatcher at exactly
// this offset: `mov rax,[reg+slot]`, NULL -> 0 (sw/hw init/exit) or 4 (controls).
static const Site kSmuSlotSwInit = {"_smu_internal_sw_init", 0xb,  {0x48, 0x8b, 0x87, 0xc0, 0x06, 0x00, 0x00}, 7};
static const Site kSmuSlotHwInit = {"_smu_internal_hw_init", 0xa,  {0x48, 0x8b, 0x87, 0xc8, 0x06, 0x00, 0x00}, 7};
static const Site kSmuSlotHwExit = {"_smu_internal_hw_exit", 0x4,  {0x48, 0x8b, 0x87, 0xd8, 0x06, 0x00, 0x00}, 7};
static const Site kSmuSlotNotify = {"_smu_event_notify", 0x31,     {0x48, 0x83, 0xbf, 0xf0, 0x06, 0x00, 0x00, 0x00}, 8};
static const Site kSmuSlotPower  = {"_smu_power_control", 0x28,    {0x49, 0x8b, 0x84, 0x24, 0x30, 0x07, 0x00, 0x00}, 8};
static const Site kSmuSlotGfxOff = {"_smu_gfx_off_control", 0x1d,  {0x49, 0x8b, 0x86, 0x50, 0x07, 0x00, 0x00}, 7};
static const Site kSmuSlotSysFt  = {"_smu_system_features_control", 0x1f, {0x49, 0x8b, 0x86, 0x58, 0x07, 0x00, 0x00}, 7};
static const Site kSmuSlotCaps   = {"_smu_power_feature_caps", 0x1e, {0x49, 0x8b, 0x86, 0x68, 0x07, 0x00, 0x00}, 7};
static const Site kSmuSlotDisp   = {"_smu_notify_number_of_displays", 0x1d, {0x49, 0x8b, 0x86, 0x80, 0x07, 0x00, 0x00}, 7};
static const Site kSmuSlotUnload = {"_smu_unload", 0x1e,           {0x48, 0x8b, 0x83, 0x90, 0x07, 0x00, 0x00}, 7};
// S15: ctx+0x18 is the enabled-feature mask (`test [rdi+0x18],rsi`, 0xc2dfa28).
static const Site kSmuFeatMask   = {"_smu_query_feature_enabled", 0x8, {0x48, 0x85, 0x77, 0x18}, 4};
// S16-S19: Apple's register accessors (called, not patched) and the two helpers Apple's builder calls.
// `add esi,[rdi+rax*4+0x4c]` = per-index register base (0xc2de370, 0xc2de429).
static const Site kSmuRreg       = {"_smu_cgs_read_register", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x4c, 0x8b, 0x4f, 0x08, 0x80, 0xbf, 0xd0, 0x02, 0x00, 0x00, 0x00, 0x74}, 16};
static const Site kSmuRregBase   = {"_smu_cgs_read_register", 0x2d, {0x03, 0x74, 0x87, 0x4c}, 4};
static const Site kSmuWreg       = {"_smu_cgs_write_register", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x4c, 0x8b, 0x57, 0x08, 0x80, 0xbf, 0xd0, 0x02, 0x00, 0x00, 0x00, 0x74}, 16};
static const Site kSmuWregBase   = {"_smu_cgs_write_register", 0x28, {0x03, 0x74, 0x87, 0x4c}, 4};
static const Site kSmuReadCfg    = {"_smu_read_config_space", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec}, 16};
static const Site kSmuUpdFns     = {"_smu_update_function_pointers", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x48, 0x8d, 0x05, 0x88, 0xfe, 0xff, 0xff, 0x48, 0x89, 0x87, 0xc8, 0x06}, 16};

static const Site *const kSmu13Sites[] = {
	&kSmuInitList, &kSmuInitLayout, &kSmuInitSriov, &kSmuInitUpdate,
	&kSmuSlotSwInit, &kSmuSlotHwInit, &kSmuSlotHwExit, &kSmuSlotNotify, &kSmuSlotPower, &kSmuSlotGfxOff,
	&kSmuSlotSysFt, &kSmuSlotCaps, &kSmuSlotDisp, &kSmuSlotUnload, &kSmuFeatMask,
	&kSmuRreg, &kSmuRregBase, &kSmuWreg, &kSmuWregBase, &kSmuReadCfg, &kSmuUpdFns,
};
static const char *const kSymRouteSmuList = "_smu_init_function_pointer_list";

// ---------------------------------------------------------------------------------------------------
// Stage 3, Mendocino (family 0x97) only: PowerPlay family switch. PATCH_TABLE rows M1-M6, DESIGN.md section 10.
// ---------------------------------------------------------------------------------------------------
// M1: the route. PHM_Initialize(pp, const u32 *asicInfo) (0xc32fddd); called once from PP_Initialize_internal
// with a stack struct (`lea rsi,[rbp-0x58]`, 0xc32f0b2). asicInfo[0] = family.
static const Site kPhmInit       = {"_PHM_Initialize", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec}, 16};
// M2: `mov eax,[r15]; mov [rbx+8],eax` - the family is copied into the hwmgr (hwmgr+8), which every later
// PowerPlay family test reads (PP_IRI_InitializeFunctionPointers 0xc3805a1, getPowerPlayTable 0xc34b90c).
static const Site kPhmFamCopy    = {"_PHM_Initialize", 0x7d,  {0x41, 0x8b, 0x07, 0x89, 0x43, 0x08}, 6};
// M3: inline APU test `mov eax,[rbx+8]; lea edx,[rax-0x7d]; cmp edx,0x18; ja` + mask 0x1aa0401 (0xc32ff57):
// 0x97 - 0x7d = 0x1a > 0x18 -> hwmgr+0x328 (APU) = 0.
static const Site kPhmApuInline  = {"_PHM_Initialize", 0x17a, {0x8b, 0x43, 0x08, 0x8d, 0x50, 0x83, 0x83, 0xfa, 0x18, 0x0f, 0x87}, 11};
// M4: back-end switch `mov eax,-0x82; add eax,[rcx]; cmp eax,0x13; ja` (0xc3302fb): 0x97 -> index 0x15 > 0x13
// -> return 0xa (r12d, 0xc3302f5 / 0xc330e51).
static const Site kPhmSwitch     = {"_PHM_Initialize", 0x51e, {0xb8, 0x7e, 0xff, 0xff, 0xff, 0x03, 0x01, 0x83, 0xf8, 0x13, 0x0f, 0x87}, 12};
// M5: jump-table entries 16..19 (families 0x92..0x95) at 0xc330ea4: 0x92 -> 0xc330338 (Phw_SwSmu back end +
// PP_Tables + PhwSoc15), 0x93 -> 0xc330e51 (fail), 0x94/0x95 -> 0xc330338. The table ends at 0xc330eb4 where
// PHM_IsAsicAPU's code starts, so widening the bound would read code as offsets - not done.
static const Site kPhmTable      = {"_PHM_Initialize", 0x10c7,
	{0xd4, 0xf4, 0xff, 0xff, 0xed, 0xff, 0xff, 0xff, 0xd4, 0xf4, 0xff, 0xff, 0xd4, 0xf4, 0xff, 0xff}, 16};
// M6: PHM_IsAsicAPU(family) `add edi,-0x7d; cmp edi,0x18; ja; ...; mov ecx,0x1aa0401` (0xc330eb8): same mask.
static const Site kPhmIsApu      = {"_PHM_IsAsicAPU", 0x4,  {0x83, 0xc7, 0x83, 0x83, 0xff, 0x18, 0x77, 0x11}, 8};
static const Site kPhmIsApuMask  = {"_PHM_IsAsicAPU", 0x11, {0xb9, 0x01, 0x04, 0xaa, 0x01}, 5};
static const Site *const kPhmSites[] = {&kPhmInit, &kPhmFamCopy, &kPhmApuInline, &kPhmSwitch, &kPhmTable, &kPhmIsApu, &kPhmIsApuMask};
static const char *const kSymRoutePhm = "_PHM_Initialize";
static const uint32_t kFamilyMendocino = 0x97;   // dal_asic_id.h:246 (151)
static const uint32_t kFamilyPhmAlias  = 0x92;   // Rembrandt (146): linux drives MP1 13.0.8 with yellow_carp_ppt too

// ---------------------------------------------------------------------------------------------------
// AMDRadeonX6000 (accelerator, bundle com.apple.kext.AMDRadeonX6000)
// ---------------------------------------------------------------------------------------------------
// AMDNavi23Hardware::allocateHWEngines (0xbe595fc) builds PM4 (+0x3b0), two AMDSDMAEngine_GC_10_3_4
// (+0x3b8, +0x3c0) and AMDVCN3HWEngine (+0x3f0). An RDNA 2 APU has one SDMA (Vega APU lesson; checked on the
// card by test T2) and VCN 3.1.x, which Apple's VCN3 engine never ran -> +0x3c0 and +0x3f0 are released.
static const Site kN23Alloc = {"__ZN32AMDRadeonX6000_AMDNavi23Hardware17allocateHWEnginesEv", 0x0,
	{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xfb, 0xbf, 0x50, 0x03, 0x00, 0x00, 0xe8}, 16};
static const uint32_t kN23Sdma1Slot = 0x3c0;
static const uint32_t kN23VcnSlot   = 0x3f0;

} // namespace r2i
