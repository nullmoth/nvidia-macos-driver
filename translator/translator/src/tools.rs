use crate::fxhash::HashMap;
use crate::native;
use std::path::{Path, PathBuf};
#[cfg(any(debug_assertions, feature = "tool-search", test))]
use std::process::Command;
#[cfg(any(debug_assertions, feature = "tool-search", test))]
use std::time::Duration;

pub const TOOL_TIMEOUT_SECS: u64 = 60;

pub const TIMEOUT_MARKER: &str = "timed out after";

pub const NO_VERDICT_MARKER: &str = "no verdict";

#[cfg(any(debug_assertions, feature = "tool-search", test))]
pub fn run(cmd: &str, args: &[&str]) -> Result<(Vec<u8>, Vec<u8>), String> {
    run_with_timeout(cmd, args, TOOL_TIMEOUT_SECS)
}

#[cfg(any(debug_assertions, feature = "tool-search", test))]
pub fn run_with_timeout(
    cmd: &str,
    args: &[&str],
    timeout_secs: u64,
) -> Result<(Vec<u8>, Vec<u8>), String> {
    use std::io::Read;
    use std::process::Stdio;
    use wait_timeout::ChildExt;

    let bin = tool_bin(cmd);
    let mut child = Command::new(&bin)
        .args(args)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| {
            format!(
                "cannot run {cmd} ({}) [{NO_VERDICT_MARKER}]: {e}",
                bin.display()
            )
        })?;
    let mut so = child.stdout.take().unwrap();
    let mut se = child.stderr.take().unwrap();
    let to = std::thread::spawn(move || {
        let mut v = Vec::new();
        let _ = so.read_to_end(&mut v);
        v
    });
    let te = std::thread::spawn(move || {
        let mut v = Vec::new();
        let _ = se.read_to_end(&mut v);
        v
    });
    match child.wait_timeout(Duration::from_secs(timeout_secs)) {
        Ok(Some(status)) => {
            let out = to.join().unwrap_or_default();
            let err = te.join().unwrap_or_default();
            if status.success() {
                Ok((out, err))
            } else if status.code().is_none() {
                Err(format!(
                    "{cmd} killed by signal [{NO_VERDICT_MARKER}]:\n{}",
                    String::from_utf8_lossy(&err)
                ))
            } else {
                Err(format!("{cmd} failed:\n{}", String::from_utf8_lossy(&err)))
            }
        }
        Ok(None) => {
            let _ = child.kill();
            let _ = to.join();
            let _ = te.join();
            Err(format!("{cmd} {TIMEOUT_MARKER} {timeout_secs}s -- killed"))
        }
        Err(e) => {
            let _ = child.kill();
            Err(format!("waiting on {cmd} [{NO_VERDICT_MARKER}]: {e}"))
        }
    }
}

/// Directories a tool may be found in. A tool is trusted only when the file is owned by root and not writable by group
/// or others, so a planted binary in a user-writable directory is never run by a release build.
#[cfg(any(debug_assertions, feature = "tool-search", test))]
const TOOL_DIRS: [&str; 5] = [
    "/usr/bin",
    "/opt/homebrew/opt/llvm/bin",
    "/usr/local/opt/llvm/bin",
    "/opt/homebrew/bin",
    "/usr/local/bin",
];

#[cfg(any(debug_assertions, feature = "tool-search", test))]
fn trusted_tool_file(p: &Path) -> bool {
    use std::os::unix::fs::MetadataExt;
    match std::fs::metadata(p) {
        Ok(m) => m.is_file() && m.uid() == 0 && m.mode() & 0o022 == 0,
        Err(_) => false,
    }
}

/// `dev` = the environment override and the PATH lookup are honoured (debug builds and the `tool-search` feature).
/// A release build resolves only inside `dirs` and only trusted files; nothing found means a path that cannot run.
#[cfg(any(debug_assertions, feature = "tool-search", test))]
fn resolve_tool(
    cmd: &str,
    dev: bool,
    env_override: Option<std::ffi::OsString>,
    dirs: &[&str],
    trusted: &dyn Fn(&Path) -> bool,
) -> PathBuf {
    if dev {
        if let Some(path) = env_override {
            return PathBuf::from(path);
        }
    }
    for dir in dirs {
        let candidate = Path::new(dir).join(cmd);
        if if dev { candidate.is_file() } else { trusted(&candidate) } {
            return candidate;
        }
    }
    if dev {
        PathBuf::from(cmd)
    } else {
        PathBuf::from("/nonexistent/nvmtl-tool").join(cmd)
    }
}

#[cfg(any(debug_assertions, feature = "tool-search", test))]
fn tool_bin(cmd: &str) -> PathBuf {
    let dev = cfg!(any(debug_assertions, feature = "tool-search"));
    let env_override = if dev { crate::env_vars::tool_path_override(cmd) } else { None };
    resolve_tool(cmd, dev, env_override, &TOOL_DIRS, &trusted_tool_file)
}

pub const VULKAN_TARGET_ENV: &str = "vulkan1.2";
pub const VULKAN_TRIPLE: &str = "spirv-unknown-vulkan1.2";

/// Bitcode is turned into text by an external tool, which only debug builds, the `tool-search` feature and unit tests carry. A
/// release build runs no external program on a shader: the caller hands it text.
#[cfg(any(debug_assertions, feature = "tool-search", test))]
fn disassemble_bitcode(src: &str, tmp: &Path) -> Result<String, String> {
    let dir = ScratchDir::new(tmp)?;
    let ll = dir.path("k.ll");
    run("llvm-dis", &[src, "-o", ll.to_str().ok_or("llvm-dis: bad scratch path")?])?;
    std::fs::read_to_string(&ll).map_err(|e| format!("read {}: {e}", ll.display()))
}

#[cfg(not(any(debug_assertions, feature = "tool-search", test)))]
fn disassemble_bitcode(_src: &str, _tmp: &Path) -> Result<String, String> {
    Err("this build runs no external tool: give it LLVM text (.ll), not bitcode".to_string())
}

pub fn air_to_sanitized_ll(src: &str, tmp: &Path) -> Result<String, String> {
    Ok(air_to_sanitized_ll_with_datalayout(src, tmp)?.0)
}

pub fn air_to_sanitized_ll_with_datalayout(
    src: &str,
    tmp: &Path,
) -> Result<(String, Option<String>), String> {
    let ll_text = if src.ends_with(".ll") {
        std::fs::read_to_string(src).map_err(|e| format!("read {src}: {e}"))?
    } else {
        disassemble_bitcode(src, tmp)?
    };

    Ok(sanitize_ll_text_with_datalayout(&ll_text))
}

pub fn sanitize_ll_text_with_datalayout(ll_text: &str) -> (String, Option<String>) {
    let mut out = String::with_capacity(ll_text.len());
    let mut datalayout = None;
    for line in ll_text.lines() {
        let t = line.trim_start();
        if t.starts_with("target triple") {
            out.push_str(&format!("target triple = \"{VULKAN_TRIPLE}\"\n"));
            continue;
        }
        if t.starts_with("target datalayout") {
            datalayout = datalayout_value(t);
            out.push_str(line);
            out.push('\n');
            continue;
        }
        if t.starts_with("; ModuleID =") {
            continue;
        }
        if t.starts_with("@llvm.global_ctors")
            || t.starts_with("@llvm.global_dtors")
            || t.starts_with("@llvm.used")
            || t.starts_with("@llvm.compiler.used")
        {
            continue;
        }
        out.push_str(line);
        out.push('\n');
    }
    (out, datalayout)
}

fn datalayout_value(line: &str) -> Option<String> {
    let start = line.find('"')?;
    let rest = &line[start + 1..];
    let end = rest.find('"')?;
    Some(rest[..end].to_string())
}

pub fn emit_vulkan_spirv(san_ll: &str, _tmp: &Path) -> Result<Vec<u8>, String> {
    native::emit_vulkan_spirv(san_ll)
}

pub(crate) fn emit_vulkan_spirv_with_sidecar(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    native::emit_vulkan_spirv_with_sidecar(san_ll, kern, entry_name, buffer_layouts)
}

pub(crate) fn emit_vulkan_spirv_with_outcome(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, crate::emit_sidecar::EmissionFailure> {
    native::emit_vulkan_spirv_with_outcome(san_ll, kern, entry_name, buffer_layouts)
}

pub fn emit_vulkan_spirv_all_buffers_raw(san_ll: &str, _tmp: &Path) -> Result<Vec<u8>, String> {
    native::emit_vulkan_spirv_all_buffers_raw(san_ll)
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_with_sidecar(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
    known_ordinary_plan_rejections: &crate::fxhash::HashSet<String>,
    known_ownership_plan_rejections: &crate::fxhash::HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    native::emit_vulkan_spirv_all_buffers_raw_with_sidecar(
        san_ll,
        kern,
        entry_name,
        buffer_layouts,
        known_ordinary_plan_rejections,
        known_ownership_plan_rejections,
    )
}

pub fn emit_vulkan_spirv_all_buffers_raw_with_workgroup(
    san_ll: &str,
    _tmp: &Path,
) -> Result<Vec<u8>, String> {
    native::emit_vulkan_spirv_all_buffers_raw_with_workgroup(san_ll)
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_with_workgroup_sidecar(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
    known_ordinary_plan_rejections: &crate::fxhash::HashSet<String>,
    known_ownership_plan_rejections: &crate::fxhash::HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    native::emit_vulkan_spirv_all_buffers_raw_with_workgroup_sidecar(
        san_ll,
        kern,
        entry_name,
        buffer_layouts,
        known_ordinary_plan_rejections,
        known_ownership_plan_rejections,
    )
}

pub fn emit_vulkan_spirv_all_buffers_raw_relooper_feed(
    san_ll: &str,
    _tmp: &Path,
) -> Result<Vec<u8>, String> {
    native::emit_vulkan_spirv_all_buffers_raw_relooper_feed(san_ll)
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_relooper_feed_with_sidecar(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    native::emit_vulkan_spirv_all_buffers_raw_relooper_feed_with_sidecar(
        san_ll,
        kern,
        entry_name,
        buffer_layouts,
    )
}

pub fn emit_vulkan_spirv_all_buffers_raw_bda(san_ll: &str, _tmp: &Path) -> Result<Vec<u8>, String> {
    native::emit_vulkan_spirv_all_buffers_raw_bda(san_ll)
}

pub(crate) fn emit_vulkan_spirv_all_buffers_raw_bda_with_sidecar(
    san_ll: &str,
    _tmp: &Path,
    kern: Option<&crate::meta::KernMeta>,
    entry_name: Option<&str>,
    buffer_layouts: Option<&HashMap<u32, crate::meta::AirType>>,
    known_ordinary_plan_rejections: &crate::fxhash::HashSet<String>,
    known_ownership_plan_rejections: &crate::fxhash::HashSet<String>,
) -> Result<crate::emit_sidecar::EmittedSpirv, String> {
    native::emit_vulkan_spirv_all_buffers_raw_bda_with_sidecar(
        san_ll,
        kern,
        entry_name,
        buffer_layouts,
        known_ordinary_plan_rejections,
        known_ownership_plan_rejections,
    )
}

/// A private scratch directory: created with mode 0700 under a random name (create_dir fails if the name exists, so a
/// pre-planted directory or symlink is never reused), removed with everything in it when dropped.
pub struct ScratchDir(PathBuf);

impl ScratchDir {
    pub fn new(tmp: &Path) -> Result<ScratchDir, String> {
        use std::hash::{BuildHasher, Hasher};
        use std::os::unix::fs::DirBuilderExt;
        // an empty path used to mean the current directory; a scratch directory belongs in the temp directory
        let base = if tmp.as_os_str().is_empty() { std::env::temp_dir() } else { tmp.to_path_buf() };
        std::fs::create_dir_all(&base).map_err(|e| format!("scratch: create {}: {e}", base.display()))?;
        for _ in 0..16 {
            let mut h = std::collections::hash_map::RandomState::new().build_hasher();
            h.write_u32(std::process::id());
            let name = format!("nvmtl-{:016x}", h.finish());
            let dir = base.join(name);
            match std::fs::DirBuilder::new().mode(0o700).create(&dir) {
                Ok(()) => return Ok(ScratchDir(dir)),
                Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(e) => return Err(format!("scratch: create {}: {e}", dir.display())),
            }
        }
        Err("scratch: no unused directory name".to_string())
    }

    pub fn path(&self, name: &str) -> PathBuf {
        self.0.join(name)
    }

    /// Creates a new file; refuses an existing one, a symlink, or anything it did not create itself.
    pub fn write(&self, name: &str, bytes: &[u8]) -> Result<PathBuf, String> {
        use std::io::Write;
        use std::os::unix::fs::OpenOptionsExt;
        let path = self.path(name);
        let mut f = std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .custom_flags(O_NOFOLLOW)
            .open(&path)
            .map_err(|e| format!("scratch: create {}: {e}", path.display()))?;
        f.write_all(bytes).map_err(|e| format!("scratch: write {}: {e}", path.display()))?;
        Ok(path)
    }
}

#[cfg(target_os = "macos")]
const O_NOFOLLOW: i32 = 0x0100;
#[cfg(not(target_os = "macos"))]
const O_NOFOLLOW: i32 = 0;

impl Drop for ScratchDir {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// Validates the SPIR-V file at `spv_path` with the same in-process validator (kept for callers that hold a path).
pub fn spirv_val(spv_path: &str) -> Result<(), String> {
    let bytes = std::fs::read(spv_path).map_err(|e| format!("spirv-val: read {spv_path}: {e}"))?;
    spirv_val_bytes(&bytes, Path::new(""))
}

/// Validates a SPIR-V module in this process with the SPIRV-Tools library, for Vulkan 1.2 and its default options, the
/// same target and options the spirv-val command line tool used. No external program runs and nothing is written to disk;
/// a module that does not validate is refused here, before it can reach the Vulkan driver. The scratch directory argument
/// is kept for the callers that already pass one.
pub fn spirv_val_bytes(spv: &[u8], _tmp: &Path) -> Result<(), String> {
    use spirv_tools::val::Validator;
    if spv.len() % 4 != 0 {
        return Err(format!("spirv-val: module length {} is not a multiple of 4", spv.len()));
    }
    let words: Vec<u32> = spv
        .chunks_exact(4)
        .map(|w| u32::from_le_bytes([w[0], w[1], w[2], w[3]]))
        .collect();
    spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))
        .validate(&words, None)
        .map(|_| ())
        .map_err(|e| format!("spirv-val: {e}"))
}

/// Assembles SPIR-V text in this process with the SPIRV-Tools library, for Vulkan 1.2. No external program runs and no file is
/// written.
pub fn spirv_as_bytes(asm: &str) -> Result<Vec<u8>, String> {
    use spirv_tools::assembler::Assembler;
    spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))
        .assemble(asm, Default::default())
        .map(|binary| binary.as_bytes().to_vec())
        .map_err(|e| format!("assemble: {e}"))
}

pub fn strip_ext(p: &str) -> String {
    match p.rfind('.') {
        Some(i) => p[..i].to_string(),
        None => p.to_string(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn always(_: &Path) -> bool {
        true
    }
    fn never(_: &Path) -> bool {
        false
    }

    const VALID_MODULE: &str = "OpCapability Shader\nOpMemoryModel Logical GLSL450\nOpEntryPoint GLCompute %main \"main\"\n\
OpExecutionMode %main LocalSize 1 1 1\n%void = OpTypeVoid\n%fn = OpTypeFunction %void\n%main = OpFunction %void None %fn\n\
%l = OpLabel\nOpReturn\nOpFunctionEnd\n";

    fn assemble(text: &str) -> Vec<u8> {
        use spirv_tools::assembler::Assembler;
        spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))
            .assemble(text, Default::default())
            .expect("the test module assembles")
            .as_bytes()
            .to_vec()
    }

    #[test]
    fn assembling_runs_in_process_and_round_trips() {
        let bytes = spirv_as_bytes(VALID_MODULE).expect("a valid module assembles");
        assert_eq!(&bytes[..4], &0x0723_0203u32.to_le_bytes(), "SPIR-V magic number");
        assert!(spirv_val_bytes(&bytes, Path::new("")).is_ok());
    }

    #[test]
    fn assembling_refuses_text_that_is_not_spirv() {
        assert!(spirv_as_bytes("OpNoSuchInstruction %x\n").is_err());
    }

    #[test]
    fn validation_runs_in_every_build_and_accepts_a_valid_module() {
        assert!(spirv_val_bytes(&assemble(VALID_MODULE), Path::new("")).is_ok());
    }

    #[test]
    fn validation_refuses_a_known_invalid_module_in_every_build() {
        // the function body has no terminator: not valid SPIR-V, whatever the build profile
        let bad = assemble(&VALID_MODULE.replace("OpReturn\n", ""));
        let e = spirv_val_bytes(&bad, Path::new("")).expect_err("an unterminated block must be refused");
        assert!(e.starts_with("spirv-val:"), "{e}");
        assert!(spirv_val_bytes(&[1, 2, 3], Path::new("")).is_err(), "a module that is not whole words is refused");
        assert!(spirv_val_bytes(&[0u8; 8], Path::new("")).is_err(), "a module with a bad header is refused");
    }

    #[test]
    fn tool_bin_ignores_env_in_release() {
        // dev = false is what a release build passes: the override must not be used even when it is set
        let p = resolve_tool("spirv-val", false, Some("/tmp/evil".into()), &["/usr/bin"], &always);
        assert_eq!(p, Path::new("/usr/bin").join("spirv-val"));
        let p = resolve_tool("spirv-val", false, Some("/tmp/evil".into()), &["/usr/bin"], &never);
        assert!(!p.starts_with("/tmp"), "an untrusted or missing tool resolves to an unrunnable path: {p:?}");
        assert!(p.starts_with("/nonexistent"));
        // control: a dev build does take the override
        let p = resolve_tool("spirv-val", true, Some("/tmp/evil".into()), &["/usr/bin"], &always);
        assert_eq!(p, Path::new("/tmp/evil"));
    }

    #[test]
    fn tool_bin_release_never_searches_path() {
        let p = resolve_tool("definitely-not-here", false, None, &[], &always);
        assert!(p.starts_with("/nonexistent"), "{p:?}");
    }

    #[test]
    fn trusted_tool_file_refuses_a_user_owned_file() {
        let dir = std::env::temp_dir().join(format!("nvmtl_trust_{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let f = dir.join("tool");
        std::fs::write(&f, b"x").unwrap();
        // owned by the test user, not root
        assert!(!trusted_tool_file(&f));
        assert!(!trusted_tool_file(&dir.join("missing")));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn scratch_refuses_existing_symlink() {
        let sd = ScratchDir::new(&std::env::temp_dir()).unwrap();
        let victim = std::env::temp_dir().join(format!("nvmtl_victim_{}", std::process::id()));
        std::fs::write(&victim, b"keep").unwrap();
        std::os::unix::fs::symlink(&victim, sd.path("module.spv")).unwrap();
        let r = sd.write("module.spv", b"overwrite");
        assert!(r.is_err(), "a symlink at the predicted name must be refused");
        assert_eq!(std::fs::read(&victim).unwrap(), b"keep");
        let _ = std::fs::remove_file(&victim);
    }

    #[test]
    fn scratch_dir_is_private_and_removed() {
        use std::os::unix::fs::PermissionsExt;
        let dir;
        {
            let sd = ScratchDir::new(&std::env::temp_dir()).unwrap();
            dir = sd.path("x").parent().unwrap().to_path_buf();
            assert_eq!(std::fs::metadata(&dir).unwrap().permissions().mode() & 0o777, 0o700);
            let f = sd.write("a", b"1").unwrap();
            assert_eq!(std::fs::metadata(&f).unwrap().permissions().mode() & 0o777, 0o600);
            assert!(sd.write("a", b"2").is_err(), "an existing file is not reused");
        }
        assert!(!dir.exists());
    }

    #[test]
    fn empty_tmp_means_the_temp_directory_not_the_current_one() {
        let sd = ScratchDir::new(Path::new("")).unwrap();
        assert!(sd.path("x").starts_with(std::env::temp_dir()));
    }

    #[test]
    fn concurrent_validations_sharing_one_scratch_directory_do_not_collide() {
        let module = crate::translate_sanitized_native(
            r#"
define void @k(ptr addrspace(1) %out) {
entry:
  store i32 7, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
"#,
            crate::passes::Stage::Kernel,
            &std::env::temp_dir().join(format!("m2v_val_race_build_{}", std::process::id())),
        )
        .expect("the probe kernel translates");

        let shared = std::env::temp_dir().join(format!("m2v_val_race_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&shared);
        std::thread::scope(|scope| {
            for _ in 0..8 {
                let module = &module;
                let shared = &shared;
                scope.spawn(move || {
                    for _ in 0..16 {
                        spirv_val_bytes(module, shared)
                            .expect("a valid module validates, whoever else is validating");
                    }
                });
            }
        });
        let _ = std::fs::remove_dir_all(&shared);
    }

    #[test]
    fn sanitizer_captures_and_preserves_target_datalayout() {
        let tmp = std::env::temp_dir();
        let src = tmp.join("m2v_r4_datalayout_test.ll");
        std::fs::write(
            &src,
            "target datalayout = \"e-m:o-i64:64-i128:128-n32:64-S128\"\n\
             target triple = \"air64-apple-macosx\"\n\
             define void @k() {\n  ret void\n}\n",
        )
        .unwrap();
        let (san, datalayout) =
            air_to_sanitized_ll_with_datalayout(src.to_str().unwrap(), &tmp).unwrap();
        assert_eq!(
            datalayout.as_deref(),
            Some("e-m:o-i64:64-i128:128-n32:64-S128")
        );
        assert!(san.contains("target datalayout = \"e-m:o-i64:64-i128:128-n32:64-S128\""));
        assert!(san.contains(&format!("target triple = \"{VULKAN_TRIPLE}\"")));
        assert_eq!(
            air_to_sanitized_ll(src.to_str().unwrap(), &tmp).unwrap(),
            san
        );
        std::fs::remove_file(&src).ok();
    }

    #[test]
    fn text_sanitizer_matches_file_sanitizer_rules() {
        let (san, datalayout) = sanitize_ll_text_with_datalayout(
            "; ModuleID = '/tmp/random/case.air'\n\
             target datalayout = \"e-p:64:64\"\n\
             target triple = \"air64-apple-ios\"\n\
             @llvm.global_ctors = appending global [0 x { i32, ptr, ptr }] []\n\
             @llvm.compiler.used = appending global [0 x ptr] [], section \"llvm.metadata\"\n\
             define void @k() {\n  ret void\n}\n",
        );

        assert_eq!(datalayout.as_deref(), Some("e-p:64:64"));
        assert!(san.contains(&format!("target triple = \"{VULKAN_TRIPLE}\"")));
        assert!(san.contains("target datalayout = \"e-p:64:64\""));
        assert!(!san.contains("ModuleID"));
        assert!(!san.contains("@llvm.global_ctors"));
        assert!(!san.contains("@llvm.compiler.used"));
        assert!(san.contains("define void @k()"));
    }

    #[test]
    fn sanitizer_identity_ignores_llvm_dis_scratch_path() {
        let first = sanitize_ll_text_with_datalayout(
            "; ModuleID = '/tmp/first/case.air'\nsource_filename = \"stable\"\ndefine void @k() { ret void }\n",
        )
        .0;
        let second = sanitize_ll_text_with_datalayout(
            "; ModuleID = '/tmp/second/case.air'\nsource_filename = \"stable\"\ndefine void @k() { ret void }\n",
        )
        .0;
        assert_eq!(first, second);
    }

    #[test]
    fn datalayout_value_extracts_quoted_string() {
        assert_eq!(
            datalayout_value("target datalayout = \"e-p:32:32\""),
            Some("e-p:32:32".to_string())
        );
        assert_eq!(datalayout_value("target datalayout = malformed"), None);
    }
}
