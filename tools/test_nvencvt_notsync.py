#!/usr/bin/env python3
"""#388 #358: remote-desktop apps (UU Remote and others) never found a keyframe because the encoder marked every keyframe
"NotSync = false". Apple's encoders leave the key out of a keyframe's attachments and set NotSync = true only on the others
(CHANGELOG.md 2.5.5, measured by the reporters). The vendored encoder (vendor/nvenc/vt/nvencvt.c, 04f6185b) wrote false on
keyframes again.

Host test on the source of the attachment block: a keyframe path that sets NotSync at all is rejected, a non-keyframe sets it
true. The control is the vendored line as it was; the same detector must reject it. What a host cannot show: that an app now
finds a keyframe (needs a card and a client); listed at the end.

usage: test_nvencvt_notsync.py [repo root]"""
import pathlib, re, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'vendor/nvenc/vt/nvencvt.c').read_text()
F = []
def arm(n, ok, d=''):
    print(('ok   ' if ok else 'FAIL ') + n + (f' ({d})' if d else ''))
    if not ok: F.append(n)

def bad(text):
    """reasons the NotSync handling is wrong"""
    lines = [l for l in text.splitlines() if 'kCMSampleAttachmentKey_NotSync' in l and not l.lstrip().startswith('//')]
    if len(lines) != 1: return [f'{len(lines)} NotSync sites']
    l = lines[0]
    p = []
    if 'kCFBooleanFalse' in l: p.append('writes false')
    if not re.search(r'if \(!fr->idr\)', l): p.append('not limited to non-keyframes')
    if 'kCFBooleanTrue' not in l: p.append('never marks a non-keyframe')
    return p

arm('a keyframe gets no NotSync key; a non-keyframe gets true', not bad(src), '; '.join(bad(src)))
old = src.replace('        if (!fr->idr) CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);\n',
                  '        CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, fr->idr ? kCFBooleanFalse : kCFBooleanTrue);\n')
arm('control: the vendored line as it was (false on a keyframe) is rejected', old != src and len(bad(old)) >= 2, str(bad(old)))
arm('DependsOnOthers is untouched by this change', 'kCMSampleAttachmentKey_DependsOnOthers, fr->idr ? kCFBooleanFalse : kCFBooleanTrue' in src)
print('NOT PROVEN offline: that UU Remote (or any client) now finds the keyframe: needs an RTX card and the client.')
print('FAILED' if F else 'all ok'); sys.exit(1 if F else 0)
