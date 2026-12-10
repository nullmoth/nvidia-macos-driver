use metal2vulkan::passes::{Stage, TransformOptions};
use metal2vulkan::reflect::{ResourceKind, ShaderReflection};
use metal2vulkan::{
    disassemble, reflect_sanitized, tools, translate_native_no_retry_constructed_with_options,
};
use std::path::PathBuf;

const V_RT: &str = include_str!("fixtures/hwrt/rt3-v_rt.ll");
const F_RT: &str = include_str!("fixtures/hwrt/rt3-f_rt.ll");
const RQ_ARG: &str = include_str!("fixtures/hwrt/rt3-rq_arg.ll");
const RQ: &str = include_str!("fixtures/hwrt/rt3-rq.ll");
const V_PLAIN: &str = include_str!("fixtures/hwrt/rt3-v_plain.ll");
const RQ_DEV: &str = include_str!("fixtures/hwrt/rt3b-rq_dev.ll");
const RQ_OFF: &str = include_str!("fixtures/hwrt/rt3b-rq_off.ll");
const RQ_AOS: &str = include_str!("fixtures/hwrt/rt3b-rq_aos.ll");
const RQ_SEL: &str = include_str!("fixtures/hwrt/rt3b-rq_sel.ll");
const RQ_UNQ: &str = include_str!("fixtures/hwrt/rt3b-rq_unq.ll");

fn tmp(name: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("m2v_hwrt_{name}_{}", std::process::id()));
    let _ = std::fs::create_dir_all(&d);
    d
}

fn translate(ll: &str, stage: Stage) -> Result<Vec<u8>, String> {
    translate_native_no_retry_constructed_with_options(ll, stage, TransformOptions::default())
}

fn reflect(ll: &str, stage: Stage) -> ShaderReflection {
    reflect_sanitized(ll, stage, TransformOptions::default()).expect("reflect")
}

fn asm_of(spv: &[u8]) -> String {
    disassemble(spv)
        .expect("disassemble")
        .lines()
        .map(|l| l.split_whitespace().collect::<Vec<_>>().join(" "))
        .collect::<Vec<_>>()
        .join("\n")
}

const ADDRESS_TABLE_BINDING: u32 = 640;

fn declares_structure_descriptor(asm: &str) -> bool {
    let result_id = |line: &str| line.split_whitespace().next().map(str::to_string);
    let Some(structure_ty) = asm
        .lines()
        .find(|l| l.contains("= OpTypeAccelerationStructureKHR"))
        .and_then(result_id)
    else {
        return false;
    };
    let pointer_types: Vec<String> = asm
        .lines()
        .filter(|l| l.ends_with(&format!("= OpTypePointer UniformConstant {structure_ty}")))
        .filter_map(result_id)
        .collect();
    asm.lines().any(|l| {
        l.contains("= OpVariable ")
            && l.ends_with(" UniformConstant")
            && pointer_types.iter().any(|p| l.contains(&format!("= OpVariable {p} ")))
    })
}

fn address_table_variable(asm: &str) -> String {
    let decorated = asm
        .lines()
        .find(|l| l.ends_with(&format!(" Binding {ADDRESS_TABLE_BINDING}")))
        .and_then(|l| l.split_whitespace().nth(1))
        .unwrap_or_else(|| panic!("no address table at binding {ADDRESS_TABLE_BINDING} in\n{asm}"))
        .to_string();
    let set = asm
        .lines()
        .any(|l| l == format!("OpDecorate {decorated} DescriptorSet 0"));
    assert!(set, "{decorated} must be in descriptor set 0\n{asm}");
    decorated
}

fn converted_structure_address_slots(asm: &str) -> Vec<u32> {
    let table = address_table_variable(asm);
    let c0 = uint_constant(asm, 0).unwrap_or_else(|| panic!("no uint 0 in\n{asm}"));
    let mut slots = Vec::new();
    for line in asm.lines() {
        if !line.contains("= OpAccessChain ") {
            continue;
        }
        let operands: Vec<&str> = line.split_whitespace().skip(4).collect();
        if operands.len() < 3 || operands[0] != table || operands[1] != c0 {
            continue;
        }
        let slot = (0..64u32)
            .find(|n| uint_constant(asm, *n).as_deref() == Some(operands[2]))
            .unwrap_or_else(|| panic!("table index {} is not a small constant\n{asm}", operands[2]));
        if !slots.contains(&slot) {
            slots.push(slot);
        }
    }
    slots
}

fn assert_structure_is_read_from_the_address_table(asm: &str, slot: u32) {
    assert!(asm.contains("OpRayQueryInitializeKHR"), "{asm}");
    assert!(
        asm.contains("OpConvertUToAccelerationStructureKHR"),
        "the structure must come from its device address\n{asm}"
    );
    assert!(
        !declares_structure_descriptor(asm),
        "no acceleration structure descriptor may be declared\n{asm}"
    );
    assert_eq!(
        converted_structure_address_slots(asm),
        vec![slot],
        "the address is read from table entry {slot}\n{asm}"
    );
}

fn uint_constant(asm: &str, value: u32) -> Option<String> {
    let uint_ty = asm
        .lines()
        .find(|l| l.ends_with("= OpTypeInt 32 0"))
        .and_then(|l| l.split_whitespace().next())
        .unwrap_or_else(|| panic!("no uint type in\n{asm}"))
        .to_string();
    asm.lines()
        .find(|l| l.ends_with(&format!("= OpConstant {uint_ty} {value}")))
        .and_then(|l| l.split_whitespace().next())
        .map(str::to_string)
}

fn has_word_chain(asm: &str, word: u32) -> bool {
    let (Some(c0), Some(cw)) = (uint_constant(asm, 0), uint_constant(asm, word)) else {
        return false;
    };
    asm.lines()
        .any(|l| l.contains("= OpAccessChain ") && l.ends_with(&format!(" {c0} {cw}")))
}

fn shadow_binding(r: &ShaderReflection, metal_index: u32) -> (Option<u32>, Option<(u32, u32)>) {
    let b = r
        .bindings
        .iter()
        .find(|b| {
            b.kind == ResourceKind::AccelerationStructureShadow && b.metal_index == metal_index
        })
        .unwrap_or_else(|| {
            panic!(
                "no AccelerationStructureShadow at buffer {metal_index} in {:?}",
                r.bindings
            )
        });
    (
        b.param_index,
        b.descriptor.as_ref().map(|d| (d.set, d.binding)),
    )
}

fn with_structure_at_buffer(ll: &str, buffer: u32) -> String {
    let declared = "!\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.arg_type_name\", !\"acceleration_structure<instancing>\"";
    assert!(ll.contains(declared), "fixture no longer declares the structure at buffer 0");
    ll.replace(
        declared,
        &declared.replace("i32 0, i32 1", &format!("i32 {buffer}, i32 1")),
    )
}

fn assert_stage_reads_structure_from_buffer(
    ll: &str,
    stage: Stage,
    buffer: u32,
    structure_param: u32,
) {
    let t = tmp(&format!("direct_{stage:?}_{buffer}"));
    let result = translate(ll, stage);
    assert!(result.is_ok(), "must translate: {:?}", result.err());
    let spv = result.unwrap();
    let asm = asm_of(&spv);
    assert_structure_is_read_from_the_address_table(&asm, buffer);
    let r = reflect(ll, stage);
    let (param, descriptor) = shadow_binding(&r, buffer);
    assert_eq!(param, Some(structure_param));
    assert_eq!(descriptor, Some((0, buffer)));
    tools::spirv_val_bytes(&spv, &t).expect("spirv-val");
}

#[test]
fn v_rt_vertex_acceleration_structure_at_buffer_0_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(V_RT, Stage::Vertex, 0, 1);
}

#[test]
fn v_rt_vertex_acceleration_structure_at_buffer_5_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(
        &with_structure_at_buffer(V_RT, 5),
        Stage::Vertex,
        5,
        1,
    );
}

#[test]
fn f_rt_fragment_acceleration_structure_at_buffer_0_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(F_RT, Stage::Fragment, 0, 4);
}

#[test]
fn f_rt_fragment_acceleration_structure_at_buffer_5_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(
        &with_structure_at_buffer(F_RT, 5),
        Stage::Fragment,
        5,
        4,
    );
}

#[test]
fn rq_kernel_acceleration_structure_at_buffer_0_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(RQ, Stage::Kernel, 0, 0);
}

#[test]
fn rq_kernel_acceleration_structure_at_buffer_5_is_read_from_the_address_table() {
    assert_stage_reads_structure_from_buffer(
        &with_structure_at_buffer(RQ, 5),
        Stage::Kernel,
        5,
        0,
    );
}

#[test]
fn v_plain_vertex_without_a_structure_mints_no_structure() {
    let t = tmp("v_plain");
    let spv = translate(V_PLAIN, Stage::Vertex).expect("v_plain translates");
    let asm = asm_of(&spv);
    assert!(!asm.contains("OpTypeAccelerationStructureKHR"), "{asm}");
    let r = reflect(V_PLAIN, Stage::Vertex);
    assert!(
        !r.bindings
            .iter()
            .any(|b| b.kind == ResourceKind::AccelerationStructureShadow),
        "{:?}",
        r.bindings
    );
    tools::spirv_val_bytes(&spv, &t).expect("spirv-val v_plain");
}

fn assert_converts_the_address(name: &str, ll: &str) -> String {
    let t = tmp(name);
    let result = translate(ll, Stage::Kernel);
    assert!(result.is_ok(), "{name} must translate: {:?}", result.err());
    let spv = result.unwrap();
    let asm = asm_of(&spv);
    assert!(
        asm.contains("OpConvertUToAccelerationStructureKHR"),
        "{name}: {asm}"
    );
    assert!(asm.contains("OpRayQueryInitializeKHR"), "{name}: {asm}");
    tools::spirv_val_bytes(&spv, &t).unwrap_or_else(|e| panic!("spirv-val {name}: {e}"));
    asm
}

#[test]
fn rq_arg_structure_in_a_constant_argument_buffer_converts_the_loaded_address() {
    let asm = assert_converts_the_address("rq_arg", RQ_ARG);
    assert!(has_word_chain(&asm, 0), "{asm}");
    assert!(has_word_chain(&asm, 1), "{asm}");
}

#[test]
fn rq_dev_structure_in_a_device_argument_buffer_converts_the_loaded_address() {
    assert_converts_the_address("rq_dev", RQ_DEV);
}

#[test]
fn rq_off_structure_field_at_byte_16_reads_words_4_and_5() {
    let asm = assert_converts_the_address("rq_off", RQ_OFF);
    assert!(has_word_chain(&asm, 4), "{asm}");
    assert!(has_word_chain(&asm, 5), "{asm}");
    assert!(
        !has_word_chain(&asm, 2) && !has_word_chain(&asm, 3),
        "field `a` (words 2, 3) must not be read\n{asm}"
    );
}

#[test]
fn rq_sel_select_of_two_structures_is_refused_by_name() {
    let err = translate(RQ_SEL, Stage::Kernel).expect_err("rq_sel must be refused");
    assert!(err.contains("ray query"), "{err}");
    assert!(
        err.contains("cannot address") && err.contains("heap load: true"),
        "{err}"
    );
}

#[test]
fn rq_aos_dynamically_indexed_structure_field_is_refused_by_name() {
    let err = translate(RQ_AOS, Stage::Kernel).expect_err("rq_aos must be refused");
    assert!(err.contains("ray query"), "{err}");
    assert!(
        err.contains("cannot address") && err.contains("dynamically indexed field: true"),
        "{err}"
    );
}

#[test]
fn rq_unq_unqueried_structure_parameter_mints_no_structure() {
    let t = tmp("rq_unq");
    let spv = translate(RQ_UNQ, Stage::Kernel).expect("rq_unq translates");
    let asm = asm_of(&spv);
    assert!(!asm.contains("OpTypeAccelerationStructureKHR"), "{asm}");
    assert!(
        !asm.contains("OpConvertUToAccelerationStructureKHR"),
        "{asm}"
    );
    tools::spirv_val_bytes(&spv, &t).expect("spirv-val rq_unq");
}
