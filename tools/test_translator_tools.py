#!/usr/bin/env python3
"""SDR-D6 source arms (host-runnable; the Rust unit tests run on a build host).

Checks that release builds cannot run an environment- or PATH-selected tool and that scratch files are private."""
import pathlib, re, sys
R = pathlib.Path(__file__).resolve().parents[1] / "translator"
T = (R / "translator/src/tools.rs").read_text(); P = (R / "translator/src/passthrough.rs").read_text()
FAILS = []
def arm(n, ok):
    print(("ok   " if ok else "FAIL ") + n)
    if not ok: FAILS.append(n)
arm("spirv-val is not run as an external program any more", 'run_with_timeout("spirv-val"' not in T and "pub fn spirv_val(spv_path: &str)" in T and "Command::new(\"spirv-val\")" not in T)
arm("validation is in-process with SPIRV-Tools for Vulkan 1.2 in every build", "spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))" in T
    and "pub fn spirv_val_bytes(spv: &[u8], _tmp: &Path) -> Result<(), String> {" in T and "Ok(())\n}" not in T[T.index("pub fn spirv_val_bytes"):T.index("pub fn spirv_val_bytes") + 700])
arm("no cfg switch can turn validation off", "validate-spirv" not in T)
arm("the environment override is read only when dev", "let env_override = if dev { crate::env_vars::tool_path_override(cmd) } else { None };" in T)
arm("tool_path_override has exactly one caller", len(re.findall(r'tool_path_override\(', T)) == 1)
arm("release resolves only trusted root-owned files", "m.uid() == 0 && m.mode() & 0o022 == 0" in T)
arm("no predictable scratch name is left", "scratch_file" not in T and "scratch_file" not in P)
arm("scratch directory is 0700 with create_new files", ".mode(0o700)" in T and ".create_new(true)" in T and "O_NOFOLLOW" in T)
arm("passthrough assembles in process, with no external program and no scratch file", "tools::spirv_as_bytes(asm)" in P and "tools::run(" not in P and "ScratchDir" not in P)
GATE = '#[cfg(any(debug_assertions, feature = "tool-search", test))]'
def gated(text, anchor):
    """True when every occurrence of `anchor` has the gate on the line above it (and there is at least one)."""
    lines = text.split("\n"); hits = [i for i, l in enumerate(lines) if l.startswith(anchor)]
    return bool(hits) and all(i > 0 and lines[i - 1].strip() == GATE for i in hits)
arm("negative control: the gate check fails on an ungated function", not gated("fn run() {}\n", "fn run(") and gated(GATE + "\nfn run() {}\n", "fn run("))
for anchor in ("use std::process::Command;", "use std::time::Duration;", "pub fn run(", "pub fn run_with_timeout(", "const TOOL_DIRS", "fn trusted_tool_file(",
               "fn resolve_tool(", "fn tool_bin("):
    arm("process-spawning code is gated to debug, tool-search and unit tests: " + anchor, gated(T, anchor))
arm("Command::new appears once, in the gated runner", T.count("Command::new(") == 1 and T.index("Command::new(") > T.index("pub fn run_with_timeout("))
arm("the bitcode disassembler is gated and has a release stub", (GATE + "\nfn disassemble_bitcode(") in T)
arm("a release build refuses bitcode input instead of running a disassembler", "this build runs no external tool" in T
    and '#[cfg(not(any(debug_assertions, feature = "tool-search", test)))]\nfn disassemble_bitcode' in T)
arm("the release stub names no external tool", "no external tool: give it LLVM text" in T)
arm("SPIR-V text is assembled in process for Vulkan 1.2", "pub fn spirv_as_bytes(asm: &str)" in T and "spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))" in T)
for t in ("validation_refuses_a_known_invalid_module_in_every_build", "validation_runs_in_every_build_and_accepts_a_valid_module", "assembling_runs_in_process_and_round_trips", "assembling_refuses_text_that_is_not_spirv", "tool_bin_ignores_env_in_release", "scratch_refuses_existing_symlink", "scratch_dir_is_private_and_removed"):
    arm("unit test " + t + " exists", "fn " + t + "(" in T)
cargo = (R / "translator/Cargo.toml").read_text(); wr = (R / "wrapper/Cargo.toml").read_text()
arm("tool-search is off by default and exposed by the wrapper; the translator depends on spirv-tools", "tool-search = []" in cargo and "default = []" in cargo
    and 'tool-search = ["metal2vulkan/tool-search"]' in wr and 'spirv-tools = "0.13.3"' in cargo and "validate-spirv" not in cargo + wr)
print("FAILED" if FAILS else "all ok"); sys.exit(1 if FAILS else 0)
