//! A vector read through a pointer to a plain struct of scalars, one scalar per lane.
//!
//! GPUI — the UI framework Zed ships and Discord's native client ("Phoenix") is built on — keeps a path-tiling origin
//! in a local `{ i32, i32 }` and reinterprets the pair as a `float2` in `path_tile_vertex`. The emitter had helpers for
//! a bare scalar array, for a vector inside an aggregate and for a single leading scalar of the vector's whole width,
//! but none for a struct of plain scalars whose count and width match the vector's lanes, so it refused the read
//! ("cannot reinterpret load ... with non-bitcastable pointee Struct([Int(32), Int(32)]) to Vector(Float, 2)");
//! `newFunction(:)` then found no function, Zed's and Discord's startup both aborted at "locating vertex function
//! path_tile_vertex", and the window never opened.
use metal2vulkan::passes::{Stage, TransformOptions};
use metal2vulkan::{disassemble, translate_native_no_retry_constructed_with_options};

const LOCAL_PAIR: &str = r#"target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @path_tile_vertex(i32 %vid) {
entry:
  %tile = alloca { i32, i32 }, align 4
  %x = getelementptr inbounds { i32, i32 }, ptr %tile, i64 0, i32 0
  store i32 7, ptr %x, align 4
  %y = getelementptr inbounds { i32, i32 }, ptr %tile, i64 0, i32 1
  store i32 9, ptr %y, align 4
  %v = load <2 x float>, ptr %tile, align 8
  %two = shufflevector <2 x float> %v, <2 x float> poison, <2 x i32> <i32 0, i32 1>
  %four = shufflevector <2 x float> %two, <2 x float> poison, <4 x i32> <i32 0, i32 1, i32 0, i32 1>
  ret <4 x float> %four
}
"#;

fn translate(ll: &str) -> Result<Vec<u8>, String> {
    translate_native_no_retry_constructed_with_options(ll, Stage::Vertex, TransformOptions::default())
}

fn spirv_val(spv: &[u8]) {
    let out = std::process::Command::new("spirv-val")
        .args(["--target-env", "vulkan1.2", "-"])
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
        .and_then(|mut c| {
            use std::io::Write;
            c.stdin.take().unwrap().write_all(spv)?;
            c.wait_with_output()
        });
    if let Ok(out) = out {
        assert!(
            out.status.success(),
            "spirv-val: {}{}",
            String::from_utf8_lossy(&out.stdout),
            String::from_utf8_lossy(&out.stderr)
        );
    }
}

#[test]
fn a_float2_read_of_a_local_int_pair_loads_both_words() {
    let spv = translate(LOCAL_PAIR).unwrap_or_else(|e| panic!("the read must translate: {e}"));
    let asm = disassemble(&spv).expect("disassemble");
    let count = |op: &str| asm.lines().filter(|l| l.contains(op)).count();
    assert_eq!(count("OpCompositeConstruct"), 1, "one vector built for the pair:\n{asm}");
    assert_eq!(count("OpBitcast"), 2, "each int word becomes a float lane:\n{asm}");
    spirv_val(&spv);
}

#[test]
fn a_float2_read_of_a_three_word_struct_is_still_refused() {
    // three words cannot supply two lanes lane for lane; inventing a mapping would be wrong
    let wider = LOCAL_PAIR.replace("alloca { i32, i32 }", "alloca { i32, i32, i32 }");
    assert_ne!(wider, LOCAL_PAIR);
    if let Ok(spv) = translate(&wider) {
        panic!("a three-word struct read as float2 translated ({} bytes)", spv.len());
    }
}

#[test]
fn a_bfloat_pair_read_as_i16_lanes_needs_no_bitcast() {
    // bfloat is stored as an i16, so its lanes already have the vector's SPIR-V type
    let ll = r#"target triple = "air64_v28-apple-macosx26.7.0"

define <4 x float> @path_tile_vertex(i32 %vid) {
entry:
  %tile = alloca { bfloat, bfloat }, align 2
  %v = load <2 x i16>, ptr %tile, align 4
  %x = extractelement <2 x i16> %v, i32 0
  %y = extractelement <2 x i16> %v, i32 1
  %fx = uitofp i16 %x to float
  %fy = uitofp i16 %y to float
  %a = insertelement <4 x float> poison, float %fx, i32 0
  %b = insertelement <4 x float> %a, float %fy, i32 1
  %c = insertelement <4 x float> %b, float 0.0, i32 2
  %d = insertelement <4 x float> %c, float 1.0, i32 3
  ret <4 x float> %d
}
"#;
    let spv = translate(ll).unwrap_or_else(|e| panic!("the read must translate: {e}"));
    let asm = disassemble(&spv).expect("disassemble");
    assert_eq!(asm.lines().filter(|l| l.contains("OpBitcast")).count(), 0, "no same-type bitcast:\n{asm}");
    spirv_val(&spv);
}
