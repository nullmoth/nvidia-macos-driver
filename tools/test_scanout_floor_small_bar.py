#!/usr/bin/env python3
"""A small BAR1 does not give every head a 4K scanout floor (#602, #364, #462, #489).

The reserve header and nvrmSurfaceBudget are compiled out of the kext sources and run on the numbers from the reports.
#602: RTX 3060 Ti, 256 MB BAR1, 3 heads. The 4K floor made 3 x 33,488,896 = 100,466,688 bytes of scanout and cursor
(the logged debug.nvrmfb_vram_display_bytes) and a surface budget of 151,191,552 (the logged budget). #489: 64 MB BAR1.

usage: test_scanout_floor_small_bar.py [repo root]"""
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
hdr = root / 'kexts/NVRMFB/fb/nvrmfb_scanout_reserve.h'
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


check('the start-up reservation passes the BAR1 length', 'nvrmfb_scanout_reserve_for(fAllocSize, fSize, pitchAlign, fBarLen, gNDpy > 0 ? (unsigned)gNDpy : 1u)' in src)
a = src.index('static inline uint64_t nvrmVramBudget(uint64_t barLen)')
body = src[a:src.index('\n}\n', src.index('static inline uint64_t nvrmSurfaceBudget')) + 3]
prog = ('#include <stdio.h>\n#include <stdlib.h>\ntypedef unsigned long long uint64_t; typedef long long SInt64;\n'
        '#define NVRM_VRAM_BAR1_BUDGET (192ull * 1024ull * 1024ull)\n#include "%s"\n' % hdr + body + r'''
int main(int c, char **v) {
    (void)gVramDisplayBytes;
    unsigned long long bar = strtoull(v[1], 0, 0); int heads = atoi(v[2]); unsigned mode_w = atoi(v[3]), mode_h = atoi(v[4]);
    const unsigned long long cursor = 256ull * 256 * 4;
    unsigned long long modes = nvrmfb_scanout_bytes(mode_w, mode_h, 256), boot = nvrmfb_scanout_bytes(1920, 1080, 256);
    unsigned long long per = nvrmfb_scanout_reserve_for(modes, boot, 256, bar, heads) + cursor;
    unsigned long long old = nvrmfb_scanout_reserve(modes, boot, 256) + cursor;
    printf("%llu %llu %llu %llu %d %d\n", per * heads, nvrmSurfaceBudget(bar, (SInt64)(per * heads)),
           old * heads, nvrmSurfaceBudget(bar, (SInt64)(old * heads)), nvrmfb_scanout_fits(3440, 1440, 256, per - cursor),
           nvrmfb_scanout_fits(3840, 2160, 256, per - cursor));
    return 0; }
''')
MB = 1 << 20
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.c').write_text(prog)
    r = subprocess.run(['clang', '-Wall', '-Werror', '-Wno-unused-function', '-o', str(d / 't'), str(d / 't.c')], capture_output=True, text=True)
    check('compiles out of the kext sources', r.returncode == 0, r.stderr[-300:])
    if r.returncode == 0:
        def run(bar, heads, w=1920, h=1080):
            return [int(x) for x in subprocess.run([str(d / 't'), str(bar), str(heads), str(w), str(h)], capture_output=True, text=True).stdout.split()]
        new_d, new_b, old_d, old_b, fits, fits4k = run(256 * MB, 3)
        check('control: the 4K floor reproduces #602 (display 100,466,688, budget 151,191,552)', (old_d, old_b) == (100466688, 151191552), f'{old_d} {old_b}')
        check('#602: three heads on 256 MB now hold under 64 MB of scanout', new_d < 64 * MB, str(new_d))
        check('#602: the surface budget grows by more than 35 MB', new_b - old_b > 35 * MB, f'{old_b} -> {new_b}')
        check('#602: budget + display + 16 MB margin stay inside the aperture', new_b + new_d + 16 * MB <= 256 * MB)
        check('#602: the reserve still holds a 3440x1440 late monitor', fits == 1)
        # Issue #792: a single head on a small BAR1 (128-512 MB) sizes its reservation from its own mode list/boot raster
        # instead of the 4K floor, so a 256 MB BAR1 is not charged ~33 MB before any surface is granted.
        new_d, new_b, old_d, old_b, fits, fits4k = run(256 * MB, 1)
        check('control: the old rule charged one 1920x1080 head on 256 MB the 4K floor (33,488,896 bytes)', old_d == 33488896, str(old_d))
        check('#792: one 1080p head on 256 MB now reserves only its boot/mode raster', new_d == 8585216 and new_d < old_d, f'{old_d} -> {new_d}')
        check('#792: the surface budget on 256 MB single-head grows by about 24 MB', new_b - old_b == 24903680 and new_b >= 231 * MB, f'{old_b} -> {new_b}')
        new_d, new_b, old_d, old_b, fits, fits4k = run(256 * MB, 1, 3840, 2160)
        check('a 4K mode list on one 256 MB head still reserves the 4K size', new_d == old_d and fits4k == 1, str(new_d))
        check('control: three heads on 256 MB do not hold 4K each (that is the #602 case)', run(256 * MB, 3)[5] == 0)
        check('two heads on 256 MB still fit 4K each inside a quarter of the window', run(256 * MB, 2)[5] == 1 and run(256 * MB, 2)[0] <= 64 * MB)
        new_d, new_b, old_d, old_b, fits, fits4k = run(128 * MB, 1)
        check('#792: one head on 128 MB also sizes from its mode list, not the 4K floor', new_d == 8585216 and new_d < old_d and fits4k == 0, f'{old_d} -> {new_d}')
        new_d, new_b, old_d, old_b, fits, fits4k = run(512 * MB, 1)
        check('one head on 512 MB keeps the 4K floor (outside the small-window rule)', new_d == old_d and fits4k == 1, str(new_d))
        check('one head on 64 MB cannot hold 4K and reserves 1920x1200 (#489)', run(64 * MB, 1)[5] == 0 and run(64 * MB, 1)[0] < 16 * MB)
        check('four heads on 512 MB still hold 4K each (4 x 33.5 MB is under a quarter)', run(512 * MB, 4)[5] == 1)
        check('five heads on 512 MB drop to 3440x1440 each, inside a quarter of the window', run(512 * MB, 5)[5] == 0 and run(512 * MB, 5)[4] == 1 and run(512 * MB, 5)[0] <= 128 * MB)
        new_d, new_b, old_d, old_b, fits, fits4k = run(64 * MB, 1)
        check('control #489: the 4K floor left a 64 MB window 16,842,752 bytes of budget', old_b == 16842752, str(old_b))
        check('#489: 64 MB BAR1 budget at least doubles', new_b >= 2 * old_b, f'{old_b} -> {new_b}')
        check('#489: it holds a 1920x1200 desktop', run(64 * MB, 1)[0] >= 9240576 + 262144)
        new_d, new_b, old_d, old_b, fits, fits4k = run(256 * MB, 1, 5120, 2880)
        check('a head whose mode list asks for more than the floor still reserves it', new_d == old_d and new_d > 56 * MB, str(new_d))
        new_d, new_b, old_d, old_b, fits, fits4k = run(8 * 1024 * MB, 3)
        check('a resizable BAR (8 GB) keeps the 4K floor', new_d == old_d)
        new_d, new_b, old_d, old_b, fits, fits4k = run(0, 3)
        check('an unknown window keeps the 4K floor', new_d == old_d)
print('FAILED' if fails else 'PASS')
sys.exit(1 if fails else 0)
