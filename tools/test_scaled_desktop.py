#!/usr/bin/env python3
"""A panel the firmware lit below native still offers HiDPI desktops larger than the raster (#535).

Report: LG 32UL950-W (3840x2160) on an RTX 5080. Alone, the GOP lights it at 1024x768 and every desktop above the 3840x2160
raster (5120x2880, 6720x3780) was refused; with a second display connected the GOP lights it at 4K and they were offered.
The rule is compiled from kexts/NVRMFB/fb/nvrmfb_scaled_desktop.h and run; the kext's use of it is checked in the source.

usage: test_scaled_desktop.py [repo root]"""
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
hdr = root / 'kexts/NVRMFB/fb/nvrmfb_scaled_desktop.h'
check('validateDetailedTiming uses the rule with the panel raster',
      'nvrmfb_scaled_desktop_raster_ok(d->horizontalActive, d->verticalActive, fBootW, fBootH, fPanelW, fPanelH)' in src)
check('the panel raster is recorded where the scanout ceilings are', 'fPanelW = mw; fPanelH = mh;' in src)
check('the old boot-raster-only comparison is gone',
      '(d->horizontalActive != fBootW || d->verticalActive != fBootH))\n            why = "desktop larger' not in src)
prog = ('#include <stdio.h>\n#include "%s"\nint main(void) {\n'
        '  printf("%%d %%d %%d %%d %%d %%d\\n",\n'
        '    nvrmfb_scaled_desktop_raster_ok(3840,2160, 1024,768, 3840,2160),\n'   # panel raster, boot 1024x768 (#535 alone)
        '    nvrmfb_scaled_desktop_raster_ok(3840,2160, 3840,2160, 3840,2160),\n'  # boot native (second display attached)
        '    nvrmfb_scaled_desktop_raster_ok(1024,768, 1024,768, 3840,2160),\n'    # the boot raster itself
        '    nvrmfb_scaled_desktop_raster_ok(2560,1440, 1024,768, 3840,2160),\n'   # a middle raster does not take a bigger desktop
        '    nvrmfb_scaled_desktop_raster_ok(3840,2160, 1024,768, 0,0),\n'         # panel unknown: old behaviour
        '    nvrmfb_scaled_desktop_raster_ok(0,0, 0,0, 0,0));\n  return 0; }\n' % hdr)
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.c').write_text(prog)
    r = subprocess.run(['clang', '-Wall', '-Werror', '-o', str(d / 't'), str(d / 't.c')], capture_output=True, text=True)
    check('the rule compiles without warnings', r.returncode == 0, r.stderr[-300:])
    if r.returncode == 0:
        g = subprocess.run([str(d / 't')], capture_output=True, text=True).stdout.split()
        check('#535: the panel raster takes a larger desktop though the firmware lit 1024x768', g[0] == '1')
        check('control: a native boot raster still does', g[1] == '1')
        check('the boot raster itself still does', g[2] == '1')
        check('a raster that is neither boot nor panel does not', g[3] == '0')
        check('with no panel raster known only the boot raster counts (the old rule)', g[4] == '0')
print('FAILED' if fails else 'PASS')
sys.exit(1 if fails else 0)
