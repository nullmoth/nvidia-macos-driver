#!/usr/bin/env python3
import pathlib, re, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
vk_src = (root / 'plugin/nvmtl_vk.c').read_text()
F = []


def arm(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    if not ok:
        F.append(name)


m = re.search(r'(#define NVMTL_BINDTABLE_POOL_CAP[\s\S]+?static void nvmtl_bindtable_free\(nvmtl_bindtable \*t\)\n\{[\s\S]+?\n\})', vk_src)
arm('extracted bindtable pool helpers from plugin/nvmtl_vk.c', m is not None)
arm('nvmtl_vk.c uses nvmtl_bindtable_alloc in both allocation sites', vk_src.count('nvmtl_bindtable_alloc()') == 2)
arm('nvmtl_vk.c uses nvmtl_bindtable_free in retire site', vk_src.count('nvmtl_bindtable_free((nvmtl_bindtable *)c->table)') == 1)
arm('no raw calloc of nvmtl_bindtable remains outside helper', vk_src.count('calloc(1, sizeof(nvmtl_bindtable))') == 1)

if not m:
    sys.exit(1)

POOL_CODE = m.group(1)

HARNESS = r'''
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t pad[65536];
} nvmtl_bindtable;

@@POOL_CODE@@

static int g_fail;
static void check(const char *name, int ok) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) g_fail++;
}

static void *worker(void *arg) {
    uint8_t tag = (uint8_t)(uintptr_t)arg;
    for (int i = 0; i < 400; i++) {
        nvmtl_bindtable *t = nvmtl_bindtable_alloc();
        if (!t) return (void *)1;
        if (t->pad[0] != 0 || t->pad[sizeof(t->pad) - 1] != 0 || t->pad[32768] != 0)
            return (void *)2;
        memset(t->pad, tag, sizeof(t->pad));
        nvmtl_bindtable_free(t);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "off")) {
        nvmtl_bindtable *a = nvmtl_bindtable_alloc();
        a->pad[0] = 0xAB;
        nvmtl_bindtable_free(a);
        check("NVMTL_BINDTABLE_POOL=0 keeps pool empty", g_btab_npool == 0);
        return g_fail != 0;
    }

    nvmtl_bindtable *a = nvmtl_bindtable_alloc();
    check("initial alloc is zeroed", a && a->pad[0] == 0 && a->pad[sizeof(a->pad) - 1] == 0);
    memset(a->pad, 0xCC, sizeof(a->pad));
    nvmtl_bindtable_free(a);
    check("free parks table in pool", g_btab_npool == 1);

    nvmtl_bindtable *b = nvmtl_bindtable_alloc();
    check("next alloc reuses exact parked pointer", b == a);
    check("reused table is fully zeroed", b->pad[0] == 0 && b->pad[12345] == 0 && b->pad[sizeof(b->pad) - 1] == 0);
    nvmtl_bindtable_free(b);

    nvmtl_bindtable *many[NVMTL_BINDTABLE_POOL_CAP + 4];
    for (unsigned i = 0; i < NVMTL_BINDTABLE_POOL_CAP + 4; i++)
        many[i] = nvmtl_bindtable_alloc();
    for (unsigned i = 0; i < NVMTL_BINDTABLE_POOL_CAP + 4; i++)
        nvmtl_bindtable_free(many[i]);
    check("pool count is capped at NVMTL_BINDTABLE_POOL_CAP", g_btab_npool == NVMTL_BINDTABLE_POOL_CAP);

    nvmtl_bindtable_free(NULL);

    pthread_t th[8];
    int thread_err = 0;
    for (int i = 0; i < 8; i++)
        pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < 8; i++) {
        void *rv = NULL;
        pthread_join(th[i], &rv);
        if (rv) thread_err++;
    }
    check("8-thread concurrent alloc/dirty/free stress passes", thread_err == 0);
    check("pool count remains within cap after concurrent stress", g_btab_npool <= NVMTL_BINDTABLE_POOL_CAP);

    while (g_btab_npool)
        free(g_btab_pool[--g_btab_npool]);
    return g_fail != 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    td = pathlib.Path(td)
    src = td / 'test_btab.c'
    src.write_text(HARNESS.replace('@@POOL_CODE@@', POOL_CODE))
    for san in ('address,undefined', 'thread'):
        exe = td / f'test_{san.split(",")[0]}'
        c = subprocess.run(['clang', '-Wall', '-Werror', '-pthread', f'-fsanitize={san}', str(src), '-o', str(exe)], capture_output=True, text=True)
        arm(f'compiles with -fsanitize={san}', c.returncode == 0, c.stderr[-300:])
        if c.returncode == 0:
            r1 = subprocess.run([str(exe)], capture_output=True, text=True)
            arm(f'pool tests pass under {san}', r1.returncode == 0, (r1.stdout + r1.stderr)[-300:])
            env = dict(**__import__('os').environ, NVMTL_BINDTABLE_POOL='0')
            r2 = subprocess.run([str(exe), 'off'], env=env, capture_output=True, text=True)
            arm(f'NVMTL_BINDTABLE_POOL=0 opt-out passes under {san}', r2.returncode == 0, (r2.stdout + r2.stderr)[-200:])

print('FAILED' if F else 'all ok')
sys.exit(1 if F else 0)
