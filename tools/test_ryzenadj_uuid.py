#!/usr/bin/env python3
"""#590 #631: the ryzenadj helper must carry an LC_UUID, or dyld on macOS 26 refuses it ("missing LC_UUID load command") and the
Ryzen power profile never applies. 3.0 linked it with -Wl,-no_uuid. This checks tools/ryzenadj-macos/build.sh, and (on a Mac with
clang and otool) links two tiny programs to show the gate sees the difference: the control, built with -no_uuid, has no
LC_UUID and the build.sh test expression rejects it; a default link has one and passes.

usage: test_ryzenadj_uuid.py [repo root]"""
import pathlib, platform, shutil, subprocess, sys, tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
sh = (root / 'tools/ryzenadj-macos/build.sh').read_text()
F = []


def arm(name, ok, detail=''):
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    if not ok:
        F.append(name)


code = [l for l in sh.splitlines() if not l.lstrip().startswith('#')]
body = '\n'.join(code)
arm('build.sh does not link with -no_uuid', 'no_uuid' not in body)
arm('build.sh stops the build when the binary has no LC_UUID', "otool -l \"$OUT/ryzenadj\" | grep -q LC_UUID ||" in body and 'exit 1' in body)
arm('the gate runs after strip and before the signature (strip must not be able to drop it unseen)',
    0 <= body.index('strip -x') < body.index('LC_UUID') < body.index('entitlements'))
if platform.system() == 'Darwin' and shutil.which('clang') and shutil.which('otool'):
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        (d / 't.c').write_text('int main(void){return 0;}\n')

        def has_uuid(extra):
            out = d / ('with' if not extra else 'without')
            subprocess.run(['clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0', *extra, str(d / 't.c'), '-o', str(out)], check=True)
            subprocess.run(['strip', '-x', str(out)], check=True)
            return subprocess.run(f'otool -l {out} | grep -q LC_UUID', shell=True).returncode == 0
        arm('control: a link with -no_uuid has no LC_UUID (the 3.0 binary), so the gate would stop the build', not has_uuid(['-Wl,-no_uuid']))
        arm('a default link keeps an LC_UUID after strip, so the gate passes', has_uuid([]))
else:
    print('skip the link arms: needs clang and otool on macOS')
print('FAILED' if F else 'all ok')
sys.exit(1 if F else 0)
