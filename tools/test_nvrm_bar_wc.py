#!/usr/bin/env python3
"""Verify NVRM sets physical descriptor cache mode at creation (BAR1 WC) and screencapture skips UI codec registration."""
from pathlib import Path
import sys

root = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parents[1])
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else f" ({detail})"))
    fails += not ok


nvh = (root / "kexts/NVRM/nv-xnu.h").read_text()
nvrm = (root / "kexts/NVRM/NVRM.cpp").read_text()
osx = (root / "kexts/NVRM/os-xnu.cpp").read_text()
dev = (root / "plugin/NVMTLDevice.m").read_text()

arm("nv-xnu.h defines nv_xnu_desc_cache using kIOMemoryBufferCacheShift (28)",
    "nv_xnu_desc_cache" in nvh
    and "kIOWriteCombineCache << kCacheShift" in nvh
    and "kIOInhibitCache << kCacheShift" in nvh)

cmft = nvrm.split("IOReturn NVRMUserClient::clientMemoryForType(", 1)[1].split("IOReturn NVRMUserClient::externalMethod(", 1)[0]
arm("NVRM clientMemoryForType sets nv_xnu_desc_cache on GPU BAR descriptors",
    "IOMemoryDescriptor::withAddressRange(" in cmft
    and cmft.count("nv_xnu_desc_cache(caching)") == 2
    and "withPhysicalAddress(" not in cmft)

mapfn = osx.split("void *NV_API_CALL os_map_kernel_space", 1)[1].split("NvU64 nv_xnu_phys_for_kernel_va", 1)[0]
arm("os_map_kernel_space sets nv_xnu_desc_cache on BAR descriptors",
    "IOMemoryDescriptor::withAddressRange(" in mapfn
    and "nv_xnu_desc_cache(mode)" in mapfn
    and "withPhysicalAddress(" not in mapfn)

ui_skip = dev.split("static bool nvmtl_skip_codec_in_ui(", 1)[1].split("\n}\n", 1)[0]
pre_bundle = ui_skip.split("CFBundleGetMainBundle()", 1)[0]
arm("NVMTLDevice skips codec registration in screencapture by process name before bundle lookup",
    '"screencapture"' in pre_bundle and '"screencaptureui"' in ui_skip)

print(f"{fails} failed")
sys.exit(1 if fails else 0)
