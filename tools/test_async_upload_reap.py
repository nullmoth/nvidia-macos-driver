#!/usr/bin/env python3
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
vk = (root / 'plugin/nvmtl_vk.c').read_text()
header = (root / 'plugin/nvmtl_vk.h').read_text()
sync = (root / 'plugin/NVMTLEventSync.m').read_text()
fails = 0


def check(name, ok):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name)
    fails += 0 if ok else 1


def body(text, signature):
    start = text.index(signature)
    return text[start:text.index('\n}\n', start)]


reap = body(vk, 'void nvmtl_vk_image_upload_reap(void)')
check('the reap entry point is exported', 'void nvmtl_vk_image_upload_reap(void);' in header)
check('the reap entry point skips the lock when no upload is pending',
      re.search(r'if \(__atomic_load_n\(&g_asyncup_n, __ATOMIC_ACQUIRE\)\) nvmtl_asyncup_reap_done\(\);', reap) is not None)
check('the pending-upload count changes atomically',
      '__atomic_add_fetch(&g_asyncup_n, 1, __ATOMIC_RELEASE);' in vk
      and '__atomic_sub_fetch(&g_asyncup_n, 1, __ATOMIC_RELEASE);' in vk
      and 'g_asyncup_n++' not in vk and 'g_asyncup_n--' not in vk)
finish = body(sync, '- (void)nvmtlFinishExecution:(NSError *)error {')
parts = finish.index('nvmtl_gsub_finish(p)')
call = finish.find('nvmtl_vk_image_upload_reap();')
check('command buffer completion reaps finished uploads after its own parts', call > parts)
check('the reap runs before completion is published', 0 <= call < finish.index('_executionDone = YES;'))
check('the reap runs outside the class-wide lock', '@synchronized' not in finish[parts:call])
finish_fn = body(vk, 'int nvmtl_vk_submit_finish(nvmtl_inflight *f)')
check('submit_finish does not reap: its synchronous callers may hold plugin locks', 'nvmtl_asyncup_reap' not in finish_fn
      and 'nvmtl_vk_image_upload_reap' not in finish_fn)
sys.exit(1 if fails else 0)
