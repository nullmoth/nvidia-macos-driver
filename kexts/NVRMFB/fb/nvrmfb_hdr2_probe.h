// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Run only on a rejected non-committing HDR test. cfg and scratch are private
// allocations of switchMode and are about to be discarded. Do not resubmit
// via submitConfig: it would overwrite the SDR variants with HDR parameters.
// Bits 8..11 = attempted, 0..3 = accepted. A, B, C, E. D is the original test.
template<class Kms, class Device, class Config, class Reply, class Surface>
static unsigned nvrmHdr2Probes(bool eligible, Kms *kms, Device dev, Config *cfg,
                              Reply *scratch, unsigned head, Surface *s8)
{
    if (!eligible || head >= sizeof cfg->headRequestedConfig / sizeof cfg->headRequestedConfig[0]) return 0;
    auto &hr = cfg->headRequestedConfig[head];
    auto &mc = hr.modeSetConfig;
    auto &surface = hr.layerRequestedConfig[NVKMS_KAPI_LAYER_PRIMARY_IDX].config.surface;
    if (!mc.bActive || mc.numDisplays != 1 || !mc.hdrInfoFrame.enabled || !surface) return 0;
    const auto hdr = mc.hdrInfoFrame;
    const auto color = mc.colorimetry;
    const auto pass = mc.postcompColorPassthrough;
    const auto bpc = mc.colorBpc;
    auto *s30 = surface;
    unsigned result = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 0 && !s8) continue;
        surface = i == 0 ? s8 : s30;
        mc.colorBpc = i == 0 ? 8 : i == 2 ? 10 : 0;
        mc.hdrInfoFrame = hdr;
        mc.colorimetry = color;
        mc.postcompColorPassthrough = pass;
        if (i != 3) {
            mc.hdrInfoFrame.enabled = NV_FALSE;
            mc.colorimetry = NVKMS_OUTPUT_COLORIMETRY_DEFAULT;
            mc.postcompColorPassthrough = NV_FALSE;
        }
        __builtin_memset(scratch, 0, sizeof *scratch);
        result |= 1u << (i + 8);
        if (kms->applyModeSetConfig(dev, cfg, scratch, NV_FALSE)) result |= 1u << i;
    }
    surface = s30;
    mc.colorBpc = bpc;
    mc.colorimetry = color;
    mc.hdrInfoFrame = hdr;
    mc.postcompColorPassthrough = pass;
    return result;
}
