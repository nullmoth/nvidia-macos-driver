#!/usr/bin/env python3
"""Scaled framebuffer modes carry kDisplayModeValidForHiResFlag so HiDPI "looks like" sizes reach the public list (issue 354).

IOGraphics keeps a mode out of the list System Settings reads unless it is flagged valid for hi-res; the scaled (non-preset)
modes were not, so only the native size showed. Checked on the source: the flag expression in getInformationForDisplayMode.
The control is the pre-fix expression, which must fail the same check. Whether System Settings then lists the sizes needs a
display on real hardware."""
import pathlib
root = pathlib.Path(__file__).resolve().parents[1]
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()

def scaled_modes_hires(text):
    i = text.index('info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeAcceleratorBackedFlag')
    expr = text[i:text.index(';', i)]
    return '(scaled ? kDisplayModeNotPresetFlag | kDisplayModeValidForHiResFlag : 0)' in expr and expr.count('kDisplayModeValidForHiResFlag') == 1

assert scaled_modes_hires(src), 'scaled modes are not flagged valid for hi-res (#354)'
old = src.replace('kDisplayModeNotPresetFlag | kDisplayModeValidForHiResFlag : 0', 'kDisplayModeNotPresetFlag : 0')
assert old != src and not scaled_modes_hires(old), 'control: the old expression must fail this check'
assert 'kDisplayModeValidForHiResFlag' not in src[src.index('info->flags = kDisplayModeValidFlag'):].split('scaled ?')[0], 'native modes must not gain the hi-res flag'
print('PASS: scaled modes carry ValidForHiRes, native modes do not, the old expression is refused')
