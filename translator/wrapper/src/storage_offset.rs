// Rebase scalar compute accesses on an aligned storage descriptor.
// The GPU still performs bounds checks through that descriptor.
use crate::buffer_addresses::TABLE_BINDING;
use rspirv::{
    binary::Assemble,
    dr::{Instruction, Operand},
    spirv::*,
};
use std::collections::HashMap;

fn id(operand: &Operand) -> Option<u32> {
    match operand {
        Operand::IdRef(value) => Some(*value),
        _ => None,
    }
}

pub fn rebase(bytes: &[u8], include_image_formats: bool) -> Result<Option<(Vec<u8>, [u32; 3])>, String> {
    let mut module = rspirv::dr::load_bytes(bytes).map_err(|error| error.to_string())?;
    let defs: HashMap<_, _> = module
        .all_inst_iter()
        .filter_map(|instruction| Some((instruction.result_id?, instruction.clone())))
        .collect();
    let decoration = |target, kind| {
        module
            .annotations
            .iter()
            .find_map(|ann| match ann.operands.as_slice() {
                [Operand::IdRef(var), Operand::Decoration(dec), Operand::LiteralBit32(value)]
                    if *var == target && *dec == kind =>
                {
                    Some(*value)
                }
                _ => None,
            })
    };
    let pointee = |pointer| defs.get(&pointer)?.operands.get(1).and_then(id);
    let globals = &module.types_global_values;
    let table = globals.iter().find(|var| {
        var.class.opcode == Op::Variable
            && var.result_id.is_some_and(|v| {
                decoration(v, Decoration::Binding) == Some(TABLE_BINDING)
                    && decoration(v, Decoration::DescriptorSet) == Some(0)
            })
    });
    let Some(table) = table else { return Ok(None) };
    let table_id = table.result_id.unwrap();
    let Some(Operand::StorageClass(storage)) = table.operands.first() else {
        return Ok(None);
    };
    let storage = *storage;
    let Some(table_elem) = table
        .result_type
        .and_then(pointee)
        .and_then(|block| defs.get(&block)?.operands.first().and_then(id))
        .and_then(|array| defs.get(&array)?.operands.first().and_then(id))
    else {
        return Ok(None);
    };
    let int_type = |value, width, signed| {
        defs.get(&value).is_some_and(|def| {
            def.class.opcode == Op::TypeInt
                && def.operands == [Operand::LiteralBit32(width), Operand::LiteralBit32(signed)]
        })
    };
    // Both table forms used by the plugin contain 64-bit entries. Leave
    // older uvec2 tables and other table layouts to the existing path.
    if !int_type(table_elem, 64, 0) {
        return Ok(None);
    }
    let uint = globals
        .iter()
        .find_map(|i| i.result_id.filter(|v| int_type(*v, 32, 0)));
    let Some(uint) = uint else { return Ok(None) };
    let mut roots = HashMap::new();
    for var in globals {
        if var.class.opcode != Op::Variable
            || var.operands.first() != Some(&Operand::StorageClass(StorageClass::StorageBuffer))
        {
            continue;
        }
        let root = var.result_id.unwrap();
        let Some(binding) = decoration(root, Decoration::Binding) else {
            continue;
        };
        if binding >= 32 || decoration(root, Decoration::DescriptorSet) != Some(0) {
            continue;
        }
        let Some(block) = var
            .result_type
            .and_then(pointee)
            .and_then(|ty| defs.get(&ty))
        else {
            continue;
        };
        let [Operand::IdRef(array)] = block.operands.as_slice() else {
            continue;
        };
        let Some(array_def) = defs.get(array) else {
            continue;
        };
        if block.class.opcode != Op::TypeStruct || array_def.class.opcode != Op::TypeRuntimeArray {
            continue;
        }
        let Some(element) = array_def
            .operands
            .first()
            .and_then(id)
            .and_then(|ty| defs.get(&ty))
        else {
            continue;
        };
        if !matches!(element.class.opcode, Op::TypeInt | Op::TypeFloat) {
            continue;
        }
        let shift = match (element.operands.first(), decoration(*array, Decoration::ArrayStride)) {
            (Some(Operand::LiteralBit32(8)), Some(1)) if include_image_formats => 0,
            (Some(Operand::LiteralBit32(16)), Some(2)) => 1,
            (Some(Operand::LiteralBit32(32)), Some(4)) if include_image_formats => 2,
            _ => continue,
        };
        let zero_member_offset = module.annotations.iter().any(|ann| {
            ann.class.opcode == Op::MemberDecorate
                && ann.operands == [
                    Operand::IdRef(block.result_id.unwrap()),
                    Operand::LiteralBit32(0),
                    Operand::Decoration(Decoration::Offset),
                    Operand::LiteralBit32(0),
                ]
        });
        if zero_member_offset {
            roots.insert(root, (binding, shift));
        }
    }
    for instruction in module
        .functions
        .iter()
        .flat_map(|function| &function.blocks)
        .flat_map(|block| &block.instructions)
    {
        for (position, operand) in instruction.operands.iter().enumerate() {
            let Some(root) = id(operand).filter(|root| roots.contains_key(root)) else {
                continue;
            };
            let valid = position == 0
                && matches!(
                    instruction.class.opcode,
                    Op::AccessChain | Op::InBoundsAccessChain
                )
                && instruction.operands.len() == 3
                && instruction
                    .operands
                    .get(1)
                    .and_then(id)
                    .and_then(|v| defs.get(&v))
                    .is_some_and(|def| {
                        def.class.opcode == Op::Constant
                            && def.operands == [Operand::LiteralBit32(0)]
                    })
                && instruction
                    .operands
                    .get(2)
                    .and_then(id)
                    .and_then(|v| defs.get(&v)?.result_type)
                    .is_some_and(|ty| ty == uint || ty == table_elem);
            if !valid {
                roots.remove(&root);
            }
        }
    }
    if roots.is_empty() {
        return Ok(None);
    }

    let mut next = module.header.as_ref().ok_or("no SPIR-V header")?.bound;
    let mut fresh = || {
        let value = next;
        next += 1;
        value
    };
    let boolean = globals
        .iter()
        .find(|i| i.class.opcode == Op::TypeBool)
        .and_then(|i| i.result_id);
    let pointer_args = vec![Operand::StorageClass(storage), Operand::IdRef(table_elem)];
    let mut declarations = Vec::new();
    let pointer = globals
        .iter()
        .find_map(|i| {
            (i.class.opcode == Op::TypePointer && i.operands == pointer_args)
                .then_some(i.result_id)
                .flatten()
        })
        .unwrap_or_else(|| {
            let pointer = fresh();
            declarations.push(Instruction::new(
                Op::TypePointer,
                None,
                Some(pointer),
                pointer_args,
            ));
            pointer
        });
    let boolean = boolean.unwrap_or_else(|| {
        let ty = fresh();
        declarations.push(Instruction::new(Op::TypeBool, None, Some(ty), vec![]));
        ty
    });
    let mut constants = HashMap::new();
    for constant in roots
        .values()
        .map(|&(binding, _)| binding)
        .chain([0, 1, 2, 15, 0x3fff_fff0, 0x3fff_ffff, 0x7fff_fff0, 0x7fff_ffff, 0xffff_fff0, 0xffff_ffff])
    {
        constants.entry(constant).or_insert_with(|| {
            let result = fresh();
            declarations.push(Instruction::new(
                Op::Constant,
                Some(uint),
                Some(result),
                vec![Operand::LiteralBit32(constant)],
            ));
            result
        });
    }
    let mut emit = |code: &mut Vec<Instruction>, op, ty, operands| {
        let result = fresh();
        code.push(Instruction::new(op, Some(ty), Some(result), operands));
        result
    };
    let u32_id = |value| Operand::IdRef(constants[&value]);
    let mut masks = [0; 3];
    for block in module
        .functions
        .iter_mut()
        .flat_map(|function| &mut function.blocks)
    {
        let mut rewritten = Vec::new();
        for mut instruction in std::mem::take(&mut block.instructions) {
            if let Some(&(binding, shift)) = instruction
                .operands
                .first()
                .and_then(id)
                .and_then(|root| roots.get(&root))
            {
                let r = Operand::IdRef;
                let original = id(&instruction.operands[2]).unwrap();
                let original_type = defs[&original].result_type.unwrap();
                let max_index = u32::MAX >> shift;
                let index_limit = u32_id(max_index & !15);
                let (limit, index) = if original_type == uint {
                    (index_limit, original)
                } else {
                    let limit = emit(&mut rewritten, Op::UConvert, table_elem, vec![index_limit]);
                    (
                        r(limit),
                        emit(&mut rewritten, Op::UConvert, uint, vec![r(original)]),
                    )
                };
                // Guard the index before narrowing or adding the bias. An
                // excessive index stays out of bounds in the aligned view.
                let valid = emit(
                    &mut rewritten,
                    Op::ULessThan,
                    boolean,
                    vec![r(original), limit],
                );
                let at = emit(
                    &mut rewritten,
                    Op::AccessChain,
                    pointer,
                    vec![r(table_id), u32_id(0), u32_id(binding)],
                );
                let address = emit(&mut rewritten, Op::Load, table_elem, vec![r(at)]);
                let low = emit(&mut rewritten, Op::UConvert, uint, vec![r(address)]);
                let low = emit(
                    &mut rewritten,
                    Op::BitwiseAnd,
                    uint,
                    vec![r(low), u32_id(15)],
                );
                let bias = emit(
                    &mut rewritten,
                    Op::ShiftRightLogical,
                    uint,
                    vec![r(low), u32_id(shift)],
                );
                let adjusted = emit(&mut rewritten, Op::IAdd, uint, vec![r(index), r(bias)]);
                let adjusted = emit(
                    &mut rewritten,
                    Op::Select,
                    uint,
                    vec![r(valid), r(adjusted), u32_id(max_index)],
                );
                instruction.class = Instruction::new(Op::AccessChain, None, None, vec![]).class;
                instruction.operands[2] = r(adjusted);
                masks[shift as usize] |= 1 << binding;
            }
            rewritten.push(instruction);
        }
        block.instructions = rewritten;
    }
    if masks == [0; 3] {
        return Ok(None);
    }
    module.types_global_values.extend(declarations);
    module.header.as_mut().unwrap().bound = next;
    Ok(Some((
        module
            .assemble()
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect(),
        masks,
    )))
}

#[cfg(test)]
mod tests {
    use super::*;
    use spirv_tools::{assembler::Assembler, val::Validator};

    fn shader(width: u32, offset: u32) -> Vec<u8> {
        let capability = match width {
            8 => "OpCapability StorageBuffer8BitAccess",
            16 => "OpCapability StorageBuffer16BitAccess",
            _ => "",
        };
        let stride = width / 8;
        let source = format!(
            r#"OpCapability Shader
OpCapability Int64
{capability}
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main" %output %table
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %pixels ArrayStride {stride}
OpDecorate %output_block Block
OpMemberDecorate %output_block 0 Offset {offset}
OpDecorate %output DescriptorSet 0
OpDecorate %output Binding 4
OpDecorate %addresses ArrayStride 8
OpDecorate %table_block Block
OpMemberDecorate %table_block 0 Offset 0
OpDecorate %table DescriptorSet 0
OpDecorate %table Binding {TABLE_BINDING}
%void = OpTypeVoid
%u32 = OpTypeInt 32 0
%u64 = OpTypeInt 64 0
%zero = OpConstant %u32 0
%index = OpConstant %u32 3
%pixels = OpTypeRuntimeArray {scalar}
%output_block = OpTypeStruct %pixels
%output_ptr = OpTypePointer StorageBuffer %output_block
%pixel_ptr = OpTypePointer StorageBuffer {scalar}
%addresses = OpTypeRuntimeArray %u64
%table_block = OpTypeStruct %addresses
%table_ptr = OpTypePointer StorageBuffer %table_block
%output = OpVariable %output_ptr StorageBuffer
%table = OpVariable %table_ptr StorageBuffer
%fn = OpTypeFunction %void
%main = OpFunction %void None %fn
%entry = OpLabel
%at = OpInBoundsAccessChain %pixel_ptr %output %zero %index
%pixel = OpLoad {scalar} %at Aligned {stride}
OpStore %at %pixel Aligned {stride}
OpReturn
OpFunctionEnd"#,
            scalar = if width == 32 { "%u32" } else { "%scalar" },
        );
        let source = if width == 32 {
            source
        } else {
            source.replace("%zero =", &format!("%scalar = OpTypeInt {width} 0\n%zero ="))
        };
        spirv_tools::assembler::create(Some(spirv_tools::TargetEnv::Vulkan_1_2))
            .assemble(&source, Default::default())
            .unwrap()
            .as_bytes()
            .to_vec()
    }

    #[test]
    fn rebases_byte_word_and_dword_descriptors() {
        let validator = spirv_tools::val::create(Some(spirv_tools::TargetEnv::Vulkan_1_2));
        for (shift, width) in [8, 16, 32].into_iter().enumerate() {
            let input = shader(width, 0);
            assert_eq!(rebase(&input, false).unwrap().is_some(), width == 16);
            let (output, masks) = rebase(&input, true).unwrap().unwrap();
            let mut expected = [0; 3];
            expected[shift] = 1 << 4;
            assert_eq!(masks, expected);
            let words: Vec<u32> = output
                .chunks_exact(4)
                .map(|word| u32::from_le_bytes(word.try_into().unwrap()))
                .collect();
            validator.validate(&words, None).unwrap();
        }
        assert!(rebase(&shader(32, 16), true).unwrap().is_none());
    }
}
