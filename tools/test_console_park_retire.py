#!/usr/bin/env python3
"""Console-only parked BAR1 blocks are returned to the budget after the first real modeset.

Before this change vramGrant parked every allocation that overlapped the firmware console forever, even though kapiInit
had already disabled that console (kPEDisableScreen) and applyMode had handed the panel to NVKMS. On a 256 MB BAR1
that is 8 MiB counted against the surface budget for the rest of the boot (issue #792 log: "console parks 8388608
bytes in 1 slots"). The retired-console path must:
  - only drop blocks parked over the console, never a block that overlaps the active scanout;
  - unmap/free them and subtract exactly their bytes from gVramParkedBytes;
  - stop parking new console overlaps after retirement;
  - expose the parked-bytes counter through the debug sysctl so the effect can be measured.
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def func(name, start_marker='{', last=False):
    i = src.rindex(name) if last else src.index(name)
    j = src.index(start_marker, i)
    depth = 0
    k = j
    while k < len(src):
        if src[k] == '{': depth += 1
        elif src[k] == '}':
            depth -= 1
            if depth == 0: return src[i:k + 1]
        k += 1
    return ''


check('thresholds are global and start cleared', 'static volatile SInt32 gConsoleSilenced = 0;' in src and 'static volatile SInt32 gConsoleRetired = 0;' in src)
kapi = func('bool NVRMNVDAFramebuffer::kapiInit()')
check('kapiInit marks the console silenced when it disables it',
      'setConsoleInfo(0, kPEDisableScreen)' in kapi and 'OSAddAtomic(1, &gConsoleSilenced)' in kapi)
check('both failure paths undo the silenced mark when they re-enable the console',
      kapi.count('kPEEnableScreen') == 2 and kapi.count('OSAddAtomic(-1, &gConsoleSilenced)') == 2)
apm = func('bool NVRMNVDAFramebuffer::applyMode()')
check('applyMode retires console parking only after a real modeset succeeded',
      'if (ok && !fConsoleAperture && OSAddAtomic(0, &gConsoleSilenced) > 0)' in apm and 'nvrmRetireConsoleParked(fKms, fDev)' in apm)
ret = func('static void nvrmRetireConsoleParked(', last=True)
check('retirement runs once', 'OSCompareAndSwap(0, 1, &once)' in ret and 'OSAddAtomic(1, &gConsoleRetired)' in ret)
check('retirement keeps scanout-overlapping blocks', 'if (gParkedForever[i].scanout) { kept++; continue; }' in ret)
check('retirement unmaps and frees console-only blocks', 'unmapMemory(dev, gParkedForever[i].m, NVKMS_KAPI_MAPPING_TYPE_KERNEL' in ret and 'freeMemory(dev, gParkedForever[i].m)' in ret)
check('retirement subtracts their bytes from the parked counter', 'freed += (SInt64)gParkedForever[i].n;' in ret and 'OSAddAtomic64(-freed, &gVramParkedBytes)' in ret)
check('parked blocks remember whether they overlap the scanout', 'NvU8 scanout;' in src and '.scanout = onScanout ? 1 : 0;' in src)
vg = func('bool NVRMNVDAFramebuffer::vramGrant(')
check('new grants stop treating the retired console as an obstacle', 'const bool consoleLive = OSAddAtomic(0, &gConsoleRetired) == 0;' in vg and 'bool onConsole = consoleLive &&' in vg)
check('the retired console still never hides a scanout overlap', 'bool onScanout = p && fPhys  && fSize' in vg and 'bool onConsole = consoleLive && p && fConsPhys && fConsSize' in vg)
check('parked bytes are exposed as a debug sysctl', 'nvrmfb_vram_parked_bytes' in src and 'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_parked_bytes)' in src)

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
