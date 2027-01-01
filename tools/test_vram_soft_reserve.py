#!/usr/bin/env python3
"""Phase 3A: generic BAR1 soft-reserve watermark sysctl (debug.nvrmfb_vram_soft_reserve_bytes).

Default 0 must keep the old refusal threshold byte-for-byte; a positive value lowers the grant ceiling to
budget - min(reserve, budget). The sysctl is read-write and registered with the other nvrmfb_vram_* nodes.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


start = src.index('bool NVRMNVDAFramebuffer::vramGrant(')
grant = src[start:src.index('\n}\n', start)]

check('soft reserve global starts at zero (old behaviour by default)',
      re.search(r'static SInt64 gVramSoftReserveBytes = 0;', src) is not None)
check('sysctl is declared read-write with the vram prefix',
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_soft_reserve_bytes,\s*CTLFLAG_RW \| CTLFLAG_LOCKED,', src) is not None)
check('sysctl is registered in nvrmfbInstallSysctl', 'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_soft_reserve_bytes)' in src)
check('vramGrant clamps negative and over-budget reserves',
      'if (softReserve < 0) softReserve = 0;' in grant and 'if (softReserve > budget) softReserve = budget;' in grant)
check('vramGrant uses budget - reserve as the refusal ceiling',
      'const SInt64 limit = budget - softReserve;' in grant and 'if (before + (SInt64)want > limit)' in grant)
check('zero reserve keeps the original threshold expression available in the control model',
      'budget - softReserve' in grant)
check('refusal log reports the effective limit rather than the unadjusted budget',
      'BAR1 budget spent (%lld of %llu bytes)' in grant and '(unsigned long long)limit' in grant)
check('control: a literal threshold without the limit variable fails the source check',
      'before + (SInt64)want > limit' not in grant.replace('if (before + (SInt64)want > limit)', 'if (before + (SInt64)want > budget)'))

# model: clamp and threshold arithmetic
def clamp(reserve, budget):
    r = max(0, min(reserve, budget))
    return budget - r

check('model: reserve 0 -> budget', clamp(0, 243073024) == 243073024)
check('model: reserve 32MiB -> budget - 32MiB', clamp(33554432, 243073024) == 243073024 - 33554432)
check('model: negative/over-budget clamp', clamp(-1, 243073024) == 243073024 and clamp(999999999, 243073024) == 0)
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
