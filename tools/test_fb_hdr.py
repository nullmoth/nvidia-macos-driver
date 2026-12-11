#!/usr/bin/env python3
"""HDR10 and 30-bit scanout, end to end across NVRMFB and NVAccel, off unless nvfbhdr=1 / nvfb10bit=1.

Pixel conversions are tested in tools/test_iop_10bit.c; here: the display's HDR block is read from a real CTA-861 layout, the
scanout reply flag is the same bit on both sides, and the call sites are present: HDR timings advertised only for PQ
displays, an HDR10 timing is a different mode from the SDR timing of the same raster, a 30-bit surface for the mode set,
the infoframe/colorimetry on every config with the gamma ramp and color passthrough off, and the accelerator's converter
keyed on the reply flag. The control is the old driver: SDR only, an 8-bit surface, one copy loop.

NVKMS refuses a head's postcomp passthrough unless its layer's precomp passthrough is on too (and refuses both on every
display class but one), so asking for it made every HDR10 mode set fail. The passthrough arms must fail on that revision."""
import filecmp, pathlib, re, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
for need in ['r.supportedDynamicRangeModes |= kIORangeDynamicRangeHDR10', 'if (!grouped && hdrAllowed()) {',
             '(d.dynamicRange == kIODynamicRangeHDR10) == fHdrActive', 'NvKmsSurfaceMemoryFormatX2B10G10R10',
             'r->flags = (fScan30 ? NVRM_VRAM_SCANOUT_30BIT : 0u)', 'mode.hdrInfoFrame.eotf = NVKMS_INFOFRAME_EOTF_ST2084',
             'mode.colorimetry = NVKMS_OUTPUT_COLORIMETRY_BT2100', 'nvrmHeadOlut(&head, nullptr)',
             'head.flags.hdrInfoFrameChanged = NV_TRUE',
             # a BGRA flip never reaches a 30-bit head; only the opt-in l10r flip does, through canFlipL10r()
             'if (l10r ? !canFlipL10r() : (fScan30 || fScanWant30 || fScanConsole)) return false;',
             'PE_parse_boot_argn("nvfbhdr"', 'PE_parse_boot_argn("nvfb10bit"']:
    assert need in fb, 'missing in NVRMFB: ' + need
# the l10r scanout is the 30-bit SDR desktop only: never during HDR, a pending/console 30-bit switch or a rotated head
can = fb[fb.index('bool canFlipL10r() const'):]; can = can[:can.index('}')]
for need in ['fL10rFlipEnabled', 'fScan30', '!fScanWant30', '!fScanConsole', '!fHdrActive', '!fCurTransform', '!fHeadSlept']:
    assert need in can, 'canFlipL10r must require ' + need
assert 'PE_parse_boot_argn("nvfbl10rflip"' in fb and '(1ull << NvKmsSurfaceMemoryFormatA2R10G10B10)' in fb, 'l10r flip: opt-in and NVKMS support'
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
assert fblog_outside_members(fb.replace('void NVRMNVDAFramebuffer::wakeRetry()', 'static void wakeRetry()', 1)), 'the scan does not see FBLOG in a free function'
# the EDID may arrive after the first publish: the range is published again then, since the HDR offer needs fHdrCapable
take = fb[fb.index('void NVRMNVDAFramebuffer::takeEdid('):]
assert 'if (fTimingCapsPublished) publishTimingCaps();' in take[:take.index('\n}\n')], 'takeEdid must republish the timing range'
for need in ['q.flags & NVRM_VRAM_SCANOUT_30BIT', 'nv_iop_l10r_to_x2b10g10r10(sp[x])', 'nv_iop_bgra_to_x2b10g10r10(sp[x])']:
    assert need in acc, 'missing in NVAccel: ' + need
for a in ['NVRMFB', 'NVRM']:
    assert 'NVRM_VRAM_SCANOUT_30BIT 0x1u' in (root / f'kexts/{a}/nvrm_vram_abi.h').read_text(), a
assert filecmp.cmp(root / 'kexts/NVRMFB/nvrm_vram_abi.h', root / 'kexts/NVRM/nvrm_vram_abi.h', shallow=False)
fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include "nvrm-fb-safety.h"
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
    unsigned char e[256];
    edid(e, true);  assert(nvrmEdidHdrPq(e, 256));
    edid(e, false); assert(!nvrmEdidHdrPq(e, 256));                    // HDR block without PQ: no HDR10
    memset(e, 0, 256); assert(!nvrmEdidHdrPq(e, 256));                 // no extension
    edid(e, true); assert(!nvrmEdidHdrPq(e, 128) && !nvrmEdidHdrPq(nullptr, 256));
    edid(e, true); e[128 + 4 + 3 + 1] = 5;                                    // a different extended tag
    assert(!nvrmEdidHdrPq(e, 256));
    edid(e, true); e[126] = 0;
    assert(!nvrmEdidHdrPq(e, 256)); // Unadvertised extension is ignored.
    edid(e, true); e[130] -= 2;
    assert(!nvrmEdidHdrPq(e, 256)); // Malformed block is ignored.
    puts("PASS: valid CTA PQ metadata required");

}
'''
def code(source):
    """The source without its line comments, so that a comment cannot satisfy or trip an arm."""
    return re.sub(r'//[^\n]*', '', source)


def submit_config(source):
    start = source.index('NvBool NVRMNVDAFramebuffer::submitConfig(struct')
    return source[start:source.index('\n}\n', start)]


def passthrough_arms(source):
    body = code(submit_config(source))
    # everything NVKMS validates is set by the HDR branch; what it does not set stays zero from the caller's nvu_zero
    return {'the HDR config leaves color passthrough off': not re.search(r'ColorPassthrough\s*=\s*(NV_TRUE|true|1|hdr)\b', body),
            'the mode set marks no passthrough change': 'ColorPassthroughChanged' not in body}


for name, ok in passthrough_arms(fb).items():
    assert ok, name
assert not re.search(r'p(re|ost)compColorPassthrough', code(fb)), 'passthrough is set outside submitConfig'

# Negative control: the newest revision that still asked for passthrough must fail both arms.
REL = 'kexts/NVRMFB/fb/nvrm-fb.cpp'
log = subprocess.run(['git', '-C', str(root), 'log', '--format=%H', '-S', 'mode.postcompColorPassthrough = NV_TRUE', '--', REL],
                     capture_output=True, text=True, check=True).stdout.split()
assert log, 'no earlier revision of the passthrough line: the negative control needs a full-history clone'
for rev in (log[0], log[0] + '^'):
    old = subprocess.run(['git', '-C', str(root), 'show', f'{rev}:{REL}'], capture_output=True, text=True).stdout
    if 'mode.postcompColorPassthrough = NV_TRUE' in old:
        break
else:
    raise AssertionError('the negative control found no revision with the passthrough line')
assert not any(passthrough_arms(old).values()), 'the old driver passed a passthrough arm'
print('PASS: HDR10 config does not ask for color passthrough (the old driver does)')

with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d/'t.cpp').write_text(fixture)
    subprocess.run(['clang++','-std=c++17','-Wall','-Werror',f'-I{root}/kexts/NVRMFB/fb',str(d/'t.cpp'),'-o',str(d/'t')],check=True)
    subprocess.run([str(d/'t')],check=True)
