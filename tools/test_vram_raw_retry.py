#!/usr/bin/env python3
"""Small-BAR1 FRAGMENTED fallback: retry a failed size-class request at its raw 64 KiB-aligned size.

On a 256 MB BAR1 NVRMFB rounds requests up to a size class (a 12,349,440 B 1920x804 surface becomes 12 MiB) so freed
blocks fit later requests of the same class. With the lazy BAR1 reclaim active (3D-lite) the biggest holes seen were
12-13.96 MiB, and a 12 MiB class block can still miss a hole between the raw 12,386,304 B and the 12,582,912 B class.
vramGrant now has two passes:
the existing size-class pass, then (only when the class differs from the raw size) one pass at the raw 64 KiB-aligned size
for VIDMEM allocations. Refusal counters/logs fire once, only when the final pass also fails; ALLOW_SYSMEM fallback still
happens only after both VIDMEM passes fail and only with the explicit request flag. No ABI change.
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def func(src, sig):
    i = src.rindex(sig)
    return src[i:src.index('\n}\n', i)] + '\n}\n'


def problems(src):
    p = []
    g = func(src, 'bool NVRMNVDAFramebuffer::vramGrant(struct NVRMVramRequest *r)')
    if not ('const NvU64 sysmemWant = want;' in g and
            g.index('const NvU64 sysmemWant = want;') < g.index('want = nvrmVramSizeClass(want);') <
            g.index('const NvU64 classWant = want;')):
        p.append('raw aligned request must be saved before size-class rounding')
    if 'const bool sizeClassed = classWant != sysmemWant;' not in g or 'const int vramPasses = sizeClassed ? 2 : 1;' not in g:
        p.append('two VIDMEM passes when the size class differs from raw')
    if 'for (int vramPass = 0; vramPass < vramPasses; vramPass++) {' not in g or 'const bool finalPass = (vramPass == vramPasses - 1);' not in g:
        p.append('vramGrant loops over class and raw passes with a finalPass flag')
    old = g[g.index('if (vramPass == 1) {'):g.index('// Parked blocks keep their BAR1 mapping')]
    if 'want = sysmemWant;' not in old or old.index('FBLOG("nvAllocVram(%llu): size-class request failed') > old.index('want = sysmemWant;'):
        p.append('second pass logs and retries the raw aligned request')
    if 'const SInt64 before = OSAddAtomic64((SInt64)want, &gVramMappedBytes) + gVramParkedBytes;' not in g or \
       'if (before + (SInt64)want > limit) {' not in g:
        p.append('budget reservation uses the current pass request size')
    if g.count('if (!finalPass) continue;') < 5:
        p.append('class-pass failures continue to the raw pass without final refusal accounting')
    bud = g[g.index('if (before + (SInt64)want > limit) {'):g.index('struct NvKmsKapiMemory *mem = nullptr;', g.index('if (before + (SInt64)want > limit) {'))]
    if 'if (!finalPass) continue;' not in bud or bud.index('if (!finalPass) continue;') > bud.index('gCntRefusedBudget'):
        p.append('budget refusal counter/log only on the final pass')
    if 'if (finalPass) {\n                    const unsigned long long hole = nvrmHolesLargest(&gVramHoles, fBarLen);' not in g:
        p.append('mapMemory failure counter/log only on the final pass')
    if "OSAddAtomic64(1, hole < want ? &gCntRefusedFrag : &gCntRefusedRm);" not in g:
        p.append('fragmentation/RM refusal counter remains')
    if 'r->flags = NVRM_VRAM_GRANT_MAPPED;' not in g or 'r->actualSize = (unsigned long long)want;' not in g or \
       'r->mappedTotal = (unsigned long long)(before + (SInt64)want);' not in g:
        p.append('successful grant reports the size actually granted')
    if 'nvrmHolesAdd(&gVramHoles, p - fBar1Base, want);' not in g or 'OSAddAtomic64((SInt64)want, &gCntGrantBytes);' not in g:
        p.append('holes and grant counters use the granted pass size')
    tail = g[g.rindex('return true;'):]
    if 'if (reqFlags & NVRM_VRAM_REQ_ALLOW_SYSMEM) return vramGrantSysmem(r, sysmemWant);' not in tail:
        p.append('ALLOW_SYSMEM fallback only after both VIDMEM passes fail')
    if g.count('vramGrantSysmem(r, sysmemWant)') != 2:
        p.append('sysmem is called only by FORCE_SYSMEM and the final ALLOW fallback')
    return p


probs = problems(fb)
for m in probs:
    check('NVRMFB contract: ' + m, False)
check('NVRMFB raw-size retry source contract', not probs, f'{len(probs)} violations')


def mut(old, new):
    assert old in fb, old[:70]
    return fb.replace(old, new, 1)


controls = [
    ('no second raw pass', mut('const int vramPasses = sizeClassed ? 2 : 1;', 'const int vramPasses = 1;')),
    ('raw size not restored on pass 1', mut('want = sysmemWant;', 'want = want;')),
    ('mapMemory refusal counted on class pass', mut('if (finalPass) {\n                    const unsigned long long hole = nvrmHolesLargest(&gVramHoles, fBarLen);',
                                                     'if (true) {\n                    const unsigned long long hole = nvrmHolesLargest(&gVramHoles, fBarLen);')),
    ('ALLOW_SYSMEM fallback removed', mut('    if (reqFlags & NVRM_VRAM_REQ_ALLOW_SYSMEM) return vramGrantSysmem(r, sysmemWant);\n    return false;\n}',
                                           '    return false;\n}')),
]
for label, src in controls:
    check(f'control: {label} fails the contract', bool(problems(src)))


# ---- model: class pass -> raw pass, budget/holes, counters only on final refusal, sysmem only with ALLOW ----
def align64k(n):
    return (n + 0xFFFF) & ~0xFFFF


def size_class(n):
    if n > (16 << 20):
        return n
    if (8 << 20) < n <= (12 << 20):
        return 12 << 20
    c = 512 << 10
    while c < n:
        c <<= 1
    return c


def grant(raw_size, budget, mapped, parked, max_hole, allow=False, force=False, small_bar=True):
    raw = align64k(raw_size)
    want0 = size_class(raw) if small_bar else raw
    passes = [want0, raw] if want0 != raw else [want0]
    sysmem_calls, refusals = [], {'budget': 0, 'frag': 0}
    for i, w in enumerate(passes):
        final = i == len(passes) - 1
        if force:
            sysmem_calls.append(raw)
            return {'want': raw, 'mapped': mapped + raw, 'holes': [raw], 'sysmem': sysmem_calls,
                    'refusals': refusals, 'passes': 0}
        if mapped + parked + w > budget:
            if not final:
                continue
            refusals['budget'] += 1
            break
        if max_hole < w:
            if not final:
                continue
            refusals['frag'] += 1
            break
        return {'want': w, 'mapped': mapped + w, 'holes': [w], 'sysmem': sysmem_calls,
                'refusals': refusals, 'passes': i + 1}
    if allow:
        sysmem_calls.append(raw)
    return {'want': 0, 'mapped': mapped, 'holes': [], 'sysmem': sysmem_calls,
            'refusals': refusals, 'passes': len(passes)}


raw_iina = 12_349_440
check('model: 1920x804 raw request aligns to 12,386,304 B, class rounds to 12 MiB (12,582,912 B)',
      align64k(raw_iina) == 12_386_304 and size_class(12_386_304) == 12 << 20)
r = grant(raw_iina, 243_073_024, 221_773_824, 0, 13_959_168)
check('model: class 12 MiB fits a 12-13.96 MiB hole directly in one pass with no refusal and no sysmem',
      r['want'] == 12_582_912 and r['holes'] == [12_582_912] and r['passes'] == 1 and
      r['refusals'] == {'budget': 0, 'frag': 0} and r['sysmem'] == [] and
      r['mapped'] == 221_773_824 + 12_582_912)
r = grant(raw_iina, 243_073_024, 221_773_824, 0, 12_517_376)
check('model: class 12 MiB misses a 12,517,376 B hole, raw 12,386,304 B succeeds on pass 2 with no refusal counted and no sysmem',
      r['want'] == 12_386_304 and r['holes'] == [12_386_304] and r['passes'] == 2 and
      r['refusals'] == {'budget': 0, 'frag': 0} and r['sysmem'] == [] and
      r['mapped'] == 221_773_824 + 12_386_304)
r = grant(raw_iina, 243_073_024, 230_686_720, 0, 1 << 40)
check('model: class 12 MiB fails the budget by 196,608 B, raw fits exactly under the same limit with no refusal/sysmem',
      r['want'] == 12_386_304 and r['mapped'] == 243_073_024 and r['passes'] == 2 and
      r['refusals'] == {'budget': 0, 'frag': 0} and r['sysmem'] == [])
r = grant(raw_iina, 243_073_024, 239_075_328, 0, 1 << 40, allow=True)
check('model: both passes fail when only 4 MiB is free; one budget refusal (not two) and ALLOW sysmem uses raw size',
      r['want'] == 0 and r['passes'] == 2 and r['refusals'] == {'budget': 1, 'frag': 0} and r['sysmem'] == [12_386_304])
r = grant(raw_iina, 243_073_024, 239_075_328, 0, 1 << 40, allow=False)
check('model: both passes failing without ALLOW calls no sysmem', r['sysmem'] == [] and r['refusals']['budget'] == 1)
r = grant(8 << 20, 243_073_024, 221_773_824, 0, 8_323_072, allow=True)
check('model: an exact 8 MiB class has a single pass, counts one fragmentation refusal and may fall back with ALLOW',
      size_class(8 << 20) == 8 << 20 and r['passes'] == 1 and r['refusals'] == {'budget': 0, 'frag': 1} and r['sysmem'] == [8 << 20])
r = grant(raw_iina, 243_073_024, 100_000_000, 0, 1 << 40, force=True)
check('model: FORCE_SYSMEM bypasses VIDMEM and allocates the raw aligned size without touching BAR1', r['passes'] == 0 and r['sysmem'] == [12_386_304])

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
