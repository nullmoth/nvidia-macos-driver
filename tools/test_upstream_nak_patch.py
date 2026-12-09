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
    "src/nouveau/compiler/nak/sm120_instr_latencies.rs",
}
moved_to_chain = {
    "src/nouveau/compiler/nak/ir.rs",
    "src/nouveau/compiler/nak/opt_bar_prop.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_common.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_postpass.rs",
    "src/nouveau/compiler/nak/opt_instr_sched_prepass.rs",
    "src/nouveau/compiler/nak/opt_jump_thread.rs",
    "src/nouveau/compiler/nak_nir.c",
    "src/nouveau/vulkan/nvk_shader.c",
}
chain_markers = [
    "+    #[src_type(Bar)]\n     pub bar_in: Src,",
    "+                            bmovs.insert(0, instr);",
    "+fn new_future_ready_instr<E>(",
    "+        jump_thread(self);\n+        opt_fall_through(self);",
]


def default_chain(build_text):
    line = next(l for l in build_text.splitlines() if l.strip().startswith("3.1)"))
    following = build_text.splitlines()[build_text.splitlines().index(line) + 1]
    return following.split('"')[1].split()


chain_patch = (ROOT / "nvk/nvk-nir-nak-opt.patch").read_text()
arm("rebased nvk-upstream-nak.patch removes the 3 hunks already in MESA_BASE", not has_stale_hunks(cur_patch))
arm("nvk-upstream-nak.patch keeps only the SM120 latency files", set(patch_files(cur_patch)) == expected)
arm("the default 3.1 chain applies nvk-nir-nak-opt", "nvk-nir-nak-opt" in default_chain(cur_build))
arm("nvk-nir-nak-opt.patch carries the upstream NAK fixes removed from the extra patch",
    all(marker in chain_patch for marker in chain_markers))
arm("build_nvk.sh invokes patch non-interactively with --batch -N", patch_calls_noninteractive(cur_build))

old_patch = subprocess.check_output(["git", "-C", str(ROOT), "show", "177cfda:nvk/nvk-upstream-nak.patch"], text=True)
old_build = subprocess.check_output(["git", "-C", str(ROOT), "show", "177cfda:build/build_nvk.sh"], text=True)
arm("negative control: 177cfda nvk-upstream-nak.patch had stale hunks", has_stale_hunks(old_patch))
arm("negative control: 177cfda build_nvk.sh invoked patch without --batch -N", not patch_calls_noninteractive(old_build))
pre_chain_patch = subprocess.check_output(["git", "-C", str(ROOT), "show", "6bdb950d:nvk/nvk-upstream-nak.patch"], text=True)
arm("negative control: 6bdb950d nvk-upstream-nak.patch repeated fixes now in the default chain",
    moved_to_chain <= set(patch_files(pre_chain_patch)))

if fails:
    sys.exit(1)
print("PASS")
