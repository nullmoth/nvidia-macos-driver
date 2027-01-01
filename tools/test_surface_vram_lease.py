#!/usr/bin/env python3
"""Phase 3C12: plugin-side revocable surface VRAM imports (idle lease drop), default on (pressure-gated).

The Metal plugin imports a surface's family VRAM through NVK (an RM duplicate). While a live wrapper holds that import,
NVAccel's idle-backing release correctly refuses it. With debug.nvaccel_vm_surface_lease=1 the plugin's background
watcher converts an idle surface wrapper back to a private image: it checks no command buffer/view/cache sharer holds
the import, locks the IOSurface (forcing the family page-off so the surface pages are current), creates a private image,
swaps to the private image and retires the old placed alias and imported buffer through NVK's deferred grace queues
(waiting for every submit in flight or command buffer begun at that point), then drops the import. The next import
then goes through nvAccelSurfVram (new backing + CE page-in). Default 0 keeps the old behaviour.

Checks the kernel switch/default/allowlist, the plugin watcher and revocation contract, and negative controls.
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
acc = (root / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
dev = (root / 'plugin/NVMTLDevice.m').read_text()
obj = (root / 'plugin/NVMTLObjects.m').read_text()
hdr = (root / 'plugin/NVMTLObjects.h').read_text()
vk = (root / 'plugin/nvmtl_vk.c').read_text()
vkh = (root / 'plugin/nvmtl_vk.h').read_text()
allow = (root / 'tools/test_sysctl_allowlist.py').read_text()
fails = 0


def check(name, ok, detail=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + (f' ({detail})' if detail else ''))
    fails += not ok


def bounds(src, start, end='\n}\n'):
    i = src.index(start)
    return src[i:src.index(end, i)]


# kernel switch, default on, root-only RW on allowlist
check('NVAccel exposes debug.nvaccel_vm_surface_lease default 1, registered and allowlisted',
      'static int gNvVmSurfaceLease = 1;' in acc and
      'SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_surface_lease, CTLFLAG_RW | CTLFLAG_LOCKED, &gNvVmSurfaceLease, 0,' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_surface_lease)' in acc and
      '"nvaccel_vm_surface_lease"' in allow)

# plugin polling + watcher
lease_on = bounds(dev, 'static int nvmtl_surface_lease_on(')
check('plugin polls debug.nvaccel_vm_surface_lease and treats a missing switch as off',
      'sysctlbyname("debug.nvaccel_vm_surface_lease", &v, &n, NULL, 0)' in lease_on and
      'return 0;' in lease_on and 'return v != 0;' in lease_on)
tick = bounds(dev, 'static void nvmtl_sv_tick(void)\n{')
check('watcher releases only idle VRAM wrappers and only while the switch is 1 and pressure allows',
      'const int lease = nvmtl_surface_lease_on();' in tick and
      'const int pressureOk = lease ? nvmtl_sv_pressure_allow() : 0;' in tick and
      'if (!__atomic_load_n(&t->_vramOn, __ATOMIC_ACQUIRE) || !lease || !pressureOk) continue;' in tick and
      'now - last < idle' in tick and '[idleCand[i] nvmtlRevokeSurfaceVramIfIdle]' in tick and
      'nvmtl_surface_vram_idle_ns()' in tick)
check('VRAM wrappers are registered once with a weak table and last-use time is updated',
      'nvmtl_surface_vram_watch(t);' in dev and 'gSurfVramReg = [NSHashTable weakObjectsHashTable];' in dev and
      't->_vramLastUseNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);' in dev and
      '__atomic_load_n(&t->_vramOn, __ATOMIC_ACQUIRE))' in obj and
      '__atomic_store_n(&t->_vramLastUseNs' in obj and
      'r->_vramOn) __atomic_store_n(&r->_vramLastUseNs' in obj)
check('import-cache detach refuses a shared cache entry and removes only a sole one',
      'static int nvmtl_surface_vram_detach(nvk_buffer *b)' in dev and
      'if (e->refs > 1) shared = 1;' in dev and 'else memset(e, 0, sizeof *e);' in dev and
      'return shared ? -1 : 0;' in dev)

rev = bounds(obj, '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {')
check('revocation checks sole use/view safety, forces page-off, preserves the image attributes and swaps to a private image',
      all(x in rev for x in ['_vramOn', '_resRefs', '_nviews', '_swzView', '_sampledDepthView', '_ownView', '_hasSwz',
                             'nvmtl_surface_sync(self)', 'IOSurfaceLock(_surf, kIOSurfaceLockReadOnly, &seed)',
                             'nvmtl_vk_image_create_typed(_i.w, _i.h, vkf, bpp, a8, mips, _stex ? 1 : 0, _i.mtl_type, layers, &ni)',
                             'nvmtl_surface_vram_detach(&_vramBuf)', 'const size_t vb_bytes = vb.size;',
                             '_vramOn = NO; _vramRevoked = YES; _surfSynced = NO; _surfGen = 0; _surfSeed = 0;']) and
      rev.index('IOSurfaceLock(') < rev.index('nvmtl_vk_image_create_typed(') < rev.index('nvmtl_surface_vram_detach(') <
      rev.index('const size_t vb_bytes = vb.size;') < rev.index('nvmtl_vk_bindless_rewrite(slot, ni.view)') <
      rev.index('nvmtl_vk_lease_retire(&old, &vb)') < rev.index('nvmtl_sv_stat_ok(vb_bytes)') and
      'nvmtl_vk_image_destroy_immediate(&old)' not in rev and 'nvmtl_vk_buffer_destroy_immediate(&vb)' not in rev)
reap = bounds(vk, 'static void nvmtl_image_grace_reap(void)\n{')
check('lease retirement uses one deferred grace node with the full in-flight and begun horizon',
      'int nvmtl_vk_lease_retire(nvk_image *img, nvk_buffer *buf)' in vk and
      'int  nvmtl_vk_lease_retire(nvk_image *img, nvk_buffer *buf);' in vkh and
      'int nvmtl_vk_image_destroy_leased' not in vk and 'int nvmtl_vk_buffer_destroy_leased' not in vk and
      'if (buf && !buf->buf) return 0;' in vk and 'if (buf) {' in vk and
      'e->seq = nvmtl_grace_seq_locked();' in vk and 'e->has_buf = 1;' in vk and
      'nvmtl_vk_image_destroy_now(&e->img);' in reap and 'if (e->has_buf)' in reap and
      't_grace_reaping = 1;' in reap and 'nvmtl_vk_buffer_destroy_body(&e->buf);' in reap and
      reap.index('nvmtl_vk_image_destroy_now(&e->img);') < reap.index('nvmtl_vk_buffer_destroy_body(&e->buf);') and
      'if (!nvmtl_vk_lease_retire(&old, &vb))' in rev and
      'nvmtl_vk_lease_retire(&old, &vb);' not in rev.replace('if (!nvmtl_vk_lease_retire(&old, &vb))', ''))
reimp = bounds(obj, '- (BOOL)nvmtlReimportSurfaceVramIfNeeded:')
check('P4 reimport: a revoked wrapper returns to shared family VRAM on next use and retires the private image through grace',
      all(x in reimp for x in ['_vramRevoked', '_vramOn', 'nvmtl_surface_pending_write(cb, r)',
                               'nvmtl_surface_vram_alias(r->_surf, r->_plane, r->_i.w, r->_i.h, vkf, bpp, a8, r->_stex ? 1 : 0, &vb, &ni)',
                               'r->_i.placed', 'const size_t vb_bytes = vb.size;',
                               'r->_vramOn = YES;', 'r->_vramRevoked = NO;',
                               'nvmtl_vram_tag_set(r->_surf, r->_plane, seed);',
                               'nvmtl_vk_bindless_rewrite(slot, ni.view)',
                               'nvmtl_vk_lease_retire(&old, NULL)', 'nvmtl_sv_stat_reimport(1, vb_bytes)']) and
      reimp.index('nvmtl_surface_pending_write(cb, r)') < reimp.index('nvmtl_surface_vram_alias(') <
      reimp.index('const size_t vb_bytes = vb.size;') < reimp.index('nvmtl_vk_lease_retire(&old, NULL)') <
      reimp.index('nvmtl_sv_stat_reimport(1, vb_bytes)') and
      'nvmtl_vk_image_destroy_immediate(&old)' not in reimp and
      'int nvmtl_surface_vram_alias(IOSurfaceRef surf, NSUInteger plane, uint32_t w, uint32_t h, uint32_t vkf,' in dev)
check('P4 reimport: hooks run before every surface use (bind, render attachment, view creation, CPU replace) and after pending writes',
      'if (nvmtl_surface_pending_write(cb, r)) return;' in bounds(obj, 'static void nvmtl_surface_in_for_cb(') and
      'if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:cb];' in obj and
      'if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:nil];' in obj and
      obj.count('nvmtlReimportSurfaceVramIfNeeded:cb]') >= 4 and
      'nvmtlReimportSurfaceVramIfNeeded:nil]' in bounds(obj, '- (id<MTLTexture>)nvmtlViewWithFormat:') and
      'nvmtlReimportSurfaceVramIfNeeded:nil]' in bounds(obj, '- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:') and
      'nvmtlReimportSurfaceVramIfNeeded:nil]' in bounds(obj, '- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:'))

def reimport_problems(o):
    p = []
    if '- (BOOL)nvmtlReimportSurfaceVramIfNeeded:' not in o: return ['reimport method missing']
    r = bounds(o, '- (BOOL)nvmtlReimportSurfaceVramIfNeeded:')
    if 'if (cb ? nvmtl_surface_pending_write(cb, r) : nvmtl_surface_pending_write_any(r)) return NO;' not in r: p.append('pending write not checked before reimport')
    if 'nvmtl_surface_vram_alias(r->_surf' not in r: p.append('family VRAM alias not re-created')
    if 'r->_vramOn = YES;' not in r or 'r->_vramRevoked = NO;' not in r: p.append('wrapper not switched back to VRAM')
    if 'nvmtl_vk_bindless_rewrite(slot, ni.view)' not in r: p.append('bindless slot not rewritten to re-imported view')
    if 'nvmtl_vk_lease_retire(&old, NULL)' not in r: p.append('old private image not retired through grace')
    if 'nvmtl_vram_tag_set(r->_surf, r->_plane, seed);' not in r: p.append('surface tag not marked current after page-in')
    if 'nvmtl_vk_image_destroy_immediate(&old)' in r: p.append('old private image destroyed immediately')
    if 'if (nvmtl_surface_pending_write(cb, r)) return;' not in o: p.append('bind path does not check pending writes before reimport')
    if 'if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:cb];' not in o: p.append('bind path does not reimport')
    if 'if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:nil];' not in o: p.append('surface-in/view/CPU path does not reimport')
    if '_vramOn = NO; _vramRevoked = YES;' not in o: p.append('revocation does not mark wrapper revoked')
    return p

check('P4 reimport: current re-import contract passes', reimport_problems(obj) == [])
for label, o in [
    ('without the pending-write guard before re-import', obj.replace('if (cb ? nvmtl_surface_pending_write(cb, r) : nvmtl_surface_pending_write_any(r)) return NO;', '')),
    ('without re-creating the family VRAM alias', obj.replace('nvmtl_surface_vram_alias(r->_surf, r->_plane, r->_i.w, r->_i.h, vkf, bpp, a8, r->_stex ? 1 : 0, &vb, &ni)', '0')),
    ('without switching the wrapper back to VRAM', obj.replace('r->_vramOn = YES;', 'r->_vramOn = NO;')),
    ('without rewriting the bindless slot', obj.replace('nvmtl_vk_bindless_rewrite(slot, ni.view);', 'nvmtl_vk_bindless_rewrite(slot, old.view);')),
    ('destroying the old private image immediately', obj.replace('nvmtl_vk_lease_retire(&old, NULL)', 'nvmtl_vk_image_destroy_immediate(&old)')),
    ('without marking the surface current after page-in', obj.replace('nvmtl_vram_tag_set(r->_surf, r->_plane, seed);', '')),
    ('without the SurfaceIn re-import hook', obj.replace('if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:nil];', '')),
    ('without the bind-path re-import hook', obj.replace('if (__atomic_load_n(&r->_vramRevoked, __ATOMIC_ACQUIRE)) [r nvmtlReimportSurfaceVramIfNeeded:cb];', '')),
    ('without marking the wrapper revoked on revocation', obj.replace('_vramOn = NO; _vramRevoked = YES;', '_vramOn = NO;')),
]:
    check(f'P4 reimport control: {label} is rejected', reimport_problems(o) != [])
check('view teardown returns the root _nviews count and resref waits for a move/revoke gate before counting a new use',
      'if (_parent) __atomic_sub_fetch(&_parent->_nviews, 1, __ATOMIC_ACQ_REL);' in obj and
      'while (__atomic_load_n(&t->_rstate, __ATOMIC_ACQUIRE) == 2) sched_yield();' in obj and
      'while (__atomic_load_n(&b->_rstate, __ATOMIC_ACQUIRE) == 2) sched_yield();' in obj and
      '__atomic_add_fetch(&t->_resRefs, d, __ATOMIC_ACQ_REL);' in obj)
check('immediate destroy helpers remain for a fresh never-used private image only',
      'void nvmtl_vk_image_destroy_immediate(nvk_image *i)' in vk and
      'void nvmtl_vk_buffer_destroy_immediate(nvk_buffer *b)' in vk and
      'void nvmtl_vk_image_destroy_immediate(nvk_image *i);' in vkh and
      'void nvmtl_vk_buffer_destroy_immediate(nvk_buffer *b);' in vkh and
      'void nvmtl_vk_image_destroy_immediate(nvk_image *i)\n{' in vk and 'nvmtl_vk_image_destroy_now(i);' in vk and
      'nvmtl_vk_image_destroy_immediate(&ni)' in rev)

# negative controls
def lease_problems(d, o):
    p = []
    if 'sysctlbyname("debug.nvaccel_vm_surface_lease"' not in d: p.append('no switch poll')
    if 'if (e->refs > 1) shared = 1;' not in d: p.append('shared cache not refused')
    if 'IOSurfaceLock(_surf, kIOSurfaceLockReadOnly, &seed)' not in o: p.append('no page-off lock')
    if 'nvmtl_vk_lease_retire(&old, &vb)' not in o: p.append('old alias/buffer not retired together through grace')
    if 'nvmtl_vk_image_destroy_immediate(&old)' in o or 'nvmtl_vk_buffer_destroy_immediate(&vb)' in o:
        p.append('old import destroyed immediately')
    if 'nvmtl_vk_bindless_rewrite(slot, ni.view)' not in o: p.append('bindless slot not rewritten before retire')
    if 'nvmtl_vk_image_create_typed(_i.w, _i.h, vkf, bpp, a8, mips, _stex ? 1 : 0, _i.mtl_type, layers, &ni)' not in o:
        p.append('private image attributes not preserved')
    if '_vramOn = NO; _vramRevoked = YES;' not in o: p.append('state not switched to private/revoked')
    rv = bounds(o, '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {')
    if 'if (_i.vfl' in rv or '&& !_i.vfl' in rv: p.append('vfl guard rejects family VRAM alias format lists')
    return p


check('current plugin lease contract passes', lease_problems(dev, obj) == [])
for label, d, o in [
    ('without the sysctl gate', dev.replace('sysctlbyname("debug.nvaccel_vm_surface_lease", &v, &n, NULL, 0)', '0'), obj),
    ('while allowing a shared cache import to be destroyed', dev.replace('if (e->refs > 1) shared = 1;', 'if (false) shared = 1;'), obj),
    ('without forcing the surface page-off first', dev, obj.replace('IOSurfaceLock(_surf, kIOSurfaceLockReadOnly, &seed)', '0')),
    ('without joint deferred retirement', dev, obj.replace('nvmtl_vk_lease_retire(&old, &vb)', 'nvmtl_vk_image_destroy_immediate(&old)')),
    ('with the buffer freed before the placed image', dev, obj.replace('nvmtl_vk_lease_retire(&old, &vb)', 'nvmtl_vk_image_destroy_immediate(&old); nvmtl_vk_buffer_destroy_immediate(&vb)')),
    ('without rewriting the bindless slot first', dev, obj.replace('nvmtl_vk_bindless_rewrite(slot, ni.view)', 'nvmtl_vk_bindless_rewrite(slot, old.view)')),
    ('without preserving the image attributes', dev, obj.replace('a8, mips, _stex ? 1 : 0, _i.mtl_type, layers, &ni)', 'a8, 1, _stex ? 1 : 0, 2, 1, &ni)')),
    ('with the vfl format-list guard reintroduced (lease skip=type bug)', dev,
     obj.replace('if (_i.samples > 1 || _i.mtl_type == 4', 'if (_i.vfl || _i.samples > 1 || _i.mtl_type == 4', 1)),
]:
    check(f'control: {label} is rejected', lease_problems(d, o) != [])

# model: eligibility and state transition
def eligible(v, lease, idle_ms, res_refs=0, nviews=0, shared=False, placed=True):
    return bool(lease and v['vram_on'] and v['placed'] == placed and res_refs == 0 and nviews == 0 and
                not shared and v['last_use'] and idle_ms >= 4000 and v['surf'] and v['img'])
base = {'vram_on': True, 'placed': True, 'last_use': True, 'surf': True, 'img': True}
check('model: idle sole VRAM wrapper is eligible while lease is on', eligible(base, 1, 4000))
check('model: default off, recent use, shared cache, busy refs/views, placed/private and missing surface are excluded',
      not eligible(base, 0, 4000) and not eligible(base, 1, 3999) and not eligible(base, 1, 4000, res_refs=1) and
      not eligible(base, 1, 4000, nviews=1) and not eligible(base, 1, 4000, shared=True) and
      not eligible(base, 1, 4000, placed=False) and not eligible({**base, 'surf': False}, 1, 4000))

# P4 step 1: lease statistics and type/eligibility audit (counters only, no lease decision changes)
stats = bounds(dev, 'static void nvmtl_sv_stats_log(')
check('P4 stats: process-local atomic counters cover attempt/ok/skip/fail, page-off, released bytes, re-import and retirement leak',
      all(x in dev for x in ['gSvStatAttempt', 'gSvStatOk', 'gSvStatSkipTotal', 'gSvStatFailTotal',
                             'gSvStatPageoff', 'gSvStatPageoffFail', 'gSvStatRelBytes', 'gSvStatRetireLeak',
                             'gSvStatReimportOk', 'gSvStatReimportFail', 'gSvStatReimportBytes',
                             'gSvStatAttemptTypes[11]', 'gSvStatImportTypes[11]',
                             'gSvStatSkip[NVMTL_SV_SKIP_N]', 'gSvStatFail[NVMTL_SV_FAIL_N]']) and
      'nvmtl_sv_stat_attempt(' in dev and 'nvmtl_sv_stat_import(' in dev and
      'nvmtl_sv_stat_ok(' in dev and 'nvmtl_sv_stat_skip(' in dev and 'nvmtl_sv_stat_fail(' in dev and
      'nvmtl_sv_stat_pageoff(' in dev and 'nvmtl_sv_stat_reimport(' in dev and 'nvmtl_sv_stat_retire_leak(' in dev)
check('P4 stats: syslog summary reports attempt/ok/skip/fail, pageoff, relbytes, reimport and audit types/reasons without pointers',
      'syslog(LOG_NOTICE, "NullMoth: surfvram lease stats pid=%d lease=%d pressure=%d pstate=%d pblocks=%llu '
      'ticks=%llu reg=%lu vram=%u idle=%u '
      'revoke=%u batch=%u idle_ms=%llu attempt=%llu ok=%llu skip=%llu fail=%llu pageoff=%llu pageoff_fail=%llu '
      'relbytes=%llu reimport=%llu reimport_fail=%llu retire_leak=%llu"' in stats and
      'syslog(LOG_NOTICE, "NullMoth: surfvram lease audit pid=%d types_attempt=[1d:%llu 1da:%llu 2d:%llu 2da:%llu '
      'ms:%llu cube:%llu cubea:%llu 3d:%llu msa:%llu tb:%llu other:%llu] types_import=[' in stats and
      all(x in stats for x in ['types_attempt=[1d:', 'types_import=[1d:', 'skip=[notvram:', 'root:', 'surf:', 'img:',
                             'swz:', 'views:', 'type:', 'usage:', 'sysmem:', 'busy:', 'shared:', 'unplaced:', 'recheck:',
                             'fail=[lock:', 'pixfmt:', 'image:']) and
      '%p' not in stats and 'IOSurfaceGetID' not in stats and '&_surf' not in stats)
check('P4 stats: tick logs on lease transition, first ticks and every 60 ticks, and never logs while lease stays off',
      'gSvStatTicks' in tick and 'gSvLeaseWasOn' in tick and
      'nvmtl_sv_stats_log((unsigned long)all.count, vram, idleN, revokeN, batch, idle_ms, lease)' in tick and
      'lease ? (wasOn != lease || ticks <= 4 || ticks % 60 == 0) : (wasOn != lease)' in tick and
      'nvmtl_sv_stats_log(' in tick and
      'nvmtl_sv_stat_import(t->_i.mtl_type)' in dev)
check('P4 stats: every revocation path records one attempt and one outcome; page-off and released bytes are counted',
      'if (_i.vfl' not in rev and '&& !_i.vfl' not in rev and
      rev.count('nvmtl_sv_stat_attempt(_i.mtl_type)') == 1 and
      rev.count('return NO;') == 10 and
      all(x in rev for x in ['NVMTL_SV_SKIP_NOT_VRAM', 'NVMTL_SV_SKIP_ROOT', 'NVMTL_SV_SKIP_SURF', 'NVMTL_SV_SKIP_IMG',
                             'NVMTL_SV_SKIP_SWZ', 'NVMTL_SV_SKIP_VIEWS', 'NVMTL_SV_SKIP_TYPE', 'NVMTL_SV_SKIP_USAGE',
                             'NVMTL_SV_SKIP_SYSMEM', 'NVMTL_SV_SKIP_BUSY', 'NVMTL_SV_SKIP_SHARED', 'NVMTL_SV_SKIP_UNPLACED',
                             'NVMTL_SV_SKIP_RECHECK', 'NVMTL_SV_FAIL_LOCK', 'NVMTL_SV_FAIL_PIXFMT', 'NVMTL_SV_FAIL_IMAGE']) and
      'nvmtl_sv_stat_pageoff(1)' in rev and 'nvmtl_sv_stat_pageoff(0)' in rev and
      'const size_t vb_bytes = vb.size;' in rev and
      'nvmtl_sv_stat_ok(vb_bytes)' in rev and 'nvmtl_sv_stat_retire_leak()' in rev and
      rev.index('nvmtl_sv_stat_attempt(') < rev.index('if (!_vramOn)') < rev.index('nvmtl_sv_stat_ok(vb_bytes)') < rev.index('return done;'))

# P4 stats negative controls
def stats_problems(d, o):
    p = []
    st = bounds(d, 'static void nvmtl_sv_stats_log(') if 'static void nvmtl_sv_stats_log(' in d else ''
    tk = bounds(d, 'static void nvmtl_sv_tick(void)\n{') if 'static void nvmtl_sv_tick(void)\n{' in d else ''
    rv = bounds(o, '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {') if '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {' in o else ''
    if 'attempt=%llu ok=%llu skip=%llu fail=%llu' not in st: p.append('summary counters missing')
    if 'revoke=%u batch=%u idle_ms=%llu' not in st: p.append('batch/idle summary fields missing')
    if 'pressure=%d pstate=%d pblocks=%llu' not in st: p.append('pressure summary fields missing')
    if 'reimport=%llu reimport_fail=%llu' not in st: p.append('reimport summary fields missing')
    if 'types_attempt=' not in st or 'types_import=' not in st or 'skip=[' not in st or 'fail=[' not in st: p.append('audit counters missing')
    if '%p' in st: p.append('pointer format in stats')
    if 'nvmtl_sv_stats_log(' not in tk or 'gSvLeaseWasOn' not in tk: p.append('tick does not log transitions/periodically')
    if 'nvmtl_sv_stat_attempt(_i.mtl_type)' not in rv: p.append('attempt not counted')
    if 'nvmtl_sv_stat_skip(NVMTL_SV_SKIP_SHARED)' not in rv: p.append('shared skip not counted')
    if 'nvmtl_sv_stat_fail(pf_ok ? NVMTL_SV_FAIL_IMAGE : NVMTL_SV_FAIL_PIXFMT)' not in rv: p.append('image/pixfmt failure not counted')
    if 'const size_t vb_bytes = vb.size;' not in rv or 'nvmtl_sv_stat_ok(vb_bytes)' not in rv: p.append('released bytes not captured before retire')
    if 'nvmtl_sv_stat_import(t->_i.mtl_type)' not in d: p.append('import type not counted')
    return p


check('P4 stats: current audit contract passes', stats_problems(dev, obj) == [])
for label, d, o in [
    ('without the stats line', dev.replace('nvmtl_sv_stats_log((unsigned long)all.count, vram, idleN, revokeN, batch, idle_ms, lease)', '0'), obj),
    ('without attempt counting', dev, obj.replace('nvmtl_sv_stat_attempt(_i.mtl_type);', '')),
    ('without shared-cache skip counting', dev, obj.replace('nvmtl_sv_stat_skip(NVMTL_SV_SKIP_SHARED);', '')),
    ('without image/pixfmt failure counting', dev, obj.replace('nvmtl_sv_stat_fail(pf_ok ? NVMTL_SV_FAIL_IMAGE : NVMTL_SV_FAIL_PIXFMT);', '')),
    ('without released-byte counting', dev, obj.replace('nvmtl_sv_stat_ok(vb_bytes);', '')),
    ('with released bytes read after retire (the old relbytes=0 bug)', dev, obj.replace('nvmtl_sv_stat_ok(vb_bytes);', 'nvmtl_sv_stat_ok(vb.size);')),
    ('with a pointer format in the stats line', dev.replace('relbytes=%llu reimport=%llu reimport_fail=%llu retire_leak=%llu', 'relbytes=%llu reimport=%llu reimport_fail=%llu ptr=%p retire_leak=%llu'), obj),
    ('without import-type counting', dev.replace('nvmtl_sv_stat_import(t->_i.mtl_type);', ''), obj),
]:
    check(f'P4 stats control: {label} is rejected', stats_problems(d, o) != [])

# model: every attempt has exactly one outcome and type buckets match the audit labels
TYPE_NAMES = ['1d', '1da', '2d', '2da', 'ms', 'cube', 'cubea', '3d', 'msa', 'tb', 'other']
def type_bucket(t): return t if 0 <= t < 10 else 10
def sv_model(lease_on=True, vram=True, root=True, surf=True, img=True, swz=False, views=False, typ_ok=True,
             usage_ok=True, sysmem=False, busy=False, shared=False, placed=True, lock=True, pixfmt=True, create=True,
             retire=True):
    st = {'attempt': 0, 'ok': 0, 'skip': 0, 'fail': 0, 'pageoff': 0, 'pageoff_fail': 0, 'relbytes': 0, 'leak': 0}
    if not lease_on:
        return st
    st['attempt'] += 1
    if not vram or not root or not surf or not img or swz or views or not typ_ok or not usage_ok or sysmem or busy:
        st['skip'] += 1; return st
    if not placed:
        st['skip'] += 1; return st
    if not lock:
        st['pageoff_fail'] += 1; st['fail'] += 1; return st
    st['pageoff'] += 1
    if not pixfmt or not create:
        st['fail'] += 1; return st
    if shared:
        st['skip'] += 1; return st
    st['ok'] += 1; st['relbytes'] += 4096
    if not retire: st['leak'] += 1
    return st
check('P4 stats model: ok+skip+fail == attempt for every outcome and released bytes/leaks are exact',
      all((lambda s: s['ok'] + s['skip'] + s['fail'] == s['attempt'])(sv_model(**kw)) for kw in [
          {}, {'lease_on': False}, {'vram': False}, {'root': False}, {'surf': False}, {'img': False}, {'swz': True},
          {'views': True}, {'typ_ok': False}, {'usage_ok': False}, {'sysmem': True}, {'busy': True}, {'placed': False},
          {'lock': False}, {'pixfmt': False}, {'create': False}, {'shared': True}, {'retire': False}]) and
      sv_model()['relbytes'] == 4096 and sv_model(retire=False)['leak'] == 1 and sv_model(lease_on=False)['attempt'] == 0)
check('P4 stats model: texture type buckets cover 1D..texture-buffer and collapse unknown types to other',
      [type_bucket(i) for i in range(10)] == list(range(10)) and type_bucket(10) == 10 and type_bucket(99) == 10 and
      len(TYPE_NAMES) == 11)

# P4 step 2: per-tick batch/stagger, idle_ms validation and lease=0 poll downclock
idle_fn = bounds(dev, 'static uint64_t nvmtl_surface_vram_idle_ns(')
batch_fn = bounds(dev, 'static unsigned nvmtl_surface_vram_batch(')
arm_fn = bounds(dev, 'static void nvmtl_sv_arm(')
check('P4 step 2: idle_ms validates and clamps NVMTL_SURF_VRAM_IDLE_MS; batch defaults to 4 and clamps to 1..64',
      all(x in dev for x in ['NVMTL_SV_IDLE_DEFAULT_MS 4000ull', 'NVMTL_SV_IDLE_MIN_MS     100ull',
                             'NVMTL_SV_IDLE_MAX_MS     3600000ull', 'NVMTL_SV_BATCH_DEFAULT   4u',
                             'NVMTL_SV_BATCH_MAX       64u', 'NVMTL_SV_POLL_ON_NS      1000000000ull',
                             'NVMTL_SV_POLL_OFF_NS     5000000000ull']) and
      'end && end != e && *end == \'\\0\'' in idle_fn and
      'if (ms < NVMTL_SV_IDLE_MIN_MS) ms = NVMTL_SV_IDLE_MIN_MS;' in idle_fn and
      'if (ms > NVMTL_SV_IDLE_MAX_MS) ms = NVMTL_SV_IDLE_MAX_MS;' in idle_fn and
      'end && end != e && *end == \'\\0\'' in batch_fn and
      'if (n < 1) n = 1;' in batch_fn and 'if (n > NVMTL_SV_BATCH_MAX) n = NVMTL_SV_BATCH_MAX;' in batch_fn)
check('P4 step 2: tick sorts idle candidates oldest-first, caps attempts per tick and staggers the rest to later ticks',
      'NSMutableArray *idleCand' in tick and
      '[idleCand sortUsingComparator:^NSComparisonResult(id a, id b)' in tick and
      'la < lb ? NSOrderedAscending' in tick and
      'const NSUInteger n = idleCand.count < batch ? idleCand.count : (NSUInteger)batch;' in tick and
      'revokeN = (unsigned)n;' in tick and
      'for (NSUInteger i = 0; i < n; i++) [idleCand[i] nvmtlRevokeSurfaceVramIfIdle];' in tick)
check('P4 step 2: lease=0 polls at 5 s and lease=1 at 1 s; watcher uses the cached lease state',
      'dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns)' in arm_fn and
      'if (more) nvmtl_sv_arm(lease ? NVMTL_SV_POLL_ON_NS : NVMTL_SV_POLL_OFF_NS);' in tick and
      'nvmtl_sv_arm(atomic_load_explicit(&gSvLeaseWasOn, memory_order_relaxed) ? NVMTL_SV_POLL_ON_NS : NVMTL_SV_POLL_OFF_NS);' in dev and
      'nvmtl_surface_lease_on()' not in dev[dev.index('static void nvmtl_surface_vram_watch('):
                                           dev.index('\n}\n', dev.index('static void nvmtl_surface_vram_watch('))])
check('P4 step 2: skipped/failed idle candidates defer another idle interval so an ineligible old wrapper cannot starve a batch',
      'static inline void nvmtl_sv_defer_idle(NVMTLTexture *t)' in dev and
      'if (t) __atomic_store_n(&t->_vramLastUseNs, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), __ATOMIC_RELEASE);' in dev and
      rev.count('nvmtl_sv_defer_idle(self)') == 13)

def step2_problems(d, o):
    p = []
    idf = bounds(d, 'static uint64_t nvmtl_surface_vram_idle_ns(') if 'static uint64_t nvmtl_surface_vram_idle_ns(' in d else ''
    bf = bounds(d, 'static unsigned nvmtl_surface_vram_batch(') if 'static unsigned nvmtl_surface_vram_batch(' in d else ''
    tk = bounds(d, 'static void nvmtl_sv_tick(void)\n{') if 'static void nvmtl_sv_tick(void)\n{' in d else ''
    rv = bounds(o, '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {') if '- (BOOL)nvmtlRevokeSurfaceVramIfIdle {' in o else ''
    if 'NVMTL_SV_IDLE_MIN_MS' not in idf or 'NVMTL_SV_IDLE_MAX_MS' not in idf: p.append('idle_ms not clamped')
    if 'NVMTL_SV_BATCH_MAX' not in bf or 'if (n < 1) n = 1;' not in bf: p.append('batch not clamped')
    if 'sortUsingComparator' not in tk or 'idleCand.count < batch' not in tk: p.append('tick batch/sort missing')
    if 'NVMTL_SV_POLL_OFF_NS' not in tk or 'NVMTL_SV_POLL_ON_NS' not in tk: p.append('poll intervals missing')
    if 'nvmtl_sv_defer_idle(self)' not in rv: p.append('skip defer missing')
    return p


check('P4 step 2: current batch/poll contract passes', step2_problems(dev, obj) == [])
for label, d, o in [
    ('without idle_ms clamps', dev.replace('if (ms < NVMTL_SV_IDLE_MIN_MS) ms = NVMTL_SV_IDLE_MIN_MS;', '')
                                  .replace('if (ms > NVMTL_SV_IDLE_MAX_MS) ms = NVMTL_SV_IDLE_MAX_MS;', ''), obj),
    ('without batch clamps', dev.replace('if (n < 1) n = 1;', '').replace('if (n > NVMTL_SV_BATCH_MAX) n = NVMTL_SV_BATCH_MAX;', ''), obj),
    ('without per-tick batch cap', dev.replace('const NSUInteger n = idleCand.count < batch ? idleCand.count : (NSUInteger)batch;',
                                               'const NSUInteger n = idleCand.count;'), obj),
    ('without oldest-first sorting', dev.replace('[idleCand sortUsingComparator:^NSComparisonResult(id a, id b) {', 'if (0) {'), obj),
    ('with lease=0 polling at the on interval', dev.replace('if (more) nvmtl_sv_arm(lease ? NVMTL_SV_POLL_ON_NS : NVMTL_SV_POLL_OFF_NS);',
                                                           'if (more) nvmtl_sv_arm(NVMTL_SV_POLL_ON_NS);'), obj),
    ('without deferred retry after a skip', dev, obj.replace('nvmtl_sv_defer_idle(self);', '')),
]:
    check(f'P4 step 2 control: {label} is rejected', step2_problems(d, o) != [])

def parse_ms(s, default, lo, hi):
    if s is None or s == '': ms = default
    else:
        try: ms = int(s, 10) if s.isdigit() else default
        except ValueError: ms = default
    return min(hi, max(lo, ms))
def poll_ns(lease): return 1000000000 if lease else 5000000000
def pick_batch(cands, batch):
    return sorted(cands, key=lambda c: c[0])[:batch]
check('P4 step 2 model: idle_ms defaults to 4000, rejects junk, and clamps 100..3600000; batch clamps 1..64',
      parse_ms(None, 4000, 100, 3600000) == 4000 and parse_ms('', 4000, 100, 3600000) == 4000 and
      parse_ms('junk', 4000, 100, 3600000) == 4000 and parse_ms('500', 4000, 100, 3600000) == 500 and
      parse_ms('0', 4000, 100, 3600000) == 100 and parse_ms('99', 4000, 100, 3600000) == 100 and
      parse_ms('999999999', 4000, 100, 3600000) == 3600000 and
      parse_ms('0', 4, 1, 64) == 1 and parse_ms('4', 4, 1, 64) == 4 and parse_ms('999', 4, 1, 64) == 64)
check('P4 step 2 model: lease=0 lowers polling to 5 s; oldest idle candidates fill the batch and the rest wait a tick',
      poll_ns(0) == 5000000000 and poll_ns(1) == 1000000000 and
      pick_batch([(30, 'c'), (10, 'a'), (20, 'b')], 2) == [(10, 'a'), (20, 'b')] and
      pick_batch([(10, 'a')], 4) == [(10, 'a')])

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
