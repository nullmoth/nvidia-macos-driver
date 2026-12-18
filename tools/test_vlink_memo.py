#!/usr/bin/env python3
"""nvmtl_needs_visible_link asks the translator once per AIR text, not on every newFunctionWithName: call (#567).

VideoToolbox's pixel-transfer shaders (System Settings > Displays thumbnails) were scanned to the end of their text on each
call. The production memo (plugin/NVMTLLibraryLoad.m, g_vlink_memo through nvmtl_needs_visible_link) runs here with the
uncached query replaced by a counting stand-in. Arms: a definite answer is asked once; an indefinite answer (the
translator could not answer) is NOT kept, so a failed query never reads as "no references"; an empty text bypasses the
memo. Negative controls: the memo lookup removed, and the definite guard removed, must each fail the fixture."""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'plugin/NVMTLLibraryLoad.m').read_text()
a = source.index('static NSMapTable<NSString *, NSNumber *> *g_vlink_memo;')
b = source.index('static BOOL nvmtl_needs_visible_link_uncached(NSString *air, NSString *why, BOOL *definite)\n{', a)
BLOCK = source[a:b]

FIXTURE = r'''
#import <Foundation/Foundation.h>
#include <os/lock.h>
#include <stdio.h>
static unsigned calls;
%s
static BOOL nvmtl_needs_visible_link_uncached(NSString *air, NSString *why, BOOL *definite) {
    calls++;
    if (definite) *definite = [air hasPrefix:@"def"];
    return [air hasSuffix:@"yes"];
}
static unsigned errors;
static void check(int ok, const char *name) { printf("%%s %%s\n", ok ? "ok  " : "FAIL", name); if (!ok) errors++; }
int main(void) { @autoreleasepool {
    NSString *t = [NSString stringWithFormat:@"def-%%d-yes", 1];
    check(nvmtl_needs_visible_link(t, nil) == YES && calls == 1, "first ask runs the query and returns its answer");
    check(nvmtl_needs_visible_link(t, nil) == YES && nvmtl_needs_visible_link(t, nil) == YES && calls == 1, "later asks for the same text do not run it again");
    NSString *u = [NSString stringWithFormat:@"def-%%d-no", 2];
    calls = 0;
    check(nvmtl_needs_visible_link(u, nil) == NO && nvmtl_needs_visible_link(u, nil) == NO && calls == 1, "a definite 'no references' is kept too");
    NSString *w = [NSString stringWithFormat:@"ind-%%d-yes", 3];
    calls = 0;
    nvmtl_needs_visible_link(w, nil); nvmtl_needs_visible_link(w, nil);
    check(calls == 2, "an indefinite answer is not kept: the translator is asked again");
    calls = 0;
    nvmtl_needs_visible_link(@"", nil); nvmtl_needs_visible_link(@"", nil);
    check(calls == 2, "an empty text never enters the memo");
    printf("%%s: %%u failures\n", errors ? "FAIL" : "PASS", errors);
    return errors ? 1 : 0;
} }
'''


def run_block(block):
    with tempfile.TemporaryDirectory(prefix='nvmtl-vlink-memo-') as t:
        p = pathlib.Path(t)
        (p / 't.m').write_text(FIXTURE % block)
        r = subprocess.run(['xcrun', 'clang', '-fobjc-arc', '-O0', str(p / 't.m'), '-framework', 'Foundation', '-o', str(p / 't')],
                           capture_output=True, text=True, timeout=200)
        if r.returncode:
            print(r.stderr[-1500:]); return None
        return subprocess.run([str(p / 't')], capture_output=True, text=True, timeout=30)


ok = True
def arm(name, cond):
    global ok
    print(('ok   ' if cond else 'FAIL ') + name); ok &= bool(cond)

prod = run_block(BLOCK)
arm('the production memo compiles and every count holds', prod is not None and prod.returncode == 0)
if prod is not None: print(prod.stdout.rstrip())
no_lookup = BLOCK.replace('if (hit) return hit.boolValue;', '')
no_guard = BLOCK.replace('if (definite) {', 'if (1) {')
assert no_lookup != BLOCK and no_guard != BLOCK
n1 = run_block(no_lookup); n2 = run_block(no_guard)
arm('NEG: with the memo lookup removed the fixture fails', n1 is not None and n1.returncode != 0)
arm('NEG: with the definite guard removed (an indefinite answer kept) the fixture fails', n2 is not None and n2.returncode != 0)
sys.exit(0 if ok else 1)
