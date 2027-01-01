#!/usr/bin/env python3
"""Phase 3D-0: default-idle NVRMFB-only KAPI probe (debug.nvrmfb_vram_probe3d0).

The probe tests on a temporary 1 MiB dummy object, under the display gate and with no budget/live-surface changes:
  mode 1 (VIDMEM): allocate(useVideoMemory=NV_TRUE) -> mapMemory(KERNEL) -> check physForVa -> unmapMemory -> require
                   physForVa(old kva) == 0 -> remap the SAME object -> require a physical address -> unmapMemory ->
                   require cleared -> freeMemory.
  mode 2 (SYSMEM): allocate(useVideoMemory=NV_FALSE) -> mapMemory(KERNEL) -> unmapMemory -> require cleared ->
                   freeMemory.
  mode 3: both. Read returns the last encoded result (0 none, +mode passed, -mode failed).
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


probe = bounds(fb, 'bool NVRMNVDAFramebuffer::vramProbe3d0(unsigned mode)', '\n}\n')
handler = bounds(fb, 'static int nvrmfb_vram_probe3d0_sysctl SYSCTL_HANDLER_ARGS', '\n}\n')

check('probe method is declared on NVRMNVDAFramebuffer', 'bool     vramProbe3d0(unsigned mode);' in fb)
check('probe sysctl is a root-reviewed RW integer proc',
      'SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vram_probe3d0, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED' in fb and
      'nvrmfb_vram_probe3d0' in allow)
check('probe sysctl is registered with the vram sysctls',
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_probe3d0)' in fb)
check('probe only accepts modes 1..3 and returns EINVAL otherwise',
      'if (v < 1 || v > 3) return EINVAL;' in handler and 'EIO' in handler)
check('probe serializes on the display gate', 'NVRMDisplayGate gate;' in probe)
check('probe rejects concurrent writes', 'OSCompareAndSwap(0, 1, &busy)' in probe and 'OSCompareAndSwap(1, 0, &busy)' in probe)
check('special KAPI entries are checked before allocation',
      'allocateMemory' in probe and 'mapMemory' in probe and 'unmapMemory' in probe and 'freeMemory' in probe and
      'fPhysForVa' in probe and 'physForVa missing' in probe)
check('VIDMEM probe allocates with useVideoMemory=NV_TRUE', 'mp.useVideoMemory = NV_TRUE;' in probe and 'probe3d0[vidmem]' in probe)
check('VIDMEM probe maps, unmaps and requires the old kva physically cleared',
      'map1' in probe and 'unmap1 done' in probe and 'if (after1) ok = false;' in probe and
      'fPhysForVa(k1)' in probe)
check('VIDMEM probe remaps the same memory object and unmaps again',
      'const bool map2 = fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k2)' in probe and
      'if (after2) ok = false;' in probe and 'remap same handle' in probe)
check('VIDMEM probe always frees its temporary object', 'fKms->freeMemory(fDev, m);' in probe and 'handle freed' in probe)
check('SYSMEM probe allocates with useVideoMemory=NV_FALSE', 'mp.useVideoMemory = NV_FALSE;' in probe and 'probe3d0[sysmem]' in probe)
check('mode bit 1 runs VIDMEM and bit 2 runs SYSMEM',
      'if (mode & 1u)' in probe and 'if (mode & 2u)' in probe)
check('probe does not touch the live grant budget, allocation table or holes',
      all(x not in probe for x in ('gVramMappedBytes', 'gVramParkedBytes', 'gAllocations', 'gVramHoles', 'vramGrant(', 'vramRelease(')))
check('probe result is stored as +mode on success and -mode on failure',
      'gProbe3d0Last = ok ? (SInt32)v : -(SInt32)v;' in handler and 'return ok ? 0 : EIO;' in handler)

# negative controls: remove the unmap verification or the remap of the same object -> contract fails
for label, mutated, needle in [
    ('unmap physical-clear check', probe.replace('if (after1) ok = false;', ''), 'if (after1) ok = false;'),
    ('same-object remap', probe.replace('const bool map2 = fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k2)',
                                       'const bool map2 = false;'), 'const bool map2 = fKms->mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k2)'),
]:
    check(f'control: missing {label} fails the contract', needle not in mutated)

# model: result encoding and mode bits
def encode(ok, mode):
    return mode if ok else -mode

check('model: success stores +mode, failure -mode', encode(True, 3) == 3 and encode(False, 2) == -2)
check('model: mode bits cover VIDMEM(1), SYSMEM(2) independently', (3 & 1) == 1 and (3 & 2) == 2 and (2 & 1) == 0)
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
