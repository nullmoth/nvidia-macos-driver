#!/usr/bin/env python3
"""nvfbhz=N picks the highest validated refresh rate at most N Hz on the preferred raster (issue #93: a 4K monitor
started at its EDID-preferred 95 Hz and its 160 Hz mode was reachable only after a run-time change).

The rule is compiled from kexts/NVRMFB/fb/nvrmfb_start_rate.h and run on the report's numbers. The control is the
previous behaviour (no argument): the preferred rate, which is NOT 160. The kext's use of the rule is checked in the source.

usage: test_start_rate.py [repo root]"""
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += 0 if ok else 1


hdr = root / 'kexts/NVRMFB/fb/nvrmfb_start_rate.h'
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
check('the rule has its own header', hdr.exists())
check('the kext includes it and calls it', '#include "nvrmfb_start_rate.h"' in src and 'nvrmfb_start_rate(rates, 256, prefHz, wantHz)' in src)
check('the argument is read only when asked for', 'PE_parse_boot_argn("nvfbhz", &wantHz, sizeof wantHz) && wantHz >= 24' in src)

prog = r'''
#include <stdio.h>
#include "nvrmfb_start_rate.h"
int main(void) {
    const unsigned r[] = { 60, 95, 100, 120, 144, 160, 0, 240 };   /* the report's monitor, plus a rate above the ask */
    const unsigned n = sizeof r / sizeof r[0];
    printf("%u %u %u %u %u %u\n",
        nvrmfb_start_rate(r, n, 95, 160),   /* the report: 160 */
        nvrmfb_start_rate(r, n, 95, 0),     /* no argument: the preferred rate */
        nvrmfb_start_rate(r, n, 95, 23),    /* not a refresh rate: the preferred rate */
        nvrmfb_start_rate(r, n, 95, 100),   /* 100 */
        nvrmfb_start_rate(r, n, 144, 90),   /* nothing at or below 90 except 60 */
        nvrmfb_start_rate(r, 0, 95, 160));  /* no validated rates: the preferred rate */
    return 0;
}
'''
d = pathlib.Path(tempfile.mkdtemp())
(d / 't.c').write_text(prog)
cc = subprocess.run(['clang', '-I', str(hdr.parent), '-o', str(d / 't'), str(d / 't.c')], capture_output=True, text=True)
check('the rule compiles', cc.returncode == 0, cc.stderr.strip()[:200])
if cc.returncode == 0:
    out = subprocess.run([str(d / 't')], capture_output=True, text=True).stdout.split()
    check('nvfbhz=160 starts the 95 Hz monitor at 160 Hz', out[0] == '160', out[0])
    check('control: no argument keeps the EDID-preferred 95 Hz (not 160)', out[1] == '95' and out[1] != '160', out[1])
    check('an ask below 24 Hz is ignored', out[2] == '95', out[2])
    check('nvfbhz=100 picks 100', out[3] == '100', out[3])
    check('the highest rate at or below the ask wins over the preferred one', out[4] == '60', out[4])
    check('no validated rates keeps the preferred rate', out[5] == '95', out[5])
sys.exit(1 if fails else 0)
