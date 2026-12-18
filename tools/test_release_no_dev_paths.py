#!/usr/bin/env python3
"""A release plugin holds no development request path (plugin/nvmtl_devtmp.h).

The plugin used to carry the names of its request files (/tmp/nvmtl-dump-request, -trace-request, -noseed, -passtime-request) in
every build and refuse them at run time (nvmtl_rel_access). A refusal is a redirect: the strings stay in the binary, and the next
edit that forgets the redirect turns a release plugin into one that reads files anyone can create in /tmp. Now the preprocessor
drops them: this test preprocesses the release translation unit (-DNVMTL_RELEASE=1) and greps the result.

Needs a Mac with clang and the macOS SDK, and the Vulkan headers (the plugin build's -I); it is UNKNOWN, not a pass, where they are
missing: set NVMTL_VULKAN_INCLUDE to the include directory. The negative controls: the same grep finds the names in the dev build
of the same unit, and in a planted literal."""
import os, pathlib, re, subprocess, sys, tempfile

root = pathlib.Path(__file__).resolve().parents[1]
plugin = root / 'plugin'
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


REQUEST_NAMES = ['nvmtl-dump-request', 'nvmtl-trace-request', 'nvmtl-trace-big', 'nvmtl-trace-huge', 'nvmtl-trace-long',
                 'nvmtl-trace-%d', 'nvmtl-noseed', 'nvmtl-passtime-request']


def held(text):
    return [n for n in REQUEST_NAMES if n in text]


# 1. the grep itself, on a planted literal (a check that cannot find a known hit says nothing)
check('negative control: the grep finds a planted request name', held('x = access("/tmp/nvmtl-dump-request", 0);') == ['nvmtl-dump-request'])
check('the grep finds nothing in clean text', held('int main(void) { return 0; }') == [])

# 2. the macro, on its own (no SDK needed)
macro_c = '#include "nvmtl_devtmp.h"\nint a = access(NVMTL_DEVTMP("/tmp/nvmtl-dump-request"), 0);\n'
def cpp(src, *flags, extra=()):
    with tempfile.TemporaryDirectory() as d:
        f = pathlib.Path(d) / 't.c'
        f.write_text(src)
        r = subprocess.run(['clang', '-E', '-P', f'-I{plugin}', *flags, *extra, str(f)], capture_output=True, text=True, timeout=300)
        return r
r = cpp(macro_c, '-DNVMTL_RELEASE=1')
check('the macro drops its argument in a release build', r.returncode == 0 and 'nvmtl' not in r.stdout and 'access("", 0)' in r.stdout, r.stderr[:200])
r = cpp(macro_c, '-DNVMTL_RELEASE=0')
check('negative control: the macro keeps it in a dev build', r.returncode == 0 and '"/tmp/nvmtl-dump-request"' in r.stdout, r.stderr[:200])

# 3. no bare literal in the sources outside the macro (an edit that forgets the macro is caught before any build)
ALLOWED_BARE = ('"/tmp/nvmtl-"', '"/private/tmp/nvmtl-"', '"/private/tmp/nvmtl-off.log"')   # the release redirect's prefixes and the off-process log
def bare_dev_paths(text):
    out = []
    for n, line in enumerate(text.split('\n'), 1):
        st = line.lstrip()
        if st.startswith(('//', '/*', '*')):
            continue
        for m in re.finditer(r'"/(?:private/)?tmp/nvmtl-[^"]*"', line):
            if m.group(0) in ALLOWED_BARE or line[:m.start()].endswith('NVMTL_DEVTMP('):
                continue
            out.append(n)
    return out
planted = 'access("/tmp/nvmtl-dump-request", F_OK);\naccess(NVMTL_DEVTMP("/tmp/nvmtl-dump-request"), F_OK);\n'
check('negative control: a bare request path is caught, a wrapped one is not', bare_dev_paths(planted) == [1])
# the one allowed exception inside nvtrace_emit is the output name, which sits in a branch compiled only for dev builds
objs = (plugin / 'NVMTLObjects.m').read_text()
DEF = 'static void nvtrace_emit(const char *fmt, ...) {'   # the prototype near the top of the file has no body
assert objs.count(DEF) == 1, 'nvtrace_emit definition anchor'
emit = objs[objs.index(DEF):]
emit = emit[:emit.index('\n}\n')]
check('the trace output name sits in the #else branch of a NVMTL_RELEASE conditional', '#if NVMTL_RELEASE' in emit
      and emit.index('#else') < emit.index('/tmp/nvmtl-trace-%d.txt') < emit.index('#endif'))
scanned, offenders = 0, []
for f in sorted(list(plugin.glob('*.m')) + list(plugin.glob('*.c')) + list(plugin.glob('*.h')) + list(plugin.glob('*.inc'))):
    text = f.read_text(errors='replace')
    scanned += 1
    if f.name == 'NVMTLObjects.m':
        text = text.replace('"/tmp/nvmtl-trace-%d.txt"', '')   # the one literal covered by the arm above
    b = bare_dev_paths(text)
    if b:
        offenders.append(f'{f.name}:' + ','.join(map(str, b[:6])))
check('no plugin source names a development request path outside the macro', scanned > 20 and not offenders, ' '.join(offenders) or f'{scanned} files')

# 4. the preprocessed translation unit, release and dev
vk = pathlib.Path(os.environ.get('NVMTL_VULKAN_INCLUDE', pathlib.Path.home() / 'Vulkan-Headers/include'))
def tu(release):
    cmd = ['xcrun', 'clang', '-E', '-P', '-x', 'objective-c', '-fobjc-arc', '-arch', 'x86_64', '-mmacosx-version-min=15.0',
           f'-DNVMTL_RELEASE={1 if release else 0}', f'-I{plugin}', f'-I{vk}', str(plugin / 'NVMTLDevice.m')]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=900)
rel, dev = tu(True), tu(False)
if rel.returncode or dev.returncode:
    print('UNKNOWN: could not preprocess the plugin translation unit (clang/SDK/Vulkan headers):')
    print((rel.stderr or dev.stderr)[-600:])
    sys.exit(2)
check('negative control: the DEV build of the same unit holds every request name', sorted(held(dev.stdout)) == sorted(REQUEST_NAMES), held(dev.stdout))
check('the RELEASE build of the unit holds none of them', held(rel.stdout) == [], held(rel.stdout))
check('the release unit carries the release marker and not the dev one', 'NVMTL_FLAVOR=release' in rel.stdout and 'NVMTL_FLAVOR=dev' not in rel.stdout)
check('the dev unit carries the dev marker and not the release one', 'NVMTL_FLAVOR=dev' in dev.stdout and 'NVMTL_FLAVOR=release' not in dev.stdout)
check('the release redirect is still compiled in (defence in depth)', 'nvmtl_rel_devpath' in rel.stdout)

print('FAILED' if fails else 'PASS')
sys.exit(1 if fails else 0)
