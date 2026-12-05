#!/usr/bin/env python3
"""The ShaderWrite-without-storage-view note in setFragmentTexture is made once per texture shape, with no string or
object built per bind (#531).

OpenGL rebinds every texture before each draw and its textures carry ShaderWrite, so the note's check runs thousands of
times a frame; the reporter's sample had the render thread formatting an NSString on every bind. The production block
(plugin/NVMTLObjects.m, from `static uint64_t seen[64]` to the unlock) runs here on stand-in textures with its result
counted. Negative controls: the same fixture with the table lookup removed, and with a per-bind string, must be caught."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'plugin/NVMTLObjects.m').read_text()
a = source.index('static uint64_t seen[64]; static int nseen;')
b = source.index('if (fresh) nvlog("setFragmentTexture: texture %lu is ShaderWrite but has no storage view', a)
BLOCK = source[a:b]
# the production block must not make a string or object per bind: this is the check the fixture's NEG arm also uses
def per_bind_string(text): return 'stringWithFormat' in text or 'NSString' in text or '@"' in text

FIXTURE = r'''
#include <os/lock.h>
#include <stdint.h>
#include <stdio.h>
typedef signed char BOOL;
#define YES 1
#define NO 0
typedef struct { unsigned long pixelFormat, usage, textureType; } Tex;
static int bind(Tex nt) {
    %s
    return fresh;
}
static unsigned errors;
static void check(int ok, const char *name) { printf("%%s %%s\n", ok ? "ok  " : "FAIL", name); if (!ok) errors++; }
int main(void) {
    int fresh_count = 0;
    Tex same = { 80, 0x3, 2 };
    for (int i = 0; i < 1000; i++) fresh_count += bind(same);
    check(fresh_count == 1, "1000 binds of one texture shape report once");
    fresh_count = 0;
    Tex b = { 81, 0x3, 2 }, c = { 80, 0x7, 2 }, d = { 80, 0x3, 3 };
    fresh_count += bind(same) + bind(b) + bind(c) + bind(d) + bind(b) + bind(c) + bind(d);
    check(fresh_count == 3, "three more shapes report once each (the first shape is already known)");
    fresh_count = 0;
    for (unsigned long p = 1000; p < 1100; p++) { Tex t = { p, 1, 1 }; fresh_count += bind(t); }
    check(fresh_count == 64 - 4, "a full 64-entry table says nothing more: 60 of 100 new shapes report, the rest are quiet");
    printf("%%s: %%u failures\n", errors ? "FAIL" : "PASS", errors);
    return errors ? 1 : 0;
}
'''


def run_block(block):
    with tempfile.TemporaryDirectory(prefix='nvmtl-bind-log-') as t:
        p = pathlib.Path(t)
        (p / 't.c').write_text(FIXTURE % block)
        r = subprocess.run(['clang', '-O0', str(p / 't.c'), '-o', str(p / 't')], capture_output=True, text=True, timeout=120)
        if r.returncode:
            print(r.stderr[-1500:]); return None
        return subprocess.run([str(p / 't')], capture_output=True, text=True, timeout=30)


ok = True
def arm(name, cond):
    global ok
    print(('ok   ' if cond else 'FAIL ') + name); ok &= bool(cond)

prod = run_block(BLOCK)
arm('the production block compiles and every count holds', prod is not None and prod.returncode == 0)
if prod is not None: print(prod.stdout.rstrip())
arm('the production block builds no string per bind', not per_bind_string(BLOCK))
no_table = BLOCK.replace('for (int q = 0; q < nseen; q++) if (seen[q] == k) { fresh = NO; break; }', '')
assert no_table != BLOCK
neg = run_block(no_table)
arm('NEG: without the table lookup every bind reports and the fixture fails', neg is not None and neg.returncode != 0)
arm('NEG: a per-bind string in the block is caught', per_bind_string(BLOCK + ' NSString *s = [NSString stringWithFormat:@"x"];'))
sys.exit(0 if ok else 1)
