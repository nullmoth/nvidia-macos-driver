#!/usr/bin/env python3
"""P0 capacity diagnostics for the NVRMFB grant allocation table (4096 slots).

The table's insert failure used to be silent: vramGrant/vramGrantSysmem unmapped and freed the new object and
returned failure, with no dedicated counter, no log or occupancy report. These checks compile the header and
verify used() counts insert/remove/take/clear, then check the source declares the failure counter, occupancy sysctl
and throttled logs in both grant paths. The negative control removes the counter/log from a copy and must be caught.
"""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
tab = (root / 'kexts/NVRMFB/fb/nvrm-allocation-table.h').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


check('NVRMAllocationTable exposes used()', 'unsigned used() const' in tab and 'entries[i].memory' in tab)
check('NVRMFB has insert-failure counter and occupancy sysctl',
      'static volatile SInt64 gCntVramInsertFail;' in fb and
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_insert_fail,\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvrmfb_vram_table_used,\s*CTLTYPE_INT \| CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_insert_fail)' in fb and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_table_used)' in fb)
grant = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
sysg = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrantSysmem(', '\n}\n')
check('vramGrant counts and logs insert failure with table occupancy',
      'OSAddAtomic64(1, &gCntVramInsertFail)' in grant and 'gAllocations.used()' in grant and
      'allocation table insert FAILED' in grant and 'table_used=%u/4096' in grant)
check('vramGrantSysmem counts and logs insert failure with table occupancy',
      'OSAddAtomic64(1, &gCntVramInsertFail)' in sysg and 'gAllocations.used()' in sysg and
      'SYSMEM allocation table insert FAILED' in sysg and 'table_used=%u/4096' in sysg)
check('insert-failure logging is throttled (first 8 then every 256th; CE and temporary-map insert sites)',
      grant.count('(nFail & 255) == 0') == 2 and sysg.count('(nFail & 255) == 0') == 1)
check('table_used handler returns gAllocations.used() read-only',
      'int v = (int)gAllocations.used();' in fb and 'sysctl_handle_int(oidp, &v, 0, req)' in fb and
      'nvrmfb_vram_table_used_sysctl, "I", "NVRMFB grant allocation table slots in use' in fb)

# compiled behavioural test: used() follows insert/remove/take, full insert returns 0 and leaves occupancy full
cxx = '/usr/bin/clang++' if pathlib.Path('/usr/bin/clang++').exists() else (shutil.which('clang++') or shutil.which('c++'))
if not cxx:
    check('clang++ is available for the allocation-table used() test', False)
else:
    cpp = r'''
#include "nvrm-allocation-table.h"
struct Mem { int id; };
int main() {
    NVRMAllocationTable<Mem, 2> t;
    if (t.used() != 0) return 1;
    Mem a{1}, b{2}, c{3};
    unsigned long long ca = t.insert(&a, 10), cb = t.insert(&b, 20);
    if (!ca || !cb || t.used() != 2) return 2;
    if (t.insert(&c, 30) != 0 || t.used() != 2) return 3;       // full: fail, occupancy unchanged
    if (!t.remove(&a, ca) || t.used() != 1) return 4;
    unsigned long long bytes = 0; bool mapped = false, sys = false; void *kva = nullptr; unsigned long long phys = 0;
    if (!t.setMapping(&b, cb, (void *)0x1000, 0x2000) || t.used() != 1) return 5;
    if (!t.take(&b, cb, &bytes, &mapped, &kva, &phys, &sys) || t.used() != 0) return 6;
    if (t.used() != 0 || t.remove(&b, cb)) return 7;
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='nm-table-guard-') as td:
        src = pathlib.Path(td) / 't.cpp'; exe = pathlib.Path(td) / 't'; src.write_text(cpp)
        b = subprocess.run([cxx, '-std=c++17', '-Wall', '-Werror', '-I', str(root / 'kexts/NVRMFB/fb'), str(src), '-o', str(exe)],
                           capture_output=True, text=True)
        if b.returncode:
            check('allocation-table used() behavioural test builds', False, (b.stdout + b.stderr)[-300:])
        else:
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            check('used() counts live slots; full insert fails without changing occupancy; remove/take decrement',
                  r.returncode == 0, f'exit {r.returncode}')

# negative controls: an older source without the counter/log or used() fails the detector
def table_problems(src, header):
    p = []
    if 'unsigned used() const' not in header: p.append('no used()')
    if 'gCntVramInsertFail' not in src: p.append('no insert failure counter')
    g = bounds(src, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
    s = bounds(src, 'bool NVRMNVDAFramebuffer::vramGrantSysmem(', '\n}\n')
    if 'OSAddAtomic64(1, &gCntVramInsertFail)' not in g: p.append('no grant counter')
    if 'OSAddAtomic64(1, &gCntVramInsertFail)' not in s: p.append('no sysmem counter')
    if 'allocation table insert FAILED' not in g: p.append('no grant log')
    if 'SYSMEM allocation table insert FAILED' not in s: p.append('no sysmem log')
    return p


check('current source passes the table-guard detector', table_problems(fb, tab) == [])
old_fb = fb.replace('OSAddAtomic64(1, &gCntVramInsertFail)', '0')
check('control: removing the insert-failure counter is rejected', table_problems(old_fb, tab) != [])
old_tab = tab.replace('unsigned used() const', 'unsigned remaining() const')
check('control: removing used() is rejected', table_problems(fb, old_tab) != [])
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
