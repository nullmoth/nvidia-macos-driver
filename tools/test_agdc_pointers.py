#!/usr/bin/env python3
"""AGDC's 0x980 reply gives kernel object pointers only to kernel threads, root and the window server.

The caller test is lifted from nvrm-agdc.cpp and run in both directions (uid 0 and 88 see pointers; 501, 65 and
4294967294 'nobody' do not). The source check proves the scrub runs after the reply is filled and before it returns,
and covers every framebuffer slot. A mutant that lets every uid through must fail the arms."""
import pathlib, re, subprocess, tempfile, sys
root = pathlib.Path(__file__).resolve().parents[1]
src = (root / 'kexts/NVRMAGDC/nvrm-agdc.cpp').read_text()

# order inside the 0x980 branch: fill -> maxFramebuffers out -> scrub -> return
b = src.index('if (cmd == 0x980) {'); e = src.index('return kIOReturnSuccess;', src.index('gAgdcMaxFBOut = (int)c->maxFramebuffers;', b))
branch = src[b:e]
assert branch.count('c->pciDevice = fPci') == 2, 'both fill paths set pciDevice before the scrub'
scrub = branch.index('if (!nvrmAgdcCallerSeesPointers((unsigned)kauth_getuid()))')
assert scrub > branch.index('c->framebuffer[i] = gAgdcFB[i]') and scrub > branch.index('c->framebuffer[0] = fFB')
assert 'c->pciDevice = nullptr;' in branch[scrub:]
assert 'i < sizeof c->framebuffer / sizeof c->framebuffer[0]' in branch[scrub:], 'every slot, not only the started ones'

a = src.index('static inline int nvrmAgdcCallerSeesPointers'); fn = src[a:src.index('\n', a) + 1]
ARMS = r'''
#include <cstdio>
int main() {
    int bad = 0;
    struct { unsigned uid; int want; const char *who; } t[] = {
        {0, 1, "kernel thread / root"}, {88, 1, "window server"}, {501, 0, "console user"},
        {65, 0, "system daemon"}, {4294967294u, 0, "nobody"}, {89, 0, "uid next to the window server"} };
    for (auto &x : t) { int got = nvrmAgdcCallerSeesPointers(x.uid);
        if (got != x.want) { bad++; std::printf("FAIL %s uid %u got %d\n", x.who, x.uid, got); } }
    std::printf(bad ? "FAILED %d\n" : "PASS: pointers only for uid 0 and 88\n", bad);
    return bad != 0;
}
'''


def run(fn_text):
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d); (d / 't.cpp').write_text(fn_text + ARMS)
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Werror', str(d / 't.cpp'), '-o', str(d / 't')], check=True)
        return subprocess.run([str(d / 't')]).returncode


assert run(fn) == 0
mutant = fn.replace('return uid == 0 || uid == 88;', 'return 1;')
assert mutant != fn and run(mutant) != 0, 'the mutant that shows pointers to everyone must fail'
print('PASS: mutant caught')
