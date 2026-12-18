/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// NVIDIA's open-gpu-kernel-modules headers (third-party) carry their own integer-conversion warnings under the kernel
// compiler's defaults; the exception is scoped to these includes and our code below stays checked.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-conversion"
#pragma clang diagnostic ignored "-Wimplicit-int-conversion"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#include "nvkms-kapi-internal.h"
#pragma clang diagnostic pop

unsigned int nvrm_kapi_mem_handle(const void *mem)
{
    const struct NvKmsKapiMemory *m = (const struct NvKmsKapiMemory *)mem;
    return m ? (unsigned int)m->hRmHandle : 0u;
}

int nvrm_kapi_dev_handles(const void *dev, unsigned int *hClient,
                          unsigned int *hDevice, unsigned int *hSubDevice)
{
    const struct NvKmsKapiDevice *d = (const struct NvKmsKapiDevice *)dev;
    if (!d) return 0;
    if (hClient)    *hClient    = (unsigned int)d->hRmClient;
    if (hDevice)    *hDevice    = (unsigned int)d->hRmDevice;
    if (hSubDevice) *hSubDevice = (unsigned int)d->hRmSubDevice;
    return 1;
}

unsigned int nvrm_kapi_link_bpc(const void *dev, unsigned int display, unsigned int head)
{
    const struct NvKmsKapiDevice *d = (const struct NvKmsKapiDevice *)dev;
    struct NvKmsGetDpyAttributeParams a = {0};
    unsigned int depth = 0;
    if (!d || !d->pKmsOpen || !d->hKmsDevice || head >= NVKMS_KAPI_MAX_HEADS)
        return 0;
    a.request.deviceHandle = d->hKmsDevice;
    a.request.dispHandle = d->hKmsDisp;
    a.request.dpyId = nvNvU32ToDpyId(display);
    for (unsigned i = 0; i < 3; ++i) {
        a.request.attribute = i == 1 ? NV_KMS_DPY_ATTRIBUTE_CURRENT_COLOR_BPC
                                     : NV_KMS_DPY_ATTRIBUTE_HEAD;
        a.reply.value = -1;
        if (!nvkms_ioctl_from_kapi_try_pmlock(d->pKmsOpen, NVKMS_IOCTL_GET_DPY_ATTRIBUTE,
                                              &a, sizeof(a)))
            return 0;
        if (i != 1) {
            if (a.reply.value != head) return 0;
        } else {
            if (a.reply.value != 6 && a.reply.value != 8 &&
                a.reply.value != 10 && a.reply.value != 12) return 0;
            depth = (unsigned int)a.reply.value;
        }
    }
    return depth;
}
