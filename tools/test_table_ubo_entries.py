#!/usr/bin/env python3
"""The Uniform address table at binding 640 must cover all buffer and texture slots.

plugin/nvmtl_vk.c sizes each address-table snapshot to NVMTL_TABLE_BYTES = (2 * NVMTL_NBUF + NVMTL_NTEX) * 8 bytes
(192 entries: 32 buffer addresses, 32 self-pointers, and 128 bindless texture heap indices at slots 64..191). The
translator emits OpAccessChain into binding 640 at TEXTURE_INDEX_BASE + slot (64..191). table_ubo::convert turns the
runtime array into a fixed-length OpTypeArray of TABLE_ENTRIES; when TABLE_ENTRIES was 64, every texture slot read
indexed past the declared Uniform array length.

The negative control runs the same check on the pre-fix source (v3.4.1, commit f2ca179) and must fail."""
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
PRE_FIX = "f2ca179"
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += not ok


def parse_define(text, name):
    m = re.search(rf"^#define\s+{re.escape(name)}\s+(\d+)\b", text, re.M)
    return int(m.group(1)) if m else None


def parse_rust_u32(text, name):
    m = re.search(rf"\bconst\s+{re.escape(name)}\s*:\s*u32\s*=\s*(\d+)\s*;", text)
    return int(m.group(1)) if m else None


def check_sources(vk_src, addr_src, ubo_src):
    nbuf = parse_define(vk_src, "NVMTL_NBUF")
    ntex = parse_define(vk_src, "NVMTL_NTEX")
    has_formula = bool(re.search(
        r"#define\s+NVMTL_TABLE_BYTES\s+\(\(2\s*\*\s*NVMTL_NBUF\s*\+\s*NVMTL_NTEX\)\s*\*\s*sizeof\(uint64_t\)\)",
        vk_src,
    ))
    self_base = parse_rust_u32(addr_src, "ADDRESS_TABLE_SELF_BASE")
    tex_base = parse_rust_u32(addr_src, "TEXTURE_INDEX_BASE")
    entries = parse_rust_u32(ubo_src, "TABLE_ENTRIES")
    expected = None if (nbuf is None or ntex is None) else (2 * nbuf + ntex)
    ok = (
        has_formula
        and expected is not None
        and self_base == nbuf
        and tex_base == 2 * nbuf
        and entries == expected
        and entries >= tex_base + ntex
    )
    detail = f"nbuf={nbuf} ntex={ntex} self_base={self_base} tex_base={tex_base} entries={entries} expected={expected}"
    return ok, detail


vk_cur = (ROOT / "plugin/nvmtl_vk.c").read_text()
addr_cur = (ROOT / "translator/translator/src/passes/resources/buffer_addresses.rs").read_text()
ubo_cur = (ROOT / "translator/wrapper/src/table_ubo.rs").read_text()

ok_cur, det_cur = check_sources(vk_cur, addr_cur, ubo_cur)
arm("TABLE_ENTRIES matches NVMTL_TABLE_BYTES and covers texture slots 64..191", ok_cur, det_cur)

has_prev = subprocess.run(["git", "-C", str(ROOT), "cat-file", "-e", PRE_FIX], capture_output=True).returncode == 0
if has_prev:
    vk_old = subprocess.run(["git", "-C", str(ROOT), "show", f"{PRE_FIX}:plugin/nvmtl_vk.c"],
                            capture_output=True, text=True, check=True).stdout
    addr_old = subprocess.run(["git", "-C", str(ROOT), "show",
                               f"{PRE_FIX}:translator/translator/src/passes/resources/buffer_addresses.rs"],
                              capture_output=True, text=True, check=True).stdout
    ubo_old = subprocess.run(["git", "-C", str(ROOT), "show", f"{PRE_FIX}:translator/wrapper/src/table_ubo.rs"],
                             capture_output=True, text=True, check=True).stdout
    ok_old, det_old = check_sources(vk_old, addr_old, ubo_old)
    arm(f"negative control: pre-fix {PRE_FIX} fails the table size check", not ok_old, det_old)
else:
    arm(f"negative control: pre-fix {PRE_FIX} present in full clone", False, "shallow clone")

print("FAILED" if fails else "all ok")
sys.exit(1 if fails else 0)
