#!/usr/bin/env python3
"""Reads `nm -m` output of libvulkan_nouveau.dylib on stdin and checks its undefined symbols.

A strong undefined symbol looked up at run time makes dlopen fail in WindowServer: always an error. A weak one is
resolved by dyld at launch of every process that loads the library (#682: 2,964 of them cost 0.22 s per process), so
the count may only go down: the ceiling is the number in the file named by --ceiling-file, and a build with no such file
only reports. Exit 0 ok, 5 strong unresolved, 7 over the ceiling.

usage: nm -m lib.dylib | check_nvk_imports.py [--ceiling-file nvk/WEAK_IMPORTS]   |   check_nvk_imports.py --selftest"""
import pathlib, sys


def classify(text):
    strong, weak = [], []
    for line in text.splitlines():
        if '(undefined)' not in line or 'dynamically looked up' not in line:
            continue
        (weak if ' weak ' in line else strong).append(line.strip())
    return strong, weak


def check(text, ceiling):
    strong, weak = classify(text)
    if strong:
        return 5, 'STOP: unresolved strong references (dlopen fails in WindowServer):\n' + '\n'.join(strong)
    if ceiling is not None and len(weak) > ceiling:
        return 7, f'STOP: {len(weak)} weak dynamically looked up imports, more than the {ceiling} in the ceiling file'
    return 0, f'weak dynamically looked up imports {len(weak)}' + (f' (ceiling {ceiling})' if ceiling is not None else ' (no ceiling file)')


def selftest():
    fake = ('0000 (undefined) external _malloc (from libSystem)\n'
            '0000 (undefined) weak external _foo (dynamically looked up)\n'
            '0000 (undefined) weak external _bar (dynamically looked up)\n'
            '0000 (__TEXT,__text) external _defined\n')
    strong = fake + '0000 (undefined) external _baz (dynamically looked up)\n'
    cases = [('weak only, no ceiling', check(fake, None)[0] == 0), ('weak under ceiling', check(fake, 2)[0] == 0),
             ('weak over ceiling', check(fake, 1)[0] == 7), ('a strong unresolved stops', check(strong, 99)[0] == 5),
             ('libSystem and defined symbols are not counted', len(classify(fake)[1]) == 2 and not classify(fake)[0]),
             ('an empty listing is ok and counts 0', check('', 0) == (0, 'weak dynamically looked up imports 0 (ceiling 0)'))]
    bad = 0
    for name, ok in cases:
        print(('ok   ' if ok else 'FAIL ') + name)
        bad += 0 if ok else 1
    return 1 if bad else 0


if __name__ == '__main__':
    if '--selftest' in sys.argv:
        sys.exit(selftest())
    ceiling = None
    if '--ceiling-file' in sys.argv:
        f = pathlib.Path(sys.argv[sys.argv.index('--ceiling-file') + 1])
        if f.exists():
            ceiling = int(f.read_text().split()[0])
    code, msg = check(sys.stdin.read(), ceiling)
    print(msg)
    sys.exit(code)
