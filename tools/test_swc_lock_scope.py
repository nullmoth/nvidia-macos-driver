#!/usr/bin/env python3
import re
import sys
from pathlib import Path

root = Path(__file__).resolve().parent.parent
objects = (root / 'plugin/NVMTLObjects.m').read_text()


def body(name):
    m = re.search(r'\nstatic void ' + re.escape(name) + r'\([^)]*\)\n\{\n', objects)
    if not m:
        sys.exit(f'FAIL: {name} not found')
    end = objects.index('\n}\n', m.end())
    return objects[m.end():end]


def locked_spans(text):
    spans, depth, start = [], 0, 0
    for t in re.finditer(r'os_unfair_lock_(lock|unlock)\(&gSwcLock\)', text):
        if t.group(1) == 'lock':
            if depth == 0:
                start = t.end()
            depth += 1
        else:
            depth -= 1
            if depth == 0:
                spans.append((start, t.start()))
    return spans


failures = []
for name, needles in (('nvmtl_swc_sync_in', ('nvmtl_swc_diff_locked', 'nvmtl_vk_copy_buffer_batch')),
                      ('nvmtl_buffers_sync_in', ('nvmtl_swc_diff_locked', 'nvmtl_vk_copy_buffer_batch')),
                      ('nvmtl_swc_sync_out', ('nvmtl_vk_copy_buffer(', 'nvmtl_swc_after_complete')),
                      ('nvmtl_buffer_sync_out_batch', ('nvmtl_vk_copy_buffer_batch', 'nvmtl_swc_after_complete'))):
    text = body(name)
    spans = locked_spans(text)
    for needle in needles:
        hits = [m.start() for m in re.finditer(re.escape(needle), text)]
        if not hits:
            failures.append(f'{name}: no {needle}')
        for h in hits:
            if not any(a <= h < b for a, b in spans):
                failures.append(f'{name}: {needle} outside gSwcLock')

diff = body('nvmtl_swc_diff_locked')
if 'os_unfair_lock' in diff or 'nvmtl_swc_before_submit' not in diff:
    failures.append('nvmtl_swc_diff_locked: must diff without taking the lock itself')
if 'nvmtl_swc_pre_flush' in objects or 't_swc_pre_batch' in objects:
    failures.append('working-copy uploads deferred past the lock that hashed them')

if failures:
    print('FAIL:\n  ' + '\n  '.join(failures))
    sys.exit(1)
print('PASS: working-copy diff, upload and copy-back all inside gSwcLock')
