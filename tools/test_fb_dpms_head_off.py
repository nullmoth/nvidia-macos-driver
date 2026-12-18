#!/usr/bin/env python3
"""Display sleep turns the head off through NVKMS, and -nvrmnodpms keeps the old behaviour (issue 90).

Before the fix display sleep was only logged, so the monitor kept its last frame and never went to standby. Checked on the
source: headOff() deactivates the head and drops its displays; the sleep path calls it and records the sleep; the opt-out
boot-arg is read; a wake while the GPU is not back does not push to NVKMS. Control: the same checks on a source with the
head-off call removed must fail. Whether the monitor goes to standby needs that monitor."""
import pathlib
root = pathlib.Path(__file__).resolve().parents[1]
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()

def ok(s):
    try:
        a = s.index('bool NVRMNVDAFramebuffer::headOff()'); body = s[a:s.index('\n}\n', a)]
        sl = s.index('const bool ok = headOff();')
    except ValueError:
        return False
    return ('hr->modeSetConfig.bActive = NV_FALSE;' in body and 'hr->modeSetConfig.numDisplays = 0;' in body
            and 'activeChanged = hr->flags.displaysChanged = NV_TRUE' in body
            and 'if (ok) {' in s[sl:sl + 140]
            and 'fHeadSlept = true;' in s[sl:sl + 140]
            and 'removeProperty("NVRMLastModeLinkBpc");' in s[sl:sl + 140]
            and 'PE_parse_boot_argn("-nvrmnodpms"' in s and 'if (!rmGpuReady()) {' in s)

assert ok(src), 'display sleep no longer turns the head off (#90)'
assert not ok(src.replace('const bool ok = headOff();', 'const bool ok = true;')), 'control: no head-off call must fail'
assert not ok(src.replace('hr->modeSetConfig.bActive = NV_FALSE;', '')), 'control: a head left active must fail'
print('PASS: display sleep deactivates the head and records it; the opt-out and the GPU-not-ready guard are present')
