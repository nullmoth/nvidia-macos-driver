#!/usr/bin/env python3
"""G13 surface range guard: private surface upload/readback checks mapped pages before copying.

Issue #815 reports Safari crashing in nvmtl_vk_image_read from nvmtlSurfaceOutDirtied: with a 180x180 BGRA
private image (720-byte rows, 180 rows) where the destination pointer landed inside a PROT_NONE guard
region. IOSurfaceLock and the logical alloc-size check passed, but the page was not mapped. The guard
validates the destination range is actually readable/writable in this task before importing or copying,
and skips the publication/upload with a rate-limited diagnostic instead of faulting.

Compiles the production helper block against stand-in IOSurface functions and tests real mmap/protection
layouts; also checks both surface paths call the guard before any GPU/CPU copy.
"""
import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'plugin/NVMTLObjects.m').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


BEGIN = '// G13 surface range guard BEGIN'
END = '// G13 surface range guard END'
if BEGIN not in src or END not in src:
    print('FAIL G13 surface range guard helper block is missing')
    sys.exit(1)
helpers = src[src.index(BEGIN) + len(BEGIN):src.index(END)]

# Both upload and readback paths must guard before the imported-page copy or CPU fallback.
in_start = src.index('- (void)nvmtlSurfaceIn {')
in_end = src.index('// A re-mark after', in_start)
surface_in = src[in_start:in_end]
out_start = src.index('- (BOOL)nvmtlSurfaceOutDirtied:(BOOL)dirtied {')
out_end = src.index('\n- (NSUInteger)width', out_start)
surface_out = src[out_start:out_end]

check('surface-in validates a readable mapping before importing or copying',
      'nvmtl_iosurface_range_access(r->_surf, base, row, r->_i.w, r->_i.h, r->_i.bpp, 0)' in surface_in and
      surface_in.index('nvmtl_iosurface_range_access(') < surface_in.index('nvmtl_surfin_import()') <
      surface_in.index('nvmtl_vk_image_write(') and
      'not a mapped readable range - upload skipped' in surface_in)
check('surface-out validates a writable mapping before importing or copying',
      'nvmtl_iosurface_range_access(r->_surf, base, row, r->_i.w, r->_i.h, r->_i.bpp, 1)' in surface_out and
      surface_out.index('nvmtl_iosurface_range_access(') < surface_out.index('nvmtl_surfout_import()') <
      surface_out.index('nvmtl_vk_image_read(') and
      'not a mapped writable range - readback skipped' in surface_out)
check('negative control: the unguarded call sites from issue #815 are not left outside the guard blocks',
      surface_out.index('if (rc) rc = nvmtl_vk_image_read(') >
      surface_out.index('if (!nvmtl_iosurface_range_access(') and
      'if (rc) rc = (base && row) ? nvmtl_vk_image_read(' not in surface_out and
      'if (rc) rc = (base && row) ? nvmtl_vk_image_write(' not in surface_in)
check('guard requires alloc bounds, stride/last-row fit, integer overflow safety and mapped protections',
      'IOSurfaceGetBaseAddress(surf)' in helpers and 'IOSurfaceGetAllocSize(surf)' in helpers and
      'bytes > alloc - off' in helpers and 'SIZE_MAX / elem' in helpers and
      '(SIZE_MAX - last) / row' in helpers and
      'VM_PROT_READ | (need_write ? VM_PROT_WRITE : 0)' in helpers and
      'mach_vm_region_recurse(mach_task_self()' in helpers and '(bi.protection & want) != want' in helpers and
      'mach_port_deallocate' not in helpers)

HARNESS = r'''
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
typedef struct { void *base; size_t alloc; } surf_t;
typedef surf_t *IOSurfaceRef;
static void *IOSurfaceGetBaseAddress(IOSurfaceRef s) { return s->base; }
static size_t IOSurfaceGetAllocSize(IOSurfaceRef s) { return s->alloc; }
''' + helpers + r'''
static int run(surf_t *s, const void *base, size_t row, uint32_t w, uint32_t h, uint32_t bpp, int wr) {
    return nvmtl_iosurface_range_access(s, base, row, w, h, bpp, wr);
}
int main(void) {
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const size_t big = page * 200;
    unsigned char *m = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return 2;
    unsigned char *ro = mmap(NULL, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ro == MAP_FAILED) return 2;
    if (mprotect(m + page * 40, page, PROT_NONE)) return 2;
    /* A real 180x180 BGRA surface: 720-byte rows, 129600 bytes (natural IOSurface alloc size). */
    surf_t s180 = { m, 129600 };
    /* A surface whose reported alloc ends at the guard page: rows that fit succeed, one more row is refused by
       the allocation/geometry check without touching the guard. */
    surf_t sfit = { m, page * 40 };
    /* A surface whose reported alloc spans a guard page beyond the image: the full range mapping check refuses it. */
    surf_t sguard = { m, page * 50 };
    printf("rw_region %d\n", nvmtl_range_access(m, page * 40, 1));
    printf("guard_region %d\n", nvmtl_range_access(m + page * 40, 64, 1));
    printf("cross_guard %d\n", nvmtl_range_access(m + page * 40 - 64, 128, 1));
    printf("ro_read %d\n", nvmtl_range_access(ro, page, 0));
    printf("ro_write %d\n", nvmtl_range_access(ro, page, 1));
    printf("exact_180 %d\n", run(&s180, m, 720, 180, 180, 4, 1));
    printf("exact_180_read %d\n", run(&s180, m, 720, 180, 180, 4, 0));
    printf("over_last_row %d\n", run(&s180, m, 720, 180, 181, 4, 1));        /* h=181 -> 130320 > alloc */
    printf("tail_guard %d\n", run(&sguard, m, 720, 180, 1, 4, 1));            /* image fits, full alloc spans guard */
    printf("tail_fits %d\n", run(&sfit, m, 720, 180, 227, 4, 1));             /* h=227 -> 163440 fits 40 pages */
    printf("past_alloc %d\n", run(&sfit, m, 720, 180, 228, 4, 1));            /* h=228 -> 164160 > 40 pages */
    printf("stride_short %d\n", run(&s180, m, 700, 180, 1, 4, 1));           /* 720 bytes > 700 stride */
    printf("base_before %d\n", run(&s180, m - 1, 720, 1, 1, 4, 1));
    printf("base_past_alloc %d\n", run(&s180, m + 129600, 720, 1, 1, 4, 1));
    printf("zero_dims %d\n", run(&s180, m, 720, 0, 1, 4, 1));
    printf("overflow %d\n", run(&s180, m, (size_t)-1, 180, 180, 4, 1));
    munmap(ro, page); munmap(m, big);
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    c, exe = pathlib.Path(d) / 'guard.c', pathlib.Path(d) / 'guard'
    c.write_text(HARNESS)
    r = subprocess.run(['cc', '-w', '-O0', '-o', str(exe), str(c)], capture_output=True, text=True)
    if r.returncode:
        print(r.stderr[-2000:])
        sys.exit('could not compile nvmtl surface range guard - check is UNKNOWN')
    got = dict(line.split() for line in subprocess.check_output([str(exe)], text=True).splitlines())

want = {
    'rw_region': '1', 'guard_region': '0', 'cross_guard': '0', 'ro_read': '1', 'ro_write': '0',
    'exact_180': '1', 'exact_180_read': '1', 'over_last_row': '0', 'tail_guard': '0', 'tail_fits': '1',
    'past_alloc': '0', 'stride_short': '0', 'base_before': '0', 'base_past_alloc': '0', 'zero_dims': '0', 'overflow': '0',
}
for k, v in want.items():
    check(f'model: {k} == {v}', got.get(k) == v, f'got {got.get(k)}')

if fails:
    print(f'FAILED: {fails} checks')
    sys.exit(1)
print('PASS: G13 surface range guard validates mapped surfaces and guards upload/readback')
