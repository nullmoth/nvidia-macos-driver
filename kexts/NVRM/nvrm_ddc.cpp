/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
// DDC/CI for NVRMFB. The resource manager registers an I2C adapter per DDC port and per DisplayPort AUX channel at GPU
// init (RmI2cAddGpuPorts) through nv_i2c_add_adapter(); on this platform that returned nothing, so the table stayed empty.
// Here the adapters are recorded. nvrm_ddc_transfer() sends chip-connected DisplayPort transfers through the display
// common AUX I2C control and keeps rm_i2c_transfer() for the other connectors and for explicit DP AUX refusal.
#include "nv-xnu.h"
extern "C" {
#include "nvtypes.h"
#include "nvos.h"
#include "nvmisc.h"
#include "nv-kernel-rmapi-ops.h"
#include "ctrl/ctrl0073/ctrl0073specific.h"
#include "ctrl/ctrl0073/ctrl0073dp.h"
void NV_API_CALL rm_kernel_rmapi_op(nvidia_stack_t *sp, void *ops_cmd);
NV_STATUS NV_API_CALL rm_i2c_transfer(nvidia_stack_t *, nv_state_t *, void *, nv_i2c_cmd_t, NvU8, NvU8, NvU32, NvU8 *);
nv_state_t *nv_xnu_gpu_state(void);
}
#include "nvrm_ddc_abi.h"

namespace {
enum { kMaxAdapters = 32 };
struct Adapter { nv_state_t *nv; NvU32 port; bool used; };
Adapter gAd[kMaxAdapters];
IOLock *volatile gAdLock;

void lockInit()
{
    if (gAdLock) return;
    IOLock *lock = IOLockAlloc();
    if (lock && !OSCompareAndSwapPtr(nullptr, lock, (void *volatile *)&gAdLock)) IOLockFree(lock);
}

NV_STATUS displayControl(nv_state_t *nv, NvU32 command, void *params, NvU32 paramsSize)
{
    nvidia_kernel_rmapi_ops_t ops;
    for (unsigned i = 0; i < sizeof ops; i++) ((unsigned char *)&ops)[i] = 0;
    ops.op = NV04_CONTROL;
    ops.params.control.hClient = nv->rmapi.hClient;
    ops.params.control.hObject = nv->rmapi.hDisp;
    ops.params.control.cmd = command;
    ops.params.control.params = (NvP64)(NvUPtr)params;
    ops.params.control.paramsSize = paramsSize;
    rm_kernel_rmapi_op(NULL, &ops);
    return ops.params.control.status;
}

bool isDirectDisplayPort(nv_state_t *nv, NvU32 displayId)
{
    NV0073_CTRL_SPECIFIC_OR_GET_INFO_PARAMS info;
    for (unsigned i = 0; i < sizeof info; i++) ((unsigned char *)&info)[i] = 0;
    info.displayId = displayId;
    if (displayControl(nv, NV0073_CTRL_CMD_SPECIFIC_OR_GET_INFO, &info, sizeof info) != NV_OK) return false;
    return info.type == NV0073_CTRL_SPECIFIC_OR_TYPE_SOR &&
           (info.protocol == NV0073_CTRL_SPECIFIC_OR_PROTOCOL_SOR_DP_A ||
            info.protocol == NV0073_CTRL_SPECIFIC_OR_PROTOCOL_SOR_DP_B) &&
           info.location == NV0073_CTRL_SPECIFIC_OR_LOCATION_CHIP &&
           !info.bIsDispDynamic;
}

NV_STATUS displayPortI2cTransfer(nv_state_t *nv, struct NVRMDdcRequest *request)
{
    NV0073_CTRL_DP_AUXCH_I2C_TRANSFER_CTRL_PARAMS transfer;
    for (unsigned i = 0; i < sizeof transfer; i++) ((unsigned char *)&transfer)[i] = 0;
    transfer.displayId = request->displayId;
    transfer.addr = request->addr7;
    transfer.bWrite = request->op == kNvrmDdcWrite;
    transfer.size = request->len;
    if (transfer.bWrite)
        for (unsigned i = 0; i < request->len; i++) transfer.data[i] = request->data[i];

    NV_STATUS status = displayControl(nv, NV0073_CTRL_CMD_DP_AUXCH_I2C_TRANSFER_CTRL, &transfer, sizeof transfer);
    if (status == NV_OK && !transfer.bWrite) {
        const unsigned replyLength = transfer.size < request->len ? transfer.size : request->len;
        for (unsigned i = 0; i < replyLength; i++) request->data[i] = transfer.data[i];
    }
    return status;
}
}

// Strong definitions: they replace the weak stubs in nv_xnu_stubs.cpp. The returned cookie is only compared by the
// resource manager, never dereferenced.
extern "C" void *NV_API_CALL nv_i2c_add_adapter(nv_state_t *nv, NvU32 port)
{
    // Opt-in (boot-arg nvrmfbddc=1, the same switch NVRMFB reads): without it the stub's old answer, no adapter, stands.
    UInt32 on = 0;
    if (!PE_parse_boot_argn("nvrmfbddc", &on, sizeof on) || on != 1) return NULL;
    lockInit();
    if (!gAdLock) return NULL;
    void *cookie = NULL;
    IOLockLock(gAdLock);
    for (unsigned i = 0; i < kMaxAdapters; i++)
        if (gAd[i].used && gAd[i].nv == nv && gAd[i].port == port) { cookie = (void *)(uintptr_t)(i + 1); break; }
    if (!cookie)
        for (unsigned i = 0; i < kMaxAdapters; i++)
            if (!gAd[i].used) { gAd[i] = { nv, port, true }; cookie = (void *)(uintptr_t)(i + 1); break; }
    IOLockUnlock(gAdLock);
    return cookie;
}
extern "C" void NV_API_CALL nv_i2c_del_adapter(nv_state_t *nv, void *cookie)
{
    lockInit();
    const uintptr_t i = (uintptr_t)cookie;
    if (!gAdLock || !i || i > kMaxAdapters) return;
    IOLockLock(gAdLock);
    if (gAd[i - 1].used && gAd[i - 1].nv == nv) gAd[i - 1].used = false;
    IOLockUnlock(gAdLock);
}

// RM_ERR status codes are NV_STATUS values; 0 is NV_OK. Anything else is returned to the caller in r->status.
extern "C" int nvrm_ddc_transfer(struct NVRMDdcRequest *r)
{
    if (!r) return -1;
    r->status = 0;
    if (!nvrmDdcAddrAllowed(r->addr7) || !r->len || r->len > kNvrmDdcMax ||
        (r->op != kNvrmDdcWrite && r->op != kNvrmDdcRead) ||
        (r->op == kNvrmDdcWrite && !nvrmDdcWriteLenAllowed(r->addr7, r->len)))
        { r->status = NV_ERR_INVALID_ARGUMENT; return -1; }
    nv_state_t *nv = nv_xnu_gpu_state();
    if (!nv || nv->gpu_id != r->gpuId || !nv->rmapi.hClient || !nv->rmapi.hDisp) { r->status = NV_ERR_OBJECT_NOT_FOUND; return -1; }

    if (isDirectDisplayPort(nv, r->displayId)) {
        r->status = displayPortI2cTransfer(nv, r);
        if (r->status != NV_ERR_NOT_SUPPORTED) return r->status == NV_OK ? 0 : -1;
    }

    // The display's DDC port: the resource manager numbers adapters by (port - 1), as rm_i2c_add_adapter() does.
    NV0073_CTRL_SPECIFIC_GET_I2C_PORTID_PARAMS pid;
    for (unsigned i = 0; i < sizeof pid; i++) ((unsigned char *)&pid)[i] = 0;
    pid.displayId = r->displayId;
    r->status = displayControl(nv, NV0073_CTRL_CMD_SPECIFIC_GET_I2C_PORTID, &pid, sizeof pid);
    if (r->status != 0) return -1;
    if (!pid.ddcPortId) { r->status = NV_ERR_OBJECT_NOT_FOUND; return -1; }

    void *cookie = NULL;
    lockInit();
    if (gAdLock) {
        IOLockLock(gAdLock);
        for (unsigned i = 0; i < kMaxAdapters; i++)
            if (gAd[i].used && gAd[i].nv == nv && gAd[i].port == pid.ddcPortId - 1) { cookie = (void *)(uintptr_t)(i + 1); break; }
        IOLockUnlock(gAdLock);
    }
    if (!cookie) { r->status = NV_ERR_OBJECT_NOT_FOUND; return -1; }
    r->status = rm_i2c_transfer(NULL, nv, cookie, r->op == kNvrmDdcWrite ? NV_I2C_CMD_WRITE : NV_I2C_CMD_READ,
                                (NvU8)r->addr7, 0, r->len, r->data);
    return r->status == 0 ? 0 : -1;
}
// One native DPCD read or write on the display's AUX channel (NV0073_CTRL_CMD_DP_AUXCH_CTRL, public control interface).
// Only the eDP panel-control range is reachable: DPCD 0x700 to 0x7ff, where the backlight registers are.
static int nvrm_dpaux_transfer(struct NVRMDpAuxRequest *r)
{
    if (!r) return -1;
    r->status = 0;
    if (!r->len || r->len > kNvrmDpAuxMax || r->addr < 0x700 || r->addr >= 0x800 || r->addr + r->len > 0x800) { r->status = NV_ERR_INVALID_ARGUMENT; return -1; }
    nv_state_t *nv = nv_xnu_gpu_state();
    if (!nv || nv->gpu_id != r->gpuId || !nv->rmapi.hClient || !nv->rmapi.hDisp) { r->status = NV_ERR_OBJECT_NOT_FOUND; return -1; }
    NV0073_CTRL_DP_AUXCH_CTRL_PARAMS p;
    for (unsigned i = 0; i < sizeof p; i++) ((unsigned char *)&p)[i] = 0;
    p.displayId = r->displayId;
    p.cmd = DRF_DEF(0073_CTRL, _DP_AUXCH_CMD, _TYPE, _AUX) | DRF_DEF(0073_CTRL, _DP_AUXCH_CMD, _I2C_MOT, _FALSE) |
            (r->write ? DRF_DEF(0073_CTRL, _DP_AUXCH_CMD, _REQ_TYPE, _WRITE) : DRF_DEF(0073_CTRL, _DP_AUXCH_CMD, _REQ_TYPE, _READ));
    p.addr = r->addr; p.size = r->len - 1; // RM uses zero-based request lengths.
    if (r->write) for (unsigned i = 0; i < r->len; i++) p.data[i] = r->data[i];
    nvidia_kernel_rmapi_ops_t ops;
    for (unsigned i = 0; i < sizeof ops; i++) ((unsigned char *)&ops)[i] = 0;
    ops.op = NV04_CONTROL;
    ops.params.control.hClient = nv->rmapi.hClient; ops.params.control.hObject = nv->rmapi.hDisp;
    ops.params.control.cmd = NV0073_CTRL_CMD_DP_AUXCH_CTRL;
    ops.params.control.params = (NvP64)(NvUPtr)&p; ops.params.control.paramsSize = sizeof p;
    rm_kernel_rmapi_op(NULL, &ops);
    if (ops.params.control.status != 0) { r->status = ops.params.control.status; return -1; }
    if (p.replyType != NV0073_CTRL_DP_AUXCH_REPLYTYPE_ACK || p.size != r->len) { r->status = NV_ERR_INVALID_STATE; return -1; }
    if (!r->write) for (unsigned i = 0; i < r->len; i++) r->data[i] = p.data[i];
    return 0;
}

#include "../NVRMFB/nvrm_edp_backlight.h"

extern "C" int nvrm_edp_backlight(NVRMEdpBacklightRequest *brightness)
{
    UInt32 enabled = 0;
    if (!brightness || brightness->percent > 100 ||
        !PE_parse_boot_argn("nvfbedpbl", &enabled, sizeof enabled) ||
        (enabled != 1 && enabled != 2)) return -1;

    auto transfer = [brightness](unsigned address, unsigned len, bool write, unsigned char *data) {
        NVRMDpAuxRequest request = {};
        request.gpuId = brightness->gpuId;
        request.displayId = brightness->displayId;
        request.addr = address;
        request.len = len;
        request.write = write;
        if (write) for (unsigned i = 0; i < len; ++i) request.data[i] = data[i];
        if (nvrm_dpaux_transfer(&request)) return false;
        if (!write) for (unsigned i = 0; i < len; ++i) data[i] = request.data[i];
        return true;
    };

    unsigned char capability[2];
    unsigned char mode[2];
    if (!transfer(kEdpGeneralCap1, 2, false, capability) ||
        !transfer(kEdpDisplayCtl, 2, false, mode)) return -1;
    const auto caps = edpBacklightCaps(capability[0], capability[1]);
    if (!caps.auxSet || !(mode[0] & kEdpCtlBacklightEnable)) return -1;
    const unsigned currentMode = mode[1] & kEdpModeMask;
    const bool takeover = enabled == 2 && currentMode == kEdpModePwm;
    if (currentMode != kEdpModeDpcd && !takeover) return -1;

    unsigned char before[2];
    const unsigned len = caps.twoBytes ? 2 : 1;
    if (!transfer(kEdpBacklightMsb, len, false, before)) return -1;
    if (!brightness->set) {
        if (takeover) {
            // The PWM level is driven outside DPCD. Report a full-scale
            // starting target and leave PWM active until a set request.
            brightness->percent = 100;
            return 0;
        }
        const unsigned level = caps.twoBytes ? ((unsigned)before[0] << 8) | before[1] : before[0];
        const unsigned max = caps.twoBytes ? 65535 : 255;
        brightness->percent = (100 * level + max / 2) / max;
        return 0;
    }

    const unsigned percent = takeover && brightness->percent < 5 ? 5 : brightness->percent;
    const unsigned level = edpBacklightLevel(percent, caps.twoBytes);
    unsigned char after[2] = { (unsigned char)(caps.twoBytes ? level >> 8 : level), (unsigned char)level };
    if (transfer(kEdpBacklightMsb, len, true, after)) {
        if (!takeover) return 0;
        unsigned char dpcd = (mode[1] & ~kEdpModeMask) | kEdpModeDpcd;
        if (transfer(kEdpBacklightMode, 1, true, &dpcd)) return 0;
        // An unacknowledged write may still have switched modes. Keep the
        // safe level unless PWM has been successfully restored.
        if (!transfer(kEdpBacklightMode, 1, true, &mode[1])) {
            kprintf("NVRM-xnu: eDP backlight could not restore the PWM control mode\n");
            return -1;
        }
    }
    // An incomplete two-byte transaction can update only the MSB.
    if (!transfer(kEdpBacklightMsb, len, true, before))
        kprintf("NVRM-xnu: eDP brightness could not be restored after a failed AUX write\n");
    return -1;
}
