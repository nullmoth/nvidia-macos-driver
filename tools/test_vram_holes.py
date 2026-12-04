#!/usr/bin/env python3
"""A refused surface grant on a small BAR1 says whether the window is full or fragmented (#399: 7.6 and 7.9 MB grants
refused at 194-242 MB of a 243 MB budget). The hole table is compiled out of nvrm-vram-holes.h and run on the
layouts from that report; the wiring in nvrm-fb.cpp is checked in its text.

usage: test_vram_holes.py [repo root]"""
import pathlib, shutil, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fbdir = root / 'kexts/NVRMFB/fb'
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += 0 if ok else 1


hdr = fbdir / 'nvrm-vram-holes.h'
src = (fbdir / 'nvrm-fb.cpp').read_text()
check('the hole table header exists', hdr.exists())
check('every recorded grant and release goes through the table',
      'nvrmHolesAdd(&gVramHoles' in src and 'nvrmHolesRemove(&gVramHoles' in src)
check('a mapMemory failure reports the largest hole and says fragmented or not',
      'largest free hole' in src and 'FRAGMENTED' in src)

cc = shutil.which('clang') or shutil.which('cc')
if hdr.exists() and cc:
    harness = r'''
#include <stdio.h>
#include "nvrm-vram-holes.h"
#define MB (1ULL << 20)
int main(void) {
    struct NvrmHoleTable t = {0};
    printf("empty %llu\n", nvrmHolesLargest(&t, 256 * MB) / MB);
    /* 8 MB blocks every 16 MB across 256 MB: 128 MB in use, no hole above 8 MB */
    for (int i = 0; i < 16; i++) nvrmHolesAdd(&t, (unsigned long long)i * 16 * MB, 8 * MB);
    printf("comb %llu\n", nvrmHolesLargest(&t, 256 * MB) / MB);
    for (int i = 0; i < 16; i += 2) nvrmHolesRemove(&t, (unsigned long long)i * 16 * MB, 8 * MB);
    printf("half %llu %d\n", nvrmHolesLargest(&t, 256 * MB) / MB, t.n);
    struct NvrmHoleTable u = {0};   /* a block against the end of the window leaves the front */
    nvrmHolesAdd(&u, 200 * MB, 56 * MB);
    printf("tail %llu\n", nvrmHolesLargest(&u, 256 * MB) / MB);
    nvrmHolesAdd(&u, 100 * MB, 10 * MB);   /* out of order insert */
    printf("two %llu\n", nvrmHolesLargest(&u, 256 * MB) / MB);
    return 0; }
'''
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 'h.c').write_text(harness)
        r = subprocess.run([cc, '-I', str(fbdir), '-o', str(d / 'h'), str(d / 'h.c')], capture_output=True, text=True)
        check('the table compiles on its own', r.returncode == 0, r.stderr.strip()[-300:])
        if r.returncode == 0:
            got = dict(l.split(' ', 1) for l in subprocess.run([str(d / 'h')], capture_output=True, text=True).stdout.splitlines())
            check('an empty window is one hole of the whole window', got.get('empty') == '256', str(got.get('empty')))
            check('8 MB blocks every 16 MB leave no hole above 8 MB although half the window is free',
                  got.get('comb') == '8', str(got.get('comb')))
            check('after freeing every other block the largest hole is 24 MB (a freed block plus the gaps beside it)',
                  got.get('half', '').startswith('24 8'), str(got.get('half')))
            check('a block at the end leaves the front of the window', got.get('tail') == '200', str(got.get('tail')))
            check('inserts out of address order are handled', got.get('two') == '100', str(got.get('two')))
else:
    check('a C compiler is available for the table', False, 'no clang or cc')
print('FAILED' if fails else 'all ok')
sys.exit(1 if fails else 0)
