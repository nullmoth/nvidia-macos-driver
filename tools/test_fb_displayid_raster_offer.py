#!/usr/bin/env python3
"""A raster that exists only in the EDID's DisplayID block is offered once NVKMS validated it and it fits (issue 29).

macOS never calls validateDetailedTiming for the 100/120/144 Hz modes held only in the DisplayID extension, so the driver
offers an NVKMS-validated raster itself, bounded by the scanout memory and the scaler. Checked on the source: the offer rule
(the boot raster at any rate, larger rasters, smaller ones only on request) and each of its bounds. Control: the rule with a bound removed must fail the check. Whether a monitor then lists the
rate needs that monitor."""
import pathlib
root = pathlib.Path(__file__).resolve().parents[1]
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
RULE = 'if (!raster && !have && (bootRaster || larger || smaller) && fMemBytes && k.hVisible <= fRasterMaxW && k.vVisible <= fScalerMaxH) {'

def offers(text):
    i = text.find(RULE)
    if i < 0: return False
    body = text[i:text.index('\n        }', i)]
    return 'nvrmCheckedPitch(k.hVisible, fPitchAlign, &pitch)' in body and '(NvU64)pitch * k.vVisible <= fMemBytes' in body and 'raster = true' in body

assert offers(src), 'the DisplayID-only raster offer is gone or lost a bound (#29)'
for cut in ('&& k.hVisible <= fRasterMaxW ', '&& k.vVisible <= fScalerMaxH', '(bootRaster || larger || smaller) ', '(NvU64)pitch * k.vVisible <= fMemBytes'):
    assert cut in src and not offers(src.replace(cut, '1 ' if 'pitch' in cut else '', 1)), 'control: dropping a bound must fail: ' + cut
print('PASS: DisplayID-only rasters are offered within scanout memory and scaler limits; each bound is required')
