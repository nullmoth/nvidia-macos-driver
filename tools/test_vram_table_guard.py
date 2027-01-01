#!/usr/bin/env python3
"""P0/P3B-2 capacity diagnostics for the NVRMFB grant allocation table (16384 slots with a hash index).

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


check('NVRMAllocationTable exposes O(1) used() and hash chains',
      'unsigned used() const' in tab and 'return usedCount;' in tab and 'heads[Capacity]' in tab and
      'entries[p - 1].memory' in tab and 'freeHead' in tab)
check('NVRMFB has insert-failure counter and occupancy sysctls',
      'static volatile SInt64 gCntVramInsertFail, gCntVramTableHigh, gCntVramTablePeak;' in fb and
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_insert_fail,\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      re.search(r'SYSCTL_PROC\(_debug, OID_AUTO, nvrmfb_vram_table_used,\s*CTLTYPE_INT \| CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_insert_fail)' in fb and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_table_used)' in fb and
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_table_peak,\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_table_peak)' in fb)
grant = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
sysg = bounds(fb, 'bool NVRMNVDAFramebuffer::vramGrantSysmem(', '\n}\n')
check('vramGrant counts and logs insert failure with table occupancy',
      'OSAddAtomic64(1, &gCntVramInsertFail)' in grant and 'gAllocations.used()' in grant and
      'allocation table insert FAILED' in grant and 'table_used=%u/16384' in grant)
check('vramGrantSysmem counts and logs insert failure with table occupancy',
      'OSAddAtomic64(1, &gCntVramInsertFail)' in sysg and 'gAllocations.used()' in sysg and
      'SYSMEM allocation table insert FAILED' in sysg and 'table_used=%u/16384' in sysg)
check('insert-failure logging is throttled (first 8 then every 256th; CE and temporary-map insert sites)',
      grant.count('(nFail & 255) == 0') == 2 and sysg.count('(nFail & 255) == 0') == 1)
check('table_used handler returns gAllocations.used() read-only',
      'int v = (int)gAllocations.used();' in fb and 'sysctl_handle_int(oidp, &v, 0, req)' in fb and
      'nvrmfb_vram_table_used_sysctl, "I", "NVRMFB grant allocation table slots in use (of 16384)' in fb)
check('grant table capacity is 16384 with a one-shot 75% high-water alarm and a real peak counter',
      'kNvrmVramTableCapacity = 16384' in fb and 'kNvrmVramTableHighWater = (kNvrmVramTableCapacity * 3) / 4' in fb and
      'NVRMAllocationTable<struct NvKmsKapiMemory, kNvrmVramTableCapacity> gAllocations' in fb and
      grant.count('vramTableWatch();') >= 2 and 'vramTableWatch();' in sysg and
      re.search(r'SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_table_highwater,\s*CTLFLAG_RD \| CTLFLAG_LOCKED,', fb) is not None and
      'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_table_highwater)' in fb and
      'OSCompareAndSwap64((UInt64)peak, (UInt64)used, (volatile UInt64 *)&gCntVramTablePeak)' in fb and
      'peak = OSAddAtomic64(0, &gCntVramTablePeak);' in fb)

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

# Larger host stress: the same hash table at the shipped capacity holds >4096 live entries and churns free slots.
cpp_big = r'''
#include "nvrm-allocation-table.h"
struct Mem { int id; };
static Mem pool[6000];
static unsigned long long cookies[6000], reused[3000];
int main() {
    static NVRMAllocationTable<Mem, 16384> t;
    for (int i = 0; i < 6000; ++i) {
        pool[i].id = i;
        cookies[i] = t.insert(&pool[i], (unsigned long long)(i + 1));
        if (!cookies[i] || t.used() != (unsigned)(i + 1)) return 1;
    }
    for (int i = 0; i < 6000; ++i)
        if (t.size(&pool[i], cookies[i]) != (unsigned long long)(i + 1)) return 2;
    for (int i = 0; i < 3000; ++i) if (!t.remove(&pool[i], cookies[i])) return 3;
    if (t.used() != 3000) return 4;
    for (int i = 0; i < 3000; ++i) {
        reused[i] = t.insert(&pool[i], 9000 + i); // reuse freed slots with new cookies
        if (!reused[i]) return 5;
    }
    if (t.used() != 6000) return 6;
    for (int i = 0; i < 3000; ++i) if (!t.remove(&pool[i], reused[i])) return 7;
    for (int i = 3000; i < 6000; ++i) if (!t.remove(&pool[i], cookies[i])) return 8;
    if (t.used() != 0 || t.size(&pool[5999], cookies[5999]) != 0) return 9;
    return 0;
}
'''
with tempfile.TemporaryDirectory(prefix='nm-table-capacity-') as td:
    src = pathlib.Path(td) / 'big.cpp'; exe = pathlib.Path(td) / 'big'; src.write_text(cpp_big)
    b = subprocess.run([cxx, '-std=c++17', '-Wall', '-Werror', '-I', str(root / 'kexts/NVRMFB/fb'), str(src), '-o', str(exe)],
                       capture_output=True, text=True)
    if b.returncode:
        check('16384-slot hash table stress test builds', False, (b.stdout + b.stderr)[-300:])
    else:
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        check('16384-slot hash table holds 6000 live entries and reuses freed slots', r.returncode == 0, f'exit {r.returncode}')

# negative controls: an older source without the counter/log or used() fails the detector
def table_problems(src, header):
    p = []
    if 'unsigned used() const' not in header or 'usedCount' not in header: p.append('no used()')
    if 'kNvrmVramTableCapacity = 16384' not in src or 'kNvrmVramTableHighWater' not in src: p.append('no 16384 capacity/high-water guard')
    if 'gCntVramInsertFail' not in src: p.append('no insert failure counter')
    if 'gCntVramTablePeak' not in src or 'nvrmfb_vram_table_peak' not in src: p.append('no table peak counter')
    g = bounds(src, 'bool NVRMNVDAFramebuffer::vramGrant(', '\n}\n')
    s = bounds(src, 'bool NVRMNVDAFramebuffer::vramGrantSysmem(', '\n}\n')
    if 'OSAddAtomic64(1, &gCntVramInsertFail)' not in g: p.append('no grant counter')
    if 'OSAddAtomic64(1, &gCntVramInsertFail)' not in s: p.append('no sysmem counter')
    if g.count('vramTableWatch();') < 2 or 'vramTableWatch();' not in s: p.append('no high-water watch calls')
    if 'allocation table insert FAILED' not in g: p.append('no grant log')
    if 'SYSMEM allocation table insert FAILED' not in s: p.append('no sysmem log')
    return p


check('current source passes the table-guard detector', table_problems(fb, tab) == [])
old_fb = fb.replace('OSAddAtomic64(1, &gCntVramInsertFail)', '0')
check('control: removing the insert-failure counter is rejected', table_problems(old_fb, tab) != [])
old_tab = tab.replace('unsigned used() const', 'unsigned remaining() const')
check('control: removing used() is rejected', table_problems(fb, old_tab) != [])
old_cap = fb.replace('kNvrmVramTableCapacity = 16384', 'kNvrmVramTableCapacity = 4096')
check('control: falling back to the 4096-slot table is rejected', table_problems(old_cap, tab) != [])
old_watch = fb.replace('vramTableWatch();', '/* no watch */')
check('control: dropping the high-water watch calls is rejected', table_problems(old_watch, tab) != [])
old_peak = fb.replace('gCntVramTablePeak', 'gNoPeak')
check('control: removing the peak occupancy counter is rejected', table_problems(old_peak, tab) != [])
print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
