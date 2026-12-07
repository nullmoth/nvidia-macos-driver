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
// r2i_smu13.cpp - an SMU 13 APU function list that Apple's macOS 26 HWLibs SMU dispatcher can call.
//
// Ported from the Linux amdgpu swsmu sources (torvalds/linux master, fetched 2026-12-06), each of which carries
// the AMD copyright and permission notice above (no GPL-only file was used):
//   pm/swsmu/smu_cmn.c                 smu_msg_v1_send_msg, __smu_msg_v1_poll_stat, __smu_msg_v1_send,
//                                      smu_msg_v1_decode_response, smu_cmn_get_enabled_mask,
//                                      smu_cmn_check_fw_version
//   pm/swsmu/smu13/smu_v13_0.c         smu_v13_0_check_fw_status, smu_v13_0_gfx_off_control,
//                                      smu_v13_0_init_msg_ctl
//   pm/swsmu/smu13/yellow_carp_ppt.c   yellow_carp_system_features_control, yellow_carp_dpm_set_vcn_enable,
//                                      yellow_carp_dpm_set_jpeg_enable, yellow_carp_is_dpm_running,
//                                      yellow_carp_post_smu_init
//   pm/swsmu/smu13/smu_v13_0_5_ppt.c   the same four for MP1 13.0.5, smu_v13_0_5_init_msg_ctl
//   pm/swsmu/amdgpu_smu.c              smu_hw_init (APU branch), smu_start_smc_engine, smu_hw_fini,
//                                      smu_disable_dpms (APU unload path)
// What is NOT ported (yet): the driver table (SetDriverDramAddr + TransferTable*, needs GPU-visible memory from
// Apple's allocator), DPM clock tables, metrics, watermarks, mode-2 reset. Their Apple slots stay NULL, which
// Apple's dispatchers answer with 4 = not supported (measured, DESIGN.md 9.2).
//
// The Apple side (slot offsets, argument shapes, return codes) is NullMoth's own measurement of the macOS 26
// AMDRadeonX6000HWLibs binary: DESIGN.md section 9, PATCH_TABLE.tsv rows S1-S19 (21 byte checks).

#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include "r2i_smu13.hpp"

namespace r2i {
namespace smu13 {
namespace {

// Return codes handed back to Apple. 0 = ok. The others reuse the values Apple's own SMU 11.0.7 code returns:
// 3 = mailbox timeout (_smu_11_0_7_send_message 0xc2ed910), 4 = not supported (dispatchers, power_control
// default 0xc2eb6f6), 2 = failure (smu_init_function_pointer_list / hw_exit asserts).
static const uint32_t kOk = 0, kFail = 2, kTimeout = 3, kUnsupported = 4;

struct Dev {
	uint8_t       *ctx         {nullptr};
	const char    *name        {"?"};
	const MsgIds  *ids         {nullptr};
	const Mailbox *mbox        {nullptr};
	uint32_t       drvIf       {0};
	uint64_t       dpmMask     {0};
	uint32_t       maj {0}, min {0}, rev {0};
	bool           skipPrePoll {true};    // linux SMU_FW_INIT: the first message after start skips the pre-poll
	bool           hung        {false};   // linux SMU_FW_HANG: an unexpected response stops all messaging
	bool           gfxOffEnabled {false}; // yellow carp: EnableGfxOff once before the first AllowGfxOff
	bool           unloaded    {false};   // PrepareMp1ForUnload sent; cleared by the next hw_init
	uint32_t       fwVersion   {0};
};

Dev dev;
AppleFns apple;
IOLock *msgLock {nullptr};

const char *respName(uint32_t r) {
	switch (r) {
	case kRespNone:       return "no response";
	case kRespOk:         return "ok";
	case kRespFailed:     return "failed";
	case kRespUnknownCmd: return "unknown command";
	case kRespPrereq:     return "bad prerequisites";
	case kRespBusy:       return "busy";
	default:              return "unexpected";
	}
}

// smu_msg_v1_decode_response, mapped onto Apple's codes.
uint32_t decode(uint32_t r) {
	switch (r) {
	case kRespOk:         return kOk;
	case kRespNone:       return kTimeout;
	case kRespUnknownCmd: return kUnsupported;
	default:              return kFail;
	}
}

bool unexpected(uint32_t r) {
	return r != kRespNone && r != kRespOk && r != kRespFailed && r != kRespUnknownCmd && r != kRespPrereq && r != kRespBusy;
}

uint32_t rd(uint32_t reg) { return apple.rreg(dev.ctx, reg, 0, 4, 0); }
void wr(uint32_t reg, uint32_t v) { apple.wreg(dev.ctx, reg, 0, v, 4, 0); }

// __smu_msg_v1_poll_stat: wait until the response register is non-zero, 1 us steps, bounded.
uint32_t pollResp() {
	uint32_t r = 0;
	for (uint32_t t = kTimeoutUs; t > 0; t--) {
		r = rd(dev.mbox->resp);
		if (r != 0) break;
		IODelay(1);
	}
	return r;
}

// smu_msg_v1_send_msg (synchronous, one argument register): pre-poll, clear response, argument, message,
// post-poll, read the argument register back as the output.
uint32_t send(const char *what, uint8_t msg, uint32_t param, uint32_t *out) {
	if (!msg) {
		SYSLOG("r2i", "SMU13 %s: message not defined for %s - not sent", what, dev.name);
		return kUnsupported;
	}
	if (dev.hung) {
		SYSLOG("r2i", "SMU13 %s: PMFW marked hung earlier - not sent", what);
		return kFail;
	}
	IOLockLock(msgLock);
	uint32_t ret = kOk, r = 0;
	do {
		if (!dev.skipPrePoll) {
			r = pollResp();
			if (r == kRespNone || unexpected(r)) {
				SYSLOG("r2i", "SMU13 %s: previous message never completed (resp 0x%x %s)", what, r, respName(r));
				ret = r == kRespNone ? kTimeout : kFail;
				break;
			}
		}
		dev.skipPrePoll = false;
		wr(dev.mbox->resp, 0);
		wr(dev.mbox->arg, param);
		wr(dev.mbox->msg, msg);
		r = pollResp();
		ret = decode(r);
		if (unexpected(r)) dev.hung = true;
		if (ret != kOk) {
			SYSLOG("r2i", "SMU13 %s (msg 0x%x, param 0x%x): resp 0x%x %s", what, msg, param, r, respName(r));
			break;
		}
		if (out) *out = rd(dev.mbox->arg);
	} while (false);
	IOLockUnlock(msgLock);
	DBGLOG("r2i", "SMU13 %s (msg 0x%x, param 0x%x) -> resp 0x%x", what, msg, param, r);
	return ret;
}

// smu_v13_0_check_fw_status reads MP1_Public | smnMP1_FIRMWARE_FLAGS with RREG32_PCIE (an SMN byte address).
// Apple's accessor takes a dword index plus ctx+0x4c[0]; above the MMIO window it uses its indirect path, which
// linux's own 13.0.5 mailbox definitions also rely on (reg * 4 = SMN address). Whether Apple's indirect path is
// SMN is UNKNOWN until test T6, so this read is logged, not used as a gate (GetSmuVersion is the gate).
void logFwFlags() {
	uint32_t base0 = *reinterpret_cast<uint32_t *>(dev.ctx + kCtxRegBase);
	uint32_t idx = (kMp1Public | kSmnMp1FwFlags) / 4;
	if (base0 > idx) { SYSLOG("r2i", "SMU13 FIRMWARE_FLAGS: MP1 base 0x%x above SMN index - not read", base0); return; }
	uint32_t f = apple.rreg(dev.ctx, idx - base0, 0, 4, 0);
	SYSLOG("r2i", "SMU13 MP1 FIRMWARE_FLAGS 0x%08x (INTERRUPTS_ENABLED %u; linux requires 1) MP1 base 0x%x",
	       f, f & kFwFlagsIntEnable, base0);
}

// smu_cmn_get_enabled_mask: GetEnabledSmuFeatures with argument 0 (low) and 1 (high). Stored at ctx+0x18, the
// mask Apple's _smu_query_feature_enabled reads (only Apple's per-version code interprets the bits, measured:
// every caller of _smu_query_feature_enabled is an smu_11_0* / smu_11_0_7* function).
uint32_t refreshFeatures() {
	uint32_t lo = 0, hi = 0;
	uint32_t r = send("GetEnabledSmuFeatures(0)", dev.ids->GetEnabledSmuFeatures, 0, &lo);
	if (r == kOk) r = send("GetEnabledSmuFeatures(1)", dev.ids->GetEnabledSmuFeatures, 1, &hi);
	if (r != kOk) return r;
	uint64_t m = (static_cast<uint64_t>(hi) << 32) | lo;
	*reinterpret_cast<uint64_t *>(dev.ctx + kCtxFeatures) = m;
	SYSLOG("r2i", "SMU13 enabled features 0x%016llx, DPM %s", m, (m & dev.dpmMask) == dev.dpmMask ? "running" : "NOT running");
	return kOk;
}

uint32_t prepareUnload() {
	if (dev.unloaded) return kOk;
	uint32_t r = send("PrepareMp1ForUnload", dev.ids->PrepareMp1ForUnload, 0, nullptr);
	if (r == kOk) dev.unloaded = true;
	return r;
}

// ---- Apple slots ------------------------------------------------------------------------------------------

// ctx+0x6c8. amdgpu_smu.c smu_hw_init for an APU: smu_start_smc_engine (no firmware load on an APU, PMFW comes
// from the system BIOS; check_fw_status + check_fw_version), then VCN and JPEG power-up, then the feature mask.
// GFXOFF: linux keeps it disallowed until the GFX block allows it; DisallowGfxOff is sent explicitly here so
// Apple's GC bring-up never races a GFXOFF entry.
uint32_t hwInit(void *ctx) {
	dev.ctx = static_cast<uint8_t *>(ctx);
	dev.skipPrePoll = true;
	dev.hung = false;
	dev.unloaded = false;
	logFwFlags();
	uint32_t v = 0, r = send("GetSmuVersion", dev.ids->GetSmuVersion, 0, &v);
	if (r != kOk) {
		SYSLOG("r2i", "SMU13 hw_init: PMFW does not answer on %s mailbox - SMC is not ready (rc %u)", dev.name, r);
		return r;
	}
	dev.fwVersion = v;
	uint32_t ifv = 0xff;
	send("GetDriverIfVersion", dev.ids->GetDriverIfVersion, 0, &ifv);
	SYSLOG("r2i", "SMU13 %s MP1 %u.%u.%u: smu fw program %u, version 0x%08x (%u.%u.%u), fw if 0x%x, driver if 0x%x%s",
	       dev.name, dev.maj, dev.min, dev.rev, (v >> 24) & 0xff, v, (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff,
	       ifv, dev.drvIf, ifv == dev.drvIf ? "" : " (mismatch: linux only warns)");
	send("DisallowGfxOff", dev.ids->DisallowGfxOff, 0, nullptr);
	// amdgpu_smu.c smu_hw_init: return values of the VCN/JPEG power-up are not checked there either.
	send("PowerUpVcn", dev.ids->PowerUpVcn, 0, nullptr);
	send("PowerUpJpeg", dev.ids->PowerUpJpeg, 0, nullptr);
	// yellow_carp / 13.0.5 system_features_control(true) sends nothing; read what PMFW has enabled.
	refreshFeatures();
	return kOk;
}

// ctx+0x6d8. amdgpu_smu.c smu_hw_fini: VCN and JPEG down, then smu_disable_dpms -> system_features_control(false)
// -> PrepareMp1ForUnload (yellow_carp_ppt.c / smu_v13_0_5_ppt.c, not in s0ix).
uint32_t hwExit(void *) {
	send("PowerDownVcn", dev.ids->PowerDownVcn, 0, nullptr);
	send("PowerDownJpeg", dev.ids->PowerDownJpeg, 0, nullptr);
	prepareUnload();
	return kOk;
}

// ctx+0x6f0. Event block {u32 size 0x10, u32 event, ...} (_smu_event_notify 0xc2e099c). Apple's SMU 11.0.7
// treats events 0/4/6/10 as "power up again" (_smu_11_0_7_notify_event jump table 0xc2ecf20), 9 as DF C-state,
// 11 as "collect debug info"; everything else is a no-op returning 0.
uint32_t notifyEvent(void *ctx, const uint32_t *ev, void *) {
	uint32_t e = ev ? ev[1] : 0xffffffff;
	switch (e) {
	case 0: case 4: case 6: case 10:
		SYSLOG("r2i", "SMU13 event %u: power up again", e);
		return hwInit(ctx);
	case 11:
		SYSLOG("r2i", "SMU13 event 11 (debug): msg 0x%x arg 0x%x resp 0x%x", rd(dev.mbox->msg), rd(dev.mbox->arg), rd(dev.mbox->resp));
		return kOk;
	default:
		return kOk;
	}
}

// ctx+0x730. power_control(ctx, cmd, in, out): cmd 8 = power-gate block *(u32 *)in, 9 = ungate (Apple's
// _smu_11_0_7_power_control jump table 0xc2eb8c8 -> enable/disable_power_gating). Blocks: 0 = VCN instance 0,
// 4 = VCN instance 1, 1 = JPEG (_smu_11_0_7_enable_power_gating 0xc2eb23c..0xc2eb33d). The APUs have one VCN,
// so block 4 is a no-op. Every other power_control command is "not supported" here.
uint32_t powerControl(void *, uint32_t cmd, const uint32_t *in, void *) {
	if ((cmd != 8 && cmd != 9) || !in) return kUnsupported;
	bool gate = cmd == 8;
	switch (*in) {
	case 0: return gate ? send("PowerDownVcn", dev.ids->PowerDownVcn, 0, nullptr) : send("PowerUpVcn", dev.ids->PowerUpVcn, 0, nullptr);
	case 1: return gate ? send("PowerDownJpeg", dev.ids->PowerDownJpeg, 0, nullptr) : send("PowerUpJpeg", dev.ids->PowerUpJpeg, 0, nullptr);
	case 4: return kOk;
	default:
		SYSLOG("r2i", "SMU13 power_control %u: unknown block %u", cmd, *in);
		return kUnsupported;
	}
}

// ctx+0x750. gfx_off_control(ctx, mode): 1 = disable, 0 = enable, other = assert + 4 (_smu_11_0_7_gfx_off_control
// 0xc2ebb44). smu_v13_0_gfx_off_control: AllowGfxOff / DisallowGfxOff. Yellow carp sends EnableGfxOff once
// first (yellow_carp_post_smu_init: "allow message will be sent after enable message").
uint32_t gfxOffControl(void *, uint32_t mode) {
	if (mode == 1) return send("DisallowGfxOff", dev.ids->DisallowGfxOff, 0, nullptr);
	if (mode != 0) return kUnsupported;
	if (!dev.gfxOffEnabled && dev.ids->EnableGfxOff) {
		uint32_t r = send("EnableGfxOff", dev.ids->EnableGfxOff, 0, nullptr);
		if (r != kOk) return r;
		dev.gfxOffEnabled = true;
	}
	return send("AllowGfxOff", dev.ids->AllowGfxOff, 0, nullptr);
}

// ctx+0x758. system_features_control(ctx, const u8 *enable) (_smu_system_features_control 0xc2e064b reads one
// byte). Enable: yellow carp / 13.0.5 send nothing, the mask is refreshed (Apple's 11.0.7 also re-reads it).
// Disable: PrepareMp1ForUnload, mask cleared (Apple's 11.0.7 clears ctx+0x18 too, 0xc2edd4f).
uint32_t systemFeaturesControl(void *, const uint8_t *en) {
	if (en && *en) return refreshFeatures();
	uint32_t r = prepareUnload();
	*reinterpret_cast<uint64_t *>(dev.ctx + kCtxFeatures) = 0;
	return r;
}

// ctx+0x768. power_feature_caps(ctx, u64 *caps): Apple's 11.0.7 zeroes the u64 and sets a bit per SMU 11 feature
// it finds enabled (0xc2ecf7e..0xc2ed0dc). The SMU 13 APU feature numbering is different and the meaning of each
// caps bit is not decoded, so this answers "no optional power features" (GFXOFF, power gating, deep sleep, OD
// caps all clear). Conservative by design: Apple then has no reason to drive features this table cannot.
uint32_t powerFeatureCaps(void *, uint64_t *caps) {
	if (!caps) return 1;   // Apple's own NULL-argument answer (0xc2ecf57)
	*caps = 0;
	return kOk;
}

// ctx+0x780. notify_number_of_displays(ctx, n): yellow carp / 13.0.5 have no display-count message (linux
// smu_init_display_count is a no-op for them).
uint32_t notifyDisplays(void *, uint32_t) { return kOk; }

// ctx+0x790. unload (_smu_unload 0xc2e0902; Apple's 11.0.7 sends its PrepareMp1ForUnload, 0xc2edbb2).
uint32_t unload(void *) { return prepareUnload(); }

} // namespace

void bind(const AppleFns &fns) {
	apple = fns;
	if (!msgLock) msgLock = IOLockAlloc();
}

bool claim(uint8_t *ctx, uint32_t maj, uint32_t min, uint32_t rev, uint32_t appleEnum) {
	if (!apple.rreg || !apple.wreg || !apple.readConfigSpace || !apple.updateFunctionPointers || !msgLock) return false;
	if (maj != 13 || min != 0) return false;
	// amdgpu_smu.c:796-806: 13.0.1 / 13.0.3 / 13.0.8 -> yellow_carp_ppt, 13.0.5 -> smu_v13_0_5_ppt.
	bool yc = rev == 1 || rev == 3 || rev == 8, v5 = rev == 5;
	if (!yc && !v5) return false;
	uint16_t flags = *reinterpret_cast<uint16_t *>(ctx + kCtxFlags);
	if (flags & 1) {
		SYSLOG("r2i", "SMU13 %u.%u.%u: SR-IOV context (flags 0x%x) - left to Apple's builder", maj, min, rev, flags);
		return false;
	}
	dev = Dev {};
	dev.ctx = ctx;
	dev.maj = maj; dev.min = min; dev.rev = rev;
	dev.name = yc ? "yellow carp (smu_v13_0_1 interface)" : "smu_v13_0_5 interface";
	dev.ids = yc ? &kMsgYC : &kMsg1305;
	dev.mbox = yc ? &kMboxYC : &kMbox1305;
	dev.drvIf = yc ? kDrvIfYC : kDrvIf1305;
	dev.dpmMask = yc ? kDpmYC : kDpm1305;

	// Mirror Apple's own builder (0xc2e00bf..0xc2e00df, 0xc2e012a..0xc2e0136) around the table.
	*reinterpret_cast<uint32_t *>(ctx + kCtxEnum) = appleEnum;
	memset(ctx + kCtxSlots, 0, kCtxSlotsLen);
	apple.readConfigSpace(ctx);
	auto set = [&](uint32_t slot, const void *fn) { *reinterpret_cast<const void **>(ctx + slot) = fn; };
	set(kSlotHwInit,   reinterpret_cast<const void *>(hwInit));
	set(kSlotHwExit,   reinterpret_cast<const void *>(hwExit));
	set(kSlotNotify,   reinterpret_cast<const void *>(notifyEvent));
	set(kSlotPower,    reinterpret_cast<const void *>(powerControl));
	set(kSlotGfxOff,   reinterpret_cast<const void *>(gfxOffControl));
	set(kSlotSysFeat,  reinterpret_cast<const void *>(systemFeaturesControl));
	set(kSlotCaps,     reinterpret_cast<const void *>(powerFeatureCaps));
	set(kSlotDisplays, reinterpret_cast<const void *>(notifyDisplays));
	set(kSlotUnload,   reinterpret_cast<const void *>(unload));
	uint32_t mode = *reinterpret_cast<uint32_t *>(ctx + kCtxUpdateMode);
	if (mode == 1) {
		apple.updateFunctionPointers(ctx);
		SYSLOG("r2i", "SMU13 %u.%u.%u: ctx+0x338 == 1, Apple's dummy pointers applied over the table", maj, min, rev);
	}
	SYSLOG("r2i", "SMU13 %u.%u.%u (enum 0x%x): %s function list installed (mailbox msg 0x%x resp 0x%x arg 0x%x)",
	       maj, min, rev, appleEnum, dev.name, dev.mbox->msg, dev.mbox->resp, dev.mbox->arg);
	return true;
}

} // namespace smu13
} // namespace r2i
