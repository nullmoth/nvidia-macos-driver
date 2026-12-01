#!/usr/bin/env python3
"""
Host regression test for nitro-perf v16:
1. NVMTLLibraryLoad.m shader cache startup stamp skip (.swept.<tag>, .swept-idx.<tag>, .trimmed).
2. NVRMFB reusable fFlipCfg / fFlipRep buffers across flipToMemory / cursorApply / reflip
   with zero per-flip IOMalloc/IOFree and clean teardown in NVRMNVDAFramebuffer::free().
"""
import pathlib, re, sys

REPO = pathlib.Path(__file__).resolve().parent.parent

def main() -> int:
    lib = (REPO / "plugin/NVMTLLibraryLoad.m").read_text()

    # 1. Stale sweep skips opendir when .swept.<tag> / .swept-idx.<tag> exists
    assert '"%s/.swept.%s"' in lib, "missing .swept.<tag> stamp in nvmtl_spvcache_drop_stale"
    assert '"%s/.swept-idx.%s"' in lib, "missing .swept-idx.<tag> stamp in nvmtl_aircache_drop_stale_idx"
    assert "nvmtl_cache_stamp_touch(stamp);" in lib
    print("ok   NVMTLLibraryLoad.m uses per-build .swept stamps to skip per-launch cache scans")

    # 2. Startup trim throttles via .trimmed while explicit trim stays unconditional
    m_trim_ex = re.search(r"static void nvmtl_spvcache_trim_now_ex\(const char \*dirc, BOOL startupOnly\)\s*\{(.*?)\n\}", lib, re.S)
    assert m_trim_ex, "nvmtl_spvcache_trim_now_ex not found"
    body = m_trim_ex.group(1)
    assert '"%s/.trimmed"' in body and "if (startupOnly" in body
    assert "nvmtl_spvcache_trim_now_ex(dirc, NO);" in lib, "explicit nvmtl_spvcache_trim_now must pass startupOnly=NO"
    assert "nvmtl_spvcache_trim_now_ex(dirc, startupOnly);" in lib, "async trim must propagate startupOnly"
    print("ok   NVMTLLibraryLoad.m throttles startup cache trim while preserving explicit trim")

    # 3. NVRMFB reusable flip config/reply buffers
    fb = (REPO / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text()
    assert "struct NvKmsKapiRequestedModeSetConfig *fFlipCfg = nullptr;" in fb
    assert "struct NvKmsKapiModeSetReplyConfig *fFlipRep = nullptr;" in fb

    for fn in ("NVRMNVDAFramebuffer::flipToMemory(", "NVRMNVDAFramebuffer::cursorApply(", "NVRMNVDAFramebuffer::reflip("):
        idx = fb.find(fn)
        assert idx != -1, f"{fn} not found"
        end = fb.find("\n}", idx)
        fn_body = fb[idx:end]
        assert "fFlipCfg" in fn_body and "fFlipRep" in fn_body, f"{fn} does not reuse fFlipCfg/fFlipRep"
        assert "IOFree(cfg" not in fn_body and "IOFree(rep" not in fn_body, f"{fn} must not IOFree reusable fFlipCfg/fFlipRep"

    m_free = re.search(r"void NVRMNVDAFramebuffer::free\(\)\s*\{(.*?)\n\}", fb, re.S)
    assert m_free, "NVRMNVDAFramebuffer::free() not found"
    free_body = m_free.group(1)
    assert "IOFree(fFlipCfg" in free_body and "IOFree(fFlipRep" in free_body
    print("ok   NVRMFB reuses fFlipCfg/fFlipRep across flip/cursor/reflip and frees in ::free()")

    # 4. nitro-perf v17: fast display-release split, partial dcache16 reset, O(1) copy-candidate skip, 144Hz VRAM cooldown
    vk = (REPO / "plugin/nvmtl_vk.c").read_text()
    ev = (REPO / "plugin/NVMTLEventSync.m").read_text()
    vp = (REPO / "kexts/NVRMFB/fb/nvrm-vram-pool.h").read_text()
    assert "int nvmtl_vk_submit_await(" in vk and "void nvmtl_vk_submit_reclaim(" in vk
    assert "offsetof(nvmtl_bindtable, dcache16) - offsetof(nvmtl_bindtable, dirty)" in vk
    assert ev.index("nvmtl_ws_part_landed(self") < ev.index("nvmtl_vk_submit_reclaim(reclaimF)")
    assert "_hasCopyCandidate" in ev
    assert "4ull * 1000ull * 1000ull" in vp
    print("ok   nitro-perf v17 fast display-release split, partial bt clear, O(1) copy skip, and 4ms VRAM cooldown verified")

    print("PASS")
    return 0

if __name__ == "__main__":
    sys.exit(main())
