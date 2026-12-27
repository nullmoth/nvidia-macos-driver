//! Unroll constant-bound single-byte pointer-induction fill loops.
//!
//! Rust/wgpu and Clang lower struct padding initializers to a post-test byte loop:
//!
//! ```text
//! entry:
//!   %arrayinit.begin = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 3, i64 0
//!   %arrayinit.end   = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 3, i64 4
//!   br label %arrayinit.body
//! arrayinit.body:
//!   %arrayinit.cur  = phi ptr [ %arrayinit.begin, %entry ], [ %arrayinit.next, %arrayinit.body ]
//!   store i8 0, ptr %arrayinit.cur, align 1, !tbaa !29
//!   %arrayinit.next = getelementptr inbounds i8, ptr %arrayinit.cur, i64 1
//!   %arrayinit.done = icmp eq ptr %arrayinit.next, %arrayinit.end
//!   br i1 %arrayinit.done, label %arrayinit.end7, label %arrayinit.body
//! ```
//!
//! Logical SPIR-V cannot represent either a `Function`-storage pointer phi or an
//! `icmp` between two non-null pointers, so the native emitter refuses the shader
//! (`native emitter: pointer icmp is only supported against null`).
//!
//! When the loop writes a constant `i8` value, steps by `+1` byte, and both bounds
//! are constant-index GEPs sharing the exact same source type, base pointer, and
//! prefix indices, the loop body is replaced with straight-line `store i8`
//! instructions and an unconditional branch to the exit block. The block label and
//! all incoming/outgoing CFG edges stay intact, so predecessor branches and exit
//! phis need no rewriting.
//!
//! Anything outside this exact shape (non-constant bounds, non-unit or negative
//! stride, non-constant fill value, volatile/atomic stores, differing GEP bases or
//! prefixes, external uses of loop values, or loops exceeding `MAX_UNROLL_BYTES`)
//! is left untouched.

use std::borrow::Cow;
use std::collections::HashMap;

const MAX_UNROLL_BYTES: i128 = 256;

struct GepParts {
    inbounds: bool,
    src_ty: String,
    ptr_ty: String,
    base: String,
    prefix: String,
    last_idx_ty: String,
    last_idx: i128,
}

struct LoopMatch {
    body_end: usize,
    ptr_ty: String,
    fill_val: String,
    align_and_meta: String,
    exit_label: String,
    begin_name: String,
    inbounds: bool,
    src_ty: String,
    base: String,
    prefix: String,
    last_idx_ty: String,
    start_idx: i128,
    end_idx: i128,
}

pub(crate) fn lower_pointer_byte_fill_loops(ll: &str) -> Cow<'_, str> {
    match rewrite(ll) {
        Some(out) => Cow::Owned(out),
        None => Cow::Borrowed(ll),
    }
}

pub(crate) fn lower_pointer_byte_fill_loops_owned(ll: String) -> String {
    match rewrite(&ll) {
        Some(out) => out,
        None => ll,
    }
}

fn block_label(line: &str) -> Option<&str> {
    let body = line.split(';').next()?.trim();
    let name = body.strip_suffix(':')?;
    if name.is_empty() || name.contains(char::is_whitespace) || name.contains('=') {
        return None;
    }
    Some(name)
}

fn function_spans(lines: &[&str]) -> Vec<(usize, usize)> {
    let mut spans = Vec::new();
    let mut start: Option<usize> = None;
    for (i, raw) in lines.iter().enumerate() {
        let trimmed = raw.trim();
        if trimmed.starts_with("define ") {
            start = Some(i);
        } else if trimmed == "}" {
            if let Some(s) = start.take() {
                spans.push((s, i));
            }
        }
    }
    spans
}

fn split_top_level_commas(s: &str) -> Vec<&str> {
    let mut parts = Vec::new();
    let mut depth = 0usize;
    let mut start = 0usize;
    for (idx, ch) in s.char_indices() {
        match ch {
            '(' | '{' | '[' | '<' => depth += 1,
            ')' | '}' | ']' | '>' => depth = depth.saturating_sub(1),
            ',' if depth == 0 => {
                parts.push(s[start..idx].trim());
                start = idx + 1;
            }
            _ => {}
        }
    }
    let tail = s[start..].trim();
    if !tail.is_empty() {
        parts.push(tail);
    }
    parts
}

fn split_type_and_value(operand: &str) -> Option<(&str, &str)> {
    let s = operand.trim();
    let idx = s.rfind(' ')?;
    let ty = s[..idx].trim();
    let val = s[idx + 1..].trim();
    if ty.is_empty() || val.is_empty() {
        return None;
    }
    Some((ty, val))
}

fn is_ident_char(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'$' | b'-')
}

fn value_use_count(lines: &[&str], name: &str) -> usize {
    let bytes = name.as_bytes();
    let mut count = 0usize;
    for line in lines {
        let code = line.split(';').next().unwrap_or(line);
        let hay = code.as_bytes();
        let mut pos = 0usize;
        while let Some(rel) = code[pos..].find(name) {
            let at = pos + rel;
            let after = at + bytes.len();
            let boundary_ok = after == hay.len() || !is_ident_char(hay[after]);
            let before_ok = at == 0 || !is_ident_char(hay[at - 1]);
            if before_ok && boundary_ok {
                count += 1;
            }
            pos = after;
        }
    }
    count
}

fn parse_assignment(line: &str) -> Option<(&str, &str)> {
    let code = line.split(';').next()?.trim();
    let (lhs, rhs) = code.split_once(" = ")?;
    let lhs = lhs.trim();
    if !lhs.starts_with('%') {
        return None;
    }
    Some((lhs, rhs.trim()))
}

fn parse_gep(rhs: &str) -> Option<GepParts> {
    let mut rest = rhs.strip_prefix("getelementptr")?.trim();
    let inbounds = if let Some(after) = rest.strip_prefix("inbounds ") {
        rest = after.trim();
        true
    } else {
        false
    };
    let parts = split_top_level_commas(rest);
    if parts.len() < 3 {
        return None;
    }
    let src_ty = parts[0].to_string();
    let (ptr_ty, base) = split_type_and_value(parts[1])?;
    if !ptr_ty.starts_with("ptr") {
        return None;
    }
    let (last_idx_ty, last_idx_str) = split_type_and_value(parts[parts.len() - 1])?;
    if !last_idx_ty.starts_with('i') || last_idx_ty[1..].parse::<u32>().is_err() {
        return None;
    }
    let last_idx = last_idx_str.parse::<i128>().ok()?;
    let prefix = if parts.len() > 3 {
        parts[2..parts.len() - 1].join(", ")
    } else {
        String::new()
    };
    Some(GepParts {
        inbounds,
        src_ty,
        ptr_ty: ptr_ty.to_string(),
        base: base.to_string(),
        prefix,
        last_idx_ty: last_idx_ty.to_string(),
        last_idx,
    })
}

fn parse_phi_two_arms<'a>(rhs: &'a str) -> Option<(&'a str, (&'a str, &'a str), (&'a str, &'a str))> {
    let rest = rhs.strip_prefix("phi ")?.trim();
    let bracket = rest.find('[')?;
    let ty = rest[..bracket].trim();
    if !ty.starts_with("ptr") {
        return None;
    }
    let arm_strs: Vec<&str> = split_top_level_commas(&rest[bracket..]);
    if arm_strs.len() != 2 {
        return None;
    }
    let arm0 = parse_phi_arm(arm_strs[0])?;
    let arm1 = parse_phi_arm(arm_strs[1])?;
    Some((ty, arm0, arm1))
}

fn parse_phi_arm(arm: &str) -> Option<(&str, &str)> {
    let inner = arm.trim().strip_prefix('[')?.strip_suffix(']')?.trim();
    let (val, lbl) = inner.split_once(',')?;
    let val = val.trim();
    let lbl = lbl.trim().strip_prefix('%')?;
    if val.is_empty() || lbl.is_empty() {
        return None;
    }
    Some((val, lbl))
}

fn parse_byte_store(line: &str, ptr_ty: &str, cur: &str) -> Option<(String, String)> {
    let code = line.split(';').next()?.trim();
    let rest = code.strip_prefix("store ")?;
    if rest.starts_with("volatile ") || rest.starts_with("atomic ") {
        return None;
    }
    let parts = split_top_level_commas(rest);
    if parts.len() < 2 {
        return None;
    }
    let (val_ty, val) = split_type_and_value(parts[0])?;
    if val_ty != "i8" || val.parse::<i128>().is_err() {
        return None;
    }
    let (dst_ty, dst) = split_type_and_value(parts[1])?;
    if dst_ty != ptr_ty || dst != cur {
        return None;
    }
    let tail = if parts.len() > 2 {
        parts[2..].join(", ")
    } else {
        String::new()
    };
    Some((val.to_string(), tail))
}

fn parse_unit_byte_step(rhs: &str, ptr_ty: &str, cur: &str) -> bool {
    let Some(mut rest) = rhs.strip_prefix("getelementptr") else {
        return false;
    };
    rest = rest.trim();
    if let Some(after) = rest.strip_prefix("inbounds ") {
        rest = after.trim();
    }
    let parts = split_top_level_commas(rest);
    if parts.len() != 3 || parts[0] != "i8" {
        return false;
    }
    let Some((base_ty, base)) = split_type_and_value(parts[1]) else {
        return false;
    };
    if base_ty != ptr_ty || base != cur {
        return false;
    }
    let Some((step_ty, step_val)) = split_type_and_value(parts[2]) else {
        return false;
    };
    step_ty.starts_with('i')
        && step_ty[1..].parse::<u32>().is_ok()
        && step_val.parse::<i128>().ok() == Some(1)
}

fn parse_ptr_icmp<'a>(rhs: &'a str, ptr_ty: &str, next: &str) -> Option<(&'a str, &'a str)> {
    let rest = rhs.strip_prefix("icmp ")?.trim();
    let (pred, rest) = rest.split_once(' ')?;
    if pred != "eq" && pred != "ne" {
        return None;
    }
    let parts = split_top_level_commas(rest);
    if parts.len() != 2 {
        return None;
    }
    let (lhs_ty, lhs) = split_type_and_value(parts[0])?;
    if lhs_ty != ptr_ty {
        return None;
    }
    let rhs_val = parts[1].trim();
    if lhs == next && rhs_val.starts_with('%') {
        Some((pred, rhs_val))
    } else if rhs_val == next && lhs.starts_with('%') {
        Some((pred, lhs))
    } else {
        None
    }
}

fn collect_struct_types<'a>(lines: &[&'a str]) -> HashMap<&'a str, &'a str> {
    let mut map = HashMap::new();
    for raw in lines {
        let code = raw.split(';').next().unwrap_or(raw).trim();
        if !code.starts_with('%') {
            continue;
        }
        let Some((name, rest)) = code.split_once(" = type ") else {
            continue;
        };
        let name = name.trim();
        let body = rest.trim();
        if !name.is_empty() && !body.is_empty() {
            map.insert(name, body);
        }
    }
    map
}

fn strip_struct_fields(ty: &str) -> Option<Vec<&str>> {
    let s = ty.trim();
    let inner = if let Some(rest) = s.strip_prefix("<{").and_then(|r| r.strip_suffix("}>")) {
        rest
    } else if let Some(rest) = s.strip_prefix('{').and_then(|r| r.strip_suffix('}')) {
        rest
    } else {
        return None;
    };
    Some(split_top_level_commas(inner))
}

fn strip_seq_element(ty: &str) -> Option<&str> {
    let s = ty.trim();
    let inner = if let Some(rest) = s.strip_prefix('[').and_then(|r| r.strip_suffix(']')) {
        rest
    } else if let Some(rest) = s.strip_prefix('<').and_then(|r| r.strip_suffix('>')) {
        if rest.starts_with('{') {
            return None;
        }
        rest
    } else {
        return None;
    };
    let (_, elem) = inner.split_once(" x ")?;
    Some(elem.trim())
}

fn resolve_named_type<'a>(
    mut ty: &'a str,
    struct_types: &HashMap<&'a str, &'a str>,
) -> Option<&'a str> {
    for _ in 0..8 {
        ty = ty.trim();
        if !ty.starts_with('%') {
            return Some(ty);
        }
        ty = struct_types.get(ty).copied()?;
    }
    None
}

/// Verify that incrementing the final GEP index by +1 advances the pointer by
/// exactly 1 byte (`i8`), matching `getelementptr i8, ptr %cur, i64 1`.
fn gep_final_element_is_i8(
    src_ty: &str,
    prefix: &str,
    struct_types: &HashMap<&str, &str>,
) -> bool {
    if prefix.is_empty() {
        return src_ty.trim() == "i8";
    }
    let prefix_indices = split_top_level_commas(prefix);
    if prefix_indices.is_empty() {
        return false;
    }
    let mut cur = src_ty.trim();
    // Skip prefix_indices[0], which indexes the outer pointer without stepping inside `src_ty`.
    for idx_op in &prefix_indices[1..] {
        let Some(resolved) = resolve_named_type(cur, struct_types) else {
            return false;
        };
        if let Some(fields) = strip_struct_fields(resolved) {
            let Some((_, idx_val)) = split_type_and_value(idx_op) else {
                return false;
            };
            let Ok(field_idx) = idx_val.parse::<usize>() else {
                return false;
            };
            let Some(&field_ty) = fields.get(field_idx) else {
                return false;
            };
            cur = field_ty.trim();
        } else if let Some(elem_ty) = strip_seq_element(resolved) {
            cur = elem_ty;
        } else {
            return false;
        }
    }
    let Some(resolved) = resolve_named_type(cur, struct_types) else {
        return false;
    };
    matches!(strip_seq_element(resolved), Some("i8"))
}

fn parse_cond_br<'a>(line: &'a str, cond: &str) -> Option<(&'a str, &'a str)> {
    let code = line.split(';').next()?.trim();
    let rest = code.strip_prefix("br ")?;
    let parts = split_top_level_commas(rest);
    if parts.len() != 3 {
        return None;
    }
    let (ty, name) = split_type_and_value(parts[0])?;
    if ty != "i1" || name != cond {
        return None;
    }
    let t_lbl = parts[1].strip_prefix("label %")?.trim();
    let f_lbl = parts[2].strip_prefix("label %")?.trim();
    Some((t_lbl, f_lbl))
}

fn find_gep_def(fn_lines: &[&str], name: &str) -> Option<GepParts> {
    for raw in fn_lines {
        let Some((lhs, rhs)) = parse_assignment(raw) else {
            continue;
        };
        if lhs == name {
            return parse_gep(rhs);
        }
    }
    None
}

fn match_block_loop(
    fn_lines: &[&str],
    body_start: usize,
    body_end: usize,
    body_label: &str,
    struct_types: &HashMap<&str, &str>,
) -> Option<LoopMatch> {
    // Collect non-empty, non-comment instruction indices inside the block body.
    let insts: Vec<usize> = (body_start + 1..body_end)
        .filter(|&i| {
            let t = fn_lines[i].trim();
            !t.is_empty() && !t.starts_with(';')
        })
        .collect();
    if insts.len() != 5 {
        return None;
    }

    let (cur, phi_rhs) = parse_assignment(fn_lines[insts[0]])?;
    let (ptr_ty, arm0, arm1) = parse_phi_two_arms(phi_rhs)?;

    let (begin_name, pred_label, backedge_val) = if arm1.1 == body_label && arm0.1 != body_label {
        (arm0.0, arm0.1, arm1.0)
    } else if arm0.1 == body_label && arm1.1 != body_label {
        (arm1.0, arm1.1, arm0.0)
    } else {
        return None;
    };
    if pred_label == body_label || !begin_name.starts_with('%') {
        return None;
    }

    let (fill_val, align_and_meta) = parse_byte_store(fn_lines[insts[1]], ptr_ty, cur)?;

    let (next, step_rhs) = parse_assignment(fn_lines[insts[2]])?;
    if next != backedge_val || !parse_unit_byte_step(step_rhs, ptr_ty, cur) {
        return None;
    }

    let (done, icmp_rhs) = parse_assignment(fn_lines[insts[3]])?;
    let (icmp_pred, end_name) = parse_ptr_icmp(icmp_rhs, ptr_ty, next)?;

    let (t_lbl, f_lbl) = parse_cond_br(fn_lines[insts[4]], done)?;
    let exit_label = match icmp_pred {
        "eq" if f_lbl == body_label && t_lbl != body_label => t_lbl,
        "ne" if t_lbl == body_label && f_lbl != body_label => f_lbl,
        _ => return None,
    };

    // Each loop-internal SSA value must be used only inside this 5-instruction loop:
    // cur: def + store + step (3), next: def + phi + icmp (3), done: def + br (2).
    if value_use_count(fn_lines, cur) != 3
        || value_use_count(fn_lines, next) != 3
        || value_use_count(fn_lines, done) != 2
    {
        return None;
    }

    let begin_gep = find_gep_def(fn_lines, begin_name)?;
    let end_gep = find_gep_def(fn_lines, end_name)?;
    if begin_gep.src_ty != end_gep.src_ty
        || begin_gep.ptr_ty != ptr_ty
        || end_gep.ptr_ty != ptr_ty
        || begin_gep.base != end_gep.base
        || begin_gep.prefix != end_gep.prefix
        || begin_gep.last_idx_ty != end_gep.last_idx_ty
    {
        return None;
    }
    let trip_count = end_gep.last_idx.checked_sub(begin_gep.last_idx)?;
    if trip_count <= 0 || trip_count > MAX_UNROLL_BYTES {
        return None;
    }
    if !gep_final_element_is_i8(&begin_gep.src_ty, &begin_gep.prefix, struct_types) {
        return None;
    }

    Some(LoopMatch {
        body_end,
        ptr_ty: ptr_ty.to_string(),
        fill_val,
        align_and_meta,
        exit_label: exit_label.to_string(),
        begin_name: begin_name.to_string(),
        inbounds: begin_gep.inbounds && end_gep.inbounds,
        src_ty: begin_gep.src_ty,
        base: begin_gep.base,
        prefix: begin_gep.prefix,
        last_idx_ty: begin_gep.last_idx_ty,
        start_idx: begin_gep.last_idx,
        end_idx: end_gep.last_idx,
    })
}

fn emit_unrolled(
    out: &mut String,
    m: &LoopMatch,
    header_line: &str,
    fn_text: &str,
    loop_id: usize,
) {
    out.push_str(header_line);
    out.push('\n');
    let inbounds = if m.inbounds { "inbounds " } else { "" };
    let tail = if m.align_and_meta.is_empty() {
        String::new()
    } else {
        format!(", {}", m.align_and_meta)
    };
    let mut name_seq = 0usize;
    for idx in m.start_idx..m.end_idx {
        let ptr_name = if idx == m.start_idx {
            m.begin_name.clone()
        } else {
            let fresh = loop {
                let candidate = format!("%__pbl_{loop_id}_{name_seq}");
                name_seq += 1;
                if !fn_text.contains(&candidate) {
                    break candidate;
                }
            };
            if m.prefix.is_empty() {
                out.push_str(&format!(
                    "  {fresh} = getelementptr {inbounds}{}, {} {}, {} {idx}\n",
                    m.src_ty, m.ptr_ty, m.base, m.last_idx_ty
                ));
            } else {
                out.push_str(&format!(
                    "  {fresh} = getelementptr {inbounds}{}, {} {}, {}, {} {idx}\n",
                    m.src_ty, m.ptr_ty, m.base, m.prefix, m.last_idx_ty
                ));
            }
            fresh
        };
        out.push_str(&format!(
            "  store i8 {}, {} {ptr_name}{tail}\n",
            m.fill_val, m.ptr_ty
        ));
    }
    out.push_str(&format!("  br label %{}\n", m.exit_label));
}

fn rewrite(ll: &str) -> Option<String> {
    if !ll.contains("icmp eq ptr") && !ll.contains("icmp ne ptr") {
        return None;
    }
    let lines: Vec<&str> = ll.lines().collect();
    let struct_types = collect_struct_types(&lines);
    let spans = function_spans(&lines);
    let mut replacements: HashMap<usize, (LoopMatch, String)> = HashMap::new();

    for (fn_start, fn_end) in spans {
        let fn_lines = &lines[fn_start..=fn_end];
        let fn_text = fn_lines.join("\n");
        let mut labels: Vec<(usize, &str)> = Vec::new();
        for (rel, raw) in fn_lines.iter().enumerate() {
            if let Some(lbl) = block_label(raw) {
                labels.push((rel, lbl));
            }
        }
        for (pos, &(rel_start, lbl)) in labels.iter().enumerate() {
            let rel_end = labels.get(pos + 1).map(|&(r, _)| r).unwrap_or(fn_lines.len() - 1);
            if let Some(m) = match_block_loop(fn_lines, rel_start, rel_end, lbl, &struct_types) {
                let global_start = fn_start + rel_start;
                let global_end = fn_start + m.body_end;
                let abs_m = LoopMatch {
                    body_end: global_end,
                    ..m
                };
                replacements.insert(global_start, (abs_m, fn_text.clone()));
            }
        }
    }

    if replacements.is_empty() {
        return None;
    }

    let mut out = String::with_capacity(ll.len() + 256);
    let mut i = 0usize;
    let mut loop_id = 0usize;
    while i < lines.len() {
        if let Some((m, fn_text)) = replacements.get(&i) {
            emit_unrolled(&mut out, m, lines[i], fn_text, loop_id);
            loop_id += 1;
            i = m.body_end;
            continue;
        }
        out.push_str(lines[i]);
        out.push('\n');
        i += 1;
    }
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::lower_pointer_byte_fill_loops;
    use std::borrow::Cow;

    fn assert_unchanged(ll: &str) {
        assert!(matches!(
            lower_pointer_byte_fill_loops(ll),
            Cow::Borrowed(v) if std::ptr::eq(v, ll)
        ));
    }

    #[test]
    fn fs_comp_blit_sequential_byte_clear_loops_unroll() {
        let input = r#"%struct.COut = type { <4 x float>, <2 x float>, i32, [4 x i8], <2 x float>, [8 x i8], <3 x float> }

define void @fs_comp_blit() {
entry:
  %in = alloca %struct.COut, align 16
  %arrayinit.begin = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 3, i64 0
  %arrayinit.end = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 3, i64 4
  br label %arrayinit.body

arrayinit.body:                                   ; preds = %arrayinit.body, %entry
  %arrayinit.cur = phi ptr [ %arrayinit.begin, %entry ], [ %arrayinit.next, %arrayinit.body ]
  store i8 0, ptr %arrayinit.cur, align 1, !tbaa !29
  %arrayinit.next = getelementptr inbounds i8, ptr %arrayinit.cur, i64 1
  %arrayinit.done = icmp eq ptr %arrayinit.next, %arrayinit.end
  br i1 %arrayinit.done, label %arrayinit.end7, label %arrayinit.body

arrayinit.end7:                                   ; preds = %arrayinit.body
  %arrayinit.begin10 = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 5, i64 0
  %arrayinit.end11 = getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 5, i64 8
  br label %arrayinit.body12

arrayinit.body12:                                 ; preds = %arrayinit.body12, %arrayinit.end7
  %arrayinit.cur13 = phi ptr [ %arrayinit.begin10, %arrayinit.end7 ], [ %arrayinit.next14, %arrayinit.body12 ]
  store i8 0, ptr %arrayinit.cur13, align 1, !tbaa !29
  %arrayinit.next14 = getelementptr inbounds i8, ptr %arrayinit.cur13, i64 1
  %arrayinit.done15 = icmp eq ptr %arrayinit.next14, %arrayinit.end11
  br i1 %arrayinit.done15, label %arrayinit.end16, label %arrayinit.body12

arrayinit.end16:                                  ; preds = %arrayinit.body12
  ret void
}
"#;
        let out = lower_pointer_byte_fill_loops(input);
        assert!(matches!(out, Cow::Owned(_)));
        assert!(!out.contains("icmp eq ptr"), "{out}");
        assert!(!out.contains("phi ptr"), "{out}");
        assert_eq!(out.matches("store i8 0, ptr ").count(), 12, "{out}");
        assert!(out.contains("store i8 0, ptr %arrayinit.begin, align 1, !tbaa !29"), "{out}");
        assert!(out.contains("getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 3, i64 3"), "{out}");
        assert!(out.contains("br label %arrayinit.end7"), "{out}");
        assert!(out.contains("store i8 0, ptr %arrayinit.begin10, align 1, !tbaa !29"), "{out}");
        assert!(out.contains("getelementptr inbounds %struct.COut, ptr %in, i64 0, i32 5, i64 7"), "{out}");
        assert!(out.contains("br label %arrayinit.end16"), "{out}");
    }

    #[test]
    fn nonzero_constant_fill_unrolls_with_value_preserved() {
        let input = r#"define void @fill_nonzero() {
entry:
  %buf = alloca [3 x i8], align 1
  %begin = getelementptr inbounds [3 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [3 x i8], ptr %buf, i64 0, i64 3
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 42, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        let out = lower_pointer_byte_fill_loops(input);
        assert_eq!(out.matches("store i8 42, ptr ").count(), 3, "{out}");
        assert!(!out.contains("icmp eq ptr"), "{out}");
    }

    #[test]
    fn reversed_phi_order_and_icmp_ne_unroll() {
        let input = r#"define void @ne_loop() {
entry:
  %buf = alloca [2 x i8], align 1
  %begin = getelementptr inbounds [2 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [2 x i8], ptr %buf, i64 0, i64 2
  br label %body
body:
  %cur = phi ptr [ %next, %body ], [ %begin, %entry ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %more = icmp ne ptr %next, %end
  br i1 %more, label %body, label %exit
exit:
  ret void
}
"#;
        let out = lower_pointer_byte_fill_loops(input);
        assert_eq!(out.matches("store i8 0, ptr ").count(), 2, "{out}");
        assert!(!out.contains("icmp ne ptr"), "{out}");
        assert!(out.contains("br label %exit"), "{out}");
    }

    #[test]
    fn slice_with_nonzero_start_index_unrolls_exact_range() {
        let input = r#"define void @slice_loop() {
entry:
  %buf = alloca [8 x i8], align 1
  %begin = getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 2
  %end = getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 5
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 7, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        let out = lower_pointer_byte_fill_loops(input);
        let body = out
            .split("body:\n")
            .nth(1)
            .and_then(|s| s.split("exit:\n").next())
            .expect("body block present");
        assert_eq!(body.matches("store i8 7, ptr ").count(), 3, "{out}");
        assert!(body.contains("getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 3"), "{out}");
        assert!(body.contains("getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 4"), "{out}");
        assert!(!body.contains("i64 5"), "{out}");
    }

    #[test]
    fn non_unit_stride_is_left_alone() {
        let input = r#"define void @stride2() {
entry:
  %buf = alloca [4 x i8], align 1
  %begin = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 2
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn negative_or_inverted_bounds_are_left_alone() {
        let input = r#"define void @inverted() {
entry:
  %buf = alloca [4 x i8], align 1
  %begin = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 4
  %end = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 0
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn non_constant_bound_is_left_alone() {
        let input = r#"define void @dyn_bound(i64 %n) {
entry:
  %buf = alloca [8 x i8], align 1
  %begin = getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [8 x i8], ptr %buf, i64 0, i64 %n
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn volatile_store_is_left_alone() {
        let input = r#"define void @vol() {
entry:
  %buf = alloca [4 x i8], align 1
  %begin = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store volatile i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn non_constant_fill_value_is_left_alone() {
        let input = r#"define void @dyn_val(i8 %v) {
entry:
  %buf = alloca [4 x i8], align 1
  %begin = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 %v, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn mismatched_gep_prefix_is_left_alone() {
        let input = r#"%struct.S = type { [4 x i8], [4 x i8] }
define void @mismatch() {
entry:
  %in = alloca %struct.S, align 1
  %begin = getelementptr inbounds %struct.S, ptr %in, i64 0, i32 0, i64 0
  %end = getelementptr inbounds %struct.S, ptr %in, i64 0, i32 1, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn external_use_of_cur_refuses_rewrite() {
        let input = r#"define ptr @escape() {
entry:
  %buf = alloca [4 x i8], align 1
  %begin = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [4 x i8], ptr %buf, i64 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret ptr %cur
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn oversized_loop_is_left_alone() {
        let input = r#"define void @huge() {
entry:
  %buf = alloca [512 x i8], align 1
  %begin = getelementptr inbounds [512 x i8], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [512 x i8], ptr %buf, i64 0, i64 512
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(input);
    }

    #[test]
    fn non_i8_element_gep_is_left_alone() {
        let arr_i32 = r#"define void @i32_bounds() {
entry:
  %buf = alloca [4 x i32], align 4
  %begin = getelementptr inbounds [4 x i32], ptr %buf, i64 0, i64 0
  %end = getelementptr inbounds [4 x i32], ptr %buf, i64 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(arr_i32);

        let struct_i32 = r#"%struct.Words = type { [4 x i32] }
define void @struct_i32_bounds() {
entry:
  %buf = alloca %struct.Words, align 4
  %begin = getelementptr inbounds %struct.Words, ptr %buf, i64 0, i32 0, i64 0
  %end = getelementptr inbounds %struct.Words, ptr %buf, i64 0, i32 0, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %next, %end
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        assert_unchanged(struct_i32);
    }

    #[test]
    fn flat_i8_gep_and_commuted_icmp_unroll() {
        let input = r#"define void @flat_i8(ptr %buf) {
entry:
  %begin = getelementptr inbounds i8, ptr %buf, i64 1
  %end = getelementptr inbounds i8, ptr %buf, i64 4
  br label %body
body:
  %cur = phi ptr [ %begin, %entry ], [ %next, %body ]
  store i8 0, ptr %cur, align 1
  %next = getelementptr inbounds i8, ptr %cur, i64 1
  %done = icmp eq ptr %end, %next
  br i1 %done, label %exit, label %body
exit:
  ret void
}
"#;
        let out = lower_pointer_byte_fill_loops(input);
        let body = out
            .split("body:\n")
            .nth(1)
            .and_then(|s| s.split("exit:\n").next())
            .expect("body block present");
        assert_eq!(body.matches("store i8 0, ptr ").count(), 3, "{out}");
        assert!(body.contains("getelementptr inbounds i8, ptr %buf, i64 2"), "{out}");
        assert!(body.contains("getelementptr inbounds i8, ptr %buf, i64 3"), "{out}");
        assert!(!body.contains("icmp"), "{out}");
    }

    #[test]
    fn nothing_to_do_returns_borrowed() {
        let input = "define void @empty() {\nentry:\n  ret void\n}\n";
        assert_unchanged(input);
    }
}
