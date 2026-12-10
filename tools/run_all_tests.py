#!/usr/bin/env python3
"""run_all_tests.py [-j N] [name ...]: every host test in tools/, in one run, with one answer.

The tests are separate programs (Python scripts, C and C++ files with their build line in the header comment, shell
scripts), and nothing ran them all: seven of them had been failing unnoticed because the code they lift pieces from had
moved on. This runs each one, prints the failures with the end of their output, and exits 1 if any failed.

  Python   tools/test_*.py, run as they are.
  C, C++   tools/test_*.c and .cpp whose header names their build ("cc <flags> <file> -o /tmp/x && /tmp/x"): built into a
           temporary folder with those flags and run. A file without such a line is listed as not run.
  Shell    tools/test_*.sh that take no argument.

Not run here, and listed at the end with the reason: tests that need a built library or an outside source tree. They are
run at the build step, where those exist. Needs a Mac with the Xcode command line tools (the tests compile Objective-C
and x86_64 code). Run it from a full clone: negative controls read older revisions of the source."""
import concurrent.futures
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
# name -> why this runner cannot run it
NEEDS_INPUT = {
    "test_fcwarm.py": "needs a built libnvmtl_translate.dylib and a shader file (build step)",
    "test_gl_translation.py": "needs a built libnvmtl_translate.dylib (build step)",
    "test_resource_phi_fold.py": "needs a built libnvmtl_translate.dylib (build step)",
    "test_patch_chain.sh": "needs a pristine NVIDIA open-gpu-kernel-modules 620.70.06 tree (build_nvrm.sh runs it)",
    "test_kapi_dvi_rgb.py": "needs --ogkm, a pristine NVIDIA open-gpu-kernel-modules 620.70.06 tree",
    "test_nvk_queue_finish.py": "needs the Mesa source tree of an NVK build with the patch chain applied (<out>/mesa)",
    "test_kapi_yuv420.py": "needs --ogkm, a pristine NVIDIA open-gpu-kernel-modules 620.70.06 tree",
    "test_modeset_vblank_restore.py": "needs --ogkm, a pristine NVIDIA open-gpu-kernel-modules 620.70.06 tree",
    "test_native_host_present.py": "needs --runtime, --sdl and --output: a built native Minecraft runtime and SDL",
    "test_native_mapped_memory.py": "needs --runtime, --lwjgl and --output: a built native Minecraft runtime and LWJGL",
    "test_nvk_small_bar_memory.py": "needs --mesa and --output, a patched Mesa source tree",
    "test_nvk_vram_pressure.py": "needs --runtime and --output, a built NVK renderer and the GPU; fills the whole VRAM heap",
    "test_raster_rate_caps.py": "needs a built libnvmtl_translate.dylib (build step)",
    "test_translator_readback.py": "needs --plugin, --translator, --tools and --out from a build",
    "test_video_codec_policy.py": "needs the codec source tree as its argument",
    "test_opengl_audit_repairs.py": "needs the built translator dependencies (rspirv, metal2vulkan)",
    "test_zink_buffer_uploads.py": "needs --runtime and --output, a built Zink runtime",
    "test_zink_iosurface_concurrency.py": "needs --runtime and --output, a built Zink runtime",
    "test_zink_iosurface_lifetime.py": "needs --output, a scratch folder for its sanitizer builds",
    "test_zink_iosurface_transfers.py": "needs --runtime and --output, a built Zink runtime",
    "test_zink_mpv_iosurface.py": "needs --runtime, --output, --libmpv, --headers and --video",
    "test_zink_runtime.py": "needs --runtime and --output, a built Zink runtime",
}
NOT_TAKEN = {
    "test_accel_registry_props.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_agdc_maxfb.py": "upstream nvagdcheads opt-in; the fork keeps its NVRMAGDC (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_archive_patch_record.py": "upstream patch-record layout; the fork's build_nvrm.sh checks its own patch chain and archive digests",
    "test_backlight_startup_default.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_bar1_move_quiesce.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_bar_recover.py": "upstream fix not ported to the fork (BAR recovery; the fork keeps its PCI sizing policy)",
    "test_boot_raster_modes.py": "needs upstream DSR and derived-rate modes, which the fork does not take (docs/FORK-MERGE-NOTES.md)",
    "test_bootguard_ws_loop.py": "upstream fix not ported to the fork (boot guard WindowServer restart loop)",
    "test_derived_rates.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_fb_bounded_gate.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_color.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_displayid_raster_offer.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_fb_dsc_connector.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_edid_override.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_gamma_scale.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_hidpi_modes_flag.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_fb_highrefresh.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_keep_front.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_location.py": "upstream per-head location helper; the fork sets it in configureDisplayIdentity",
    "test_fb_rot_scale.py": "upstream nvfbrotscale opt-in; the fork keeps its own rotation (docs/DISPLAY-ROTATION.md)",
    "test_fb_scaler_limit.py": "upstream framebuffer feature; the fork keeps its own NVRMFB (docs/UPSTREAM-2.9-INTEGRATION.md)",
    "test_fb_timing_budget.py": "upstream fix not ported to the fork (timing list prioritised by refresh rate)",
    "test_host_pages_lease.py": "upstream fix not ported to the fork (shared host-page leases; the fork's lease code is not wired)",
    "test_hybrid_scripts.sh": "upstream hybrid kernel log lines; the fork uses its own Intel panel bridge (docs/HYBRID-LAPTOPS.md)",
    "test_hybrid_wiring.py": "upstream hybrid wiring; the fork uses its own Intel panel bridge (docs/HYBRID-LAPTOPS.md)",
    "test_multigpu_wiring.py": "upstream kernel multi-GPU publication, not taken by the fork",
    "test_nmhda_gain.py": "upstream NMHDA volume hooks; the fork does not build or ship NMHDA",
    "test_nmxvt_register.py": "upstream NMXVT opt-in; the fork keeps its codec registrar (docs/UPSTREAM-2.9-REVIEW.md)",
    "test_notebook_power_wiring.py": "upstream notebook power wiring; the fork has its own TGP manager (docs/NOTEBOOK-TGP.md)",
    "test_nv_rtd3_refusal.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration); test_nv_rtd3_policy.py covers the fork's",
    "test_nvaccel_log_volume.py": "upstream fix not ported to the fork (NVAccel verbose-only log lines)",
    "test_nvencvt_selection.py": "upstream libnvencvt selection; the fork scopes it with nvmtl_nvencvt_scope",
    "test_nvk_tsg_reprioritise.py": "upstream fix not ported to the fork (Game Mode live TSG re-prioritisation)",
    "test_nvrmfb_log_volume.py": "upstream fix not ported to the fork (nvfblog verbose-only log lines)",
    "test_nvrmfb_rotate_180.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_off_bar.py": "upstream nvoffbar opt-in, not wired in the fork",
    "test_pageoff_hold.py": "upstream unlocked page-off wait; the fork's pageoff waits with the lock held",
    "test_rearm_policy.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_startup_policy.py": "upstream fix not ported to the fork (upstream start-up policy wiring)",
    "test_vlink_memo.py": "upstream test of a differing fork implementation (docs/FORK-MERGE-NOTES.md, upstream 3.2 integration)",
    "test_vram_class.py": "upstream fix not ported to the fork (small-BAR1 request size classes)",
    "test_warn_ceiling.py": "upstream fix not ported to the fork (warning-ceiling gates in every build script)",
}
BUILD_LINE = re.compile(r"(?:^|[\s*/])(cc|c\+\+|clang|clang\+\+)\s+(.*?)\s+&&\s+\S+")
TIMEOUT = 600


def c_command(path, out):
    """-> (argv, cwd) from the header's build line, or None. The line is written for the repository root when it names the
    file as tools/<file>, and for tools/ otherwise."""
    head = "\n".join(path.read_text(errors="replace").splitlines()[:12])
    for m in BUILD_LINE.finditer(head):
        words = shlex.split(m.group(2))
        if path.name not in [Path(w).name for w in words] or "-o" not in words:
            continue
        if any("<" in w or ">" in w for w in words):
            return "placeholder"      # the line names something to fill in (a header folder, a library)
        cwd = ROOT if f"tools/{path.name}" in words else TOOLS
        i = words.index("-o")
        words[i + 1] = str(out)
        return [m.group(1)] + words, cwd
    return None


def run_one(path):
    """-> (name, state, detail): state is ok, FAIL, skip or norun."""
    name = path.name
    if name in NEEDS_INPUT:
        return name, "norun", NEEDS_INPUT[name]
    if name in NOT_TAKEN:
        return name, "fork", NOT_TAKEN[name]
    try:
        if path.suffix == ".py":
            r = subprocess.run([sys.executable, str(path)], cwd=ROOT, capture_output=True, text=True, timeout=TIMEOUT)
        elif path.suffix == ".sh":
            env = dict(os.environ)
            zstd = shutil.which("zstd")
            if zstd and "ZSTD" not in env:
                env["ZSTD"] = zstd
            r = subprocess.run(["/bin/bash", str(path)], cwd=TOOLS, env=env, capture_output=True, text=True, timeout=TIMEOUT)
        else:
            with tempfile.TemporaryDirectory(prefix="nmtest-") as t:
                cmd = c_command(path, Path(t) / "t")
                if cmd == "placeholder":
                    return name, "norun", "its build line needs a path filled in (see its header)"
                if not cmd:
                    return name, "norun", "its header names no build line"
                b = subprocess.run(cmd[0], cwd=cmd[1], capture_output=True, text=True, timeout=TIMEOUT)
                if b.returncode:
                    return name, "FAIL", "does not build:\n" + (b.stdout + b.stderr)[-1200:]
                r = subprocess.run([str(Path(t) / "t")], cwd=cmd[1], capture_output=True, text=True, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return name, "FAIL", f"no result after {TIMEOUT} s"
    out = (r.stdout + r.stderr)
    if r.returncode == 0:
        return name, "ok", ""
    if r.returncode == 2 and "SKIP" in out:
        return name, "skip", out.strip().splitlines()[-1][:200]
    return name, "FAIL", f"exit {r.returncode}\n" + out[-1200:]


def main(argv):
    jobs = 4
    if argv[:1] == ["-j"]:
        jobs, argv = int(argv[1]), argv[2:]
    tests = sorted(p for p in TOOLS.glob("test_*") if p.suffix in (".py", ".c", ".cpp", ".sh"))
    if argv:
        tests = [p for p in tests if p.name in argv or p.stem in argv]
    if not tests:
        print("no test matched"); return 1
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(run_one, tests))
    by = {s: [(n, d) for n, st, d in results if st == s] for s in ("ok", "FAIL", "skip", "norun", "fork")}
    for n, d in by["FAIL"]:
        print(f"FAIL {n}: {d}\n")
    for n, d in by["skip"]:
        print(f"skip {n}: {d}")
    for n, d in by["norun"]:
        print(f"not run {n}: {d}")
    for n, d in by["fork"]:
        print(f"not taken {n}: {d}")
    print(f"{len(by['ok'])} passed, {len(by['FAIL'])} failed, {len(by['skip'])} skipped, {len(by['norun'])} not run, "
          f"{len(by['fork'])} not taken, of {len(results)}")
    return 1 if by["FAIL"] else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
