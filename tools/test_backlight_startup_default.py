#!/usr/bin/env python3
"""A start-up request for full brightness does not overwrite the saved level (issue 525).

The display stack sends "maximum" as its first request at every start; the driver stored it, so the laptop came up at 100
percent after every reboot. The real predicate is compiled from nvrm_off.h. Arms: the first maximum request with a lower saved
level is a start-up default; a maximum after the user moved the level is a choice; an intermediate level is a choice; without a
saved level there is nothing to protect. Control: the old behaviour, which treated every request as a choice, fails the first
arm. Whether the panel then keeps its level across a reboot needs that laptop."""
import pathlib, re, subprocess, tempfile
root = pathlib.Path(__file__).resolve().parents[1]
h = (root / 'kexts/NVRMFB/nvrm_off.h').read_text()
src = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
m = re.search(r'static inline bool nvrm_backlight_startup_default\(.*?\n}\n', h, re.S)
assert m, 'the start-up default predicate is gone (#525)'
assert 'nvrm_backlight_startup_default(userRequest, (UInt32)level' in src and 'if (startupDefault) {' in src, 'the framebuffer no longer uses the predicate'
mx = re.search(r'kNVRMBacklightMax\s*=\s*(0x[0-9A-Fa-f]+|\d+)', h) or re.search(r'kNVRMBacklightMax[^=]*=\s*(0x[0-9A-Fa-f]+|\d+)', h)
assert mx, 'cannot read the maximum level'
fx = '''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint32_t UInt32; typedef int32_t SInt32;
static const UInt32 kNVRMBacklightMax = %s;
%s
int main(void) {
    const UInt32 M = kNVRMBacklightMax;
    assert(nvrm_backlight_startup_default(true, M, true, false, 40));      /* first request is full, saved level is lower */
    assert(!nvrm_backlight_startup_default(true, M, true, true, 40));      /* the user already moved it: a real choice */
    assert(!nvrm_backlight_startup_default(true, M - 1, true, false, 40)); /* an intermediate level is a choice */
    assert(!nvrm_backlight_startup_default(true, M, false, false, 40));    /* no saved level to protect */
    assert(!nvrm_backlight_startup_default(false, M, true, false, 40));    /* power requests are not user requests */
    assert(!nvrm_backlight_startup_default(true, M, true, false, (SInt32)M)); /* saved level is already full */
    return 0;
}
''' % (mx.group(1), m.group(0))
with tempfile.TemporaryDirectory() as d:
    f = pathlib.Path(d) / 't.c'; f.write_text(fx)
    subprocess.run(['cc', '-Wall', str(f), '-o', d + '/t'], check=True); subprocess.run([d + '/t'], check=True)
    f.write_text(fx.replace('return userRequest && haveSaved', 'return 0 && haveSaved'))
    subprocess.run(['cc', str(f), '-o', d + '/c'], check=True)
    assert subprocess.run([d + '/c'], stderr=subprocess.DEVNULL).returncode != 0, 'control: the old behaviour must fail the first arm'
print('PASS: the start-up full-brightness request is not stored; real choices still are')
