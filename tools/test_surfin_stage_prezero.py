#!/usr/bin/env python3
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
objects = (root / 'plugin/NVMTLObjects.m').read_text()
vk = (root / 'plugin/nvmtl_vk.c').read_text()
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()
failures = []


def arm(name, ok):
    print(("ok   " if ok else "FAIL ") + name)
    if not ok:
        failures.append(name)


def body(source, signature):
    start = source.index(signature)
    open_at = source.index('{', start)
    depth = 0
    for at in range(open_at, len(source)):
        if source[at] == '{':
            depth += 1
        elif source[at] == '}':
            depth -= 1
            if depth == 0:
                return source[open_at:at + 1]
    raise ValueError(signature)


batch_switch = body(objects, 'static void nvmtl_surfin_batch_init(void)')
arm('surface-in batching is on by default in every process, WindowServer included',
    'getprogname' not in batch_switch and 'WindowServer' not in batch_switch
    and "!(e && e[0] == '0')" in batch_switch)

for signature in ('static int nvmtl_surfin_run_staged(', 'static int nvmtl_surfin_run_host(',
                  'int nvmtl_vk_image_write_host_batch('):
    arm(f'{signature.split("(")[0].split()[-1]} leaves the layout the command buffer recorded',
        not re.search(r'->layout\s*=', body(vk, signature)))

queued = body(objects, 'static void nvmtl_surface_in_for_cb(')
arm('a queued surface still records the post-upload layout when it is queued',
    'sr->_i.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;' in queued)

staged_switch = body(vk, 'static void nvmtl_surfin_stage_batch_init(void)')
arm('staged surface-in batching has an opt-out', 'NVMTL_SURFIN_STAGE_BATCH' in staged_switch)

free_body = body(fb, 'void NVRMNVDAFramebuffer::free()')
arm('free() releases no reference and drains no pool', 'release()' not in free_body and 'prezeroDrain' not in free_body)
arm('free() frees the prezero call and lock', 'thread_call_free(fPrezeroCall)' in free_body and 'IOLockFree(fPrezeroLock)' in free_body)

stop_body = body(fb, 'void NVRMNVDAFramebuffer::stop(IOService *provider)')
arm('stop() drains the pool and tears down the prezero call',
    'prezeroDrain(true)' in stop_body and '&fPrezeroCall' in stop_body)

arm('the prezero worker uses the driver callback allocator', 'fPrezeroCall = nvrmfbCall(prezeroFire, this);' in fb)

grant = body(fb, 'bool NVRMNVDAFramebuffer::vramGrant(')
hit = grant[grant.index('if (gotHit) {'):grant.index('OSAddAtomic64(1, &gCntPrezeroMisses);')]
arm('a pre-zeroed grant records an allocation cookie and advances the flip epoch',
    'gAllocations.insert(hit.mem, hit.size)' in hit and 'advanceFlipEpoch();' in hit
    and 'r->allocationCookie = allocationCookie;' in hit)
arm('a pre-zeroed block over the scanout or console is never handed out',
    'if (onScanout || onConsole) {' in hit)

worker = body(fb, 'void NVRMNVDAFramebuffer::prezeroFire(')
arm('the worker zeroes and verifies a block before pooling it',
    worker.index('nvu_zero_wide(kva, (size_t)allocSize);') < worker.index('fPrezeroSlots[me->fPrezeroCount++]')
    and 'live &&' in worker)

print(f'{len(failures)} failed')
sys.exit(1 if failures else 0)
