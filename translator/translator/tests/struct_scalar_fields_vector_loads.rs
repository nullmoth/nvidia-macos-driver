//! A vector read through a pointer to a struct whose members are the vector's lanes, one scalar each.
//!
//! Discord's desktop client (GPUI) passes two `struct Size { int width; int height; }` (LLVM `{ i32, i32 }`) in one
//! constant buffer and reads the second as a float2, one `load <2 x float>` through the struct. The emitter refused that
//! read ("cannot reinterpret load ... with non-bitcastable pointee Struct([Int(32), Int(32)])"), ten of its vertex
//! functions, `path_tile_vertex` first, did not build, and the client could not open its window.
use metal2vulkan::passes::{Stage, TransformOptions};
use metal2vulkan::{disassemble, translate_native_no_retry_constructed_with_options};

const PAIR: &str = r#"target triple = "air64_v24-apple-macosx12.0.0"

%struct.Pair = type { i32, i32 }

define <{ <4 x float> }> @vs(i32 %vid, i32 %iid) {
entry:
  %pair = alloca %struct.Pair, align 4
  %first = getelementptr inbounds %struct.Pair, ptr %pair, i64 0, i32 0
  store i32 %vid, ptr %first, align 4
  %second = getelementptr inbounds %struct.Pair, ptr %pair, i64 0, i32 1
  store i32 %iid, ptr %second, align 4
  %v = load <2 x float>, ptr %pair, align 4
  %x = extractelement <2 x float> %v, i64 0
  %y = extractelement <2 x float> %v, i64 1
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.000000e+00, float 1.000000e+00>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %ret = insertvalue <{ <4 x float> }> undef, <4 x float> %p1, 0
  ret <{ <4 x float> }> %ret
}

!air.vertex = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{ptr @vs, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4, !5}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"iid"}
!6 = !{i32 2, i32 4, i32 0}
!7 = !{!"Metal", i32 2, i32 4, i32 0}
"#;

// The client's own shape: the second element of a constant buffer of pairs.
const BUFFER: &str = r#"target triple = "air64_v24-apple-macosx12.0.0"

%struct.Pair = type { i32, i32 }

define <{ <4 x float> }> @vs(ptr addrspace(2) readonly %sizes) {
entry:
  %next = getelementptr inbounds %struct.Pair, ptr addrspace(2) %sizes, i64 1
  %v = load <2 x float>, ptr addrspace(2) %next, align 8
  %x = extractelement <2 x float> %v, i64 0
  %y = extractelement <2 x float> %v, i64 1
  %p0 = insertelement <4 x float> <float undef, float undef, float 0.000000e+00, float 1.000000e+00>, float %x, i64 0
  %p1 = insertelement <4 x float> %p0, float %y, i64 1
  %ret = insertvalue <{ <4 x float> }> undef, <4 x float> %p1, 0
  ret <{ <4 x float> }> %ret
}

!air.vertex = !{!0}
!air.version = !{!6}
!air.language_version = !{!7}

!0 = !{ptr @vs, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !5, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Pair", !"air.arg_name", !"sizes"}
!5 = !{i32 0, i32 4, i32 0, !"int", !"width", i32 4, i32 4, i32 0, !"int", !"height"}
!6 = !{i32 2, i32 4, i32 0}
!7 = !{!"Metal", i32 2, i32 4, i32 0}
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
fn a_float2_read_of_a_struct_of_two_ints_builds_the_vector_from_both_members_in_order() {
    for ll in [PAIR, BUFFER] {
        lanes_come_from_members_in_order(ll);
    }
}

fn lanes_come_from_members_in_order(ll: &str) {
    let spv = translate(ll).unwrap_or_else(|e| panic!("the read must translate: {e}"));
    let asm = disassemble(&spv).expect("disassemble");
    // Follow each lane of the two-lane vector back through its bitcast and its load to the member it came from.
    let lines: Vec<Vec<&str>> = asm.lines().map(|l| l.split_whitespace().collect()).collect();
    let def = |id: &str| {
        lines
            .iter()
            .find(|w| w.len() > 2 && w[0] == id && w[1] == "=")
            .unwrap_or_else(|| panic!("no definition of {id}:\n{asm}"))
    };
    let pair = lines
        .iter()
        .find(|w| w.len() == 6 && w[2] == "OpCompositeConstruct" && def(w[4])[2] == "OpBitcast")
        .unwrap_or_else(|| panic!("no vector built from two bitcast words:\n{asm}"));
    let members: Vec<&str> = pair[4..6]
        .iter()
        .map(|lane| {
            let load = def(def(lane)[4]);
            assert_eq!(load[2], "OpLoad", "{asm}");
            let member = def(load[4]);
            assert_eq!(member[2], "OpInBoundsAccessChain", "{asm}");
            let index = def(member.last().unwrap());
            *index.last().unwrap()
        })
        .collect();
    assert_eq!(members, ["0", "1"], "lane i must hold member i:\n{asm}");
    spirv_val(&spv);
}

#[test]
fn a_float2_read_of_a_struct_whose_members_are_not_its_lanes_is_still_refused() {
    // a lone word cannot supply two lanes, and halfwords are not the lanes of a float2
    for other in ["type { i32 }", "type { i16, i16 }"] {
        let ll = PAIR
            .replace("type { i32, i32 }", other)
            .replace("  %second = getelementptr inbounds %struct.Pair, ptr %pair, i64 0, i32 1\n", "")
            .replace("  store i32 %iid, ptr %second, align 4\n", "")
            .replace("  store i32 %vid, ptr %first, align 4\n", "");
        assert!(ll.contains(other));
        if let Ok(spv) = translate(&ll) {
            panic!("{other} read as float2 translated ({} bytes)", spv.len());
        }
    }
}
