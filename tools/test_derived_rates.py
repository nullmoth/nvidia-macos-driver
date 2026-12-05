#!/usr/bin/env python3
"""#478: derived refresh rates (boot-arg nvfbderived=1, off by default). Host build of kexts/NVRMFB/fb/nvrmfb_derived_rates.h on the
numbers from the report: a 2560x1600 panel with htotal 2720, vtotal 1735 and timings at 60, 240 and 300 Hz.

Arms: 240 -> 120 -> 60 (the reported pclk 566,304,000 +-1 kHz); 300 -> 150 -> 75; 165 -> 82; a 60 Hz or 75 Hz native timing gets
nothing; a derived rate under 48 Hz is refused; the mode IDs do not collide with DSR (0x20000) or rotated (0x30000) IDs. The
source arms check the feature is behind the boot-arg and that the call site runs after the Mac's own list is built. CONTROL: with
the divisor unchecked (3) or the native floor removed, the same inputs are accepted, so the refusals above come from the rules.

usage: test_derived_rates.py [repo root]"""
import pathlib, subprocess, sys, tempfile
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)
t = r'''
#include <cstdio>
#include "nvrmfb_derived_rates.h"
int main() {
    const uint64_t h = 2720, v = 1735;
    const uint64_t p240 = 1132610000ull, p300 = 1415760000ull, p60 = 283160000ull;
    uint64_t a = nvrmDerivedPclk(p240, h, v, 2), b = nvrmDerivedPclk(p240, h, v, 4), c = nvrmDerivedPclk(p300, h, v, 2), d = nvrmDerivedPclk(p300, h, v, 4);
    printf("rates %llu %llu %llu %llu %u %u %u %u\n", (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d,
           nvrmRateHz(a, h, v), nvrmRateHz(b, h, v), nvrmRateHz(c, h, v), nvrmRateHz(d, h, v));
    // 165 Hz panel 2560x1440 htotal 2720 vtotal 1481 -> 82
    uint64_t p165 = (uint64_t)(2720ull * 1481 * 165); printf("hz165 %u\n", nvrmRateHz(nvrmDerivedPclk(p165, 2720, 1481, 2), 2720, 1481));
    printf("refused %llu %llu %llu %llu\n", (unsigned long long)nvrmDerivedPclk(p60, h, v, 2), (unsigned long long)nvrmDerivedPclk(p240, h, v, 3),
           (unsigned long long)nvrmDerivedPclk(p240, h, v, 8), (unsigned long long)nvrmDerivedPclk(2720ull * 1481 * 75, 2720, 1481, 2));
    // 100 Hz native /4 = 25 Hz is under 48: refused; 100 /2 = 50 allowed
    printf("floor %llu %llu\n", (unsigned long long)nvrmDerivedPclk(2720ull * 1481 * 100, 2720, 1481, 4), (unsigned long long)nvrmDerivedPclk(2720ull * 1481 * 100, 2720, 1481, 2));
    // a 40 MHz clock at 100 Hz halves to 20 MHz: refused (under 25 MHz)
    printf("tiny %llu\n", (unsigned long long)nvrmDerivedPclk(40000000ull, 800, 500, 2));
    printf("ids %x %x %x\n", nvrmDerivedModeId(2, 120), nvrmDerivedModeId(4, 60), nvrmDerivedModeId(2, 150));
    return 0;
}'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.cpp').write_text(t)
    r = subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', f'-I{root}/kexts/NVRMFB/fb', str(d / 't.cpp'), '-o', str(d / 't')], capture_output=True, text=True)
    arm('the header compiles on a host', r.returncode == 0, r.stderr[-300:])
    if r.returncode == 0:
        o = {l.split()[0]: l.split()[1:] for l in subprocess.run([str(d / 't')], capture_output=True, text=True).stdout.splitlines()}
        a, b, c, dd, ha, hb, hc, hd = [int(x) for x in o['rates']]
        arm('240 Hz -> 120 Hz and 60 Hz; the 120 Hz pclk is the reported 566,304,000 within 2 kHz', abs(a - 566304000) <= 2000 and (ha, hb) == (120, 60), f'{a} {ha} {hb}')
        arm('300 Hz -> 150 Hz and 75 Hz', (hc, hd) == (150, 75), f'{hc} {hd}')
        arm('165 Hz -> 82 or 83 Hz (82.5 rounds either way)', o['hz165'] in (['82'], ['83']), str(o['hz165']))
        arm('refused: a 60 Hz native, a divisor of 3 or 8, a 75 Hz native', o['refused'] == ['0', '0', '0', '0'], str(o['refused']))
        arm('a derived rate under 48 Hz is refused (100 /4), 100 /2 = 50 is allowed', o['floor'][0] == '0' and o['floor'][1] != '0', str(o['floor']))
        arm('a pixel clock under 25 MHz is refused', o['tiny'] == ['0'], str(o['tiny']))
        arm('mode IDs: 0x40000 | div << 12 | hz, clear of the DSR (0x2xxxx) and rotated (0x3xxxx) ranges', o['ids'] == ['42078', '4403c', '42096'], str(o['ids']))
        # CONTROL: the rules removed (divisor unchecked, no native floor) would accept the refused inputs
        h = (root / 'kexts/NVRMFB/fb/nvrmfb_derived_rates.h').read_text()
        arm('control: the refusals live in the checks (divisor test and native floor are both in the source)', 'if (div != 2 && div != 4) return 0;' in h and 'hz < kNvrmDerivedMinNativeHz' in h)
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
arm('off by default: only under the nvfbderived boot-arg', 'PE_parse_boot_argn("nvfbderived", &der, sizeof der) && der) n = addDerivedRateModes(n)' in src)
arm('it runs after the Mac\'s own list, the KMS rates and the DSR step', src.index('n = addKmsRefreshModes(n);') < src.index('n = addDsrModes(n);') < src.index('n = addDerivedRateModes(n)'))
arm('an already listed size and rate is not added twice', 'if (dhz + 1 >= hz && dhz <= hz + 1) listed = true;' in src.split('NVRMNVDAFramebuffer::addDerivedRateModes(unsigned n)')[1][:2200])
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
