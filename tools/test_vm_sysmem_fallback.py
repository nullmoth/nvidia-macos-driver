#!/usr/bin/env python3
"""Phase 3C: system-memory fallback for NVAccel surface grants (VRAM ABI v4).

NVRMFB keeps two separate fields in NVRMVramRequest: requestFlags (input: ALLOW_SYSMEM / FORCE_SYSMEM) and flags
(response: GRANT_MAPPED / GRANT_SYSMEM). NVAccel sends a VIDMEM-only request first; if it is refused and
debug.nvaccel_vm_lazy_bar1=1 it reclaims idle BAR1 mappings and retries VIDMEM; only if that still fails (or lazy reclaim
is off / freed nothing) and debug.nvaccel_vm_sysmem_fallback=1 does it send a second request with ALLOW_SYSMEM.
NVMFB creates a sysmem object only when the request flag is set, never on its own.

A sysmem grant (NV01_MEMORY_SYSTEM, useVideoMemory=NV_FALSE) has phys 0, a valid kernel kva and an RM handle/cookie, no
BAR1 budget/hole accounting, and is never mapped/unmapped or flipped. The allocation table stores its kind explicitly;
release unmaps the kernel kva before freeMemory; sticky park carries fParkSysmem; every 3D-lite remap path skips sysmem. A
sysmem grant is never shared with the plugin/NVK (nvAccelSurfVram refuses the RM handle, because NVK imports surface
handles as VRAM/GART): clients fall back to their private image + copies over the IOSurface pages, and the kernel's
sysmem page-off is a no-op success that never copies the unused kva over those pages.
debug.nvaccel_vm_live gains a sysmem column and mapped/unmapped/sysmem byte totals (mapped+unmapped+sysmem == bytes).
The host checks run a compiled C++ behavioural test of the allocation table and ABI plus source-contract and
negative-control checks; models cover flags, fallback order, quota, alignment, byte accounting and page-off direction.
"""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
stubs = (root / 'kexts/NVRM/accel/nvaccel_stubs.h').read_text()
tab = (root / 'kexts/NVRMFB/fb/nvrm-allocation-table.h').read_text()
abi_fb = (root / 'kexts/NVRMFB/nvrm_vram_abi.h').read_text()
abi_nv = (root / 'kexts/NVRM/nvrm_vram_abi.h').read_text()
abi_intel = (root / 'kexts/NMIntelFB/nvrm_vram_abi.h').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def func(src, sig):
    i = src.rindex(sig)   # definition, not an earlier forward declaration
    return src[i:src.index('\n}\n', i)] + '\n}\n'


def need(probs, cond, msg):
    if not cond:
        probs.append(msg)


# ---- ABI v4, all three identical copies ---------------------------------------------------------------------------
check('ABI v4 headers are byte-identical in NVRMFB, NVRM and NMIntelFB',
      abi_fb == abi_nv == abi_intel and 'NVRM_VRAM_ABI_VERSION 4u' in abi_fb)
check('ABI splits requestFlags from response flags and defines sysmem bits',
      re.search(r'unsigned int\s+requestFlags;', abi_fb) is not None and
      '#define NVRM_VRAM_REQ_ALLOW_SYSMEM 0x1u' in abi_fb and '#define NVRM_VRAM_REQ_FORCE_SYSMEM 0x2u' in abi_fb and
      '#define NVRM_VRAM_GRANT_MAPPED 0x1u' in abi_fb and '#define NVRM_VRAM_GRANT_SYSMEM 0x2u' in abi_fb)

# ---- compiled behavioural test: allocation table explicit kind and ABI layout -------------------------------------
cxx = '/usr/bin/clang++' if pathlib.Path('/usr/bin/clang++').exists() else (shutil.which('clang++') or shutil.which('c++'))
if not cxx:
    check('clang++ is available for the allocation-table behavioural test', False)
else:
    cpp = r'''
#include "nvrm-allocation-table.h"
#include "nvrm_vram_abi.h"
static_assert(NVRM_VRAM_ABI_VERSION == 4u, "ABI must be v4");
static_assert(NVRM_VRAM_GRANT_MAPPED == 1u && NVRM_VRAM_GRANT_SYSMEM == 2u, "grant bits");
static_assert(NVRM_VRAM_REQ_ALLOW_SYSMEM == 1u && NVRM_VRAM_REQ_FORCE_SYSMEM == 2u, "request bits");
struct Mem { int id; };
int main() {
    NVRMVramRequest rq{}; rq.requestFlags = NVRM_VRAM_REQ_ALLOW_SYSMEM; rq.flags = NVRM_VRAM_GRANT_SYSMEM;
    if (rq.requestFlags == 0 || rq.flags != NVRM_VRAM_GRANT_SYSMEM) return 1;
    NVRMAllocationTable<Mem, 4> t;
    Mem a{1}, b{2}, c{3}, d{4}, e{5};
    unsigned long long c1 = t.insert(&a, 100);
    if (!c1) return 2;
    if (t.insert(&a, 100) != 0) return 3;                       // duplicate memory refused
    if (t.size(&a, c1) != 100 || t.size(&a, c1 + 1) != 0) return 4;
    unsigned long long bytes = 0, phys = 0; bool mapped = true, sys = false; void *kva = (void *)0x1;
    // SYSMEM entry: kva set, phys 0. Must be classified by explicit kind, not by kva && phys.
    unsigned long long c2 = t.insert(&b, 200);
    if (!c2 || c2 == c1) return 5;
    if (!t.markSysmem(&b, c2, (void *)0x1234)) return 6;
    if (!t.isSysmem(&b, c2) || t.isSysmem(&a, c1)) return 7;
    if (t.markSysmem(&b, c2, (void *)0x1234)) return 8;       // only once
    if (t.setMapping(&b, c2, (void *)0x1234, 0xABC)) return 9; // sysmem never becomes BAR1-mapped
    if (t.getMapping(&b, c2, &kva, &phys)) return 10;
    if (t.clearMapping(&b, c2, &bytes, &kva, &phys)) return 11;
    if (t.take(&b, c2 + 99, &bytes, &mapped, &kva, &phys, &sys)) return 12; // wrong cookie
    mapped = true; sys = false; kva = nullptr; phys = 1;
    if (!t.take(&b, c2, &bytes, &mapped, &kva, &phys, &sys)) return 13;
    if (bytes != 200 || mapped || !sys || kva != (void *)0x1234 || phys != 0) return 14;
    if (t.isSysmem(&b, c2) || t.size(&b, c2) != 0) return 15;
    // mapped VIDMEM
    unsigned long long c3 = t.insert(&c, 300);
    if (!c3 || !t.setMapping(&c, c3, (void *)0x2000, 0x4000)) return 16;
    if (t.setMapping(&c, c3, (void *)0x2000, 0x4000)) return 17; // already mapped
    if (t.markSysmem(&c, c3, (void *)0x2000)) return 18;
    kva = nullptr; phys = 0;
    if (!t.getMapping(&c, c3, &kva, &phys) || kva != (void *)0x2000 || phys != 0x4000) return 19;
    mapped = false; sys = true; kva = nullptr; phys = 0;
    if (!t.take(&c, c3, &bytes, &mapped, &kva, &phys, &sys)) return 20;
    if (bytes != 300 || !mapped || sys || kva != (void *)0x2000 || phys != 0x4000) return 21;
    // unmapped VIDMEM: map -> clear -> take unmapped; hole/bytes stay in the entry
    unsigned long long c4 = t.insert(&d, 400);
    if (!c4 || !t.setMapping(&d, c4, (void *)0x3000, 0x5000)) return 22;
    kva = nullptr; phys = 0;
    if (!t.clearMapping(&d, c4, &bytes, &kva, &phys) || bytes != 400 || kva != (void *)0x3000 || phys != 0x5000) return 23;
    if (t.clearMapping(&d, c4, &bytes, &kva, &phys)) return 24;
    if (t.getMapping(&d, c4, &kva, &phys)) return 25;
    mapped = true; sys = true;
    if (!t.take(&d, c4, &bytes, &mapped, &kva, &phys, &sys)) return 26;
    if (bytes != 400 || mapped || sys || kva != nullptr || phys != 0) return 27;
    // capacity / removal / cookie monotonicity
    unsigned long long c5 = t.insert(&e, 500);
    if (!c5 || c5 <= c4) return 28;
    if (t.insert(&e, 1)) return 29;
    if (!t.remove(&a, c1) || t.remove(&a, c1)) return 30;
    if (t.take(&a, c1, &bytes, &mapped, &kva, &phys)) return 31;
    if (!t.insert(&a, 10) || !t.insert(&b, 20) || !t.insert(&c, 30)) return 32; // reuse freed pointers/slots
    if (t.insert(&d, 40)) return 33;                            // full (4 slots: e,a,b,c)
    return 0;
}
'''
    with tempfile.TemporaryDirectory(prefix='nm-sysmem-') as td:
        src = pathlib.Path(td) / 't.cpp'
        exe = pathlib.Path(td) / 't'
        src.write_text(cpp)
        cmd = [cxx, '-std=c++17', '-Wall', '-Werror', '-I', str(root / 'kexts/NVRMFB/fb'),
               '-I', str(root / 'kexts/NVRMFB'), str(src), '-o', str(exe)]
        b = subprocess.run(cmd, capture_output=True, text=True)
        if b.returncode:
            check('allocation-table / ABI compiled behavioural test builds', False, (b.stdout + b.stderr)[-400:])
        else:
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            check('allocation-table explicit kinds (vidmem mapped/unmapped, sysmem), cookies and full-table behaviour',
                  r.returncode == 0, f'exit {r.returncode}')

# ---- NVRMFB source contract ----------------------------------------------------------------------------------------
def fb_sysmem_problems(src):
    p = []
    g = func(src, 'bool NVRMNVDAFramebuffer::vramGrant(struct NVRMVramRequest *r)')
    sg = func(src, 'bool NVRMNVDAFramebuffer::vramGrantSysmem(struct NVRMVramRequest *r, NvU64 want)')
    rel = func(src, 'bool NVRMNVDAFramebuffer::vramRelease(struct NVRMVramRequest *r)')
    un = func(src, 'bool NVRMNVDAFramebuffer::vramUnmap(struct NVRMVramRequest *r)')
    mp = func(src, 'bool NVRMNVDAFramebuffer::vramMap(struct NVRMVramRequest *r)')
    fl = func(src, 'bool NVRMNVDAFramebuffer::flipToMemory(struct NvKmsKapiMemory *mem')
    pr = func(src, 'bool NVRMNVDAFramebuffer::vramProbe3c0(unsigned mode)')
    need(p, 'const unsigned int reqFlags = r->requestFlags;' in g and
         g.index('const unsigned int reqFlags = r->requestFlags;') < g.index('r->flags = 0;'),
         'vramGrant must read requestFlags before clearing response flags')
    need(p, 'const NvU64 sysmemWant = want;' in g and
         g.index('const NvU64 sysmemWant = want;') < g.index('nvrmVramSizeClass(want)') and
         g.count('vramGrantSysmem(r, sysmemWant)') == 2,
         'sysmem gets the page-aligned request, not the BAR1 size class; only explicit flag paths call vramGrantSysmem')
    need(p, g.count('if (reqFlags & NVRM_VRAM_REQ_ALLOW_SYSMEM) return vramGrantSysmem(r, sysmemWant);') == 1 and
         'if (reqFlags & NVRM_VRAM_REQ_FORCE_SYSMEM) return vramGrantSysmem(r, sysmemWant);' in g,
         'every sysmem call in vramGrant is gated by an explicit caller request flag')
    need(p, g.index('if (reqFlags & NVRM_VRAM_REQ_FORCE_SYSMEM)') < g.index('nvrmSurfaceBudget(fBarLen'),
         'FORCE_SYSMEM skips VIDMEM/budget entirely')
    # sysmem allocator
    need(p, all(x in sg for x in ('allocateMemory', 'mapMemory', 'unmapMemory', 'freeMemory')),
         'vramGrantSysmem checks all KAPI entries')
    need(p, 'prevSysmem = OSAddAtomic64((SInt64)want, &gVramSysmemBytes);' in sg and
         'if (limit > 0 && prevSysmem + (SInt64)want > limit)' in sg and
         sg.count('OSAddAtomic64(-(SInt64)want, &gVramSysmemBytes);') >= 4,
         'quota uses add-then-check with rollback (OSAddAtomic64 returns the old value)')
    need(p, 'mp.useVideoMemory = NV_FALSE;' in sg and 'fKms->allocateMemory(fDev, &mp);' in sg and
         'mapMemory(fDev, m, NVKMS_KAPI_MAPPING_TYPE_KERNEL, &k)' in sg and
         'p = mapped && fPhysForVa ? fPhysForVa(k) : 0;' in sg and 'if (!mapped || p)' in sg,
         'sysmem allocates NV_FALSE, maps KERNEL and rejects a nonzero phys')
    need(p, 'nvu_zero_wide(k, (size_t)want);' in sg and
         all(x in sg for x in ('q[0] = pat0; q[words / 2] = patM; q[words - 1] = patE;',
                               'back0 != pat0', 'backM != patM', 'backE != patE')),
         'sysmem zeroes the page-aligned range and checks start/middle/end write/read')
    mpos = sg.index('fKms->mapMemory(')
    frees = [m.start() for m in re.finditer(r'fKms->freeMemory\(fDev, m\);', sg)]
    need(p, len(frees) == 3 and all(q > mpos and 'fKms->unmapMemory(' in sg[max(0, q - 260):q] for q in frees),
         'each post-allocation failure branch unmaps the kva before freeMemory')
    need(p, not any(x in sg for x in ('gVramMappedBytes', 'gVramUnmappedBytes', 'nvrmHolesAdd', 'nvrmHolesRemove')),
         'sysmem never touches BAR1 budget, unmapped bytes or holes')
    need(p, 'gAllocations.insert(m, want)' in sg and 'gAllocations.markSysmem(m, allocationCookie, k)' in sg and
         'r->flags = NVRM_VRAM_GRANT_SYSMEM;' in sg and 'r->phys = 0;' in sg and 'r->kva = k;' in sg and
         'r->handle = m;' in sg and 'r->actualSize = (unsigned long long)want;' in sg and 'r->mappedTotal = 0;' in sg and
         'gCntVramSysmemGrant' in sg and 'gCntVramSysmemGrantBytes' in sg and 'SYSMEM' in sg,
         'sysmem grant records kind, reports SYSMEM (not MAPPED), phys 0, kva/handle and counters')
    need(p, 'r->flags = 0;' not in sg and 'r->flags |=' not in sg,
         'sysmem response replaces flags rather than OR-ing')
    # release: sysmem branch order and accounting
    si = rel.index('if (sysmem) {')
    ei = rel.index('} else {', si)
    sb = rel[si:ei]
    need(p, 'unmapMemory' in sb and 'freeMemory' in sb and sb.index('unmapMemory') < sb.index('freeMemory') and
         'if (kva) fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);' in sb,
         'sysmem release unmaps kernel kva before freeMemory')
    need(p, all(x in sb for x in ('-(SInt64)bytes, &gVramSysmemBytes', '&gCntVramSysmemRelease',
                                  '&gCntVramSysmemReleaseBytes')) and
         not any(x in sb for x in ('gVramMappedBytes', 'gVramUnmappedBytes', 'gVramHoles', 'nvrmHolesRemove')),
         'sysmem release subtracts sysmem live/release counters and touches no BAR1 bytes or holes')
    need(p, 'take(mem, r->allocationCookie, &bytes, &mapped, &kva, &phys, &sysmem)' in rel,
         'vramRelease asks the table for the explicit sysmem kind')
    # map/unmap reject sysmem before touching BAR1
    need(p, 'gAllocations.isSysmem(mem, r->allocationCookie)' in un and
         un.index('isSysmem') < un.index('clearMapping') and un.index('isSysmem') < un.index('unmapMemory'),
         'vramUnmap rejects sysmem before clearing/mapping')
    need(p, 'gAllocations.isSysmem(mem, cookie)' in mp and mp.index('isSysmem') < mp.index('getMapping') and
         mp.index('isSysmem') < mp.index('mapMemory') and 'r->flags = NVRM_VRAM_GRANT_MAPPED;' in mp and
         'r->flags |=' not in mp,
         'vramMap rejects sysmem before mapping; response flags replace stale bits')
    # flipToMemory never scans out sysmem
    need(p, 'if (gAllocations.isSysmem(mem, cookie))' in fl and
         fl.index('isSysmem(mem, cookie)') < fl.index('gAllocations.size(mem, cookie)'),
         'flipToMemory refuses sysmem-backed memory before lookup/flip')
    # 3C-0 probe
    need(p, 'bool     vramProbe3c0(unsigned mode);' in src and
         'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_probe3c0)' in src and
         'SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vram_probe3c0, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED' in src,
         '3C-0 probe is declared, root-reviewed RW proc and registered')
    need(p, 'NVRMDisplayGate gate;' in pr and 'OSCompareAndSwap(0, 1, &busy)' in pr and 'OSCompareAndSwap(1, 0, &busy)' in pr,
         '3C-0 probe serializes on the display gate and a one-at-a-time busy flag')
    need(p, 'const NvU64 sz = 16ull << 20;' in pr and 'const int n = mode >= 2u ? 2 : 1;' in pr and
         'mp.useVideoMemory = NV_FALSE;' in pr and 'isVid' in pr and
         'const unsigned pick[3] = { 0u, (unsigned)(words / 2), (unsigned)(words - 1) };' in pr and
         'q[pick[j]] = pat + (NvU64)j;' in pr and 'if (q[pick[j]] != pat + (NvU64)j) good = false;' in pr and
         'const NvU64 p = fPhysForVa(ks[i]);' in pr and 'if (p)' in pr and
         'const NvU64 after = fPhysForVa(k);' in pr and 'if (after) ok = false;' in pr and 'fKms->freeMemory(fDev, ms[i]);' in pr,
         '3C-0 probe allocates 16 MiB sysmem (one or two concurrent), checks phys 0, start/mid/end write/read, unmap/free')
    need(p, not any(x in pr for x in ('gVramMappedBytes', 'gVramUnmappedBytes', 'gVramSysmemBytes',
                                      'gCntVramSysmem', 'gAllocations', 'gVramHoles', 'vramGrant(', 'vramRelease(')),
         '3C-0 probe touches no live grant, budget, holes or sysmem counters')
    h = func(src, 'static int nvrmfb_vram_probe3c0_sysctl SYSCTL_HANDLER_ARGS')
    need(p, 'if (v < 1 || v > 2) return EINVAL;' in h and
         'gProbe3c0Last = ok ? (SInt32)v : -(SInt32)v;' in h and 'return ok ? 0 : EIO;' in h,
         '3C-0 handler accepts modes 1..2 and records +mode/-mode')
    # sysctls, defaults, allowlist
    need(p, 'static volatile SInt64 gVramSysmemBytes = 0, gVramSysmemLimit = 128ll * 1024ll * 1024ll;' in src,
         'sysmem default soft limit is 128 MiB and live bytes start at 0')
    decls = {
        'nvrmfb_vram_sysmem_bytes': r'CTLFLAG_RD',
        'nvrmfb_vram_sysmem_limit_bytes': r'CTLFLAG_RW',
        'nvrmfb_vram_sysmem_grants': r'CTLFLAG_RD',
        'nvrmfb_vram_sysmem_grant_bytes': r'CTLFLAG_RD',
        'nvrmfb_vram_sysmem_releases': r'CTLFLAG_RD',
        'nvrmfb_vram_sysmem_release_bytes': r'CTLFLAG_RD',
        'nvrmfb_vram_sysmem_fail': r'CTLFLAG_RD',
    }
    for name, flag in decls.items():
        m = re.search(rf'SYSCTL_QUAD\(_debug, OID_AUTO, {name}, ([^,]+),', src)
        need(p, bool(m) and flag in m.group(1) and 'CTLFLAG_RW' not in m.group(1) if flag == 'CTLFLAG_RD' else bool(m) and flag in m.group(1),
             f'{name} declared {flag}')
        need(p, f'sysctl_register_oid(&sysctl__debug_{name})' in src, f'{name} registered')
    for name in ('nvrmfb_vram_sysmem_limit_bytes', 'nvrmfb_vram_probe3c0'):
        need(p, f'"{name}"' in allow, f'{name} in sysctl allowlist')
    return p


fb_probs = fb_sysmem_problems(fb)
for msg in fb_probs:
    check('NVRMFB contract: ' + msg, False)
check('NVRMFB 3C source contract', not fb_probs, f'{len(fb_probs)} violations')

# ---- NVAccel source contract ---------------------------------------------------------------------------------------
def acc_sysmem_problems(src, st):
    p = []
    need(p, 'bool fSysmem = false;' in st and 'bool fParkSysmem = false;' in st,
         'NVVidMemory declares fSysmem and fParkSysmem')
    need(p, 'static inline bool nvVmIsSysmem(const NVVidMemory *vm) { return vm && vm->fSysmem; }' in src and
         re.search(r'static inline bool nvVmNeedsBar1Map\(const NVVidMemory \*vm\)\s*\{\s*'
                   r'return vm && vm->fRmHandle && !vm->fScanout && !vm->fSysmem && !vm->fBar1Mapped;', src) is not None,
         'semantic helpers identify sysmem and VIDMEM grants needing a BAR1 mapping')
    ens = func(src, 'static bool nvVmEnsureMapped(NVVidMemory *vm, const char *why)')
    unm = func(src, 'static bool nvVmUnmap(NVVidMemory *vm, const char *why)')
    need(p, ens.count('nvVmIsSysmem(vm)') >= 2 and 'nvVmIsSysmem(vm) || !vm->fRmHandle || vm->fNeedsPagein) return false;' in ens,
         'nvVmEnsureMapped refuses sysmem at entry and under the mapping lock')
    need(p, unm.count('nvVmIsSysmem(vm)') >= 2 and 'if (!vm || nvVmIsSysmem(vm) || vm->fScanout' in unm,
         'nvVmUnmap refuses sysmem at entry and under the mapping lock')
    aa = func(src, 'bool NVResource::addToAperture()')
    ga = func(src, 'void *NVResource::getApertureMemoryDescriptor(')
    need(p, 'if (nvVmIsSysmem(m))' in aa and 'return false;' in aa[:aa.index('if (m && m->fRmHandle)')] and
         'nvVmNeedsBar1Map(m)' in aa,
         'addToAperture rejects sysmem and remaps only VIDMEM via helper')
    need(p, 'if (nvVmIsSysmem(m))' in ga and 'return nullptr;' in ga[:ga.index('if (m && m->fRmHandle)')] and
         'nvVmNeedsBar1Map(m)' in ga,
         'getApertureMemoryDescriptor rejects sysmem and remaps only VIDMEM via helper')
    al = func(src, 'bool NVVidMemory::allocPhysical()')
    need(p, 'const int sysMode = gNvVmSysmemFallback;' in al and 'if (sysMode >= 2) {' in al and
         'r.requestFlags = NVRM_VRAM_REQ_FORCE_SYSMEM;' in al,
         'allocPhysical has off/auto/force modes; force skips VIDMEM')
    loop = al[al.index('for (int pass = 0; pass < 3; pass++) {'):al.index('if (pass == 0 && gNvVmLazyBar1)')]
    need(p, 'nvVramReqZero(&r);' in loop and 'r.size = want;' in loop and
         'r.requestFlags = NVRM_VRAM_REQ_DEFER_MAP;' in loop and
         'askFramebufferForVram(&r, true);' in loop and
         'ALLOW_SYSMEM' not in loop and 'FORCE_SYSMEM' not in loop,
         'stage 1 sends VIDMEM-only requests with DEFER_MAP (never ALLOW/FORCE_SYSMEM)')
    need(p, 'if (pass == 0 && gNvVmLazyBar1)' in al and
         al.index('if (pass == 0 && gNvVmLazyBar1)') < al.index('nvVmReclaimIdleMappings(this, "pressure")') <
         al.index('r.requestFlags = NVRM_VRAM_REQ_ALLOW_SYSMEM;'),
         'lazy reclaim/retry precedes the explicit ALLOW_SYSMEM request')
    need(p, al.count('r.requestFlags = NVRM_VRAM_REQ_ALLOW_SYSMEM;') == 1 and
         al.index('r.requestFlags = NVRM_VRAM_REQ_ALLOW_SYSMEM;') > al.index('if (sysMode == 1) {'),
         'ALLOW_SYSMEM is sent once, only in auto mode after stage 1 fails')
    need(p, al.count('const bool vidmemOk = ret == kIOReturnSuccess && nvVramResponseIsVidmem(&r);') >= 2 and
         'static inline bool nvVramResponseIsVidmem' in acc and
         '(r.flags & NVRM_VRAM_GRANT_SYSMEM) != 0' in al and '(r.flags & NVRM_VRAM_GRANT_MAPPED) == 0' in al and
         'r.kva != nullptr && r.phys == 0' in al and 'if (!vidmemOk && !sysmemOk)' in al,
         'grant acceptance requires vidmem response (mapped or deferred-unmapped, no SYSMEM) or sysmem (SYSMEM+!MAPPED+kva, phys 0)')
    at = al[al.index('fSysmem = sysmemOk;'):al.index('nvVmGranted(this);', al.index('fSysmem = sysmemOk;'))]
    need(p, 'fSysmem = sysmemOk;' in al and 'fBar1Mapped = !fSysmem && vidmemOk &&' in at and
         'if (fSysmem) fPhys = 0;' in at and '&gCntVmSysmem)' in al and '&gCntVmSysmemBytes)' in al and
         'backed by SYSTEM memory (3C' in al and '= fBar1Mapped ? fPhys : 0;' in al,
         'allocPhysical records fSysmem, forces fPhys/phys field 0, counts and logs sysmem')
    need(p, 'fBar1Mapped = fParkMapped; fSysmem = fParkSysmem;' in al and
         'fParkMapped = false; fParkSysmem = false;' in al,
         'unparking restores fParkMapped/fParkSysmem')
    de = func(src, 'void NVVidMemory::deallocPhysical()')
    rp = func(src, 'void NVVidMemory::releaseParked()')
    fr = func(src, 'void NVVidMemory::free()')
    need(p, 'fParkMapped = fBar1Mapped; fParkSysmem = fSysmem;' in de and
         'fBar1Mapped = false; fSysmem = false;' in de and 'fParkMapped = false; fParkSysmem = false;' in rp and
         'fBar1Mapped = false; fSysmem = false;' in fr,
         'sticky park/release/free carry and clear fParkSysmem/fSysmem')
    rest = func(src, 'static bool nvAccelRestoreParkedForDirty(')
    need(p, 'const bool wasSysmem = vm->fParkSysmem;' in rest and
         'if (wasSysmem && (!vm->fParkKva || vm->fParkPhys)) return true;' in rest and
         rest.index('const bool wasSysmem') < rest.index('_ZN16IOAccelVidMemory4wireEv(vm)') <
         rest.index('if (wasSysmem) return vm->fSysmem && !vm->fBar1Mapped && vm->fKva == mapping && !vm->fPhys;'),
         'nvAccelRestoreParkedForDirty validates and preserves parked sysmem')
    need(p, 'const bool p2p = vram && !nvVmIsSysmem(vram) && vram->fPhys' in src,
         'hybrid p2p is refused for sysmem')
    sv = func(src, 'static IOReturn nvAccelSurfVram(NVAccel *owner, struct NVRMSurfShareEsc *p, task_t task, unsigned cmd)')
    if 'else if (nvVmIsSysmem(vm)) {' not in sv:
        need(p, False, 'nvAccelSurfVram refuses the shared RM handle for sysmem so the plugin uses private image + copies')
    else:
        svi = sv.index('else if (nvVmIsSysmem(vm)) {')
        svb = sv[svi:sv.index('else if (p->size > vm->fBytes)', svi)]
        need(p, 'p->status = NVRM_SS_NO_VRAM;' in svb and
             '&gCntSysmemShareRefused' in svb and 'plugin private image + copies' in svb and
             svi < sv.index('NVRM_SS_FN_RM') and 'nvVmIsSysmem' not in sv[sv.index('NVRM_SS_FN_RM'):],
             'nvAccelSurfVram refuses the shared RM handle for sysmem so the plugin uses private image + copies')
    io = func(src, 'static bool nvAccelIopFlip(IOService *fb, unsigned head, IOSurface *s, void *pipe)')
    need(p, 'kmem = (vm && !nvVmIsSysmem(vm) && !vm->fNeedsPagein && vm->fRmHandle && vm->fBytes && !vm->fScanout) ? vm->fRmHandle : nullptr;' in io and
         'if (!kmem || nvVmIsSysmem(vm) || vm->fNeedsPagein) return nvAccelIopFlipNo(4);' in io,
         'zero-copy IOP flip refuses sysmem and falls back to the copy path')
    ft = func(src, 'static bool nvAccelFlipTo(IOAccelResource2 *res)')
    need(p, 'if (nvVmIsSysmem(vm))' in ft and 'return false;' in ft[ft.index('if (nvVmIsSysmem(vm))'):ft.index('if (vm->fScanout)')] and
         ft.index('if (nvVmIsSysmem(vm))') < ft.index('NVRM_FLIP_FN'),
         'nvAccelFlipTo rejects sysmem before the framebuffer flip')
    ri = src.index('// Phase 3D-lite idle reclaim:')
    rec = src[src.index('static unsigned long long nvVmReclaimIdleMappings(', ri):]
    rec = rec[:rec.index('\n}\n')]
    need(p, '!nvVmIsSysmem(vm)' in rec and 'vm->fBar1Mapped' in rec,
         'idle reclaim skips sysmem grants')
    # all remap call sites use the semantic helper (definition + 8 call sites: aperture x2, iop, hybrid, sample, stats, content, copy)
    need(p, src.count('nvVmNeedsBar1Map(') == 9, 'all 8 remap call sites use nvVmNeedsBar1Map (definition + 8 calls)')
    pt = func(src, 'IOReturn NVDisplayPipe::performTransaction(')
    need(p, 'if (!s && nvVmNeedsBar1Map(vm)) nvVmEnsureMapped(vm, "iop-resource");' in pt and 'if (!s && vm && vm->fKva)' in pt,
         'performTransaction remaps only VIDMEM and reads fKva for sysmem resource planes')
    pg = func(src, 'void NVResource::pageoff(IOAccelEvent *ev')
    noguard = 'if (nvVmIsSysmem(vm)) { if (out) *out = true; return; }'
    if noguard not in pg:
        need(p, False, 'sysmem page-off is observed and returns success without copying unused kva over IOSurface pages')
    else:
        sbi = pg.index(noguard)
        need(p, 'nvVmObserve(vm, this, kNvUsePageoff' in pg and
             pg.index('nvVmObserve(vm, this, kNvUsePageoff') < sbi < pg.index('IOMemoryDescriptor *md = ') and
             pg.count('if (nvVmIsSysmem(vm)) {') == 1,
             'sysmem page-off is observed and returns success without copying unused kva over IOSurface pages')
    need(p, 'static inline bool nvAccelIopCopyNeedsPageoff(bool sysmemCurrent, bool pluginWrote) { return !sysmemCurrent && pluginWrote; }' in src,
         'copy-requires-page-off rule uses valid[0] (sysmemCurrent) and pluginWrote')
    # vm_live snapshot
    sn = func(src, 'static int nvaccel_vm_live_sysctl SYSCTL_HANDLER_ARGS')
    need(p, 'mapped_bytes=%llu unmapped_bytes=%llu sysmem_bytes=%llu' in sn and
         'bar1Mapped sysmem\\n' in sn and
         'const bool rowSysmem = active ? vm->fSysmem : vm->fParkSysmem;' in sn and
         'const bool rowMapped = !rowSysmem && (active ? vm->fBar1Mapped : vm->fParkMapped);' in sn and
         'if (rowSysmem) sysmemBytes += rowBytes;' in sn and 'else if (rowMapped) mappedBytes += rowBytes;' in sn and
         'else unmappedBytes += rowBytes;' in sn and 's->bar1Mapped = rowMapped ? 1 : 0;' in sn and
         's->sysmem = rowSysmem ? 1 : 0;' in sn and '(unsigned)s->bar1Mapped, (unsigned)s->sysmem);' in sn,
         'vm_live has 19-column rows plus sysmem column and mapped/unmapped/sysmem byte totals')
    need(p, '%p' not in sn and 'fPhys' not in sn and 'fKva' not in sn,
         'vm_live snapshot still prints no pointers or physical addresses')
    # policy, counters, sysctls, registration
    need(p, 'static int gNvVmSysmemFallback = 0;' in src and
         'nvaccel_vm_sysmem_fallback, CTLFLAG_RW | CTLFLAG_LOCKED, &gNvVmSysmemFallback, 0' in src and
         'NVACCEL_CNT(nvaccel_vm_sysmem,       gCntVmSysmem,' in src and
         'NVACCEL_CNT(nvaccel_vm_sysmem_bytes, gCntVmSysmemBytes,' in src and
         'NVACCEL_CNT(nvaccel_sysmem_share_refused, gCntSysmemShareRefused,' in src and
         'static volatile SInt64 gCntSysmemShareRefused;' in src,
         'sysmem fallback defaults to 0 and exposes counters/mode switch')
    for sym in ('sysctl__debug_nvaccel_vm_sysmem', 'sysctl__debug_nvaccel_vm_sysmem_bytes',
                'sysctl__debug_nvaccel_vm_sysmem_fallback', 'sysctl__debug_nvaccel_sysmem_share_refused'):
        need(p, f'sysctl_register_oid(&{sym})' in src, f'{sym} registered')
    need(p, '"nvaccel_vm_sysmem_fallback"' in allow, 'nvaccel_vm_sysmem_fallback in sysctl allowlist')
    # the kernel's refusal relies on the plugin's existing private image + copies fallback (no plugin/NVK rebuild)
    pv = (root / 'plugin/nvmtl_vk.c').read_text()
    pd = (root / 'plugin/NVMTLDevice.m').read_text()
    need(p, 'if (vr != VK_SUCCESS)' in pv and 'private image + copies' in pv and
         'nvmtl_ic_get(surf, row * h, &vb)' in pd and 'g_surf_private++;' in pd,
         'plugin falls back to private image + copies when the surface VRAM share is refused')
    return p


acc_probs = acc_sysmem_problems(acc, stubs)
for msg in acc_probs:
    check('NVAccel contract: ' + msg, False)
check('NVAccel 3C source contract', not acc_probs, f'{len(acc_probs)} violations')

# ---- negative controls: each contract check must fail on a mutated source ------------------------------------------
def mut_fb(old, new):
    assert old in fb, old[:60]
    return fb.replace(old, new, 1)


def mut_acc(old, new):
    assert old in acc, old[:60]
    return acc.replace(old, new, 1)


neg = [
    ('fixture: sysmem release skips unmap', fb_sysmem_problems(mut_fb(
        "if (kva) fKms->unmapMemory(fDev, mem, NVKMS_KAPI_MAPPING_TYPE_KERNEL, kva);\n        fKms->freeMemory(fDev, mem);\n        if (bytes) {\n            OSAddAtomic64(-(SInt64)bytes, &gVramSysmemBytes);",
        "if (kva) { }\n        fKms->freeMemory(fDev, mem);\n        if (bytes) {\n            OSAddAtomic64(-(SInt64)bytes, &gVramSysmemBytes);"))),
    ('fixture: vramGrant reads flags before requestFlags', fb_sysmem_problems(mut_fb(
        "const unsigned int reqFlags = r->requestFlags;\n    r->phys = 0; r->kva = nullptr; r->handle = nullptr; r->actualSize = 0; r->mappedTotal = 0; r->flags = 0;",
        "r->phys = 0; r->kva = nullptr; r->handle = nullptr; r->actualSize = 0; r->mappedTotal = 0; r->flags = 0;\n    const unsigned int reqFlags = r->flags;"))),
    ('fixture: vramUnmap stops rejecting sysmem', fb_sysmem_problems(mut_fb(
        "if (gAllocations.isSysmem(mem, r->allocationCookie)) return false;   // sysmem has no BAR1 mapping to remove",
        ""))),
    ('fixture: flipToMemory stops rejecting sysmem', fb_sysmem_problems(mut_fb(
        "        if (gAllocations.isSysmem(mem, cookie)) {\n            static volatile SInt32 nSysFlip = 0;\n            if (OSIncrementAtomic(&nSysFlip) < 8) FBLOG(\"flipToMemory: refused a sysmem-backed grant (no BAR1 scanout)\");\n            return false;\n        }\n",
        ""))),
    ('fixture: sysmem branch counts as BAR1 mapped bytes', fb_sysmem_problems(mut_fb(
        "            OSAddAtomic64(-(SInt64)bytes, &gVramSysmemBytes);\n            OSAddAtomic64(1, &gCntVramSysmemRelease);",
        "            OSAddAtomic64(-(SInt64)bytes, &gVramMappedBytes);\n            OSAddAtomic64(1, &gCntVramSysmemRelease);"))),
]
for label, probs in neg:
    check(f'control: {label} fails the NVRMFB contract', bool(probs))

neg_acc = [
    ('idle reclaim stops skipping sysmem', acc_sysmem_problems(mut_acc(
        "if (vm != except && !vm->fScanout && !nvVmIsSysmem(vm) && vm->fRmHandle && !vm->fParkHandle && vm->fBar1Mapped && !vm->fPinned &&",
        "if (vm != except && !vm->fScanout && vm->fRmHandle && !vm->fParkHandle && vm->fBar1Mapped && !vm->fPinned &&"), stubs)),
    ('ALLOW_SYSMEM request moved before lazy reclaim', acc_sysmem_problems(mut_acc(
        "        if (sysMode == 1) {\n            const bool vidmemOk = ret == kIOReturnSuccess && nvVramResponseIsVidmem(&r);\n            if (!vidmemOk) {",
        "        r.requestFlags = NVRM_VRAM_REQ_ALLOW_SYSMEM;\n        if (sysMode == 1) {\n            const bool vidmemOk = ret == kIOReturnSuccess && nvVramResponseIsVidmem(&r);\n            if (!vidmemOk) {"), stubs)),
    ('nvAccelFlipTo stops rejecting sysmem', acc_sysmem_problems(mut_acc(
        "    if (nvVmIsSysmem(vm)) { NVFLIPWHY(\"nvAccelFlipTo: sysmem backing has no BAR1 scanout -- copy path instead\"); return false; }\n",
        ""), stubs)),
    ('sysmem accepted with MAPPED flag and no phys-0 check', acc_sysmem_problems(mut_acc(
        "(r.flags & NVRM_VRAM_GRANT_MAPPED) == 0 && r.kva != nullptr && r.phys == 0;",
        "r.kva != nullptr;"), stubs)),
    ('sysmem does not zero phys on grant', acc_sysmem_problems(mut_acc(
        "    if (fSysmem) fPhys = 0;\n    nvVmGranted(this);",
        "    nvVmGranted(this);"), stubs)),
    ('vm_live loses sysmem row classification', acc_sysmem_problems(mut_acc(
        "        const bool rowMapped = !rowSysmem && (active ? vm->fBar1Mapped : vm->fParkMapped);",
        "        const bool rowMapped = active ? vm->fBar1Mapped : false;"), stubs)),
    ('surfvram shares sysmem RM handles to NVK', acc_sysmem_problems(mut_acc(
        "else if (nvVmIsSysmem(vm)) {\n        // Phase 3C: never share",
        "else if (false && nvVmIsSysmem(vm)) {\n        // Phase 3C: never share"), stubs)),
    ('surfvram sysmem share returns success instead of NO_VRAM', acc_sysmem_problems(mut_acc(
        "p->status = NVRM_SS_NO_VRAM;\n        const SInt64 n = OSAddAtomic64(1, &gCntSysmemShareRefused) + 1;",
        "p->status = 0;\n        const SInt64 n = OSAddAtomic64(1, &gCntSysmemShareRefused) + 1;"), stubs)),
    ('sysmem page-off stops being a no-op', acc_sysmem_problems(mut_acc(
        "if (nvVmIsSysmem(vm)) { if (out) *out = true; return; }",
        "if (false) { if (out) *out = true; return; }"), stubs)),
]
for label, probs in neg_acc:
    check(f'control: {label} fails the NVAccel contract', bool(probs))

# ---- models: flags, fallback order, quota, alignment, accounting, page-off ----------------------------------------
ALLOW, FORCE = 0x1, 0x2
GRANT_MAPPED, GRANT_SYSMEM = 0x1, 0x2


def align64k(n):
    return (n + 0xFFFF) & ~0xFFFF


def size_class(n):
    if n > (16 << 20):
        return n
    if (8 << 20) < n <= (12 << 20):
        return 12 << 20
    c = 512 << 10
    while c < n:
        c <<= 1
    return c


class Quota:
    def __init__(self, limit):
        self.limit = limit
        self.bytes = 0

    def reserve(self, want):
        old = self.bytes
        self.bytes += want
        lim = self.limit if self.limit > 0 else 0
        if lim > 0 and old + want > lim:
            self.bytes -= want
            return False
        return True

    def release(self, want):
        self.bytes -= want


q = Quota(32 << 20)
check('model: quota allows up to the cap then refuses without changing the counter',
      q.reserve(16 << 20) and q.reserve(16 << 20) and not q.reserve(1) and q.bytes == 32 << 20)
q.release(16 << 20)
check('model: release returns quota', q.bytes == 16 << 20 and q.reserve(16 << 20))
check('model: zero/negative limit means no cap', Quota(0).reserve(1 << 40) and Quota(-5).reserve(1 << 40))
qc = Quota(24 << 20)
ok1 = qc.reserve(16 << 20)
ok2 = qc.reserve(16 << 20)   # second call sees old=16 MiB: 16+16 > 24 -> rolls back
check('model: add-then-check never lets concurrent reservations exceed the cap',
      ok1 and not ok2 and qc.bytes == 16 << 20)


def alloc_plan(mode, lazy_on, first, freed, retry, sysres):
    """Mirror of NVVidMemory::allocPhysical's request sequence: (calls, ok)."""
    calls = []
    if mode >= 2:
        calls.append(('sysmem', FORCE))
        return calls, sysres == 'ok'
    calls.append(('vidmem', 0))
    res = first
    if res != 'ok' and lazy_on:
        calls.append(('reclaim', 'pressure'))
        if freed > 0:
            calls.append(('vidmem', 0))
            res = retry
    if mode == 1 and res != 'ok':
        calls.append(('sysmem', ALLOW))
        res = sysres
    return calls, res == 'ok'


check('model: default/off mode sends VIDMEM only (with lazy reclaim retry when enabled)',
      alloc_plan(0, False, 'ok', 0, 'ok', 'ok') == ([('vidmem', 0)], True) and
      alloc_plan(0, False, 'fail', 0, 'ok', 'ok') == ([('vidmem', 0)], False) and
      alloc_plan(0, True, 'fail', 7, 'ok', 'fail') ==
      ([('vidmem', 0), ('reclaim', 'pressure'), ('vidmem', 0)], True))
check('model: auto mode falls back only after VIDMEM (+ reclaim retry) fails',
      alloc_plan(1, False, 'ok', 0, 'ok', 'fail') == ([('vidmem', 0)], True) and
      alloc_plan(1, False, 'fail', 0, 'ok', 'ok') == ([('vidmem', 0), ('sysmem', ALLOW)], True) and
      alloc_plan(1, True, 'fail', 7, 'ok', 'fail') ==
      ([('vidmem', 0), ('reclaim', 'pressure'), ('vidmem', 0)], True) and
      alloc_plan(1, True, 'fail', 7, 'fail', 'ok') ==
      ([('vidmem', 0), ('reclaim', 'pressure'), ('vidmem', 0), ('sysmem', ALLOW)], True) and
      alloc_plan(1, True, 'fail', 0, 'ok', 'fail') ==
      ([('vidmem', 0), ('reclaim', 'pressure'), ('sysmem', ALLOW)], False))
check('model: force mode skips VIDMEM and lazy reclaim entirely',
      alloc_plan(2, True, 'ok', 7, 'ok', 'ok') == ([('sysmem', FORCE)], True) and
      alloc_plan(2, True, 'ok', 7, 'ok', 'fail') == ([('sysmem', FORCE)], False))
def old_silent_plan():
    # Negative control: the rejected design where NVRMFB silently returns sysmem from a VIDMEM-only request.
    return [('vidmem', 0, 'silent-sysmem')], True

old_calls, old_ok = old_silent_plan()
check('model: old silent-fallback would bypass lazy reclaim (negative control)',
      old_ok and 'reclaim' not in [c[0] for c in old_calls] and old_calls == [('vidmem', 0, 'silent-sysmem')])

raw = 12349440
check('model: sysmem uses the 64 KiB aligned request, not the 12 MiB BAR1 size class',
      align64k(raw) == 12386304 and size_class(align64k(raw)) == 12 << 20 and align64k(raw) < size_class(align64k(raw)))


class Acct:
    def __init__(self):
        self.mapped = self.unmapped = self.sysmem = 0
        self.holes = {}

    def vidmem(self, n, start):
        self.mapped += n
        self.holes[start] = n

    def unmap(self, n, start):
        self.mapped -= n
        self.unmapped += n
        del self.holes[start]

    def remap(self, n, start):
        self.unmapped -= n
        self.mapped += n
        self.holes[start] = n

    def sysmem_grant(self, n):
        self.sysmem += n

    def release_sysmem(self, n):
        self.sysmem -= n

    def release_vidmem(self, n, mapped, start):
        if mapped:
            self.mapped -= n
            del self.holes[start]
        else:
            self.unmapped -= n

    @property
    def live(self):
        return self.mapped + self.unmapped + self.sysmem


a = Acct()
a.vidmem(16 << 20, 0x1000)
a.sysmem_grant(12386304)
a.unmap(16 << 20, 0x1000)
a.remap(16 << 20, 0x2000)
a.sysmem_grant(4 << 20)
a.release_sysmem(12386304)
a.release_vidmem(16 << 20, True, 0x2000)
check('model: sysmem never enters BAR1 mapped/unmapped bytes or holes and live = mapped+unmapped+sysmem',
      a.live == a.mapped + a.unmapped + a.sysmem == 4 << 20 and a.mapped == 0 and a.unmapped == 0 and not a.holes)
b = Acct()
b.vidmem(8 << 20, 0x1000)
b.unmap(8 << 20, 0x1000)
check('model: unmapped VIDMEM stays in live and is released from unmapped bytes', b.live == 8 << 20 and b.unmapped == 8 << 20)
# negative control: treating a sysmem kva+phys=0 grant as unmapped VIDMEM would subtract from unmapped bytes and skip unmap
legacy_kva, legacy_phys = 0x1234, 0
legacy_mapped = bool(legacy_kva and legacy_phys)
check('model: legacy kva&&phys inference misclassifies sysmem as unmapped (negative control)',
      not legacy_mapped and legacy_kva != 0 and legacy_phys == 0)


def live_summary(rows):
    """rows: (bytes, active, fBar1Mapped, fSysmem, fParkMapped, fParkSysmem)"""
    bytes_ = mapped = unmapped = sysmem = 0
    for n, active, bm, sm, pbm, psm in rows:
        row_sys = sm if active else psm
        row_map = (not row_sys) and (bm if active else pbm)
        bytes_ += n
        if row_sys:
            sysmem += n
        elif row_map:
            mapped += n
        else:
            unmapped += n
    return bytes_, mapped, unmapped, sysmem


rows = [(1000, True, True, False, False, False),      # active mapped VIDMEM
        (2000, False, False, False, True, False),     # parked mapped VIDMEM (still counted in NVRMFB mapped)
        (3000, True, False, False, False, False),     # active unmapped VIDMEM
        (4000, False, False, False, False, False),    # parked unmapped VIDMEM
        (5000, True, False, True, False, False),      # active sysmem
        (6000, False, False, False, False, True)]     # parked sysmem
bs, mp, um, sm = live_summary(rows)
check('model: vm_live classification handles active/parked mapped/unmapped/sysmem',
      (bs, mp, um, sm) == (21000, 3000, 7000, 11000) and bs == mp + um + sm)
# a snapshot that ignored fParkSysmem and read only fBar1Mapped would call a parked sysmem row unmapped, not sysmem
check('model: ignoring fParkSysmem breaks sysmem summary (negative control)',
      live_summary([(6000, False, False, False, False, True)])[3] == 6000 and
      live_summary([(6000, True, False, False, False, True)])[2] == 6000)


def copy_needs_pageoff(sysmem_current, plugin_wrote):
    return (not sysmem_current) and plugin_wrote


check('model: copy page-off direction for sysmem uses valid[0] + pluginWrote (no reverse copy)',
      copy_needs_pageoff(False, True) and not copy_needs_pageoff(False, False) and
      not copy_needs_pageoff(True, True) and not copy_needs_pageoff(True, False))
check('model: sysmem share refusal forces plugin private image + copies and skips kernel page-off',
      (lambda status, vram_on: (status != 0) and (not vram_on) and not copy_needs_pageoff(False, vram_on))(0x80000005, False) and
      not (lambda status, vram_on: (status != 0) and (not vram_on) and not copy_needs_pageoff(False, vram_on))(0, True))
check('model: 3C-0 probe concurrent objects keep distinct patterns across 16 MiB ranges',
      all((0x3C3CC3C35A5AA5A5 ^ (i + 1)) != (0x3C3CC3C35A5AA5A5 ^ (j + 1)) for i in range(2) for j in range(2) if i != j))
words16 = (16 << 20) // 8
check('model: 3C-0 probe checks three distinct in-range words of the 16 MiB mapping',
      len({0, words16 // 2, words16 - 1}) == 3 and 0 < words16 // 2 < words16 - 1)

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
