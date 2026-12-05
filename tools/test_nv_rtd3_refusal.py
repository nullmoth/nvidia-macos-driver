#!/usr/bin/env python3
"""nv_rtd3_refusal names why a laptop GPU stays powered, and agrees with nv_rtd3_may_power_off on every combination
(an empty reason exactly when power off is allowed). Needs a C compiler.

usage: test_nv_rtd3_refusal.py [repo root]"""
import pathlib, shutil, subprocess, sys, tempfile
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0
def check(n, ok, d=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else '')); fails += 0 if ok else 1
hdr = root / 'kexts/NVRM/nv_rtd3_policy.h'
check('the refusal function exists', 'nv_rtd3_refusal(' in hdr.read_text())
cpp = (root / 'kexts/NVRM/nv_rtd3.cpp').read_text()
check('the monitor logs the reason', 'nv_rtd3_refusal(&g_rtd3' in cpp)
cc = shutil.which('cc')
if cc and 'nv_rtd3_refusal(' in hdr.read_text():
    src = r'''#include <stdio.h>
#include "nv_rtd3_policy.h"
int main(void) {
 int bad = 0, allowed = 0;
 for (int en = 0; en < 2; en++) for (int res = 0; res < 2; res++) for (int st = 0; st < 2; st++) for (int sus = 0; sus < 2; sus++)
 for (int h = 0; h < 2; h++) for (int c = 0; c < 2; c++) for (int idle = 0; idle < 2; idle++) {
   struct nv_rtd3 s = {en, st, res}; unsigned i = idle ? 60 : 59;
   int ok = nv_rtd3_may_power_off(&s, sus, h, c, i); const char *w = nv_rtd3_refusal(&s, sus, h, c, i);
   if (ok != (w[0] == 0)) bad++; allowed += ok; }
 struct nv_rtd3 s = {1, NV_RTD3_ON, 1};
 printf("%d %d %s | %s | %s\n", bad, allowed, nv_rtd3_refusal(&s, 1, 0, 3, 600), nv_rtd3_refusal(&s, 1, 1, 3, 600), nv_rtd3_refusal(&s, 1, 0, 0, 10));
 return 0; }
'''
    with tempfile.TemporaryDirectory() as d:
        pathlib.Path(d, 't.c').write_text(src)
        r = subprocess.run([cc, '-I', str(hdr.parent), '-o', d + '/t', d + '/t.c'], capture_output=True, text=True)
        check('it compiles', r.returncode == 0, r.stderr[-200:])
        if r.returncode == 0:
            o = subprocess.run([d + '/t'], capture_output=True, text=True).stdout.strip()
            bad, allowed, rest = o.split(' ', 2)
            check('reason is empty exactly when power off is allowed, over all 128 inputs', bad == '0' and allowed == '1', o[:40])
            check('clients are named when they are the only blocker', 'user clients are attached' in rest.split('|')[0])
            check('a lit head is named before clients', 'a display head is lit' in rest.split('|')[1])
            check('short idle is named last', 'idle time below the limit' in rest.split('|')[2])
else:
    check('compiler present and function present', False)
print('FAILED' if fails else 'all ok'); sys.exit(1 if fails else 0)
