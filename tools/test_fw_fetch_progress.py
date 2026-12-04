#!/usr/bin/env python3
"""The firmware package download shows progress and resumes a dropped transfer (issue 598).

The installer sat on "installing" for minutes with nothing moving. Checked on package/fw_fetch.sh: a progress line every 15 s
while curl runs, resume with -C -, eight tries with a growing pause, and a hard failure after the last. Controls: removing the
progress line, the resume flag or the failure each fails the same check. Whether a slow link finishes needs that network."""
import pathlib
root = pathlib.Path(__file__).resolve().parents[1]
t = (root / 'package/fw_fetch.sh').read_text()

def ok(s):
    needs = ['for i in 1 2 3 4 5 6 7 8; do', '-C - -o "$T/driver.run"', '[ $((tick % 15)) = 0 ]',
             'echo "   downloaded $((have / 1048576)) MB of about 550 MB"', 'if wait "$cpid"; then ok=1; break; fi',
             'sleep $((i * 3))', '[ "$ok" = 1 ] || fail "the download from download.nvidia.com did not finish']
    return all(n in s for n in needs)

assert ok(t), 'the firmware download lost its progress, resume or failure path (#598)'
for cut in ('-C - -o "$T/driver.run"', 'echo "   downloaded $((have / 1048576)) MB of about 550 MB"', '[ "$ok" = 1 ] || fail'):
    assert not ok(t.replace(cut, '', 1)), 'control: removing this must fail the check: ' + cut
print('PASS: progress every 15 s, resume with -C, eight tries, hard failure after the last')
