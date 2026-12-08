#!/usr/bin/env python3
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
PATCH_PATH = ROOT / "nvk/nvk-upstream-nak.patch"
BUILD_PATH = ROOT / "build/build_nvk.sh"
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += not ok


def patch_files(text):
    return re.findall(r"^--- a/(.+)$", text, re.M)


def has_stale_hunks(text):
    files = set(patch_files(text))
    if "src/nouveau/compiler/nak/sm70_encode.rs" in files:
        return True
    if "src/nouveau/compiler/nak_nir_lower_tex.c" in files:
        return True
    if "+        Op::Ldcg(_) => ToUr," in text:
        return True
    return False


def patch_calls_noninteractive(text):
    calls = [line.strip() for line in text.splitlines() if line.strip().startswith("patch -p1 ")]
    return len(calls) >= 3 and all("--batch" in c and " -N " in c for c in calls)


cur_patch = PATCH_PATH.read_text()
cur_build = BUILD_PATH.read_text()

expected = {
    "src/nouveau/compiler/latencies/lat_rs_gen.py",
    "src/nouveau/compiler/nak/ir.rs",
    "src/nouveau/compiler/nak/opt_bar_prop.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_common.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_postpass.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_prepass.rs",
    "src/nouveau/compiler/nak/opt_jump_thread.rs",
    "src/nouveau/compiler/nak/sm120_instr_latencies.rs",
    "src/nouveau/compiler/nak_nir.c",
    "src/nouveau/vulkan/nvk_shader.c",
}
arm("rebased nvk-upstream-nak.patch removes the 3 hunks already in MESA_BASE", not has_stale_hunks(cur_patch))
arm("rebased nvk-upstream-nak.patch retains all 10 remaining upstream files", set(patch_files(cur_patch)) == expected)
arm("build_nvk.sh invokes patch non-interactively with --batch -N", patch_calls_noninteractive(cur_build))

old_patch = subprocess.check_output(["git", "-C", str(ROOT), "show", "177cfda:nvk/nvk-upstream-nak.patch"], text=True)
old_build = subprocess.check_output(["git", "-C", str(ROOT), "show", "177cfda:build/build_nvk.sh"], text=True)
arm("negative control: 177cfda nvk-upstream-nak.patch had stale hunks", has_stale_hunks(old_patch))
arm("negative control: 177cfda build_nvk.sh invoked patch without --batch -N", not patch_calls_noninteractive(old_build))

if fails:
    sys.exit(1)
print("PASS")
