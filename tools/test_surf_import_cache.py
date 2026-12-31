#!/usr/bin/env python3
"""Shared family-VRAM imports (NVMTL_SURF_IMPORT_CACHE): on by default, off only when set to 0, and the default cap
comes from nvmtl_ic_default_max_mb so an 8 GB card caches its 4K surface. The table rules and the cap tiers are
proven by tools/test_import_cache.c; these arms prove the plugin wiring."""
import pathlib, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
dev = (root / 'plugin/NVMTLDevice.m').read_text()
fails = 0
def check(name, ok):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name); fails += not ok
def func(src, head):
    i = src.find(head)
    return src[i:src.index('\n}\n', i)] if i >= 0 else ''
on = func(dev, 'static int nvmtl_ic_on(void)')
check('the cache is on by default and off only with NVMTL_SURF_IMPORT_CACHE=0', "on = !(e && e[0] == '0')" in on)
check('the switch is read once from the environment', 'getenv("NVMTL_SURF_IMPORT_CACHE")' in on and 'static int on = -1' in on)
maxb = func(dev, 'static uint64_t nvmtl_ic_max_bytes(void)')
check('the default surface cap is the card tier from nvmtl_ic_default_max_mb', 'nvmtl_ic_default_max_mb(nvmtl_vk_vram_bytes())' in maxb)
check('NVMTL_SURF_IMPORT_CACHE_MAX_MB still overrides the cap', 'NVMTL_SURF_IMPORT_CACHE_MAX_MB' in maxb)
sys.exit(1 if fails else 0)
