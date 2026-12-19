#!/usr/bin/env python3
"""HDR10 and 30-bit scanout, end to end across NVRMFB and NVAccel, off unless nvfbhdr=1 / nvfb10bit=1.

Pixel conversions are tested in tools/test_iop_10bit.c; here: the display's HDR block is read from a real CTA-861 layout, the
scanout reply flag is the same bit on both sides, and the call sites are present: HDR timings advertised only for PQ
displays, an HDR10 timing is a different mode from the SDR timing of the same raster, a 30-bit surface for the mode set,
HDR metadata on every config with passthrough and the gamma ramp off, and the accelerator's converter keyed on
the reply flag. The control is the old driver: SDR only, an 8-bit surface, one copy loop."""
import filecmp, pathlib, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
for need in ['r.supportedDynamicRangeModes |= kIORangeDynamicRangeHDR10', 'if (gHdrOn && fHdrCapable) {',
             '(d.dynamicRange == kIODynamicRangeHDR10) == fHdrActive', 'NvKmsSurfaceMemoryFormatX2B10G10R10',
             'r->flags = fScan30 ? NVRM_VRAM_SCANOUT_30BIT : 0;', 'mc.hdrInfoFrame.eotf = NVKMS_INFOFRAME_EOTF_ST2084',
             'mc.colorimetry = NVKMS_OUTPUT_COLORIMETRY_BT2100', 'mc.olut.enabled = NV_FALSE',
             'attribute == kIOFBHDRMetaDataAttribute', 'PE_parse_boot_argn("nvfbhdr"', 'PE_parse_boot_argn("nvfb10bit"']:
    assert need in fb, 'missing in NVRMFB: ' + need
# NVKMS rejects postcomp bypass without main-layer precomp bypass, even on a passthrough-capable head.
submit = fb.split('NvBool NVRMNVDAFramebuffer::submitConfig(', 1)[1].split('\n}', 1)[0]
hdr = submit.split('if (fHdrActive) {', 1)[1].split('if (full)', 1)[0]
assert 'mc.postcompColorPassthrough = NV_FALSE;' in hdr, 'HDR10 must keep normal composition on the primary layer'
assert 'vh->flags.postcompColorPassthroughChanged = NV_TRUE;' in submit, 'full mode sets must update passthrough'
assert 'nvrmOffer10Bpc(gTenBit, gHdrOn, fHdrCapable) ? kIORangeBitsPerColorComponent10' in fb, 'the timing range must offer 10 bpc when the mode set can scan it (#30)'
assert 'supportedBitsPerColorComponent = kIORangeBitsPerColorComponent8;' not in fb, 'the unconditional 8 bpc range is back'


def boot_args_before_timing_caps(src):
    """The boot-args that gate the 10 bpc offer must be read before kapiInit, which publishes the timing range (#30)."""
    start = src.index('bool NVRMNVDAFramebuffer::start(IOService *provider)')
    call = src.index('parseBootArgs();', start)
    init = src.index('bool kapiOk = kapiInit();', start)
    func = src.index('void NVRMNVDAFramebuffer::parseBootArgs()')
    body = src[func:src.index('\n}\n', func)]
    return (call < init and 'PE_parse_boot_argn("nvfbhdr"' in body and 'PE_parse_boot_argn("nvfb10bit"' in body
            and src.count('gTenBit = PE_parse_boot_argn') == 1 and src.count('gHdrOn = PE_parse_boot_argn') == 1)

assert boot_args_before_timing_caps(fb), 'nvfbhdr / nvfb10bit must be read before kapiInit publishes the timing range (#30)'
# negative control: the old order (read after kapiInit) must be caught
old_order = fb.replace('    parseBootArgs();\n    IORecursiveLockLock(sl); bool kapiOk', '    IORecursiveLockLock(sl); bool kapiOk', 1) \
              .replace('    publishDdcBus();   ', '    parseBootArgs();\n    publishDdcBus();   ', 1)
assert old_order != fb and not boot_args_before_timing_caps(old_order), 'the check does not catch the old order'
def fblog_outside_members(text):
    """(line, function header) of every FBLOG / FBLOGV written in a top-level function that is not a member of
    NVRMNVDAFramebuffer. FBLOG expands to a call of the static member trace(), so one outside a member does not compile (it
    did once: the boot-arg block was moved into a free function and the kext build failed on the mini, 12-02)."""
    import re
    out, depth, hdr, cur_ok, cur_name, k, n = [], 0, '', True, '', 0, len(text)
    while k < n:
        c = text[k]
        if text.startswith('//', k):
            e = text.find('\n', k); k = n if e < 0 else e; continue
        if text.startswith('/*', k):
            e = text.find('*/', k + 2); k = n if e < 0 else e + 2; continue
        if c in '"\'':
            q = c; k += 1
            while k < n and text[k] != q: k += 2 if text[k] == '\\' else 1
            k += 1; hdr += q + q; continue
        if c == '{':
            if depth == 0:
                h = ' '.join(hdr.split()); cur_name = h[-120:]
                cur_ok = (bool(re.search(r'\b(class|struct|namespace|enum|union)\b', h)) or 'NVRMNVDAFramebuffer::' in h
                          or h.startswith('extern') or '=' in h.split('(')[0] or h.endswith('=') or '[]' in h)
            depth += 1; hdr = ''
        elif c == '}':
            depth -= 1
            if depth == 0: hdr = ''
        elif c == ';' and depth == 0: hdr = ''
        elif depth == 0: hdr += c
        if depth > 0 and not cur_ok and (text.startswith('FBLOG(', k) or text.startswith('FBLOGV(', k)) and not (text[k - 1].isalnum() or text[k - 1] == '_'):
            out.append((text.count('\n', 0, k) + 1, cur_name))
        k += 1
    return out

assert not fblog_outside_members(fb), 'FBLOG outside a member of NVRMNVDAFramebuffer (it calls trace()): %s' % fblog_outside_members(fb)
# negative control: the free-function form that broke the build must be caught
assert fblog_outside_members(fb.replace('void NVRMNVDAFramebuffer::parseBootArgs()', 'static void parseBootArgs()', 1)), 'the scan does not see FBLOG in a free function'
# the EDID may arrive after the first publish: the range is published again then, since the HDR offer needs fHdrCapable
take = fb[fb.index('void NVRMNVDAFramebuffer::takeEdid('):]
assert 'if (fTimingCapsPublished) publishTimingCaps();' in take[:take.index('\n}\n')], 'takeEdid must republish the timing range'
for need in ['q.flags & NVRM_VRAM_SCANOUT_30BIT', 'nv_iop_convert_row(dp, sp, w, srcFmt, dst30)', 'fmt != NV_IOP_FMT_RGHA']:
    assert need in acc, 'missing in NVAccel: ' + need
for a in ['NVRMFB', 'NVRM', 'NMIntelFB']:
    assert 'NVRM_VRAM_SCANOUT_30BIT 0x1u' in (root / f'kexts/{a}/nvrm_vram_abi.h').read_text(), a
assert filecmp.cmp(root / 'kexts/NVRMFB/nvrm_vram_abi.h', root / 'kexts/NVRM/nvrm_vram_abi.h', shallow=False)
fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nvrm-fb-safety.h"
static void bpc() {
    assert(!nvrmOffer10Bpc(false, false, false)); assert(!nvrmOffer10Bpc(false, false, true)); assert(!nvrmOffer10Bpc(false, true, false));
    assert(nvrmOffer10Bpc(false, true, true)); assert(nvrmOffer10Bpc(true, false, false)); assert(nvrmOffer10Bpc(true, true, true));
}
// EDID with a CTA-861 extension carrying: a video data block, then the HDR static metadata block
static void edid(unsigned char *e, bool pq) {
    memset(e, 0, 256); e[126] = 1;
    unsigned char *x = e + 128; x[0] = 0x02; x[1] = 3;
    unsigned i = 4;
    x[i++] = (2 << 5) | 2; x[i++] = 0x10; x[i++] = 0x1f;                    // video data block, 2 bytes
    x[i++] = (7 << 5) | 6; x[i++] = 6; x[i++] = pq ? 0x05 : 0x01; x[i++] = 0x01; x[i++] = 0x6b; x[i++] = 0x5b; x[i++] = 0x20;
    x[2] = i;                                                                // where the detailed timings start
}
int main() {
    bpc();
    unsigned char e[256]; unsigned code = 0;
    edid(e, true);  assert(nvrmEdidHdrPq(e, 256, &code) && code == 0x6b);
    edid(e, false); assert(!nvrmEdidHdrPq(e, 256, &code));                    // HDR block without PQ: no HDR10
    memset(e, 0, 256); assert(!nvrmEdidHdrPq(e, 256, &code));                 // no extension
    edid(e, true); assert(!nvrmEdidHdrPq(e, 128, &code) && !nvrmEdidHdrPq(nullptr, 256, &code));
    edid(e, true); e[128 + 4 + 3 + 1] = 5;                                    // a different extended tag
    assert(!nvrmEdidHdrPq(e, 256, &code));
    assert(nvrmHdrLuminanceFromCode(0) == 0 && nvrmHdrLuminanceFromCode(32) == 100 && nvrmHdrLuminanceFromCode(64) == 200);
    assert(nvrmHdrLuminanceFromCode(0x6b) > 500 && nvrmHdrLuminanceFromCode(0x6b) < 1000);                   // 0x6b = 107: about 50 * 2^(107/32)
    assert(nvrmHdrLuminanceFromCode(255) > 12000 && nvrmHdrLuminanceFromCode(255) < 13000);   // 50 * 2^(255/32)
    puts("PASS: HDR block parsed from a CTA-861 extension, PQ required, luminance code decoded");
}
'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d/'t.cpp').write_text(fixture)
    subprocess.run(['clang++','-std=c++17','-Wall','-Werror',f'-I{root}/kexts/NVRMFB/fb',str(d/'t.cpp'),'-o',str(d/'t')],check=True)
    subprocess.run([str(d/'t')],check=True)
