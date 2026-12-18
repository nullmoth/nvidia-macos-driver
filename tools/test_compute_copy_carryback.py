#!/usr/bin/env python3
"""A compute kernel's writes into a copy-bound unaligned buffer are carried back, changed bytes only (issue 498).

The plugin binds an unaligned range through a copy; the copy was never read back, so a kernel's output vanished. The carry
loop is taken from the source text and compiled as it is. Arms: a written byte lands in the real buffer; a byte somebody else
wrote to the real buffer meanwhile is NOT undone (the reason only changed bytes move); the control is a whole-range copy,
which does undo it and must be caught by the same arm."""
import pathlib, re, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
src = (root / 'plugin/NVMTLObjects.m').read_text()
m = re.search(r'for \(size_t k = 0; k < n; k\+\+\) if \(now\[k\] != was\[k\]\) dst\[k\] = now\[k\];', src)
assert m, 'the changed-bytes-only carry loop is gone (#498)'
assert 'addCompletedHandler' in src[m.start() - 700:m.start()], 'the carry must run when the command buffer completes'
assert 'NSData *orig = [NSData dataWithBytes:' in src, 'the encode-time snapshot is gone'
fx = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#ifdef WHOLE
#define CARRY memcpy(dst, now, n);
#else
#define CARRY %s
#endif
int main(void) {
    enum { n = 16 };
    uint8_t home[n], copy[n], orig[n];
    for (int k = 0; k < n; k++) home[k] = orig[k] = (uint8_t)k;
    memcpy(copy, orig, n);
    copy[3] = 0xAA;            /* the kernel writes byte 3 of its copy */
    home[9] = 0x55;            /* another writer changes byte 9 of the real buffer meanwhile */
    const uint8_t *now = copy, *was = orig; uint8_t *dst = home;
    CARRY
    assert(home[3] == 0xAA);   /* the kernel's output arrived */
    assert(home[9] == 0x55);   /* the other writer was not undone */
    return 0;
}
''' % m.group(0)
with tempfile.TemporaryDirectory() as d:
    f = pathlib.Path(d) / 't.c'; f.write_text(fx)
    subprocess.run(['cc', '-Wall', str(f), '-o', d + '/t'], check=True); subprocess.run([d + '/t'], check=True)
    subprocess.run(['cc', '-DWHOLE', str(f), '-o', d + '/w'], check=True)
    assert subprocess.run([d + '/w'], stderr=subprocess.DEVNULL).returncode != 0, 'control: a whole-range copy must lose the other writer\'s byte'
print('PASS: kernel writes carried back, concurrent writes kept, whole-range copy refused')
