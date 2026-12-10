#!/usr/bin/env python3
import pathlib, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
F = []


def arm(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    if not ok:
        F.append(name)


patch = (root / 'nvk/nvk-local-map-apps.patch').read_text()
fixes = (root / 'nvk/nvk-fixes-after-def16.patch').read_text()
added = [l[1:] for l in patch.splitlines() if l.startswith('+') and not l.startswith('+++') and 'why);' not in l]
old_line = next(l[1:] for l in patch.splitlines() if l.startswith('-') and 'on = ' in l)
chain = next((l for l in (root / 'build/build_nvk.sh').read_text().splitlines() if 'nvk-local-map-apps' in l and l.lstrip().startswith('CHAIN=')), '')
arm('one hunk in nvk-local-map-apps.patch', patch.count('\n@@') == 1)
arm('3.1 chain carries nvk-local-map-apps after @FIXES', '@FIXES' in chain and 'nvk-local-map-apps' in chain and chain.index('@FIXES') < chain.index('nvk-local-map-apps'))
arm('patch targets nvkmd_nvrm_mem.c after nvk-fixes-after-def16', 'nvkmd_nvrm_mem.c' in fixes and 'LOCAL+mapped memory' in fixes)

PROG = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct dev_info { uint64_t bar_size_B; uint64_t vram_size_B; };
struct base_pdev { struct dev_info dev_info; };
struct nvkmd_nvrm_pdev { struct base_pdev base; };
static const char *g_env;
static const char *g_prog;
const char *getprogname(void) { return g_prog; }
static const char *nvmtl_cfg_getenv(const char *k) { (void)k; return g_env; }
static int eval(const char *env, const char *prog, uint64_t bar_mb, uint64_t vram_mb) {
    struct nvkmd_nvrm_pdev p0 = { .base = { .dev_info = { bar_mb << 20, vram_mb << 20 } } };
    struct nvkmd_nvrm_pdev *pdev = &p0;
    g_env = env;
    g_prog = prog;
    int on = -1;
    if (on < 0) {
       const char *e = nvmtl_cfg_getenv("NVK_LOCAL_MAP_SYSMEM");
       const bool bar_covers_vram = pdev->base.dev_info.bar_size_B >= pdev->base.dev_info.vram_size_B;
@@BODY@@
       (void)e;
    }
    return on;
}
int main(void) {
    const char *envs[] = { NULL, "1", "0", "apps", "Apps" };
    const char *enames[] = { "unset", "1", "0", "apps", "Apps" };
    const char *procs[] = { "WindowServer", "Cyberpunk2077", "Minecraft" };
    uint64_t bars[] = { 8192, 256 };
    for (int b = 0; b < 2; b++)
        for (int s = 0; s < 5; s++)
            for (int p = 0; p < 3; p++)
                printf("%llu %s %s %d\n", (unsigned long long)bars[b], enames[s], procs[p], eval(envs[s], procs[p], bars[b], 6141));
    return 0;
}
'''

res = {}
with tempfile.TemporaryDirectory() as td:
    td = pathlib.Path(td)
    for name, body in (('new', '\n'.join(added) + '\n      (void)why;'), ('old', old_line)):
        cpath = td / f'{name}.c'
        bpath = td / name
        cpath.write_text(PROG.replace('@@BODY@@', body))
        r = subprocess.run(['clang', '-Wall', '-Werror', '-fsanitize=address,undefined', str(cpath), '-o', str(bpath)], capture_output=True, text=True)
        arm(f'{name} harness compiles under ASan+UBSan', r.returncode == 0, r.stderr[-300:])
        if r.returncode == 0:
            run = subprocess.run([str(bpath)], capture_output=True, text=True)
            arm(f'{name} harness runs clean', run.returncode == 0, run.stderr[-200:])
            res[name] = {tuple(l.split()[:3]): int(l.split()[3]) for l in run.stdout.splitlines()}

if len(res) == 2:
    n, o = res['new'], res['old']
    arm('apps on full BAR1: WindowServer stays sysmem, apps use BAR1 VRAM',
        n[('8192', 'apps', 'WindowServer')] == 0
        and n[('8192', 'apps', 'Cyberpunk2077')] == 1
        and n[('8192', 'apps', 'Minecraft')] == 1)
    arm('Apps case-insensitive matches apps',
        n[('8192', 'Apps', 'WindowServer')] == 0
        and n[('8192', 'Apps', 'Minecraft')] == 1)
    arm('small BAR1 stays sysmem even with apps or 0',
        all(n[('256', e, p)] == 0 for e in ('unset', '1', '0', 'apps', 'Apps') for p in ('WindowServer', 'Cyberpunk2077', 'Minecraft')))
    arm('unset and 1 keep sysmem default for every process',
        all(n[('8192', e, p)] == 0 for e in ('unset', '1') for p in ('WindowServer', 'Cyberpunk2077', 'Minecraft')))
    arm('0 enables VRAM for every process on full BAR1',
        all(n[('8192', '0', p)] == 1 for p in ('WindowServer', 'Cyberpunk2077', 'Minecraft')))
    arm('negative control: unpatched ignores apps',
        o[('8192', 'apps', 'Minecraft')] == 0 and o[('8192', 'apps', 'Cyberpunk2077')] == 0)

print('FAILED' if F else 'all ok')
sys.exit(1 if F else 0)
