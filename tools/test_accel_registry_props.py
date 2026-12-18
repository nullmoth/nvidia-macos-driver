#!/usr/bin/env python3
"""#379 #384: the accelerator publishes IOAccelRevision and IOVARendererID the way Apple's accelerators do, because game engines
walk the IOAccelerator services to choose the GPU and read both (fix 745a221e, 2.9; it had no test).

Host test on the source: both properties are set in the accelerator's start path, only when nothing else set them, before the
service is registered (a client can match the moment registerService runs). The control removes the two lines from the same
text and checks the detector reports them missing, so a detector that passes everything cannot pass this test.

usage: test_accel_registry_props.py [repo root]"""
import pathlib, re, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)

def check(text):
    """(missing, problems) for the two properties in the start path"""
    prob = []
    for key in ('IOAccelRevision', 'IOVARendererID'):
        m = re.search(r'if \(!getProperty\("%s"\)\) setProperty\("%s", ' % (key, key), text)
        if not m: prob.append(key + ' is not set only-if-absent'); continue
        reg = text.find('registerService()', m.end())
        if reg < 0 or reg - m.end() > 600: prob.append(key + ' is not set just before registerService')
    return prob

arm('both properties are set only when absent, just before registerService', not check(src), '; '.join(check(src)))
arm('IOVARendererID carries the accelerator count in its low 16 bits (two GPUs get different ids)',
    '0x01020000ULL | (gAccelTab.count() & 0xffff)' in src)
ctl = re.sub(r'\n[^\n]*if \(!getProperty\("IOAccelRevision"\)\)[^\n]*', '', src)
ctl = re.sub(r'\n[^\n]*if \(!getProperty\("IOVARendererID"\)\)[^\n]*', '', ctl)
arm('control: the same file without the two lines is reported as missing both', len(check(ctl)) == 2, str(check(ctl)))
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
