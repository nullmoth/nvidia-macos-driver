#!/usr/bin/env python3
"""README.md and docs/HOW-IT-WORKS.md must give the same OpenCore BAR advice, and neither may tell users to force
ResizeGpuBars=13 with ResizeAppleGpuBars=-1: with a 32 GB firmware BAR1 (RTX 4090, issue #93) that pair froze the boot
before the picker, while -1 / 0 booted. The control is the previous HOW-IT-WORKS table row, which must be flagged."""
import pathlib, re, sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def check(name, ok):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name)
    fails += not ok


def rows(text):
    return [l for l in text.splitlines() if 'ResizeGpuBars' in l or 'ResizeAppleGpuBars' in l]


def forces_pair(text):
    r = '\n'.join(rows(text))
    return bool(re.search(r'ResizeGpuBars` \| `13`', r) and re.search(r'ResizeAppleGpuBars` \| `-1`', r))


readme = (root / 'README.md').read_text()
how = (root / 'docs/HOW-IT-WORKS.md').read_text()
old_row = ("| `UEFI > Quirks > ResizeGpuBars` | `13` | 8 GB BAR1 for full memory bandwidth |\n"
           "| `Booter > Quirks > ResizeAppleGpuBars` | `-1` | macOS sees the full BAR |")
check('control: the old forced 13 / -1 table is recognised', forces_pair(old_row))
check('README does not force 13 / -1', not forces_pair(readme))
check('HOW-IT-WORKS does not force 13 / -1', not forces_pair(how))
check('HOW-IT-WORKS names the 32 GB BAR1 freeze', '32 GB' in how and '#93' in how)
sys.exit(1 if fails else 0)
