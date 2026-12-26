#!/usr/bin/env python3
"""P4 step 3: NVRMFB read-only VRAM pressure, pressure-gated plugin lease and NVAccel auto idle-backing release.

NVRMFB exposes live VIDMEM bytes, total VRAM (VRAM,totalsize), a 0..100 pressure value and root-only high/low
watermark percentages. The Metal plugin only leases idle surface VRAM imports while pressure is at/above the high
watermark (with low-watermark hysteresis; a missing pressure signal keeps the pre-P4 behaviour). NVAccel's periodic
utilization timer runs an automatic (default on, pressure-gated) auto-release loop that requires surface_lease=1, queries the same
pressure through the nvVramPressure platform function, applies the same hysteresis and calls the existing guarded
nvVmReclaimIdleBackings. Page-in on the next import is the existing nvAccelSurfVram path.
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
dev = (root / 'plugin/NVMTLDevice.m').read_text()
abi = [(root / p).read_text() for p in ('kexts/NVRM/nvrm_vram_abi.h', 'kexts/NVRMFB/nvrm_vram_abi.h', 'kexts/NMIntelFB/nvrm_vram_abi.h')]
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end='\n}\n'):
    i = src.index(start)
    return src[i:src.index(end, i)]


def member_bounds(src, start):
    i = src.index(start)
    return src[i:src.index('\n    }\n', i)]


# ---- ABI copies ----------------------------------------------------------------------------------------------------
check('pressure ABI is identical in all three nvrm_vram_abi.h copies',
      abi[0] == abi[1] == abi[2] and '#define NVRM_VRAM_FN_PRESSURE "nvVramPressure"' in abi[0] and
      '#define NVRM_VRAM_PRESSURE_ABI_VERSION 1u' in abi[0] and 'struct NVRMVramPressure {' in abi[0] and
      all(x in abi[0] for x in ['unsigned int       version', 'unsigned int       pressure', 'unsigned int       highPct',
                                'unsigned int       lowPct', 'unsigned long long liveBytes', 'unsigned long long unmappedBytes',
                                'unsigned long long totalBytes', 'unsigned long long budgetBytes',
                                'unsigned long long mappedBytes', 'unsigned long long parkedBytes']))

# ---- NVRMFB pressure signal ----------------------------------------------------------------------------------------
fill = bounds(fb, 'void NVRMNVDAFramebuffer::fillVramPressure(')
check('NVRMFB pressure fill uses mapped+unmapped live bytes, VRAM,totalsize, BAR1 occupancy and clamps high/low',
      all(x in fill for x in ['const unsigned long long mapped = gVramMappedBytes > 0', 'const unsigned long long unmapped = gVramUnmappedBytes > 0',
                              'const unsigned long long parked = gVramParkedBytes > 0', 'const unsigned long long live = mapped + unmapped;',
                              'propU64(nub, "VRAM,totalsize")', 'const unsigned int livePct = total ? (unsigned int)((live * 100ull) / total) : 0u;',
                              'const unsigned int bar1Pct = budget ? (unsigned int)(((mapped + parked) * 100ull) / budget) : 0u;',
                              'unsigned int pressure = livePct > bar1Pct ? livePct : bar1Pct;', 'if (pressure > 100u) pressure = 100u;',
                              'if (high < 1) high = 1;', 'if (high > 100) high = 100;', 'if (low < 0) low = 0;',
                              'if (low >= high) low = high - 1;', 'p->version = NVRM_VRAM_PRESSURE_ABI_VERSION;',
                              'p->pressure = pressure;', 'p->highPct = (unsigned int)high;', 'p->lowPct = (unsigned int)low;',
                              'p->liveBytes = live;', 'p->unmappedBytes = unmapped;', 'p->totalBytes = total;',
                              'p->budgetBytes = budget;', 'p->mappedBytes = mapped;', 'p->parkedBytes = parked;']))
check('NVRMFB exposes read-only pressure/live/total sysctls and root-only high/low percentage watermarks',
      'SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vram_pressure, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED' in fb and
      'SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vram_live_bytes, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED' in fb and
      'SYSCTL_PROC(_debug, OID_AUTO, nvrmfb_vram_total_bytes, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED' in fb and
      'SYSCTL_INT(_debug, OID_AUTO, nvrmfb_vram_pressure_high_pct, CTLFLAG_RW | CTLFLAG_LOCKED, &gVramPressureHighPct, 0,' in fb and
      'SYSCTL_INT(_debug, OID_AUTO, nvrmfb_vram_pressure_low_pct, CTLFLAG_RW | CTLFLAG_LOCKED, &gVramPressureLowPct, 0,' in fb and
      'static int gVramPressureHighPct = 75;' in fb and 'static int gVramPressureLowPct = 60;' in fb and
      all(f'sysctl_register_oid(&sysctl__debug_nvrmfb_vram_{n})' in fb for n in
          ['pressure', 'live_bytes', 'total_bytes', 'pressure_high_pct', 'pressure_low_pct']) and
      '"nvrmfb_vram_pressure_high_pct"' in allow and '"nvrmfb_vram_pressure_low_pct"' in allow)
call = bounds(fb, 'IOReturn NVRMNVDAFramebuffer::callPlatformFunction(')
check('NVRMFB nvVramPressure platform call validates the ABI version and fills the pressure struct',
      'functionName->isEqualTo(NVRM_VRAM_FN_PRESSURE)' in call and
      'if (!p || p->version != NVRM_VRAM_PRESSURE_ABI_VERSION) return kIOReturnBadArgument;' in call and
      'fillVramPressure(p);' in call and 'return kIOReturnSuccess;' in call)

# ---- NVAccel auto release ------------------------------------------------------------------------------------------
tick = member_bounds(acc, '    void autoReleaseTick() {')
check('NVAccel auto release is default on and its sysctl/counters are registered and allowlisted',
      'static int gNvVmAutoRelease = 1;' in acc and
      'SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_auto_release, CTLFLAG_RW | CTLFLAG_LOCKED, &gNvVmAutoRelease, 0,' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_auto_release)' in acc and
      'NVACCEL_CNT(nvaccel_vm_auto_release_passes, gCntVmAutoReleasePasses' in acc and
      'NVACCEL_CNT(nvaccel_vm_auto_release_state, gCntVmAutoReleaseState' in acc and
      '"nvaccel_vm_auto_release"' in allow)
check('NVAccel auto release requires surface_lease=1, throttles to 5 s, queries nvVramPressure and validates the reply',
      'if (!__atomic_load_n(&gNvVmAutoRelease, __ATOMIC_ACQUIRE) ||' in tick and
      '!__atomic_load_n(&gNvVmSurfaceLease, __ATOMIC_ACQUIRE))' in tick and
      'if (ns < 5000ull * 1000000ull) return;' in tick and
      'const OSSymbol *sym = OSSymbol::withCStringNoCopy(NVRM_VRAM_FN_PRESSURE);' in tick and
      'pr.version = NVRM_VRAM_PRESSURE_ABI_VERSION;' in tick and
      'const IOReturn r = fFB->callPlatformFunction(sym, false, &pr, nullptr, nullptr, nullptr);' in tick and
      'if (r != kIOReturnSuccess || pr.version != NVRM_VRAM_PRESSURE_ABI_VERSION) return;' in tick)
check('NVAccel auto release applies high/low hysteresis and calls guarded reclaim only in the high state',
      'if (pr.pressure >= high) state = 1;' in tick and 'else if (pr.pressure <= low) state = 0;' in tick and
      'if (!state) return;' in tick and 'OSAddAtomic64(1, &gCntVmAutoReleasePasses);' in tick and
      'nvVmReclaimIdleBackings(nullptr, "auto", false)' in tick and
      'const unsigned high = pr.highPct ? pr.highPct : 75u;' in tick and
      'const unsigned low = pr.lowPct < high ? pr.lowPct : (high ? high - 1u : 0u);' in tick)
check('NVAccel auto release runs from the periodic util timer after unlocking and resets on stop',
      'IOLockUnlock(fUtilLock);\n        autoReleaseTick();' in acc and
      'if (fUtilTimer) {\n            fUtilTimer->cancelTimeout();' in acc and
      'stopUtilization() {\n        __atomic_store_n(&gNvVmAutoReleaseHigh, 0, __ATOMIC_RELEASE);\n        gCntVmAutoReleaseState = 0;\n        fAutoReleaseLastAbs = 0;' in acc)
reclaim = acc[acc.rindex('static unsigned long long nvVmReclaimIdleBackings('):]
reclaim = reclaim[:reclaim.index('\n}\n')]
check('auto release reuses the existing conservative reclaim guards and page-in path unchanged',
      all(x in reclaim for x in ['vm->fScanout', 'nvVmIsSysmem(vm)', 'vm->fParkHandle', 'vm->fPinned', 'vm->fNeedsPagein',
                                 'vm->fResType != 0xc0', 'nvSVPend(vm->fSurfaceID, 2, nullptr) || nvSurfIsPending(vm->fSurfaceID)',
                                 'vm->fGpuVaMaps == 0', 'nvVmKapiQueryRefs', 'dupCount != 1 || refCount != 1',
                                 'vm->releaseVram(handle, kva, bytes, cookie)', 'vm->fNeedsPagein = true;']) and
      'nvVmPageinFromSurface(vm, (IOSurface *)surf, a, &h)' in acc)

# ---- plugin pressure gate ------------------------------------------------------------------------------------------
pa = bounds(dev, 'static int nvmtl_sv_pressure_allow(void)')
check('plugin pressure gate reads NVRMFB pressure and watermarks, falls back allow when missing, clamps and uses hysteresis',
      'sysctlbyname("debug.nvrmfb_vram_pressure", &pressure, &n, NULL, 0)' in pa and
      'return 1;' in pa and
      'nvmtl_sv_sysctl_int("debug.nvrmfb_vram_pressure_high_pct", 75)' in pa and
      'nvmtl_sv_sysctl_int("debug.nvrmfb_vram_pressure_low_pct", 60)' in pa and
      'if (pressure < 0) pressure = 0;' in pa and 'if (pressure > 100) pressure = 100;' in pa and
      'if (high < 1) high = 1;' in pa and 'if (high > 100) high = 100;' in pa and
      'if (low < 0) low = 0;' in pa and 'if (low >= high) low = high - 1;' in pa and
      'if (pressure >= high) state = 1;' in pa and 'else if (pressure <= low) state = 0;' in pa and
      'atomic_store_explicit(&gSvStatPressure, -1' in pa)
tick_dev = bounds(dev, 'static void nvmtl_sv_tick(void)\n{')
check('plugin tick gates idle candidates on pressure only while lease=1 and logs pressure/pstate/pblocks',
      'const int pressureOk = lease ? nvmtl_sv_pressure_allow() : 0;' in tick_dev and
      '} else if (!pressureOk) {' in tick_dev and 'gSvStatPressureBlocks' in tick_dev and
      'if (!__atomic_load_n(&t->_vramOn, __ATOMIC_ACQUIRE) || !lease || !pressureOk) continue;' in tick_dev and
      'pressure=%d pstate=%d pblocks=%llu' in bounds(dev, 'static void nvmtl_sv_stats_log('))

# ---- model ---------------------------------------------------------------------------------------------------------
def pressure_pct(live, total, mapped, parked, budget):
    live_pct = (live * 100 // total) if total else 0
    bar1_pct = ((mapped + parked) * 100 // budget) if budget else 0
    return min(100, max(live_pct, bar1_pct))
def clamp_marks(high, low):
    high = min(100, max(1, high))
    low = min(max(0, low), high - 1)
    return high, low
def hysteresis(state, p, high, low):
    if p >= high: return 1
    if p <= low: return 0
    return state
def auto_step(on, lease, state, p, high=75, low=60):
    if not on or not lease:
        return 0, False
    high, low = clamp_marks(high, low)
    state = hysteresis(state, p, high, low)
    return state, state == 1
check('pressure model: max(live VRAM %, BAR1 occupancy %) with 100 clamp and BAR1 fallback when total VRAM unknown',
      pressure_pct(2 << 30, 8 << 30, 0, 0, 243 << 20) == 25 and
      pressure_pct(0, 8 << 30, 120 << 20, 120 << 20, 240 << 20) == 100 and
      pressure_pct(6 << 30, 8 << 30, 0, 0, 243 << 20) == 75 and
      pressure_pct(100, 0, 120, 0, 240) == 50 and pressure_pct(100, 8 << 30, 200, 100, 200) == 100)
check('hysteresis model: high enters, low exits, middle keeps state; invalid marks clamp safely',
      hysteresis(0, 74, 75, 60) == 0 and hysteresis(0, 75, 75, 60) == 1 and
      hysteresis(1, 61, 75, 60) == 1 and hysteresis(1, 60, 75, 60) == 0 and
      clamp_marks(0, 90) == (1, 0) and clamp_marks(200, 90) == (100, 90) and clamp_marks(50, 50) == (50, 49))
check('auto-release model: default/lease-off never runs; high triggers; low stops; middle keeps previous state',
      auto_step(False, True, 0, 90) == (0, False) and auto_step(True, False, 0, 90) == (0, False) and
      auto_step(True, True, 0, 75) == (1, True) and auto_step(True, True, 1, 61) == (1, True) and
      auto_step(True, True, 1, 60) == (0, False) and auto_step(True, True, 0, 70) == (0, False))

# ---- negative controls ---------------------------------------------------------------------------------------------
def pressure_problems(f, a, d):
    p = []
    ffn = bounds(f, 'void NVRMNVDAFramebuffer::fillVramPressure(') if 'void NVRMNVDAFramebuffer::fillVramPressure(' in f else ''
    tfn = member_bounds(a, '    void autoReleaseTick() {') if '    void autoReleaseTick() {' in a else ''
    pfn = bounds(d, 'static int nvmtl_sv_pressure_allow(void)') if 'static int nvmtl_sv_pressure_allow(void)' in d else ''
    if 'const unsigned long long live = mapped + unmapped;' not in ffn: p.append('live bytes not mapped+unmapped')
    if 'if (pressure > 100u) pressure = 100u;' not in ffn: p.append('pressure not clamped')
    if 'if (low >= high) low = high - 1;' not in ffn: p.append('low watermark not clamped')
    if ('if (!__atomic_load_n(&gNvVmAutoRelease, __ATOMIC_ACQUIRE)' not in tfn or
            '!__atomic_load_n(&gNvVmSurfaceLease, __ATOMIC_ACQUIRE))' not in tfn):
        p.append('auto release default/lease gate missing')
    if 'if (pr.pressure >= high) state = 1;' not in tfn or 'else if (pr.pressure <= low) state = 0;' not in tfn:
        p.append('auto release hysteresis missing')
    if 'if (ns < 5000ull * 1000000ull) return;' not in tfn: p.append('auto release throttle missing')
    if 'nvVmReclaimIdleBackings(nullptr, "auto", false)' not in tfn: p.append('auto release does not call reclaim')
    if 'return 1;' not in pfn or 'sysctlbyname("debug.nvrmfb_vram_pressure"' not in pfn: p.append('plugin pressure fallback/poll missing')
    if 'static int gNvVmAutoRelease = 1;' not in a: p.append('auto release not default on')
    if ('const int pressureOk = lease ? nvmtl_sv_pressure_allow() : 0;' not in d or
            'if (!__atomic_load_n(&t->_vramOn, __ATOMIC_ACQUIRE) || !lease || !pressureOk) continue;' not in d):
        p.append('plugin pressure gate missing')
    if 'if (pressure >= high) state = 1;' not in pfn or 'else if (pressure <= low) state = 0;' not in pfn:
        p.append('plugin pressure hysteresis missing')
    return p


check('P4 step 3: current pressure/auto-release contract passes', pressure_problems(fb, acc, dev) == [])
for label, f, a, d in [
    ('without live = mapped + unmapped', fb.replace('const unsigned long long live = mapped + unmapped;', 'const unsigned long long live = mapped;'), acc, dev),
    ('without pressure clamp', fb.replace('if (pressure > 100u) pressure = 100u;', ''), acc, dev),
    ('without low-watermark clamp', fb.replace('if (low >= high) low = high - 1;', ''), acc, dev),
    ('with auto release default off', fb, acc.replace('static int gNvVmAutoRelease = 1;', 'static int gNvVmAutoRelease = 0;'), dev),
    ('without surface_lease coupling', fb, acc.replace(' ||\n            !__atomic_load_n(&gNvVmSurfaceLease, __ATOMIC_ACQUIRE)', ''), dev),
    ('without auto-release hysteresis', fb, acc.replace('else if (pr.pressure <= low) state = 0;', ''), dev),
    ('without auto-release throttle', fb, acc.replace('if (ns < 5000ull * 1000000ull) return;', ''), dev),
    ('without plugin pressure fallback', fb, acc, dev.replace('atomic_store_explicit(&gSvStatPressureState, 1, memory_order_relaxed);\n        return 1;',
                                                               'atomic_store_explicit(&gSvStatPressureState, 1, memory_order_relaxed);\n        return 0;')),
    ('without plugin pressure gate', fb, acc, dev.replace('const int pressureOk = lease ? nvmtl_sv_pressure_allow() : 0;', 'const int pressureOk = 1;')),
]:
    check(f'P4 step 3 control: {label} is rejected', pressure_problems(f, a, d) != [])

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
