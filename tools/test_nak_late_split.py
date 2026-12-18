#!/usr/bin/env python3
"""#624 #569: the lock screen and login window crashed in a loop because nine VFX ray-tracing kernels failed with "Internal compiler
error in NAK": a global load 3 x 32 bit at align 4 (wider than its alignment) reached from_nir.rs, which asserts size <= align.
The fix (f0dc6bbf, e6e002f5) is nvk/nvk-nak-late-split.patch: a second nir_lower_mem_access_bit_sizes before load/store lowering and
a final pass, split_wide_global_load, that cuts any still-wide global load into one-component loads. It had no host test.

What a host can prove: (1) the patch's split rule, modelled line for line, leaves no load wider than its alignment and keeps
every byte (base + i * component size) and the access flags; (2) the control, the same loads without the rule, violates the
assert; (3) the patch hunks sit where they must (the late lower before nak_nir_lower_load_store, the last pass after the
last rematerialize); (4) when a Mesa checkout is given, the patch applies to nak_nir.c (patch --dry-run). What it cannot prove:
that NAK compiles the nine kernels (needs the NVK build); that is listed at the end.

usage: test_nak_late_split.py [repo root] [mesa nak_nir.c]"""
import pathlib, re, shutil, subprocess, sys, tempfile
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
mesa = pathlib.Path(sys.argv[2]) if len(sys.argv) > 2 else None
patch = (root / 'nvk/nvk-nak-late-split.patch').read_text()
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)

def split(load):
    """the rule of split_wide_global_load: load = (bit_size, num_components, align, base). Returns the loads after it."""
    bit, n, align, base = load
    comp = bit // 8
    if comp * n <= align or n == 1 or comp > align:
        return [load]
    return [(bit, 1, comp, base + i * comp) for i in range(n)]      # each is its own component's size, aligned to itself

def legal(load): bit, n, align, _ = load; return (bit // 8) * n <= align
cases = [(32, 3, 4, 0), (32, 4, 4, 16), (16, 8, 2, 0), (64, 2, 8, 8), (32, 1, 4, 0), (32, 4, 16, 0), (8, 16, 1, 3)]
out = [x for c in cases for x in split(c)]
arm('every split load is legal (size <= align), for the VFX shape 3 x 32 bit align 4 and six others', all(legal(x) for x in out), str([x for x in out if not legal(x)]))
arm('control: without the rule the VFX shape violates the assert from_nir.rs makes', not legal((32, 3, 4, 0)) and not all(legal(c) for c in cases))
cover = {}
for c in cases:
    bit, n, align, base = c
    got = sorted((x[3], (x[0] // 8) * x[1]) for x in split(c))
    arm(f'{c}: the bytes read are the same bytes, in order, no gap or overlap',
        sum(s for _, s in got) == (bit // 8) * n and all(got[i][0] + got[i][1] == got[i + 1][0] for i in range(len(got) - 1)) and got[0][0] == base)
arm('an already legal load is left alone (changes nothing that is legal)', split((32, 4, 16, 0)) == [(32, 4, 16, 0)] and split((32, 1, 4, 0)) == [(32, 1, 4, 0)])
arm('a component wider than its alignment is NOT split (the rule cannot fix it; the earlier lowering must)', split((64, 2, 4, 0)) == [(64, 2, 4, 0)])
# the patch itself: the rule in C matches the model, and the hunks are in the right places
arm('the C rule is the modelled one', 'bytes <= align || intr->def.num_components == 1 || comp_bytes > align' in patch
    and 'nir_intrinsic_set_base(one, base + (int)(i * comp_bytes))' in patch and 'nir_intrinsic_set_access(one, nir_intrinsic_access(intr))' in patch)
added = [l[1:] for l in patch.splitlines() if l.startswith('+') and not l.startswith('+++')]
late_at = patch.index('OPT(nir, nir_lower_mem_access_bit_sizes, &late_split_options);')
arm('the late lower runs before nak_nir_lower_load_store (the call follows it in the hunk)',
    late_at < patch.index('if (OPT(nir, nak_nir_lower_load_store, nak))', late_at))
arm('the final pass comes after nak_nir_rematerialize_load_const and before the LCSSA conversion',
    ' if (OPT(nir, nak_nir_rematerialize_load_const))' in patch and 'OPT(nir, nak_nir_split_wide_global_loads);' in patch
    and patch.index('nak_nir_rematerialize_load_const') < patch.index('OPT(nir, nak_nir_split_wide_global_loads);') < patch.index('nir_convert_to_lcssa'))
arm('the mesh stage keeps its own size callback in the late lower', 'mesa_shader_stage_is_mesh(nir->info.stage) ? nak_mesh_mem_access_size_align' in patch)
if mesa and mesa.exists() and shutil.which('patch'):
    with tempfile.TemporaryDirectory() as d:
        t = pathlib.Path(d) / 'src/nouveau/compiler'; t.mkdir(parents=True); shutil.copy(mesa, t / 'nak_nir.c')
        (pathlib.Path(d) / 'p.patch').write_text(patch)
        r = subprocess.run(['patch', '-p1', '--dry-run', '-i', str(pathlib.Path(d) / 'p.patch')], cwd=d, capture_output=True, text=True)
        arm('the patch applies to the given Mesa nak_nir.c (dry run)', r.returncode == 0, (r.stdout + r.stderr)[-200:])
else:
    print('skip: no Mesa nak_nir.c given (pass it as the second argument; the mini has one in the NVK build tree)')
print('NOT PROVEN offline: that NAK now compiles the nine VFX kernels (needs the NVK build and the kernels).')
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
