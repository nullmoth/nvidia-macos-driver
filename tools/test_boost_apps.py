#!/usr/bin/env python3
"""#685: NVRM_610_BOOST=apps (opt-in; unset, 1, 0 and hold keep their meaning). WindowServer submits every frame, so its boost lease
never lapses and the GPU sits in P3 while the panel is on; with =apps the compositor never asks and applications still do.

Host test: the block nvk/nvk-boost-apps.patch adds is compiled with stand-ins for nvrm610_value and getprogname and run for each
setting and process name. CONTROL: the program without the patch's block gives WindowServer a lease under =apps, which is what
the report measured. Also: the patch's context lines are lines the boost-burst patch adds (so it applies after it), and the 3.1
chain carries it after nvk-perf-boost-burst.

usage: test_boost_apps.py [repo root]"""
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
F = []


def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok:
        F.append(n)


patch = (root / 'nvk/nvk-boost-apps.patch').read_text()
burst = (root / 'nvk/nvk-perf-boost-burst.patch').read_text()
added = [l[1:] for l in patch.splitlines() if l.startswith('+') and not l.startswith('+++')]
ctx = [l[1:] for l in patch.splitlines() if l.startswith(' ') and l[1:].strip()]
stray = [c for c in ctx if c not in burst]
arm('one hunk, and every context line is a line the boost-burst patch adds', patch.count('\n@@') == 1 and not stray, str(stray))
chain = next((l for l in (root / 'build/build_nvk.sh').read_text().splitlines() if 'nvk-boost-apps' in l and l.lstrip().startswith('CHAIN=')), '')
arm('the 3.1 chain carries it after nvk-perf-boost-burst', 'nvk-perf-boost-burst' in chain and chain.index('nvk-perf-boost-burst') < chain.index('nvk-boost-apps'))
base = next(l for l in ctx if 'pdev->boostMode = bv ==' in l)

PROG = r'''
#include <stdio.h>
enum { NVKMD_NVRM_BOOST_OFF, NVKMD_NVRM_BOOST_BURST, NVKMD_NVRM_BOOST_HOLD };
struct P { int boostMode; };
static const char *g_prog; static int g_bv;
const char *getprogname(void) { return g_prog; }
static int nvrm610_value(const char *item) { (void)item; return g_bv; }
static int mode(int v, const char *prog) {
    struct P p0 = {0}, *pdev = &p0; g_bv = v; g_prog = prog;
    {
      int bv = nvrm610_value("BOOST");
@@BASE@@
@@EXTRA@@
    }
    return pdev->boostMode;
}
int main(void) {
    const char *procs[] = { "WindowServer", "Cyberpunk2077", "Safari" };
    int sets[] = { -1, '1', '0', 'h', 'a', 'A' };
    for (int s = 0; s < 6; s++) for (int p = 0; p < 3; p++) printf("%d %s %d\n", sets[s], procs[p], mode(sets[s], procs[p]));
    return 0; }
'''
res = {}
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    for name, extra in (('new', '\n'.join(added)), ('old', '')):
        src = PROG.replace('@@BASE@@', base).replace('@@EXTRA@@', extra)
        (d / f'{name}.c').write_text(src)
        r = subprocess.run(['clang', '-Wall', '-Werror', str(d / f'{name}.c'), '-o', str(d / name)], capture_output=True, text=True)
        arm(f'the {name} program compiles', r.returncode == 0, r.stderr[-300:])
        if r.returncode == 0:
            out = subprocess.run([str(d / name)], capture_output=True, text=True).stdout.splitlines()
            res[name] = {(l.split()[0], l.split()[1]): int(l.split()[2]) for l in out}
if len(res) == 2:
    n, o = res['new'], res['old']
    OFF, BURST, HOLD = 0, 1, 2
    apps = {k: v for k, v in n.items() if k[0] == '97'}
    arm('=apps: WindowServer never boosts, applications get the per-burst lease',
        apps[('97', 'WindowServer')] == OFF and apps[('97', 'Cyberpunk2077')] == BURST and apps[('97', 'Safari')] == BURST, str(apps))
    arm('=A is the same as =a', n[('65', 'WindowServer')] == OFF and n[('65', 'Safari')] == BURST)
    arm('unset and =1: every process, WindowServer included, gets the burst lease (the default is unchanged)',
        all(n[(s, p)] == BURST for s in ('-1', '49') for p in ('WindowServer', 'Cyberpunk2077', 'Safari')))
    arm('=0 is off for every process; =hold is hold for every process', all(n[('48', p)] == OFF and n[('104', p)] == HOLD for p in ('WindowServer', 'Safari')))
    arm('control: without the patch, =apps gives WindowServer a lease (what #685 measured)', o[('97', 'WindowServer')] == BURST)
print('NOT PROVEN offline: that the GPU then idles in P8 with the panel on (needs the laptop); the patch applies to Mesa only on the mini build.')
print('FAILED' if F else 'all ok')
sys.exit(1 if F else 0)
