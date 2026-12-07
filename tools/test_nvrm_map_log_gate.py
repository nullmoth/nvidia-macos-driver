#!/usr/bin/env python3
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC_PATH = ROOT / "kexts/NVRM/os-xnu.cpp"
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += not ok


def extract_map_fn(text):
    return text.split("void *NV_API_CALL os_map_kernel_space", 1)[1].split("NvU64 nv_xnu_phys_for_kernel_va", 1)[0]


def trace_logs_gated(text):
    fn = extract_map_fn(text)
    entry_ok = bool(re.search(r"if\s*\(\s*nv_xnu_map_verbose\(\)\s*\)\s*kprintf\(\s*\"NVRM-xnu: >os_map_kernel_space", fn))
    mapped_ok = bool(re.search(r"if\s*\(\s*nv_xnu_map_verbose\(\)\s*\)\s*kprintf\(\s*\"NVRM-xnu:\s+mapped ->", fn))
    return entry_ok and mapped_ok


def errors_unconditional(text):
    fn = extract_map_fn(text)
    for msg in ("withPhysicalAddress FAILED", "md->map(cache=0x%x) FAILED", "nv_xnu_maps FULL"):
        if msg not in fn:
            return False
        if re.search(r"nv_xnu_map_verbose\(\)\s*\)\s*kprintf\([^;{}]*" + re.escape(msg), fn):
            return False
    return True


cur = SRC_PATH.read_text()
arm("pexpert header is included for PE_parse_boot_argn", "#include <pexpert/pexpert.h>" in cur)
arm("nv_xnu_map_verbose caches -nvrmmapverbose boot-arg lookup",
    bool(re.search(r'static bool nv_xnu_map_verbose\(void\)[\s\S]*?static int v = -1;[\s\S]*?PE_parse_boot_argn\("-nvrmmapverbose"', cur)))
arm("both hot os_map_kernel_space trace kprintf calls are gated", trace_logs_gated(cur))
arm("failure and table-full kprintf calls remain unconditional", errors_unconditional(cur))

old = subprocess.check_output(
    ["git", "-C", str(ROOT), "show", "60c5fb5:kexts/NVRM/os-xnu.cpp"],
    text=True,
)
arm("negative control: unpatched 60c5fb5 fails the trace-log gate check", not trace_logs_gated(old))
arm("negative control: unpatched 60c5fb5 still had the failure logs", errors_unconditional(old))

if fails:
    sys.exit(1)
print("PASS")
