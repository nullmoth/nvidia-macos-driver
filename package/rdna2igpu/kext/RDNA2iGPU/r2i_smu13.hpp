/*
 * Copyright 2020 Advanced Micro Devices, Inc.
 * Copyright 2022 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 */
// r2i_smu13.hpp - SMU 13 APU message interface for RDNA2iGPU.
//
// The constants below are taken from the Linux amdgpu power-management sources (torvalds/linux master,
// fetched 2026-12-06), every one of which carries the AMD copyright and the permission notice above:
//   drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_1_ppsmc.h          (Copyright 2020)  message ids, 13.0.1/3/8
//   drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_5_ppsmc.h          (Copyright 2022)  message ids, 13.0.5
//   drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu13_driver_if_yellow_carp.h (Copyright 2020) driver if version 4
//   drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_5.h    (Copyright 2020)  driver if version 5
//   drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_1_pmfw.h / smu_v13_0_5_pmfw.h (Copyright 2020) feature bits
//   drivers/gpu/drm/amd/pm/swsmu/inc/smu_v13_0.h                          (Copyright 2020)  MP1_Public, FIRMWARE_FLAGS
//   drivers/gpu/drm/amd/pm/swsmu/smu13/smu_v13_0.c                        (Copyright 2020)  C2PMSG_66/82/90
//   drivers/gpu/drm/amd/pm/swsmu/smu13/smu_v13_0_5_ppt.c                  (Copyright 2020)  C2PMSG_2/33/34
//   drivers/gpu/drm/amd/pm/swsmu/smu_cmn.c                                (Copyright 2020)  response codes
//   drivers/gpu/drm/amd/include/asic_reg/mp/mp_13_0_2_sh_mask.h           (Copyright 2020)  INTERRUPTS_ENABLED
// No GPL-only file was used. The Apple-side layout (HWLibs SMU context offsets) is NullMoth's own measurement
// of the macOS 26 AMDRadeonX6000HWLibs binary and is documented in DESIGN.md section 9 and PATCH_TABLE.tsv.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace r2i {
namespace smu13 {

// ---- PMFW response codes (smu_v13_0_1_ppsmc.h / smu_v13_0_5_ppsmc.h; smu_cmn.c SMU_RESP_*) --------------------
static const uint32_t kRespNone       = 0x00;   // still executing (smu_cmn.c: -ETIME)
static const uint32_t kRespOk         = 0x01;
static const uint32_t kRespFailed     = 0xFF;
static const uint32_t kRespUnknownCmd = 0xFE;
static const uint32_t kRespPrereq     = 0xFD;
static const uint32_t kRespBusy       = 0xFC;

// ---- message ids: the two PMFW interfaces number their messages differently -----------------------------------
// Variant A = smu_v13_0_1_ppsmc.h (linux binds MP1 13.0.1, 13.0.3 and 13.0.8 to yellow_carp_ppt.c,
//             amdgpu_smu.c:796-799). Variant B = smu_v13_0_5_ppsmc.h (MP1 13.0.5, amdgpu_smu.c:804-805).
// 0 = message not defined by that interface.
struct MsgIds {
	uint8_t TestMessage, GetSmuVersion, GetDriverIfVersion, EnableGfxOff, AllowGfxOff, DisallowGfxOff,
	        PowerDownVcn, PowerUpVcn, PowerDownJpeg, PowerUpJpeg, PrepareMp1ForUnload, GetEnabledSmuFeatures;
};
static const MsgIds kMsgYC   = {0x01, 0x02, 0x03, 0x04, 0x19, 0x1A, 0x06, 0x07, 0x21, 0x22, 0x0C, 0x12};
// EnableGfxOff (3) exists in smu_v13_0_5_ppsmc.h but linux never maps or sends it for 13.0.5 -> 0 here.
static const MsgIds kMsg1305 = {1,    2,    25,   0,    22,   23,   5,    6,    18,   19,   26,   16};

// ---- mailbox registers (dword offsets, MP1 base index 0; linux SOC15_REG_OFFSET(MP1, 0, reg)) --------------------
// Variant A: smu_v13_0.c:65-72 + smu_v13_0_init_msg_ctl (smu_v13_0.c:2229-2231): msg C2PMSG_66, resp C2PMSG_90,
//            arg C2PMSG_82. These are the same three offsets Apple's own SMU 11.0.7 code writes
//            (_smu_11_0_7_send_message_with_parameter 0xc2eda14: 0x29a, 0x292, 0x282).
// Variant B: smu_v13_0_5_ppt.c:45-52 + smu_v13_0_5_init_msg_ctl (1137-1139): msg C2PMSG_2, resp C2PMSG_33,
//            arg C2PMSG_34, each defined there as (0xbee1xx + 0xb00000 / 4). They lie above the 512 KiB MMIO
//            window, so Apple's accessor routes them to its indirect path (see DESIGN.md 9.3).
struct Mailbox { uint32_t msg, resp, arg; };
static const Mailbox kMboxYC   = {0x0282, 0x029a, 0x0292};
static const Mailbox kMbox1305 = {0xbee142 + 0xb00000 / 4, 0xbee261 + 0xb00000 / 4, 0xbee262 + 0xb00000 / 4};

// ---- MP1 firmware flags (smu_v13_0.h: MP1_Public 0x03b00000, smnMP1_FIRMWARE_FLAGS 0x3010024;
//      mp_13_0_2_sh_mask.h: INTERRUPTS_ENABLED mask 0x1). smu_v13_0_check_fw_status reads it with RREG32_PCIE.
static const uint32_t kMp1Public        = 0x03b00000;
static const uint32_t kSmnMp1FwFlags    = 0x3010024;
static const uint32_t kFwFlagsIntEnable = 0x00000001;

// ---- driver interface versions (smc_driver_if_version, warning only in linux smu_cmn_check_fw_version) ----------
static const uint32_t kDrvIfYC   = 4;   // SMU13_YELLOW_CARP_DRIVER_IF_VERSION
static const uint32_t kDrvIf1305 = 5;   // SMU13_0_5_DRIVER_IF_VERSION

// ---- "DPM running" feature sets (yellow_carp_ppt.c:58-70, smu_v13_0_5_ppt.c:54-66), bit numbers from the
//      matching *_pmfw.h. Used only to log whether PMFW reports its DPM features up (linux is_dpm_running).
static const uint64_t kDpmYC = (1ull << 0)  | (1ull << 11) | (1ull << 13) | (1ull << 14) | (1ull << 15) |
                               (1ull << 16) | (1ull << 17) | (1ull << 18) | (1ull << 19);
static const uint64_t kDpm1305 = (1ull << 8) | (1ull << 9) | (1ull << 10) | (1ull << 31) | (1ull << 36) |
                                 (1ull << 41) | (1ull << 44) | (1ull << 46) | (1ull << 45);

// ---- polling budget: linux ctl->default_timeout = adev->usec_timeout * 20 (smu_v13_0.c:2234) with
//      usec_timeout = AMDGPU_MAX_USEC_TIMEOUT 100000 (amdgpu.h:278, amdgpu_device.c:3815) -> 2 s, polled every 1 us (smu_cmn.c __smu_msg_v1_poll_stat).
static const uint32_t kTimeoutUs = 2000000;

// ---- glue to Apple's HWLibs (NullMoth measurement; byte-checked in r2i.cpp before anything is routed) -----------
// smu_cgs_read_register(ctx, reg, baseIdx, 4, 0) / smu_cgs_write_register(ctx, reg, baseIdx, value, 4, 0): the
// argument pattern Apple's own SMU 11.0.7 mailbox uses (0xc2ed93b..0xc2ed99e). Both add ctx+0x4c[baseIdx] to reg
// and fall back to an indirect accessor above ctx+0x2cc (0x80000, set by smu_sw_init 0xc2dd3e7).
using CgsRead  = uint32_t (*)(void *ctx, uint32_t reg, uint32_t baseIdx, uint32_t a, uint32_t b);
using CgsWrite = uint32_t (*)(void *ctx, uint32_t reg, uint32_t baseIdx, uint32_t val, uint32_t a, uint32_t b);
using CtxFn    = uint32_t (*)(void *ctx);

struct AppleFns {
	CgsRead  rreg {nullptr};
	CgsWrite wreg {nullptr};
	CtxFn    readConfigSpace {nullptr};    // _smu_read_config_space, called by Apple's list builder (0xc2e00df)
	CtxFn    updateFunctionPointers {nullptr}; // _smu_update_function_pointers (0xc2e0136, ctx+0x338 == 1)
};

// Apple SMU context offsets (all measured, see DESIGN.md 9.1).
static const uint32_t kCtxFeatures   = 0x18;   // u64 enabled-feature mask (_smu_query_feature_enabled 0xc2dfa28)
static const uint32_t kCtxRegBase    = 0x4c;   // u32[] register base per index (_smu_cgs_read_register 0xc2de370)
static const uint32_t kCtxEnum       = 0x2c8;  // SMU enum (0xc2e00c2)
static const uint32_t kCtxFlags      = 0x2d8;  // u16; bit0 = SR-IOV VF or PF -> Apple builds no list (0xc2e00e4)
static const uint32_t kCtxUpdateMode = 0x338;  // == 1 -> dummy function pointers (0xc2e012a)
static const uint32_t kCtxSlots      = 0x6c0;  // function list, 0xf0 bytes = 30 slots (0xc2e00c8..d7)
static const uint32_t kCtxSlotsLen   = 0xf0;

// Slots this table fills (offsets proven by the generic dispatchers, PATCH_TABLE rows S5-S14). Every other slot
// stays NULL: Apple's dispatchers return 0 for a NULL sw_init/sw_exit and 4 (not supported) for NULL controls.
static const uint32_t kSlotHwInit    = 0x6c8;
static const uint32_t kSlotHwExit    = 0x6d8;
static const uint32_t kSlotNotify    = 0x6f0;
static const uint32_t kSlotPower     = 0x730;
static const uint32_t kSlotGfxOff    = 0x750;
static const uint32_t kSlotSysFeat   = 0x758;
static const uint32_t kSlotCaps      = 0x768;
static const uint32_t kSlotDisplays  = 0x780;
static const uint32_t kSlotUnload    = 0x790;

// Bind Apple's accessors (resolved + byte-checked by r2i.cpp). Must be called before claim().
void bind(const AppleFns &fns);

// Called from the route of _smu_init_function_pointer_list. Returns true when the context belongs to an SMU 13
// APU this table drives (MP1 13.0.1 / 13.0.3 / 13.0.5 / 13.0.8, not SR-IOV) and the list was built; false means
// "not ours", and the caller runs Apple's original builder unchanged.
bool claim(uint8_t *ctx, uint32_t maj, uint32_t min, uint32_t rev, uint32_t appleEnum);

} // namespace smu13
} // namespace r2i
