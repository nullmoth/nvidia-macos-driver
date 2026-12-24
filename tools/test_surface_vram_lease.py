#!/usr/bin/env python3
"""Phase 3C12: plugin-side revocable surface VRAM imports (idle lease drop), default off.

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


# kernel switch, default off, root-only RW on allowlist
check('NVAccel exposes debug.nvaccel_vm_surface_lease default 0, registered and allowlisted',
      'static int gNvVmSurfaceLease = 0;' in acc and
      'SYSCTL_INT(_debug, OID_AUTO, nvaccel_vm_surface_lease, CTLFLAG_RW | CTLFLAG_LOCKED, &gNvVmSurfaceLease, 0,' in acc and
      'sysctl_register_oid(&sysctl__debug_nvaccel_vm_surface_lease)' in acc and
      '"nvaccel_vm_surface_lease"' in allow)

# plugin polling + watcher
lease_on = bounds(dev, 'static int nvmtl_surface_lease_on(')
check('plugin polls debug.nvaccel_vm_surface_lease and treats a missing switch as off',
      'sysctlbyname("debug.nvaccel_vm_surface_lease", &v, &n, NULL, 0)' in lease_on and
      'return 0;' in lease_on and 'return v != 0;' in lease_on)
tick = bounds(dev, 'static void nvmtl_sv_tick(void)\n{')
check('watcher releases only idle VRAM wrappers and only while the switch is 1',
      'const int lease = nvmtl_surface_lease_on();' in tick and
      'if (!__atomic_load_n(&t->_vramOn, __ATOMIC_ACQUIRE) || !lease) continue;' in tick and
      'now - last < idle' in tick and '[t nvmtlRevokeSurfaceVramIfIdle]' in tick and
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
                             'nvmtl_surface_vram_detach(&_vramBuf)',
                             '_vramOn = NO; _surfSynced = NO; _surfGen = 0; _surfSeed = 0;']) and
      rev.index('IOSurfaceLock(') < rev.index('nvmtl_vk_image_create_typed(') < rev.index('nvmtl_surface_vram_detach(') <
      rev.index('nvmtl_vk_bindless_rewrite(slot, ni.view)') < rev.index('nvmtl_vk_lease_retire(&old, &vb)') and
      'nvmtl_vk_image_destroy_immediate(&old)' not in rev and 'nvmtl_vk_buffer_destroy_immediate(&vb)' not in rev)
reap = bounds(vk, 'static void nvmtl_image_grace_reap(void)\n{')
check('lease retirement uses one deferred grace node with the full in-flight and begun horizon',
      'int nvmtl_vk_lease_retire(nvk_image *img, nvk_buffer *buf)' in vk and
      'int  nvmtl_vk_lease_retire(nvk_image *img, nvk_buffer *buf);' in vkh and
      'int nvmtl_vk_image_destroy_leased' not in vk and 'int nvmtl_vk_buffer_destroy_leased' not in vk and
      'e->seq = nvmtl_grace_seq_locked();' in vk and 'e->has_buf = 1;' in vk and
      'nvmtl_vk_image_destroy_now(&e->img);' in reap and 'if (e->has_buf)' in reap and
      't_grace_reaping = 1;' in reap and 'nvmtl_vk_buffer_destroy_body(&e->buf);' in reap and
      reap.index('nvmtl_vk_image_destroy_now(&e->img);') < reap.index('nvmtl_vk_buffer_destroy_body(&e->buf);') and
      'if (!nvmtl_vk_lease_retire(&old, &vb))' in rev and
      'nvmtl_vk_lease_retire(&old, &vb);' not in rev.replace('if (!nvmtl_vk_lease_retire(&old, &vb))', ''))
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
    if '_vramOn = NO; _surfSynced = NO;' not in o: p.append('state not switched to private')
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

print('PASS' if not fails else 'FAILED')
sys.exit(1 if fails else 0)
