#!/usr/bin/env python3
"""Which NVENC engine libnvencvt opens, and the fallback to the other one.

A card can have one NVENC, and the resource manager may number it 1 (a floor-swept board has no engine 0). The session
used to ask for engine 0, fail at the channel allocation (object not found, 0x57), and only a failing engine 1 fell back
to engine 0, so such a card never encoded. The choice is compiled out of vendor/nvenc/vt/nvencvt_engine.h and run on a
table; the wiring in nvencvt.c is checked in its text.

usage: test_nvencvt_engine_fallback.py [repo root]"""
import pathlib, shutil, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
hdr = root / 'vendor/nvenc/vt/nvencvt_engine.h'
src = (root / 'vendor/nvenc/vt/nvencvt.c').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += 0 if ok else 1


check('the engine choice lives in nvencvt_engine.h', hdr.exists())
check('nvencvt.c uses it to pick the first engine', 'c.engine = nvencvt_engine_choose(gEngineUse, gEngineFailed);' in src)
check('a failing engine 0 falls back to engine 1, not only engine 1 to engine 0',
      'if (eo && c.engine == 1)' not in src and 'const int first = c.engine, other = first ^ 1;' in src)
check('an engine that failed while the other opened is remembered', 'gEngineFailed[first] = 1;' in src)

cc = shutil.which('clang') or shutil.which('cc')
if hdr.exists() and cc:
    harness = ('#include <stdio.h>\n#include "nvencvt_engine.h"\n'
               'int main(void) {\n'
               '  int use[][2] = { {0,0}, {1,0}, {0,1}, {2,1}, {1,1} };\n'
               '  int failed[][2] = { {0,0}, {1,0}, {0,1} };\n'
               '  for (int u = 0; u < 5; u++) for (int f = 0; f < 3; f++)\n'
               '    printf("%d %d %d\\n", u, f, nvencvt_engine_choose(use[u], failed[f]));\n'
               '  return 0; }\n')
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 'h.c').write_text(harness)
        r = subprocess.run([cc, '-I', str(hdr.parent), '-o', str(d / 'h'), str(d / 'h.c')], capture_output=True, text=True)
        check('the choice compiles on its own', r.returncode == 0, r.stderr.strip()[-300:])
        if r.returncode == 0:
            got = {}
            for l in subprocess.run([str(d / 'h')], capture_output=True, text=True).stdout.split('\n'):
                if l.strip():
                    u, f, v = map(int, l.split()); got[(u, f)] = v
            check('no failures: the engine with fewer sessions, engine 0 on a tie',
                  [got[(u, 0)] for u in range(5)] == [0, 1, 0, 1, 0], str([got[(u, 0)] for u in range(5)]))
            check('engine 0 known unusable: always engine 1, whatever the counts',
                  all(got[(u, 1)] == 1 for u in range(5)))
            check('engine 1 known unusable: always engine 0, whatever the counts',
                  all(got[(u, 2)] == 0 for u in range(5)))
else:
    check('a C compiler is available for the table', False, 'no clang or cc')

print('FAILED' if fails else 'all ok')
sys.exit(1 if fails else 0)
