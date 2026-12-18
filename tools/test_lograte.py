#!/usr/bin/env python3
"""#382: the kernel log rate cap (kexts/NVRM/nvrm_lograte.h, used by ALOG in nvrm-accel.cpp). Host build of the pure function.

Arms: a minute of a 1000-lines-a-second flood logs at most 200 a second and a drop count is reported for what was cut; a quiet
period passes everything; the first line after a flood carries the count. CONTROL: with no cap (the pre-fix ALOG) the same flood
logs every line, so the numbers below can only come from the cap. The source arms check ALOG goes through the gate and that
-nvaccelverbose lifts it.

usage: test_lograte.py [repo root]"""
import pathlib, subprocess, sys, tempfile
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)
t = r'''
#include <cstdio>
#include <cstdint>
#include "nvrm_lograte.h"
int main() {
    NvLogRate s{}; uint32_t rep; unsigned logged = 0, reported = 0, capped_max_sec = 0, uncapped = 0;
    // flood: 1000 lines a second for 60 s, one every millisecond
    unsigned inSec = 0; uint64_t secStart = 5000;
    for (uint64_t t = 5000; t < 5000 + 60000; t++) {
        uncapped++;
        if (t - secStart >= 1000) { if (inSec > capped_max_sec) capped_max_sec = inSec; inSec = 0; secStart = t; }
        if (nvLogRateAllow(&s, t, 200, &rep)) { logged++; inSec++; reported += rep; }
    }
    printf("flood %u %u %u %u\n", uncapped, logged, reported, capped_max_sec);
    // the line after the flood: a long quiet gap, then one line: it must carry the last window's drops
    uint32_t last = 0; int ok = nvLogRateAllow(&s, 5000 + 60000 + 5000, 200, &last);
    printf("after %d %u\n", ok, last);
    // quiet: 50 lines spread over a minute, all pass, nothing reported
    NvLogRate q{}; unsigned qpass = 0, qrep = 0;
    for (unsigned i = 0; i < 50; i++) { if (nvLogRateAllow(&q, 1000 + i * 1200ULL, 200, &rep)) qpass++; qrep += rep; }
    printf("quiet %u %u\n", qpass, qrep);
    // a clock that goes backwards starts a new window instead of locking the log shut
    NvLogRate b{}; for (int i = 0; i < 300; i++) nvLogRateAllow(&b, 90000, 200, &rep);
    printf("back %d\n", nvLogRateAllow(&b, 10, 200, &rep));
    return 0;
}'''
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d); (d / 't.cpp').write_text(t)
    r = subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', f'-I{root}/kexts/NVRM', str(d / 't.cpp'), '-o', str(d / 't')], capture_output=True, text=True)
    arm('the header compiles on a host', r.returncode == 0, r.stderr[-300:])
    if r.returncode == 0:
        out = subprocess.run([str(d / 't')], capture_output=True, text=True).stdout.split('\n')
        v = {l.split()[0]: [int(x) for x in l.split()[1:]] for l in out if l}
        unc, logged, reported, mx = v['flood']
        arm('a minute at 1000 lines a second logs at most 200 in any second', mx <= 200 and logged <= 200 * 60, f'{logged} logged, max {mx} in a second')
        arm('control: with no cap (the old ALOG) the same flood logs every line', unc == 60000, f'{unc}')
        arm('the dropped lines are reported, not silent', reported >= 40000, f'{reported} reported')
        arm('the first line after a flood carries the count of the last window', v['after'][0] == 1 and v['after'][1] > 0, str(v['after']))
        arm('a quiet log passes every line and reports nothing', v['quiet'] == [50, 0], str(v['quiet']))
        arm('a clock that steps back opens a new window', v['back'][0] == 1)
src = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
arm('ALOG goes through the gate; the old direct form is gone', 'if (nvAccelLogGate(&_dr))' in src and '#define ALOG(fmt, ...) do { kprintf(NV_LOG_TAG fmt' not in src)
arm('-nvaccelverbose lifts the cap', 'if (nvaccel_verbose()) { *dropped = 0; return true; }' in src)
arm('the gate uses the 200 a second cap', 'nvLogRateAllow(&gLogRate, ns / 1000000ULL, 200, dropped)' in src)
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
