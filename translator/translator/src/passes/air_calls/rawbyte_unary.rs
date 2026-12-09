use super::*;

pub(in crate::passes) fn atomic_i32_pointer(
    ctx: &mut Ctx,
    ptr: Word,
    out: &mut Vec<Instruction>,
) -> Word {
    let Some(ptr_ty) = value_result_type(ctx, ptr) else {
        return ptr;
    };
    let Some(pointee) = pointer_pointee_type(ctx, ptr_ty) else {
        return ptr;
    };
    if is_uint_scalar_width(ctx, pointee, 32) {
        return ptr;
    }
    if !is_uint_scalar_width(ctx, pointee, 8) {
        return ptr;
    }
    let Some((root, byte_index)) = raw_byte_access_root_and_index(ctx, ptr) else {
        return ptr;
    };
    let Some(binding) = descriptor_binding(ctx, root) else {
        return ptr;
    };
    let alias = raw_uint_alias_buffer(ctx, binding);
    let Some(word_index) = raw_byte_index_to_word_index(ctx, byte_index, out) else {
        return ptr;
    };
    let uint = ctx.ty_uint();
    let ptr_ty = ctx.ty_ptr(StorageClass::StorageBuffer, uint);
    let fixed = ctx.module.fresh_id();
    let zero = ctx.const_uint(0);
    out.push(Instruction::new(
        Op::AccessChain,
        Some(ptr_ty),
        Some(fixed),
        vec![
            Operand::IdRef(alias),
            Operand::IdRef(zero),
            Operand::IdRef(word_index),
        ],
    ));
    fixed
}

pub(in crate::passes) fn raw_byte_access_root_and_index(
    ctx: &Ctx,
    ptr: Word,
) -> Option<(Word, Word)> {
    let inst = value_def_instruction(ctx, ptr)?;
    if !matches!(
        inst.class.opcode,
        Op::AccessChain | Op::InBoundsAccessChain | Op::PtrAccessChain
    ) {
        return None;
    }
    let Some(Operand::IdRef(root)) = inst.operands.first() else {
        return None;
    };
    let indices = inst.operands[1..]
        .iter()
        .map(|operand| match operand {
            Operand::IdRef(id) => Some(*id),
            _ => None,
        })
        .collect::<Option<Vec<_>>>()?;
    if let Some(byte_index) = raw_byte_buffer_index(ctx, *root, &indices) {
        return Some((*root, byte_index));
    }
    let (root, mut base_indices) = raw_byte_access_path(ctx, *root)?;
    base_indices.extend(indices);
    raw_byte_buffer_index(ctx, root, &base_indices).map(|byte_index| (root, byte_index))
}

pub(in crate::passes) fn raw_byte_access_path(ctx: &Ctx, ptr: Word) -> Option<(Word, Vec<Word>)> {
    let inst = value_def_instruction(ctx, ptr)?;
    if !matches!(
        inst.class.opcode,
        Op::AccessChain | Op::InBoundsAccessChain | Op::PtrAccessChain
    ) {
        return None;
    }
    let Some(Operand::IdRef(base)) = inst.operands.first() else {
        return None;
    };
    let indices = inst.operands[1..]
        .iter()
        .map(|operand| match operand {
            Operand::IdRef(id) => Some(*id),
            _ => None,
        })
        .collect::<Option<Vec<_>>>()?;
    if raw_byte_buffer_index(ctx, *base, &indices).is_some() {
        return Some((*base, indices));
    }
    let (root, mut base_indices) = raw_byte_access_path(ctx, *base)?;
    base_indices.extend(indices);
    Some((root, base_indices))
}

pub(in crate::passes) fn raw_byte_buffer_index(
    ctx: &Ctx,
    root: Word,
    indices: &[Word],
) -> Option<Word> {
    let [member, byte_index] = indices else {
        return None;
    };
    if constant_u32(ctx, *member) != Some(0) {
        return None;
    }
    let root_ty = value_result_type(ctx, root)?;
    let block_ty = pointer_pointee_type(ctx, root_ty)?;
    let block_def = type_def_of(ctx, block_ty)?;
    if block_def.class.opcode != Op::TypeStruct {
        return None;
    }
    let runtime = match block_def.operands.first() {
        Some(Operand::IdRef(runtime)) => *runtime,
        _ => return None,
    };
    let runtime_def = type_def_of(ctx, runtime)?;
    if runtime_def.class.opcode != Op::TypeRuntimeArray {
        return None;
    }
    let elem = match runtime_def.operands.first() {
        Some(Operand::IdRef(elem)) => *elem,
        _ => return None,
    };
    is_uint_scalar_width(ctx, elem, 8).then_some(*byte_index)
}

pub(in crate::passes) fn raw_byte_index_to_word_index(
    ctx: &mut Ctx,
    byte_index: Word,
    out: &mut Vec<Instruction>,
) -> Option<Word> {
    if let Some(byte_index) = constant_u32(ctx, byte_index) {
        return (byte_index % 4 == 0).then(|| ctx.const_uint(byte_index / 4));
    }
    let byte_ty = value_result_type(ctx, byte_index)?;
    let byte_index = if is_uint_scalar_width(ctx, byte_ty, 32) {
        byte_index
    } else if int_scalar_width(ctx, byte_ty) == Some(64) {
        let converted = ctx.module.fresh_id();
        out.push(Instruction::new(
            Op::UConvert,
            Some(ctx.ty_uint()),
            Some(converted),
            vec![Operand::IdRef(byte_index)],
        ));
        converted
    } else {
        return None;
    };
    let word = ctx.module.fresh_id();
    let divisor = ctx.const_uint(4);
    out.push(Instruction::new(
        Op::UDiv,
        Some(ctx.ty_uint()),
        Some(word),
        vec![Operand::IdRef(byte_index), Operand::IdRef(divisor)],
    ));
    Some(word)
}

pub(in crate::passes) fn raw_uint_alias_buffer(ctx: &mut Ctx, binding: u32) -> Word {
    if let Some(var) = find_raw_uint_alias_buffer(ctx, binding) {
        return var;
    }
    let uint = ctx.ty_uint();
    let runtime = ctx.ty_runtime_array(uint);
    let block = ctx.module.fresh_id();
    ctx.new_globals.push(type_inst(
        Op::TypeStruct,
        block,
        vec![Operand::IdRef(runtime)],
    ));
    decorate_raw_uint_block(ctx, block, runtime);

    let ptr_ty = ctx.ty_ptr(StorageClass::StorageBuffer, block);
    let var = ctx.module.fresh_id();
    ctx.new_globals.push(Instruction::new(
        Op::Variable,
        Some(ptr_ty),
        Some(var),
        vec![Operand::StorageClass(StorageClass::StorageBuffer)],
    ));
    decorate_descriptor_binding(ctx, var, binding);
    ctx.interface.push(var);
    var
}

pub(in crate::passes) fn find_raw_uint_alias_buffer(ctx: &Ctx, binding: u32) -> Option<Word> {
    ctx.new_globals
        .iter()
        .chain(ctx.module.types_global_values.iter())
        .filter(|inst| inst.class.opcode == Op::Variable)
        .filter_map(|inst| inst.result_id)
        .find(|var| {
            descriptor_binding(ctx, *var) == Some(binding) && is_raw_uint_buffer_var(ctx, *var)
        })
}

pub(in crate::passes) fn is_raw_uint_buffer_var(ctx: &Ctx, var: Word) -> bool {
    let Some(var_ty) = value_result_type(ctx, var) else {
        return false;
    };
    let Some(block_ty) = pointer_pointee_type(ctx, var_ty) else {
        return false;
    };
    let Some(block_def) = type_def_of(ctx, block_ty) else {
        return false;
    };
    if block_def.class.opcode != Op::TypeStruct {
        return false;
    }
    let Some(Operand::IdRef(runtime)) = block_def.operands.first() else {
        return false;
    };
    let Some(runtime_def) = type_def_of(ctx, *runtime) else {
        return false;
    };
    if runtime_def.class.opcode != Op::TypeRuntimeArray {
        return false;
    }
    let Some(Operand::IdRef(elem)) = runtime_def.operands.first() else {
        return false;
    };
    is_uint_scalar_width(ctx, *elem, 32)
}

pub(in crate::passes) fn decorate_raw_uint_block(ctx: &mut Ctx, block: Word, runtime: Word) {
    ctx.module.annotations.push(Instruction::new(
        Op::Decorate,
        None,
        None,
        vec![
            Operand::IdRef(block),
            Operand::Decoration(Decoration::Block),
        ],
    ));
    ctx.module.annotations.push(Instruction::new(
        Op::MemberDecorate,
        None,
        None,
        vec![
            Operand::IdRef(block),
            Operand::LiteralBit32(0),
            Operand::Decoration(Decoration::Offset),
            Operand::LiteralBit32(0),
        ],
    ));
    ctx.module.annotations.push(Instruction::new(
        Op::Decorate,
        None,
        None,
        vec![
            Operand::IdRef(runtime),
            Operand::Decoration(Decoration::ArrayStride),
            Operand::LiteralBit32(4),
        ],
    ));
}

pub(in crate::passes) fn decorate_descriptor_binding(ctx: &mut Ctx, var: Word, binding: u32) {
    let set = ctx.descriptor_layout.set;
    decorate_binding(&mut ctx.module, var, set, binding);
}

pub(in crate::passes) fn descriptor_binding(ctx: &Ctx, var: Word) -> Option<u32> {
    ctx.module.annotations.iter().find_map(|inst| {
        if inst.class.opcode == Op::Decorate
            && inst.operands.first() == Some(&Operand::IdRef(var))
            && inst.operands.get(1) == Some(&Operand::Decoration(Decoration::Binding))
        {
            match inst.operands.get(2) {
                Some(Operand::LiteralBit32(binding)) => Some(*binding),
                _ => None,
            }
        } else {
            None
        }
    })
}

pub(in crate::passes) fn vector_type_shape(ctx: &Ctx, ty: Word) -> Option<(Word, u32)> {
    let def = type_def_of(ctx, ty)?;
    if def.class.opcode != Op::TypeVector {
        return None;
    }
    let elem = match def.operands.first() {
        Some(Operand::IdRef(elem)) => *elem,
        _ => return None,
    };
    let lanes = match def.operands.get(1) {
        Some(Operand::LiteralBit32(lanes)) => *lanes,
        _ => return None,
    };
    Some((elem, lanes))
}

pub(in crate::passes) fn is_image_size_query(name: &str) -> bool {
    name.starts_with("air.get_width_texture")
        || name.starts_with("air.get_height_texture")
        || name.starts_with("air.get_depth_texture")
        || name.starts_with("air.get_array_size_texture")
        || name.starts_with("air.get_width_depth")
        || name.starts_with("air.get_height_depth")
        || name.starts_with("air.get_depth_depth")
}

pub(in crate::passes) fn half_deriv(
    ctx: &mut Ctx,
    op: Op,
    res: Word,
    rty: Word,
    arg: Word,
) -> Result<Vec<Instruction>, String> {
    if !is_f32_scalar_or_vector(ctx, rty) && !is_half_scalar_or_vector(ctx, rty) {
        return Err(format!(
            "{op:?} AIR result is not a half/float scalar or vector"
        ));
    }
    if value_result_type(ctx, arg) != Some(rty) {
        return Err(format!("{op:?} AIR operand does not match its result type"));
    }
    let float_ty = float_equivalent(ctx, rty);
    if float_ty == rty {
        return Ok(vec![Instruction::new(
            op,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(arg)],
        )]);
    }
    let argf = ctx.module.fresh_id();
    let derivf = ctx.module.fresh_id();
    Ok(vec![
        Instruction::new(
            Op::FConvert,
            Some(float_ty),
            Some(argf),
            vec![Operand::IdRef(arg)],
        ),
        Instruction::new(op, Some(float_ty), Some(derivf), vec![Operand::IdRef(argf)]),
        Instruction::new(
            Op::FConvert,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(derivf)],
        ),
    ])
}

pub(in crate::passes) fn lower_post_scaled_glsl_unary(
    ctx: &mut Ctx,
    res: Word,
    rty: Word,
    arg: Word,
    scale: f32,
    op: GLSLstd450,
) -> Result<Vec<Instruction>, String> {
    let float_ty = float_equivalent(ctx, rty);
    if !is_f32_scalar_or_vector(ctx, float_ty) {
        return Err(
            "scaled transcendental result is not a half/float scalar or vector".to_string(),
        );
    }
    let ext = ctx.glsl();
    let n = vector_len(ctx, float_ty);
    let scale_c = splat_or_scalar(ctx, float_ty, scale, n);
    let mut out = Vec::new();
    let argf = if float_ty == rty {
        arg
    } else {
        let f = ctx.module.fresh_id();
        out.push(Instruction::new(
            Op::FConvert,
            Some(float_ty),
            Some(f),
            vec![Operand::IdRef(arg)],
        ));
        f
    };
    let scaled = if float_ty == rty {
        res
    } else {
        ctx.module.fresh_id()
    };
    let transcendental = ctx.module.fresh_id();
    out.push(Instruction::new(
        Op::ExtInst,
        Some(float_ty),
        Some(transcendental),
        vec![
            Operand::IdRef(ext),
            Operand::LiteralExtInstInteger(op as u32),
            Operand::IdRef(argf),
        ],
    ));
    out.push(Instruction::new(
        Op::FMul,
        Some(float_ty),
        Some(scaled),
        vec![Operand::IdRef(transcendental), Operand::IdRef(scale_c)],
    ));
    if float_ty != rty {
        out.push(Instruction::new(
            Op::FConvert,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(scaled)],
        ));
    }
    Ok(out)
}

pub(in crate::passes) fn half_glsl_op(
    ctx: &mut Ctx,
    op: GLSLstd450,
    res: Word,
    rty: Word,
    args: &[Word],
) -> Vec<Instruction> {
    let float_ty = float_equivalent(ctx, rty);
    let ext = ctx.glsl();
    let extinst = |result_ty: Word, result: Word, operands: &[Word]| {
        let mut ops = vec![
            Operand::IdRef(ext),
            Operand::LiteralExtInstInteger(op as u32),
        ];
        ops.extend(operands.iter().map(|arg| Operand::IdRef(*arg)));
        Instruction::new(Op::ExtInst, Some(result_ty), Some(result), ops)
    };
    if float_ty == rty {
        return vec![extinst(rty, res, args)];
    }
    let mut out = Vec::with_capacity(args.len() + 2);
    let widened = args
        .iter()
        .map(|arg| {
            let argf = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::FConvert,
                Some(float_ty),
                Some(argf),
                vec![Operand::IdRef(*arg)],
            ));
            argf
        })
        .collect::<Vec<_>>();
    let outf = ctx.module.fresh_id();
    out.push(extinst(float_ty, outf, &widened));
    out.push(Instruction::new(
        Op::FConvert,
        Some(rty),
        Some(res),
        vec![Operand::IdRef(outf)],
    ));
    out
}

fn const_float_width(ctx: &Ctx, ty: Word) -> Option<u32> {
    let inst = type_def_of(ctx, ty)?;
    match inst.class.opcode {
        Op::TypeFloat => match inst.operands.first() {
            Some(Operand::LiteralBit32(w @ (16 | 32))) => Some(*w),
            _ => None,
        },
        _ => None,
    }
}

fn const_scalar_f32(ctx: &Ctx, id: Word) -> Option<f32> {
    let inst = ctx
        .new_globals
        .iter()
        .chain(ctx.module.types_global_values.iter())
        .find(|i| i.result_id == Some(id))?;
    let ty = inst.result_type?;
    match inst.class.opcode {
        Op::ConstantNull => {
            if const_float_width(ctx, ty).is_some() {
                Some(0.0)
            } else {
                let elem = element_type(ctx, ty);
                const_float_width(ctx, elem).map(|_| 0.0)
            }
        }
        Op::Constant => {
            let bits = match inst.operands.first() {
                Some(Operand::LiteralBit32(b)) => *b,
                _ => return None,
            };
            match const_float_width(ctx, ty)? {
                32 => Some(f32::from_bits(bits)),
                16 => Some(crate::float16::f16_bits_to_f32(bits as u16)),
                _ => None,
            }
        }
        _ => None,
    }
}

fn uniform_const_f32(ctx: &Ctx, id: Word) -> Option<f32> {
    if let Some(v) = const_scalar_f32(ctx, id) {
        return Some(v);
    }
    let inst = ctx
        .new_globals
        .iter()
        .chain(ctx.module.types_global_values.iter())
        .find(|i| i.result_id == Some(id))?;
    if inst.class.opcode != Op::ConstantComposite || inst.operands.is_empty() {
        return None;
    }
    let mut first: Option<f32> = None;
    for op in &inst.operands {
        let Operand::IdRef(elem_id) = *op else {
            return None;
        };
        let v = const_scalar_f32(ctx, elem_id)?;
        match first {
            None => first = Some(if v == 0.0 { 0.0 } else { v }),
            Some(f) => {
                let norm = if v == 0.0 { 0.0 } else { v };
                if norm.to_bits() != f.to_bits() {
                    return None;
                }
            }
        }
    }
    first
}

fn pow_uint_mul_count(n: u32) -> u32 {
    (31 - n.leading_zeros()) + (n.count_ones() - 1)
}

fn emit_pow_uint(
    ctx: &mut Ctx,
    out: &mut Vec<Instruction>,
    float_ty: Word,
    basef: Word,
    n: u32,
    dst: Word,
) {
    let mut p = basef;
    let mut acc: Option<Word> = None;
    let mut rem = n;
    while rem > 0 {
        let take = (rem & 1) != 0;
        let next = rem >> 1;
        if take {
            acc = Some(match acc {
                None => p,
                Some(cur) => {
                    let id = if next == 0 { dst } else { ctx.module.fresh_id() };
                    out.push(Instruction::new(
                        Op::FMul,
                        Some(float_ty),
                        Some(id),
                        vec![Operand::IdRef(cur), Operand::IdRef(p)],
                    ));
                    id
                }
            });
        }
        if next > 0 {
            let sq = if next == 1 && acc.is_none() {
                dst
            } else {
                ctx.module.fresh_id()
            };
            out.push(Instruction::new(
                Op::FMul,
                Some(float_ty),
                Some(sq),
                vec![Operand::IdRef(p), Operand::IdRef(p)],
            ));
            p = sq;
        }
        rem = next;
    }
}

fn emit_guard_finite_negative(
    ctx: &mut Ctx,
    out: &mut Vec<Instruction>,
    float_ty: Word,
    bool_ty: Word,
    n: u32,
    basef: Word,
    mag: Word,
    val: Word,
    dst: Word,
) {
    let zero = splat_or_scalar(ctx, float_ty, 0.0, n);
    let infinity = splat_or_scalar(ctx, float_ty, f32::INFINITY, n);
    let not_a_number = splat_or_scalar(ctx, float_ty, f32::NAN, n);
    let base_is_negative = ctx.module.fresh_id();
    let base_is_finite = ctx.module.fresh_id();
    let out_of_domain = ctx.module.fresh_id();
    out.extend([
        Instruction::new(
            Op::FOrdLessThan,
            Some(bool_ty),
            Some(base_is_negative),
            vec![Operand::IdRef(basef), Operand::IdRef(zero)],
        ),
        Instruction::new(
            Op::FOrdNotEqual,
            Some(bool_ty),
            Some(base_is_finite),
            vec![Operand::IdRef(mag), Operand::IdRef(infinity)],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(out_of_domain),
            vec![Operand::IdRef(base_is_negative), Operand::IdRef(base_is_finite)],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(dst),
            vec![
                Operand::IdRef(out_of_domain),
                Operand::IdRef(not_a_number),
                Operand::IdRef(val),
            ],
        ),
    ]);
}

fn emit_guard_negative(
    ctx: &mut Ctx,
    out: &mut Vec<Instruction>,
    float_ty: Word,
    bool_ty: Word,
    n: u32,
    basef: Word,
    val: Word,
    dst: Word,
) {
    let zero = splat_or_scalar(ctx, float_ty, 0.0, n);
    let not_a_number = splat_or_scalar(ctx, float_ty, f32::NAN, n);
    let base_is_negative = ctx.module.fresh_id();
    out.extend([
        Instruction::new(
            Op::FOrdLessThan,
            Some(bool_ty),
            Some(base_is_negative),
            vec![Operand::IdRef(basef), Operand::IdRef(zero)],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(dst),
            vec![
                Operand::IdRef(base_is_negative),
                Operand::IdRef(not_a_number),
                Operand::IdRef(val),
            ],
        ),
    ]);
}

pub(in crate::passes) fn lower_metal_powr(
    ctx: &mut Ctx,
    name: &str,
    res: Word,
    rty: Word,
    base: Word,
    exponent: Word,
) -> Option<Vec<Instruction>> {
    let exp_val = uniform_const_f32(ctx, exponent)?;
    if !exp_val.is_finite() {
        return None;
    }
    let fast = name.starts_with("air.fast_") || name.starts_with("air.native_");
    let float_ty = float_equivalent(ctx, rty);
    let n = vector_len(ctx, float_ty);
    let is_small_pos = exp_val.fract() == 0.0
        && (2.0..=64.0).contains(&exp_val)
        && pow_uint_mul_count(exp_val as u32) <= 6;
    let is_small_neg = exp_val.fract() == 0.0
        && (-16.0..=-1.0).contains(&exp_val)
        && pow_uint_mul_count((-exp_val) as u32) <= 6;
    let is_half_int = matches!(exp_val, 0.5 | -0.5 | 1.5 | 2.5);
    if !(exp_val == 0.0 || exp_val == 1.0 || is_small_pos || is_small_neg || is_half_int) {
        return None;
    }
    if fast && exp_val == 0.0 {
        let one_rty = splat_or_scalar(ctx, rty, 1.0, n);
        return Some(vec![Instruction::new(
            Op::CopyObject,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(one_rty)],
        )]);
    }
    if fast && exp_val == 1.0 {
        return Some(vec![Instruction::new(
            Op::CopyObject,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(base)],
        )]);
    }
    let mut out = Vec::new();
    let basef = if float_ty == rty {
        base
    } else {
        let wide = ctx.module.fresh_id();
        out.push(Instruction::new(
            Op::FConvert,
            Some(float_ty),
            Some(wide),
            vec![Operand::IdRef(base)],
        ));
        wide
    };
    let guarded = if float_ty == rty {
        res
    } else {
        ctx.module.fresh_id()
    };
    let bool_ty = if n > 1 { ctx.ty_vec_bool(n) } else { ctx.ty_bool() };
    if exp_val == 0.0 {
        let zero = splat_or_scalar(ctx, float_ty, 0.0, n);
        let one = splat_or_scalar(ctx, float_ty, 1.0, n);
        let infinity = splat_or_scalar(ctx, float_ty, f32::INFINITY, n);
        let not_a_number = splat_or_scalar(ctx, float_ty, f32::NAN, n);
        let is_pos = ctx.module.fresh_id();
        let is_fin = ctx.module.fresh_id();
        let valid = ctx.module.fresh_id();
        out.extend([
            Instruction::new(
                Op::FOrdGreaterThan,
                Some(bool_ty),
                Some(is_pos),
                vec![Operand::IdRef(basef), Operand::IdRef(zero)],
            ),
            Instruction::new(
                Op::FOrdNotEqual,
                Some(bool_ty),
                Some(is_fin),
                vec![Operand::IdRef(basef), Operand::IdRef(infinity)],
            ),
            Instruction::new(
                Op::LogicalAnd,
                Some(bool_ty),
                Some(valid),
                vec![Operand::IdRef(is_pos), Operand::IdRef(is_fin)],
            ),
            Instruction::new(
                Op::Select,
                Some(float_ty),
                Some(guarded),
                vec![
                    Operand::IdRef(valid),
                    Operand::IdRef(one),
                    Operand::IdRef(not_a_number),
                ],
            ),
        ]);
    } else if exp_val == 1.0 {
        let ext = ctx.glsl();
        let mag = ctx.module.fresh_id();
        out.push(Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(mag),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                Operand::IdRef(basef),
            ],
        ));
        emit_guard_negative(ctx, &mut out, float_ty, bool_ty, n, basef, mag, guarded);
    } else if is_small_pos {
        let k = exp_val as u32;
        let val_dst = if fast { guarded } else { ctx.module.fresh_id() };
        let arg = if !fast && (k & 1) != 0 {
            let ext = ctx.glsl();
            let mag = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(mag),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                    Operand::IdRef(basef),
                ],
            ));
            mag
        } else {
            basef
        };
        emit_pow_uint(ctx, &mut out, float_ty, arg, k, val_dst);
        if !fast {
            emit_guard_negative(ctx, &mut out, float_ty, bool_ty, n, basef, val_dst, guarded);
        }
    } else if is_small_neg {
        let k = (-exp_val) as u32;
        let one = splat_or_scalar(ctx, float_ty, 1.0, n);
        let val_dst = if fast { guarded } else { ctx.module.fresh_id() };
        let arg = if !fast && (k & 1) != 0 {
            let ext = ctx.glsl();
            let mag = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(mag),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                    Operand::IdRef(basef),
                ],
            ));
            mag
        } else {
            basef
        };
        let denom = if k == 1 {
            arg
        } else {
            let tmp = ctx.module.fresh_id();
            emit_pow_uint(ctx, &mut out, float_ty, arg, k, tmp);
            tmp
        };
        out.push(Instruction::new(
            Op::FDiv,
            Some(float_ty),
            Some(val_dst),
            vec![Operand::IdRef(one), Operand::IdRef(denom)],
        ));
        if !fast {
            emit_guard_negative(ctx, &mut out, float_ty, bool_ty, n, basef, val_dst, guarded);
        }
    } else {
        let ext = ctx.glsl();
        let val_dst = if fast { guarded } else { ctx.module.fresh_id() };
        let arg = if fast {
            basef
        } else {
            let mag = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(mag),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                    Operand::IdRef(basef),
                ],
            ));
            mag
        };
        if exp_val == 0.5 || exp_val == -0.5 {
            let op = if exp_val == 0.5 {
                GLSLstd450::Sqrt
            } else {
                GLSLstd450::InverseSqrt
            };
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(val_dst),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(op as u32),
                    Operand::IdRef(arg),
                ],
            ));
        } else {
            let root = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(root),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(GLSLstd450::Sqrt as u32),
                    Operand::IdRef(arg),
                ],
            ));
            if exp_val == 1.5 {
                out.push(Instruction::new(
                    Op::FMul,
                    Some(float_ty),
                    Some(val_dst),
                    vec![Operand::IdRef(arg), Operand::IdRef(root)],
                ));
            } else {
                let mr = ctx.module.fresh_id();
                out.extend([
                    Instruction::new(
                        Op::FMul,
                        Some(float_ty),
                        Some(mr),
                        vec![Operand::IdRef(arg), Operand::IdRef(root)],
                    ),
                    Instruction::new(
                        Op::FMul,
                        Some(float_ty),
                        Some(val_dst),
                        vec![Operand::IdRef(mr), Operand::IdRef(arg)],
                    ),
                ]);
            }
        }
        if !fast {
            emit_guard_negative(ctx, &mut out, float_ty, bool_ty, n, basef, val_dst, guarded);
        }
    }
    if float_ty != rty {
        out.push(Instruction::new(
            Op::FConvert,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(guarded)],
        ));
    }
    Some(out)
}

pub(in crate::passes) fn lower_metal_pow(
    ctx: &mut Ctx,
    res: Word,
    rty: Word,
    base: Word,
    exponent: Word,
) -> Vec<Instruction> {
    let float_ty = float_equivalent(ctx, rty);
    let n = vector_len(ctx, float_ty);
    if let Some(exp_val) = uniform_const_f32(ctx, exponent) {
        if exp_val == 0.0 {
            let one_rty = splat_or_scalar(ctx, rty, 1.0, n);
            return vec![Instruction::new(
                Op::CopyObject,
                Some(rty),
                Some(res),
                vec![Operand::IdRef(one_rty)],
            )];
        }
        if exp_val == 1.0 {
            return vec![Instruction::new(
                Op::CopyObject,
                Some(rty),
                Some(res),
                vec![Operand::IdRef(base)],
            )];
        }
        if exp_val.is_finite() {
            let mut out = Vec::new();
            let basef = if float_ty == rty {
                base
            } else {
                let wide = ctx.module.fresh_id();
                out.push(Instruction::new(
                    Op::FConvert,
                    Some(float_ty),
                    Some(wide),
                    vec![Operand::IdRef(base)],
                ));
                wide
            };
            let guarded = if float_ty == rty {
                res
            } else {
                ctx.module.fresh_id()
            };
            if exp_val.fract() == 0.0 {
                if exp_val >= 2.0 && exp_val <= 64.0 {
                    let k = exp_val as u32;
                    if pow_uint_mul_count(k) <= 6 {
                        emit_pow_uint(ctx, &mut out, float_ty, basef, k, guarded);
                        if float_ty != rty {
                            out.push(Instruction::new(
                                Op::FConvert,
                                Some(rty),
                                Some(res),
                                vec![Operand::IdRef(guarded)],
                            ));
                        }
                        return out;
                    }
                }
                if exp_val <= -1.0 && exp_val >= -16.0 {
                    let k = (-exp_val) as u32;
                    if pow_uint_mul_count(k) <= 6 {
                        let one = splat_or_scalar(ctx, float_ty, 1.0, n);
                        let denom = if k == 1 {
                            basef
                        } else {
                            let tmp = ctx.module.fresh_id();
                            emit_pow_uint(ctx, &mut out, float_ty, basef, k, tmp);
                            tmp
                        };
                        out.push(Instruction::new(
                            Op::FDiv,
                            Some(float_ty),
                            Some(guarded),
                            vec![Operand::IdRef(one), Operand::IdRef(denom)],
                        ));
                        if float_ty != rty {
                            out.push(Instruction::new(
                                Op::FConvert,
                                Some(rty),
                                Some(res),
                                vec![Operand::IdRef(guarded)],
                            ));
                        }
                        return out;
                    }
                }
                let ext = ctx.glsl();
                let expf = splat_or_scalar(ctx, float_ty, exp_val, n);
                let mag = ctx.module.fresh_id();
                out.push(Instruction::new(
                    Op::ExtInst,
                    Some(float_ty),
                    Some(mag),
                    vec![
                        Operand::IdRef(ext),
                        Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                        Operand::IdRef(basef),
                    ],
                ));
                let is_odd = ((exp_val as f64) * 0.5).fract() != 0.0;
                if !is_odd {
                    out.push(Instruction::new(
                        Op::ExtInst,
                        Some(float_ty),
                        Some(guarded),
                        vec![
                            Operand::IdRef(ext),
                            Operand::LiteralExtInstInteger(GLSLstd450::Pow as u32),
                            Operand::IdRef(mag),
                            Operand::IdRef(expf),
                        ],
                    ));
                } else {
                    let bool_ty = if n > 1 { ctx.ty_vec_bool(n) } else { ctx.ty_bool() };
                    let int_scalar_ty = ctx.ty_sint();
                    let int_ty = if n > 1 { ctx.ty_vec_sint(n) } else { int_scalar_ty };
                    let zero_int_scalar = ctx.const_int_of(int_scalar_ty, 0);
                    let zero_int = if n > 1 {
                        splat(ctx, int_ty, zero_int_scalar, n)
                    } else {
                        zero_int_scalar
                    };
                    let magnitude = ctx.module.fresh_id();
                    let negated = ctx.module.fresh_id();
                    let base_bits = ctx.module.fresh_id();
                    let base_sign_bit = ctx.module.fresh_id();
                    out.extend([
                        Instruction::new(
                            Op::ExtInst,
                            Some(float_ty),
                            Some(magnitude),
                            vec![
                                Operand::IdRef(ext),
                                Operand::LiteralExtInstInteger(GLSLstd450::Pow as u32),
                                Operand::IdRef(mag),
                                Operand::IdRef(expf),
                            ],
                        ),
                        Instruction::new(
                            Op::FNegate,
                            Some(float_ty),
                            Some(negated),
                            vec![Operand::IdRef(magnitude)],
                        ),
                        Instruction::new(
                            Op::Bitcast,
                            Some(int_ty),
                            Some(base_bits),
                            vec![Operand::IdRef(basef)],
                        ),
                        Instruction::new(
                            Op::SLessThan,
                            Some(bool_ty),
                            Some(base_sign_bit),
                            vec![Operand::IdRef(base_bits), Operand::IdRef(zero_int)],
                        ),
                        Instruction::new(
                            Op::Select,
                            Some(float_ty),
                            Some(guarded),
                            vec![
                                Operand::IdRef(base_sign_bit),
                                Operand::IdRef(negated),
                                Operand::IdRef(magnitude),
                            ],
                        ),
                    ]);
                }
                if float_ty != rty {
                    out.push(Instruction::new(
                        Op::FConvert,
                        Some(rty),
                        Some(res),
                        vec![Operand::IdRef(guarded)],
                    ));
                }
                return out;
            }
            let ext = ctx.glsl();
            let bool_ty = if n > 1 { ctx.ty_vec_bool(n) } else { ctx.ty_bool() };
            let mag = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::ExtInst,
                Some(float_ty),
                Some(mag),
                vec![
                    Operand::IdRef(ext),
                    Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                    Operand::IdRef(basef),
                ],
            ));
            let val = ctx.module.fresh_id();
            if exp_val == 0.5 || exp_val == -0.5 {
                let op = if exp_val == 0.5 {
                    GLSLstd450::Sqrt
                } else {
                    GLSLstd450::InverseSqrt
                };
                out.push(Instruction::new(
                    Op::ExtInst,
                    Some(float_ty),
                    Some(val),
                    vec![
                        Operand::IdRef(ext),
                        Operand::LiteralExtInstInteger(op as u32),
                        Operand::IdRef(mag),
                    ],
                ));
            } else if exp_val == 1.5 || exp_val == 2.5 {
                let root = ctx.module.fresh_id();
                out.push(Instruction::new(
                    Op::ExtInst,
                    Some(float_ty),
                    Some(root),
                    vec![
                        Operand::IdRef(ext),
                        Operand::LiteralExtInstInteger(GLSLstd450::Sqrt as u32),
                        Operand::IdRef(mag),
                    ],
                ));
                if exp_val == 1.5 {
                    out.push(Instruction::new(
                        Op::FMul,
                        Some(float_ty),
                        Some(val),
                        vec![Operand::IdRef(mag), Operand::IdRef(root)],
                    ));
                } else {
                    let mr = ctx.module.fresh_id();
                    out.extend([
                        Instruction::new(
                            Op::FMul,
                            Some(float_ty),
                            Some(mr),
                            vec![Operand::IdRef(mag), Operand::IdRef(root)],
                        ),
                        Instruction::new(
                            Op::FMul,
                            Some(float_ty),
                            Some(val),
                            vec![Operand::IdRef(mr), Operand::IdRef(mag)],
                        ),
                    ]);
                }
            } else {
                let expf = splat_or_scalar(ctx, float_ty, exp_val, n);
                out.push(Instruction::new(
                    Op::ExtInst,
                    Some(float_ty),
                    Some(val),
                    vec![
                        Operand::IdRef(ext),
                        Operand::LiteralExtInstInteger(GLSLstd450::Pow as u32),
                        Operand::IdRef(mag),
                        Operand::IdRef(expf),
                    ],
                ));
            }
            emit_guard_finite_negative(ctx, &mut out, float_ty, bool_ty, n, basef, mag, val, guarded);
            if float_ty != rty {
                out.push(Instruction::new(
                    Op::FConvert,
                    Some(rty),
                    Some(res),
                    vec![Operand::IdRef(guarded)],
                ));
            }
            return out;
        }
    }
    let bool_ty = if n > 1 {
        ctx.ty_vec_bool(n)
    } else {
        ctx.ty_bool()
    };
    let ext = ctx.glsl();
    let zero = splat_or_scalar(ctx, float_ty, 0.0, n);
    let one = splat_or_scalar(ctx, float_ty, 1.0, n);
    let two = splat_or_scalar(ctx, float_ty, 2.0, n);
    let one_half = splat_or_scalar(ctx, float_ty, 0.5, n);
    let not_a_number = splat_or_scalar(ctx, float_ty, f32::NAN, n);
    let infinity = splat_or_scalar(ctx, float_ty, f32::INFINITY, n);
    let int_scalar_ty = ctx.ty_sint();
    let int_ty = if n > 1 {
        ctx.ty_vec_sint(n)
    } else {
        int_scalar_ty
    };
    let zero_int_scalar = ctx.const_int_of(int_scalar_ty, 0);
    let zero_int = if n > 1 {
        splat(ctx, int_ty, zero_int_scalar, n)
    } else {
        zero_int_scalar
    };
    let mut out = Vec::new();
    let widen = |ctx: &mut Ctx, out: &mut Vec<Instruction>, value: Word| {
        if float_ty == rty {
            return value;
        }
        let wide = ctx.module.fresh_id();
        out.push(Instruction::new(
            Op::FConvert,
            Some(float_ty),
            Some(wide),
            vec![Operand::IdRef(value)],
        ));
        wide
    };
    let basef = widen(ctx, &mut out, base);
    let exponentf = widen(ctx, &mut out, exponent);
    let magnitude_base = ctx.module.fresh_id();
    let magnitude = ctx.module.fresh_id();
    let base_is_unit = ctx.module.fresh_id();
    let exponent_magnitude = ctx.module.fresh_id();
    let exponent_is_finite = ctx.module.fresh_id();
    let exponent_is_not_finite = ctx.module.fresh_id();
    let answers_unit = ctx.module.fresh_id();
    let unit_or_signed = ctx.module.fresh_id();
    let integral_exponent = ctx.module.fresh_id();
    let is_integral = ctx.module.fresh_id();
    let halved = ctx.module.fresh_id();
    let halved_integral = ctx.module.fresh_id();
    let doubled = ctx.module.fresh_id();
    let is_odd = ctx.module.fresh_id();
    let odd_integer = ctx.module.fresh_id();
    let negated = ctx.module.fresh_id();
    let base_is_zero = ctx.module.fresh_id();
    let base_bits = ctx.module.fresh_id();
    let base_sign_bit = ctx.module.fresh_id();
    let base_is_negative_zero = ctx.module.fresh_id();
    let base_is_negative = ctx.module.fresh_id();
    let base_sign_is_negative = ctx.module.fresh_id();
    let apply_sign = ctx.module.fresh_id();
    let signed = ctx.module.fresh_id();
    let base_is_finite = ctx.module.fresh_id();
    let is_not_integral = ctx.module.fresh_id();
    let base_is_finite_negative = ctx.module.fresh_id();
    let out_of_domain = ctx.module.fresh_id();
    let powered = ctx.module.fresh_id();
    let exponent_is_zero = ctx.module.fresh_id();
    let guarded = if float_ty == rty {
        res
    } else {
        ctx.module.fresh_id()
    };
    out.extend([
        Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(magnitude_base),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                Operand::IdRef(basef),
            ],
        ),
        Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(magnitude),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::Pow as u32),
                Operand::IdRef(magnitude_base),
                Operand::IdRef(exponentf),
            ],
        ),
        Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(integral_exponent),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::Trunc as u32),
                Operand::IdRef(exponentf),
            ],
        ),
        Instruction::new(
            Op::FOrdEqual,
            Some(bool_ty),
            Some(is_integral),
            vec![Operand::IdRef(exponentf), Operand::IdRef(integral_exponent)],
        ),
        Instruction::new(
            Op::FMul,
            Some(float_ty),
            Some(halved),
            vec![Operand::IdRef(exponentf), Operand::IdRef(one_half)],
        ),
        Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(halved_integral),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::Trunc as u32),
                Operand::IdRef(halved),
            ],
        ),
        Instruction::new(
            Op::FMul,
            Some(float_ty),
            Some(doubled),
            vec![Operand::IdRef(halved_integral), Operand::IdRef(two)],
        ),
        Instruction::new(
            Op::FOrdNotEqual,
            Some(bool_ty),
            Some(is_odd),
            vec![Operand::IdRef(doubled), Operand::IdRef(exponentf)],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(odd_integer),
            vec![Operand::IdRef(is_integral), Operand::IdRef(is_odd)],
        ),
        Instruction::new(
            Op::FNegate,
            Some(float_ty),
            Some(negated),
            vec![Operand::IdRef(magnitude)],
        ),
        Instruction::new(
            Op::FOrdEqual,
            Some(bool_ty),
            Some(base_is_zero),
            vec![Operand::IdRef(magnitude_base), Operand::IdRef(zero)],
        ),
        Instruction::new(
            Op::Bitcast,
            Some(int_ty),
            Some(base_bits),
            vec![Operand::IdRef(basef)],
        ),
        Instruction::new(
            Op::SLessThan,
            Some(bool_ty),
            Some(base_sign_bit),
            vec![Operand::IdRef(base_bits), Operand::IdRef(zero_int)],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(base_is_negative_zero),
            vec![Operand::IdRef(base_is_zero), Operand::IdRef(base_sign_bit)],
        ),
        Instruction::new(
            Op::FOrdLessThan,
            Some(bool_ty),
            Some(base_is_negative),
            vec![Operand::IdRef(basef), Operand::IdRef(zero)],
        ),
        Instruction::new(
            Op::LogicalOr,
            Some(bool_ty),
            Some(base_sign_is_negative),
            vec![
                Operand::IdRef(base_is_negative),
                Operand::IdRef(base_is_negative_zero),
            ],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(apply_sign),
            vec![
                Operand::IdRef(base_sign_is_negative),
                Operand::IdRef(odd_integer),
            ],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(signed),
            vec![
                Operand::IdRef(apply_sign),
                Operand::IdRef(negated),
                Operand::IdRef(magnitude),
            ],
        ),
        Instruction::new(
            Op::FOrdEqual,
            Some(bool_ty),
            Some(base_is_unit),
            vec![Operand::IdRef(magnitude_base), Operand::IdRef(one)],
        ),
        Instruction::new(
            Op::ExtInst,
            Some(float_ty),
            Some(exponent_magnitude),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::FAbs as u32),
                Operand::IdRef(exponentf),
            ],
        ),
        Instruction::new(
            Op::FOrdLessThan,
            Some(bool_ty),
            Some(exponent_is_finite),
            vec![Operand::IdRef(exponent_magnitude), Operand::IdRef(infinity)],
        ),
        Instruction::new(
            Op::LogicalNot,
            Some(bool_ty),
            Some(exponent_is_not_finite),
            vec![Operand::IdRef(exponent_is_finite)],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(answers_unit),
            vec![
                Operand::IdRef(base_is_unit),
                Operand::IdRef(exponent_is_not_finite),
            ],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(unit_or_signed),
            vec![
                Operand::IdRef(answers_unit),
                Operand::IdRef(one),
                Operand::IdRef(signed),
            ],
        ),
        Instruction::new(
            Op::FOrdNotEqual,
            Some(bool_ty),
            Some(base_is_finite),
            vec![Operand::IdRef(magnitude_base), Operand::IdRef(infinity)],
        ),
        Instruction::new(
            Op::LogicalNot,
            Some(bool_ty),
            Some(is_not_integral),
            vec![Operand::IdRef(is_integral)],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(base_is_finite_negative),
            vec![
                Operand::IdRef(base_is_negative),
                Operand::IdRef(base_is_finite),
            ],
        ),
        Instruction::new(
            Op::LogicalAnd,
            Some(bool_ty),
            Some(out_of_domain),
            vec![
                Operand::IdRef(base_is_finite_negative),
                Operand::IdRef(is_not_integral),
            ],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(powered),
            vec![
                Operand::IdRef(out_of_domain),
                Operand::IdRef(not_a_number),
                Operand::IdRef(unit_or_signed),
            ],
        ),
        Instruction::new(
            Op::FOrdEqual,
            Some(bool_ty),
            Some(exponent_is_zero),
            vec![Operand::IdRef(exponentf), Operand::IdRef(zero)],
        ),
        Instruction::new(
            Op::Select,
            Some(float_ty),
            Some(guarded),
            vec![
                Operand::IdRef(exponent_is_zero),
                Operand::IdRef(one),
                Operand::IdRef(powered),
            ],
        ),
    ]);
    if float_ty != rty {
        out.push(Instruction::new(
            Op::FConvert,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(guarded)],
        ));
    }
    out
}

pub(in crate::passes) fn lower_fast_ldexp(
    ctx: &mut Ctx,
    name: &str,
    res: Word,
    rty: Word,
    args: &[Word],
) -> Result<Vec<Instruction>, String> {
    if !is_f32_scalar_or_vector(ctx, rty) {
        return Err(format!("{name} currently supports f32 scalar or vector results"));
    }
    let lanes = vector_type_shape(ctx, rty).map(|(_, lanes)| lanes);
    let mantissa_ty =
        value_result_type(ctx, args[0]).ok_or_else(|| format!("{name} mantissa has no type"))?;
    if mantissa_ty != rty {
        return Err(format!("{name} mantissa/result type mismatch"));
    }
    let exponent_ty =
        value_result_type(ctx, args[1]).ok_or_else(|| format!("{name} exponent has no type"))?;
    let mut out = Vec::new();
    // GLSL Ldexp wants the exponent shaped like the mantissa: a scalar i32 for a scalar, a
    // 32-bit integer vector of the same lane count for a vector (a scalar exponent is splatted).
    let exponent = match (lanes, int_vector_width(ctx, exponent_ty)) {
        (None, None) if is_int_scalar_width(ctx, exponent_ty, 32) => args[1],
        (Some(n), Some((lanes, 32))) if lanes == n => args[1],
        (Some(n), None) if is_int_scalar_width(ctx, exponent_ty, 32) => {
            let vector_ty = ctx.get_or_create(
                Op::TypeVector,
                None,
                vec![Operand::IdRef(exponent_ty), Operand::LiteralBit32(n)],
            );
            let splat = ctx.module.fresh_id();
            out.push(Instruction::new(
                Op::CompositeConstruct,
                Some(vector_ty),
                Some(splat),
                (0..n).map(|_| Operand::IdRef(args[1])).collect(),
            ));
            splat
        }
        _ => return Err(format!("{name} exponent is not a 32-bit integer shaped like the mantissa")),
    };
    let ext = ctx.glsl();
    out.push(Instruction::new(
        Op::ExtInst,
        Some(rty),
        Some(res),
        vec![
            Operand::IdRef(ext),
            Operand::LiteralExtInstInteger(GLSLstd450::Ldexp as u32),
            Operand::IdRef(args[0]),
            Operand::IdRef(exponent),
        ],
    ));
    Ok(out)
}

pub(in crate::passes) fn float_equivalent(ctx: &mut Ctx, ty: Word) -> Word {
    if let Some(def) = type_def_of(ctx, ty) {
        match def.class.opcode {
            Op::TypeFloat => {
                if def.operands.first() == Some(&Operand::LiteralBit32(16)) {
                    return ctx.ty_float();
                }
                return ty;
            }
            Op::TypeVector => {
                if let (Some(Operand::IdRef(elem)), Some(Operand::LiteralBit32(n))) =
                    (def.operands.first(), def.operands.get(1))
                {
                    let n = *n;
                    if is_half_scalar(ctx, *elem) {
                        return ctx.ty_vecf(n);
                    }
                }
                return ty;
            }
            _ => {}
        }
    }
    ty
}

pub(in crate::passes) fn lower_fast_tanh(
    ctx: &mut Ctx,
    res: Word,
    rty: Word,
    x: Word,
) -> Result<Vec<Instruction>, String> {
    let elem = element_type(ctx, rty);
    let (scale_scalar, one_scalar) = if is_half_scalar(ctx, elem) {
        (ctx.const_half(2.885_39), ctx.const_half(1.0))
    } else {
        (ctx.const_float(2.885_39), ctx.const_float(1.0))
    };
    let (scale, one) = clamp_edges(ctx, rty, scale_scalar, one_scalar);
    let ext = ctx.glsl();
    let scaled = ctx.module.fresh_id();
    let t = ctx.module.fresh_id();
    let num = ctx.module.fresh_id();
    let den = ctx.module.fresh_id();
    Ok(vec![
        Instruction::new(
            Op::FMul,
            Some(rty),
            Some(scaled),
            vec![Operand::IdRef(x), Operand::IdRef(scale)],
        ),
        Instruction::new(
            Op::ExtInst,
            Some(rty),
            Some(t),
            vec![
                Operand::IdRef(ext),
                Operand::LiteralExtInstInteger(GLSLstd450::Exp2 as u32),
                Operand::IdRef(scaled),
            ],
        ),
        Instruction::new(
            Op::FSub,
            Some(rty),
            Some(num),
            vec![Operand::IdRef(t), Operand::IdRef(one)],
        ),
        Instruction::new(
            Op::FAdd,
            Some(rty),
            Some(den),
            vec![Operand::IdRef(t), Operand::IdRef(one)],
        ),
        Instruction::new(
            Op::FDiv,
            Some(rty),
            Some(res),
            vec![Operand::IdRef(num), Operand::IdRef(den)],
        ),
    ])
}

pub(in crate::passes) fn scalar_zero_one(ctx: &mut Ctx, rty: Word) -> (Word, Word) {
    let elem = element_type(ctx, rty);
    if is_half_scalar(ctx, elem) {
        (ctx.const_half(0.0), ctx.const_half(1.0))
    } else {
        (ctx.const_float(0.0), ctx.const_float(1.0))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn powr(a: f32, y: f32) -> f32 {
        if y == 0.0 && (a == 0.0 || a.is_infinite() || a.is_nan()) {
            return f32::NAN;
        }
        if a == 1.0 && !y.is_finite() {
            return f32::NAN;
        }
        a.powf(y)
    }

    fn emitted_pow(x: f32, y: f32) -> f32 {
        let magnitude_base = x.abs();
        let magnitude = powr(magnitude_base, y);
        let is_integral = y == y.trunc();
        let is_odd = (y * 0.5).trunc() * 2.0 != y;
        let base_is_negative = x < 0.0;
        let sign_is_negative =
            base_is_negative || (magnitude_base == 0.0 && (x.to_bits() as i32) < 0);
        let signed = if sign_is_negative && is_integral && is_odd {
            -magnitude
        } else {
            magnitude
        };
        let unit_or_signed = if magnitude_base == 1.0 && !y.is_finite() {
            1.0
        } else {
            signed
        };
        if y == 0.0 {
            1.0
        } else if base_is_negative && magnitude_base != f32::INFINITY && !is_integral {
            f32::NAN
        } else {
            unit_or_signed
        }
    }

    #[test]
    fn emitted_pow_reproduces_metal_on_every_edge() {
        const NAN: f32 = f32::NAN;
        const INF: f32 = f32::INFINITY;
        let measured: &[(f32, f32, f32)] = &[
            (0.0, 3.0, 0.0),
            (0.0, -3.0, INF),
            (0.0, 2.0, 0.0),
            (0.0, -2.0, INF),
            (0.0, 0.5, 0.0),
            (0.0, 2.6, 0.0),
            (0.0, 0.0, 1.0),
            (0.0, -0.0, 1.0),
            (0.0, INF, 0.0),
            (0.0, -INF, INF),
            (0.0, NAN, NAN),
            (0.0, 1.0, 0.0),
            (-0.0, 3.0, -0.0),
            (-0.0, -3.0, -INF),
            (-0.0, 2.0, 0.0),
            (-0.0, -2.0, INF),
            (-0.0, 0.5, 0.0),
            (-0.0, 2.6, 0.0),
            (-0.0, 0.0, 1.0),
            (-0.0, -0.0, 1.0),
            (-0.0, INF, 0.0),
            (-0.0, -INF, INF),
            (-0.0, NAN, NAN),
            (-0.0, 1.0, -0.0),
            (-2.0, 3.0, -8.0),
            (-2.0, -3.0, -0.125),
            (-2.0, 2.0, 4.0),
            (-2.0, -2.0, 0.25),
            (-2.0, 0.5, NAN),
            (-2.0, 2.6, NAN),
            (-2.0, 0.0, 1.0),
            (-2.0, -0.0, 1.0),
            (-2.0, INF, INF),
            (-2.0, -INF, 0.0),
            (-2.0, NAN, NAN),
            (-2.0, 1.0, -2.0),
            (-1.0, 3.0, -1.0),
            (-1.0, -3.0, -1.0),
            (-1.0, 2.0, 1.0),
            (-1.0, -2.0, 1.0),
            (-1.0, 0.5, NAN),
            (-1.0, 2.6, NAN),
            (-1.0, 0.0, 1.0),
            (-1.0, -0.0, 1.0),
            (-1.0, INF, 1.0),
            (-1.0, -INF, 1.0),
            (-1.0, NAN, NAN),
            (-1.0, 1.0, -1.0),
            (-INF, 3.0, -INF),
            (-INF, -3.0, -0.0),
            (-INF, 2.0, INF),
            (-INF, -2.0, 0.0),
            (-INF, 0.5, INF),
            (-INF, 2.6, INF),
            (-INF, 0.0, 1.0),
            (-INF, -0.0, 1.0),
            (-INF, INF, INF),
            (-INF, -INF, 0.0),
            (-INF, NAN, NAN),
            (-INF, 1.0, -INF),
            (INF, 3.0, INF),
            (INF, -3.0, 0.0),
            (INF, 2.0, INF),
            (INF, -2.0, 0.0),
            (INF, 0.5, INF),
            (INF, 2.6, INF),
            (INF, 0.0, 1.0),
            (INF, -0.0, 1.0),
            (INF, INF, INF),
            (INF, -INF, 0.0),
            (INF, NAN, NAN),
            (INF, 1.0, INF),
            (2.0, 3.0, 8.0),
            (2.0, -3.0, 0.125),
            (2.0, 2.0, 4.0),
            (2.0, -2.0, 0.25),
            (2.0, 4.0, 16.0),
            (2.0, -1.0, 0.5),
            (2.0, 0.0, 1.0),
            (2.0, -0.0, 1.0),
            (2.0, INF, INF),
            (2.0, -INF, 0.0),
            (2.0, NAN, NAN),
            (2.0, 1.0, 2.0),
        ];
        assert_eq!(measured.len(), 7 * 12);
        for &(x, y, expected) in measured {
            let got = emitted_pow(x, y);
            if expected.is_nan() {
                assert!(got.is_nan(), "pow({x}, {y}) = {got}, expected NaN");
            } else {
                assert_eq!(got.to_bits(), expected.to_bits(), "pow({x}, {y})");
            }
        }
    }

    #[test]
    fn the_two_powr_guards_are_what_separate_pow_from_powr() {
        assert!(powr(f32::INFINITY, 0.0).is_nan());
        assert!(powr(0.0, 0.0).is_nan());
        assert!(powr(1.0, f32::INFINITY).is_nan());
        assert_eq!(emitted_pow(f32::INFINITY, 0.0).to_bits(), 1.0f32.to_bits());
        assert_eq!(emitted_pow(0.0, 0.0).to_bits(), 1.0f32.to_bits());
        assert_eq!(emitted_pow(1.0, f32::INFINITY).to_bits(), 1.0f32.to_bits());
    }

    #[test]
    fn the_unit_base_override_cannot_fire_at_a_finite_exponent() {
        for &y in &[0.416_666_66f32, 2.4, 1.0, -3.0, 1e30, f32::MIN_POSITIVE] {
            assert!(y.is_finite());
            for &x in &[1.0f32, -1.0, 0.0, 2.0, f32::INFINITY] {
                let answers_unit = x.abs() == 1.0 && !y.is_finite();
                assert!(!answers_unit, "pow({x}, {y})");
            }
        }
    }

    fn extinst_ops(insns: &[Instruction]) -> Vec<u32> {
        insns
            .iter()
            .filter(|i| i.class.opcode == Op::ExtInst)
            .filter_map(|i| match i.operands.get(1) {
                Some(Operand::LiteralExtInstInteger(op)) => Some(*op),
                _ => None,
            })
            .collect()
    }

    #[test]
    fn const_pow_zero_and_one_emit_copy_object() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let base = ctx.module.fresh_id();
        for exp_val in [0.0f32, -0.0f32] {
            let exp = ctx.const_float(exp_val);
            let res = ctx.module.fresh_id();
            let out = lower_metal_pow(&mut ctx, res, f32_ty, base, exp);
            assert_eq!(out.len(), 1);
            assert_eq!(out[0].class.opcode, Op::CopyObject);
            assert_eq!(out[0].result_id, Some(res));
            let Operand::IdRef(src) = out[0].operands[0] else {
                panic!("expected IdRef");
            };
            assert_eq!(const_scalar_f32(&ctx, src), Some(1.0));
        }
        let null_exp = ctx.module.fresh_id();
        ctx.module.types_global_values.push(Instruction::new(
            Op::ConstantNull,
            Some(f32_ty),
            Some(null_exp),
            vec![],
        ));
        let res_null = ctx.module.fresh_id();
        let out_null = lower_metal_pow(&mut ctx, res_null, f32_ty, base, null_exp);
        assert_eq!(out_null.len(), 1);
        assert_eq!(out_null[0].class.opcode, Op::CopyObject);

        let exp_one = ctx.const_float(1.0);
        let res_one = ctx.module.fresh_id();
        let out_one = lower_metal_pow(&mut ctx, res_one, f32_ty, base, exp_one);
        assert_eq!(out_one.len(), 1);
        assert_eq!(out_one[0].class.opcode, Op::CopyObject);
        assert_eq!(out_one[0].operands, vec![Operand::IdRef(base)]);
    }

    #[test]
    fn const_pow_small_integers_use_fmul_and_fdiv() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let base = ctx.module.fresh_id();
        for (exp_val, expected_muls) in [
            (2.0f32, 1usize),
            (3.0, 2),
            (5.0, 3),
            (16.0, 4),
            (32.0, 5),
            (64.0, 6),
        ] {
            let exp = ctx.const_float(exp_val);
            let res = ctx.module.fresh_id();
            let out = lower_metal_pow(&mut ctx, res, f32_ty, base, exp);
            assert_eq!(out.len(), expected_muls, "pow(x, {exp_val})");
            assert!(out.iter().all(|i| i.class.opcode == Op::FMul));
            assert_eq!(out.last().and_then(|i| i.result_id), Some(res));
        }
        for (exp_val, expected_muls) in [(-1.0f32, 0usize), (-2.0, 1), (-3.0, 2), (-4.0, 2)] {
            let exp = ctx.const_float(exp_val);
            let res = ctx.module.fresh_id();
            let out = lower_metal_pow(&mut ctx, res, f32_ty, base, exp);
            assert_eq!(out.len(), expected_muls + 1, "pow(x, {exp_val})");
            assert_eq!(
                out.iter().filter(|i| i.class.opcode == Op::FMul).count(),
                expected_muls
            );
            assert_eq!(out.last().map(|i| i.class.opcode), Some(Op::FDiv));
            assert_eq!(out.last().and_then(|i| i.result_id), Some(res));
            assert!(extinst_ops(&out).is_empty());
        }
    }

    #[test]
    fn const_pow_half_integers_use_sqrt_and_inversesqrt() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let base = ctx.module.fresh_id();
        for (exp_val, want_op, want_muls) in [
            (0.5f32, GLSLstd450::Sqrt as u32, 0usize),
            (-0.5, GLSLstd450::InverseSqrt as u32, 0),
            (1.5, GLSLstd450::Sqrt as u32, 1),
            (2.5, GLSLstd450::Sqrt as u32, 2),
        ] {
            let exp = ctx.const_float(exp_val);
            let res = ctx.module.fresh_id();
            let out = lower_metal_pow(&mut ctx, res, f32_ty, base, exp);
            let ops = extinst_ops(&out);
            assert_eq!(ops, vec![GLSLstd450::FAbs as u32, want_op], "pow(x, {exp_val})");
            assert_eq!(
                out.iter().filter(|i| i.class.opcode == Op::FMul).count(),
                want_muls
            );
            assert_eq!(out.last().map(|i| i.class.opcode), Some(Op::Select));
            assert_eq!(out.last().and_then(|i| i.result_id), Some(res));
        }
    }

    #[test]
    fn const_pow_large_integers_and_fractions_skip_trunc_and_rem() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let base = ctx.module.fresh_id();

        let exp_even = ctx.const_float(100.0);
        let res_even = ctx.module.fresh_id();
        let out_even = lower_metal_pow(&mut ctx, res_even, f32_ty, base, exp_even);
        assert_eq!(
            extinst_ops(&out_even),
            vec![GLSLstd450::FAbs as u32, GLSLstd450::Pow as u32]
        );
        assert!(!out_even.iter().any(|i| i.class.opcode == Op::Select));

        let exp_odd = ctx.const_float(101.0);
        let res_odd = ctx.module.fresh_id();
        let out_odd = lower_metal_pow(&mut ctx, res_odd, f32_ty, base, exp_odd);
        assert_eq!(
            extinst_ops(&out_odd),
            vec![GLSLstd450::FAbs as u32, GLSLstd450::Pow as u32]
        );
        assert!(out_odd.iter().any(|i| i.class.opcode == Op::SLessThan));
        assert_eq!(out_odd.last().map(|i| i.class.opcode), Some(Op::Select));

        let exp_gamma = ctx.const_float(2.2);
        let res_gamma = ctx.module.fresh_id();
        let out_gamma = lower_metal_pow(&mut ctx, res_gamma, f32_ty, base, exp_gamma);
        assert_eq!(
            extinst_ops(&out_gamma),
            vec![GLSLstd450::FAbs as u32, GLSLstd450::Pow as u32]
        );
        assert!(!out_gamma.iter().any(|i| i.class.opcode == Op::FRem));
        assert_eq!(out_gamma.last().map(|i| i.class.opcode), Some(Op::Select));
    }

    #[test]
    fn const_pow_vectors_half_and_fallbacks_work() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let v3_ty = ctx.ty_vecf(3);
        let base_v3 = ctx.module.fresh_id();
        let two = ctx.const_float(2.0);
        let three = ctx.const_float(3.0);
        let uniform_v3 = ctx.const_composite(v3_ty, vec![two, two, two]);
        let res_u = ctx.module.fresh_id();
        let out_u = lower_metal_pow(&mut ctx, res_u, v3_ty, base_v3, uniform_v3);
        assert_eq!(out_u.len(), 1);
        assert_eq!(out_u[0].class.opcode, Op::FMul);

        let mixed_v3 = ctx.const_composite(v3_ty, vec![two, three, two]);
        let res_m = ctx.module.fresh_id();
        let out_m = lower_metal_pow(&mut ctx, res_m, v3_ty, base_v3, mixed_v3);
        assert!(extinst_ops(&out_m).contains(&(GLSLstd450::Trunc as u32)));

        let base_s = ctx.module.fresh_id();
        for non_finite in [f32::INFINITY, f32::NEG_INFINITY, f32::NAN] {
            let exp_nf = ctx.const_float(non_finite);
            let res_nf = ctx.module.fresh_id();
            let out_nf = lower_metal_pow(&mut ctx, res_nf, f32_ty, base_s, exp_nf);
            assert!(
                extinst_ops(&out_nf).contains(&(GLSLstd450::Trunc as u32)),
                "non-finite {non_finite} must use general path"
            );
        }

        let f16_ty = ctx.ty_half();
        let base_h = ctx.module.fresh_id();
        let exp_h = ctx.const_half(3.0);
        let res_h = ctx.module.fresh_id();
        let out_h = lower_metal_pow(&mut ctx, res_h, f16_ty, base_h, exp_h);
        assert_eq!(out_h.len(), 4);
        assert_eq!(out_h[0].class.opcode, Op::FConvert);
        assert_eq!(out_h[1].class.opcode, Op::FMul);
        assert_eq!(out_h[2].class.opcode, Op::FMul);
        assert_eq!(out_h[3].class.opcode, Op::FConvert);
        assert_eq!(out_h[3].result_id, Some(res_h));
    }

    #[test]
    fn const_powr_fast_and_precise_specialize_cleanly() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let base = ctx.module.fresh_id();

        let exp16 = ctx.const_float(16.0);
        let r_fast16 = ctx.module.fresh_id();
        let out_fast16 = lower_metal_powr(&mut ctx, "air.fast_powr.f32", r_fast16, f32_ty, base, exp16)
            .expect("fast_powr 16");
        assert_eq!(out_fast16.len(), 4);
        assert!(out_fast16.iter().all(|i| i.class.opcode == Op::FMul));

        let r_nat16 = ctx.module.fresh_id();
        let out_nat16 = lower_metal_powr(&mut ctx, "air.native_powr.f32", r_nat16, f32_ty, base, exp16)
            .expect("native_powr 16");
        assert_eq!(out_nat16.len(), 4);

        let r_prec16 = ctx.module.fresh_id();
        let out_prec16 = lower_metal_powr(&mut ctx, "air.powr.f32", r_prec16, f32_ty, base, exp16)
            .expect("powr 16");
        assert_eq!(out_prec16.iter().filter(|i| i.class.opcode == Op::FMul).count(), 4);
        assert_eq!(out_prec16.last().map(|i| i.class.opcode), Some(Op::Select));
        assert!(extinst_ops(&out_prec16).is_empty());

        let exp_m8 = ctx.const_float(-8.0);
        let r_m8 = ctx.module.fresh_id();
        let out_m8 = lower_metal_pow(&mut ctx, r_m8, f32_ty, base, exp_m8);
        assert_eq!(out_m8.iter().filter(|i| i.class.opcode == Op::FMul).count(), 3);
        assert_eq!(out_m8.last().map(|i| i.class.opcode), Some(Op::FDiv));

        let exp_m05 = ctx.const_float(-0.5);
        let r_fm05 = ctx.module.fresh_id();
        let out_fm05 = lower_metal_powr(&mut ctx, "air.fast_powr.f32", r_fm05, f32_ty, base, exp_m05)
            .expect("fast_powr -0.5");
        assert_eq!(out_fm05.len(), 1);
        assert_eq!(extinst_ops(&out_fm05), vec![GLSLstd450::InverseSqrt as u32]);

        let r_pm05 = ctx.module.fresh_id();
        let out_pm05 = lower_metal_powr(&mut ctx, "air.powr.f32", r_pm05, f32_ty, base, exp_m05)
            .expect("powr -0.5");
        assert_eq!(
            extinst_ops(&out_pm05),
            vec![GLSLstd450::FAbs as u32, GLSLstd450::InverseSqrt as u32]
        );
        assert_eq!(out_pm05.last().map(|i| i.class.opcode), Some(Op::Select));

        let exp0 = ctx.const_float(0.0);
        let r_p0 = ctx.module.fresh_id();
        let out_p0 = lower_metal_powr(&mut ctx, "air.powr.f32", r_p0, f32_ty, base, exp0)
            .expect("powr 0.0");
        assert!(out_p0.iter().any(|i| i.class.opcode == Op::FOrdGreaterThan));
        assert_eq!(out_p0.last().map(|i| i.class.opcode), Some(Op::Select));

        let exp_gamma = ctx.const_float(2.2);
        let r_g = ctx.module.fresh_id();
        assert!(lower_metal_powr(&mut ctx, "air.powr.f32", r_g, f32_ty, base, exp_gamma).is_none());

        let f16_ty = ctx.ty_half();
        let base_h = ctx.module.fresh_id();
        let exp_h2 = ctx.const_half(2.0);
        let res_h2 = ctx.module.fresh_id();
        let out_h2 = lower_metal_powr(&mut ctx, "air.fast_powr.f16", res_h2, f16_ty, base_h, exp_h2)
            .expect("fast_powr f16 2.0");
        assert_eq!(out_h2.len(), 3);
        assert_eq!(out_h2[0].class.opcode, Op::FConvert);
        assert_eq!(out_h2[1].class.opcode, Op::FMul);
        assert_eq!(out_h2[2].class.opcode, Op::FConvert);
    }

    #[test]
    fn native_float_math_routes_via_is_air_math() {
        let mut ctx = Ctx::new(Module::new());
        let f32_ty = ctx.ty_float();
        let x = ctx.module.fresh_id();
        let y = ctx.module.fresh_id();
        for name in [
            "air.native_exp10.f32",
            "air.native_log10.f32",
            "air.native_cospi.f32",
            "air.native_sinpi.f32",
            "air.native_tanpi.f32",
        ] {
            let res = ctx.module.fresh_id();
            let out = lower_float_math(&mut ctx, name, res, f32_ty, &[x]).expect(name);
            assert!(!out.is_empty(), "{name}");
        }
        let res_fmod = ctx.module.fresh_id();
        assert!(lower_float_math(&mut ctx, "air.native_fmod.f32", res_fmod, f32_ty, &[x, y]).is_ok());
        let res_sc = ctx.module.fresh_id();
        assert!(lower_float_math(&mut ctx, "air.native_sincos.f32", res_sc, f32_ty, &[x, y]).is_ok());
    }
}
