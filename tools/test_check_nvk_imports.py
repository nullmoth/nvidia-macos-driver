#!/usr/bin/env python3
"""build/check_nvk_imports.py (the weak-import gate for libvulkan_nouveau.dylib, #682) stops what it must stop, and the
test notices if the gate is weakened.

The gate reads `nm -m` text: a strong undefined symbol is exit 5 (dlopen fails in WindowServer), more weak ones than the
ceiling file allows is exit 7, otherwise 0. Arms run the production script on real-shaped nm lines. Negative controls: a
copy with the strong check disabled and a copy with the ceiling comparison loosened must each fail an arm here.
The gate arrives with the translator FFI change (batch item 23); in a tree without it this test says so and passes."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
gate = root / 'build/check_nvk_imports.py'
if not gate.exists():
    print('SKIP: build/check_nvk_imports.py is not in this tree (it comes with the translator FFI change, item 23)')
    sys.exit(0)
text = gate.read_text()

CLEAN = ('0000000000001000 (undefined) external _malloc (from libSystem)\n'
         '0000000000000000 (undefined) weak external _vk_a (dynamically looked up)\n'
         '0000000000000000 (undefined) weak external _vk_b (dynamically looked up)\n'
         '0000000000002000 (__TEXT,__text) external _defined\n')
STRONG = CLEAN + '0000000000000000 (undefined) external _vk_strong (dynamically looked up)\n'


def run(path, nm, ceiling=None):
    args = [sys.executable, str(path)]
    with tempfile.TemporaryDirectory() as d:
        if ceiling is not None:
            f = pathlib.Path(d) / 'WEAK_IMPORTS'; f.write_text(str(ceiling) + '\n'); args += ['--ceiling-file', str(f)]
        return subprocess.run(args, input=nm, capture_output=True, text=True, timeout=30).returncode


def arms(path):
    return [run(path, CLEAN) == 0, run(path, CLEAN, 2) == 0, run(path, CLEAN, 1) == 7, run(path, STRONG, 99) == 5,
            run(path, '', 0) == 0]


ok = True
def arm(name, cond):
    global ok
    print(('ok   ' if cond else 'FAIL ') + name); ok &= bool(cond)

arm('the gate\'s own selftest passes', subprocess.run([sys.executable, str(gate), '--selftest'], capture_output=True, timeout=60).returncode == 0)
a = arms(gate)
arm('weak only with no ceiling file reports and passes', a[0])
arm('weak imports at the ceiling pass', a[1])
arm('one weak import over the ceiling is exit 7', a[2])
arm('a strong unresolved symbol is exit 5 whatever the ceiling', a[3])
arm('an empty listing passes', a[4])
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    no_strong = text.replace('    if strong:\n', '    if False:\n'); loose = text.replace('len(weak) > ceiling', 'len(weak) > ceiling + 100000')
    assert no_strong != text and loose != text
    (d / 'a.py').write_text(no_strong); (d / 'b.py').write_text(loose)
    arm('NEG: a gate with the strong check disabled fails the strong arm', arms(d / 'a.py') != [True] * 5)
    arm('NEG: a gate with the ceiling loosened fails the ceiling arm', arms(d / 'b.py') != [True] * 5)
sys.exit(0 if ok else 1)
