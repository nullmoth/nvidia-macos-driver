use crate::fxhash::{HashMap, HashSet};
use super::lex::split_top_level;

pub(super) fn inline_direct_function_pointer_consumers(
    san_ll: &str,
    direct_functions: &HashSet<String>,
) -> String {
    let mut source = san_ll.to_string();
    loop {
        let Some(items) = parse_items(&source) else {
            return source;
        };
        let internal = items
            .iter()
            .filter_map(|item| {
                let Item::Func(function) = item else {
                    return None;
                };
                let signature = parse_def_header(&function.header)?;
                signature.internal.then_some(signature.name)
            })
            .collect::<HashSet<_>>();
        let selected = items.iter().find_map(|item| {
            let Item::Func(function) = item else {
                return None;
            };
            function.body.iter().find_map(|line| {
                let call = parse_call(line)?;
                if !internal.contains(&call.callee) {
                    return None;
                }
                call.args
                    .iter()
                    .find(|argument| direct_functions.contains(*argument))
                    .map(|argument| (call.callee.clone(), argument.clone()))
            })
        });
        let Some((consumer, function)) = selected else {
            return source;
        };
        let targets = crate::fxhash::set_from([consumer]);
        let Some(inlined) = try_inline(&source, Some((&targets, &function, None))) else {
            return source;
        };
        if inlined == source {
            return source;
        }
        source = inlined;
    }
}

/// Every non-recursive internal call inlined into its caller, for the last emission attempt: a pointer the entry stores into
/// a field of a local object and a helper loads back (Blender's MTLShaderComputeImpl: a threadgroup array's address in a
/// member, read in `main`) only resolves once the store and the load are in one function. None when nothing changes.
/// The same whole-module inline without the shape gate, for the retry after a refusal that names a value which could
/// not cross a helper call (lib.rs needs_helper_inline): inlining keeps the program's meaning, and the alternative is a
/// refused pipeline.
pub(super) fn inline_all_internal_calls_ungated(san_ll: &str) -> Option<String> {
    try_inline(san_ll, None).filter(|out| out != san_ll)
}

pub(super) fn inline_all_internal_calls(san_ll: &str) -> Option<String> {
    if !entry_stores_qualified_pointer_argument(san_ll) {
        return None;
    }
    try_inline(san_ll, None).filter(|out| out != san_ll)
}

/// The shape the inline retry is for: an entry function storing one of its own buffer/threadgroup/constant pointers (an
/// address-space-qualified parameter or global) into a local object's field for a helper to read. A table pointer the
/// helper reads a device address out of, and also writes, is not that shape and stays refused
/// (tests::buffers::native_device_buffer_table_the_helper_also_writes_is_still_refused).
fn entry_stores_qualified_pointer_argument(san_ll: &str) -> bool {
    let Some(items) = parse_items(san_ll) else { return false };
    items.iter().any(|item| {
        let Item::Func(f) = item else { return false };
        let Some(sig) = parse_def_header(&f.header) else { return false };
        if sig.internal {
            return false;
        }
        f.body.iter().any(|line| {
            let t = line.trim();
            let Some(rest) = t.strip_prefix("store ptr addrspace(") else { return false };
            let Some((_, rest)) = rest.split_once(") ") else { return false };
            let value = rest.split(',').next().unwrap_or("").trim();
            value.starts_with('@') || sig.params.iter().any(|p| p == value)
        })
    })
}

#[cfg(test)]
pub(super) fn inline_nonrecursive_internal_calls(san_ll: &str) -> String {
    match try_inline(san_ll, None) {
        Some(out) => out,
        None => san_ll.to_string(),
    }
}

pub(super) struct PointerConsumerInlining {
    pub(super) source: String,
    pub(super) requires_relooper: bool,
}

pub(super) fn inline_pointer_select_consumers(
    san_ll: &str,
    entry_name: Option<&str>,
) -> PointerConsumerInlining {
    if std::env::var_os("NVMTL_NO_LINEAR_PTR_INLINE").is_some() {
        return inline_pointer_select_consumers_legacy(san_ll, entry_name);
    }
    inline_pointer_select_consumers_linear(san_ll, entry_name)
}

fn collect_pointer_select_consumers(
    items: &[Item],
    entry_name: Option<&str>,
) -> Vec<(String, String)> {
    let eligible_callees = items
        .iter()
        .filter_map(|item| {
            let Item::Func(function) = item else {
                return None;
            };
            let signature = parse_def_header(&function.header)?;
            signature.internal.then_some(signature.name)
        })
        .collect::<HashSet<_>>();
    let mut selected_consumers = Vec::new();
    let mut seen_pairs: HashSet<(String, String)> = HashSet::default();
    for item in items {
        let Item::Func(function) = item else {
            continue;
        };
        if let Some(entry_name) = entry_name {
            let Some(signature) = parse_def_header(&function.header) else {
                continue;
            };
            if signature.name.trim_start_matches('@') != entry_name {
                continue;
            }
        }
        let pointer_selects = function
            .body
            .iter()
            .filter_map(|line| {
                let (true_value, false_value) =
                    crate::native::tir::resolve_select_arms(line, "select")?;
                (matches!(true_value.ty, crate::native::ir::LlType::Ptr(_))
                    && matches!(false_value.ty, crate::native::ir::LlType::Ptr(_)))
                .then(|| crate::native::tir::result_name(line))
                .flatten()
            })
            .collect::<HashSet<_>>();
        if pointer_selects.is_empty() {
            continue;
        }
        for call in function
            .body
            .iter()
            .filter_map(|line| parse_call(line))
            .filter(|call| eligible_callees.contains(&call.callee))
        {
            for argument in call.args {
                if pointer_selects.contains(&argument) {
                    let pair = (argument, call.callee.clone());
                    if seen_pairs.insert(pair.clone()) {
                        selected_consumers.push(pair);
                    }
                }
            }
        }
    }
    selected_consumers
}

fn inline_pointer_select_consumers_legacy(
    san_ll: &str,
    entry_name: Option<&str>,
) -> PointerConsumerInlining {
    let Some(items) = parse_items(san_ll) else {
        return PointerConsumerInlining {
            source: san_ll.to_string(),
            requires_relooper: false,
        };
    };
    let selected_consumers = collect_pointer_select_consumers(&items, entry_name);
    let mut source = san_ll.to_string();
    let mut changed = false;
    for (selected, consumer) in selected_consumers {
        let targets = crate::fxhash::set_from([consumer]);
        if let Some(inlined) = try_inline(&source, Some((&targets, selected.as_str(), entry_name)))
        {
            changed |= inlined != source;
            source = inlined;
        }
    }
    PointerConsumerInlining {
        source,
        requires_relooper: changed,
    }
}

fn inline_pointer_select_consumers_linear(
    san_ll: &str,
    entry_name: Option<&str>,
) -> PointerConsumerInlining {
    let Some(mut items) = parse_items(san_ll) else {
        return PointerConsumerInlining {
            source: san_ll.to_string(),
            requires_relooper: false,
        };
    };
    let selected_consumers = collect_pointer_select_consumers(&items, entry_name);
    if selected_consumers.is_empty() {
        return PointerConsumerInlining {
            source: san_ll.to_string(),
            requires_relooper: false,
        };
    }

    let mut sigs: Vec<Option<DefSig>> = Vec::with_capacity(items.len());
    for item in &items {
        match item {
            Item::Func(f) => {
                let Some(sig) = parse_def_header(&f.header) else {
                    return PointerConsumerInlining {
                        source: san_ll.to_string(),
                        requires_relooper: false,
                    };
                };
                sigs.push(Some(sig));
            }
            Item::Raw(_) => sigs.push(None),
        }
    }

    let mut next_ordinal = next_inline_ordinal(san_ll);
    let mut changed = false;
    let mut any_pair_ran = false;

    for (selected, consumer) in selected_consumers {
        let mut callee_idx = None;
        for (i, sig_opt) in sigs.iter().enumerate() {
            if let Some(sig) = sig_opt {
                if sig.internal && sig.name == consumer && !sig.params.iter().any(|p| p.is_empty())
                {
                    callee_idx = Some(i);
                }
            }
        }
        let Some(callee_idx) = callee_idx else {
            continue;
        };

        let consumer_bytes = consumer.as_bytes();
        let self_recursive = match &items[callee_idx] {
            Item::Func(f) => f.body.iter().any(|line| {
                contains_bytes(line.as_bytes(), consumer_bytes)
                    && parse_call(line).is_some_and(|c| c.callee == consumer)
            }),
            Item::Raw(_) => false,
        };
        if self_recursive {
            continue;
        }

        let any_call = items.iter().any(|it| match it {
            Item::Func(f) => f.body.iter().any(|line| {
                contains_bytes(line.as_bytes(), consumer_bytes)
                    && parse_call(line).is_some_and(|c| c.callee == consumer)
            }),
            Item::Raw(_) => false,
        });
        if !any_call {
            continue;
        }

        let callee_body = match &items[callee_idx] {
            Item::Func(f) => f.body.clone(),
            Item::Raw(_) => unreachable!(),
        };
        let callee_sig = sigs[callee_idx].as_ref().unwrap();
        let Some(prepared) = PreparedCallee::new(callee_sig, &callee_body) else {
            continue;
        };

        let mut pair_counter = next_ordinal;
        let mut pair_emitted_max = next_ordinal;
        let mut pending: Vec<(usize, Vec<String>)> = Vec::new();
        let mut pair_ok = true;

        for (i, item) in items.iter().enumerate() {
            let Item::Func(f) = item else {
                continue;
            };
            let sig = sigs[i].as_ref().unwrap();
            if entry_name.is_some_and(|e| sig.name.trim_start_matches('@') != e) {
                continue;
            }
            let Some(first_idx) =
                find_inlinable_call_from(&f.body, 0, &consumer, selected.as_str())
            else {
                continue;
            };
            let Some(new_body) = inline_body_single_target(
                f.body.clone(),
                first_idx,
                &consumer,
                &prepared,
                &mut pair_counter,
                &mut pair_emitted_max,
                selected.as_str(),
            ) else {
                pair_ok = false;
                break;
            };
            pending.push((i, new_body));
        }

        if !pair_ok {
            continue;
        }
        any_pair_ran = true;
        next_ordinal = pair_emitted_max;
        for (i, new_body) in pending {
            if let Item::Func(f) = &mut items[i] {
                if f.body != new_body {
                    changed = true;
                }
                f.body = new_body;
            }
        }
        if entry_name.is_none() {
            let before_len = items.len();
            items = drop_dead_internal_functions(items);
            if items.len() != before_len {
                changed = true;
                sigs.clear();
                for item in &items {
                    match item {
                        Item::Func(f) => sigs.push(parse_def_header(&f.header)),
                        Item::Raw(_) => sigs.push(None),
                    }
                }
            }
        }
    }

    if any_pair_ran && entry_name.is_some() {
        let before_len = items.len();
        items = drop_dead_internal_functions(items);
        if items.len() != before_len {
            changed = true;
        }
    }

    if !changed {
        return PointerConsumerInlining {
            source: san_ll.to_string(),
            requires_relooper: false,
        };
    }

    let rendered = render_fast(&items, san_ll.ends_with('\n'));
    let requires_relooper = rendered != san_ll;
    PointerConsumerInlining {
        source: rendered,
        requires_relooper,
    }
}

pub(super) fn inline_cursor_call_sites(
    san_ll: &str,
    sites: &HashSet<(String, String)>,
) -> Option<String> {
    let mut ordered = sites.iter().collect::<Vec<_>>();
    ordered.sort();
    let mut source = san_ll.to_string();
    let mut changed = false;
    for (callee, argument) in ordered {
        let targets = crate::fxhash::set_from([format!("@{}", callee.trim_start_matches('@'))]);
        if let Some(inlined) = try_inline(&source, Some((&targets, argument.as_str(), None))) {
            changed |= inlined != source;
            source = inlined;
        }
    }
    changed.then_some(source)
}

#[derive(Clone)]
struct FuncBlock {
    header: String,
    body: Vec<String>,
}

enum Item {
    Func(FuncBlock),
    Raw(Vec<String>),
}

struct DefSig {
    name: String,
    internal: bool,
    ret_ty: String,
    params: Vec<String>,
    static_initializer: bool,
}

fn parse_items(san_ll: &str) -> Option<Vec<Item>> {
    let lines: Vec<&str> = san_ll.lines().collect();
    let mut items: Vec<Item> = Vec::new();
    let mut raw_start = 0;
    let mut i = 0;
    while i < lines.len() {
        let line = lines[i];
        if line.starts_with("define") && line.trim_end().ends_with('{') {
            if raw_start != i {
                items.push(Item::Raw(
                    lines[raw_start..i]
                        .iter()
                        .map(|line| (*line).to_string())
                        .collect(),
                ));
            }
            let start = i + 1;
            let mut j = start;
            while j < lines.len() && lines[j].trim() != "}" {
                j += 1;
            }
            if j >= lines.len() {
                return None;
            }
            items.push(Item::Func(FuncBlock {
                header: line.to_string(),
                body: lines[start..j].iter().map(|s| s.to_string()).collect(),
            }));
            i = j + 1;
            raw_start = i;
        } else {
            i += 1;
        }
    }
    if raw_start != lines.len() {
        items.push(Item::Raw(
            lines[raw_start..]
                .iter()
                .map(|line| (*line).to_string())
                .collect(),
        ));
    }
    Some(items)
}

fn parse_def_header(header: &str) -> Option<DefSig> {
    let h = header.trim();
    let rest = h.strip_prefix("define")?.trim_start();
    let at = rest.find('@')?;
    let paren = rest[at..].find('(')? + at;
    let name = rest[at..paren].trim().to_string();
    if name.len() < 2 {
        return None;
    }
    let pre = rest[..at].trim();
    let pre_words: Vec<&str> = pre.split_whitespace().collect();
    // Apple's OpenGL links its helpers (gld.cube_vector_to_uv, gld.compute_lod_texture2d_array_cubeAsArray, ...) into the
    // shader as external definitions, though nothing outside the module calls them. A descriptor-backed pointer (a texture
    // unit's state in the GL uniform block) passed to one cannot cross the call, so they must be splice-able like internal
    // helpers ("byte cursor cannot cross the call"; Stellaris's system view).
    let internal = pre_words.contains(&"internal") || name.starts_with("@gld.");
    let ret_ty = ret_type_from_pre(pre).unwrap_or_default();
    let close = matching_paren(rest, paren)?;
    let params_str = &rest[paren + 1..close];
    let params = parse_param_names(params_str);
    let static_initializer =
        crate::air_static_init::tail_declares_static_init_section(&rest[close + 1..]);
    Some(DefSig {
        name,
        internal,
        ret_ty,
        params,
        static_initializer,
    })
}

fn ret_type_from_pre(pre: &str) -> Option<String> {
    const KW: &[&str] = &[
        "internal",
        "fastcc",
        "coldcc",
        "cc",
        "weak",
        "weak_odr",
        "linkonce",
        "linkonce_odr",
        "private",
        "external",
        "available_externally",
        "dso_local",
        "dso_preemptable",
        "hidden",
        "protected",
        "default",
        "signext",
        "zeroext",
        "noundef",
    ];
    let toks = super::lex::split_top_level_whitespace(pre);
    let mut idx = 0;
    while idx < toks.len() && KW.contains(&toks[idx]) {
        idx += 1;
    }
    if idx >= toks.len() {
        return None;
    }
    Some(toks[idx..].join(" "))
}

fn parse_param_names(params_str: &str) -> Vec<String> {
    let s = params_str.trim();
    if s.is_empty() {
        return Vec::new();
    }
    let mut out = Vec::new();
    for chunk in split_top_level(s, ',') {
        let chunk = chunk.trim();
        if chunk == "..." {
            out.push(String::new());
            continue;
        }
        match last_local_token(chunk) {
            Some(name) => out.push(name.to_string()),
            None => out.push(String::new()),
        }
    }
    out
}

fn last_local_token(chunk: &str) -> Option<&str> {
    let tok = super::lex::split_top_level_whitespace(chunk.trim())
        .last()
        .copied()?;
    tok.starts_with('%').then_some(tok)
}

fn matching_paren(s: &str, open: usize) -> Option<usize> {
    super::lex::matching_paren(s, open)
}

struct CallSite {
    result: Option<String>,
    callee: String,
    ret_ty: String,
    args: Vec<String>,
}

fn parse_call(line: &str) -> Option<CallSite> {
    if !contains_bytes(line.as_bytes(), b"call ") {
        return None;
    }
    let trimmed = line.trim();
    let (result, rhs) = match trimmed.find(" = ") {
        Some(eq) if trimmed[..eq].trim().starts_with('%') => (
            Some(trimmed[..eq].trim().to_string()),
            trimmed[eq + 3..].trim(),
        ),
        _ => (None, trimmed),
    };
    let rhs = strip_leading_word(rhs, &["tail", "musttail", "notail"]);
    let rhs = rhs.trim_start();
    let after_call = rhs.strip_prefix("call ")?;
    let at = after_call.find('@')?;
    if after_call[..at].contains('(') {
        return None;
    }
    let paren = after_call[at..].find('(')? + at;
    let callee = after_call[at..paren].trim().to_string();
    if callee.len() < 2 || callee.contains(char::is_whitespace) {
        return None;
    }
    let close = matching_paren(after_call, paren)?;
    let args_str = &after_call[paren + 1..close];
    let ret_ty = ret_type_from_call_prefix(&after_call[..at]);
    let args = parse_call_args(args_str)?;
    Some(CallSite {
        result,
        callee,
        ret_ty,
        args,
    })
}

fn ret_type_from_call_prefix(prefix: &str) -> String {
    const SKIP: &[&str] = &[
        "fastcc",
        "coldcc",
        "cc",
        "tailcc",
        "swiftcc",
        "swifttailcc",
        "cfguard_checkcc",
        "fast",
        "nnan",
        "ninf",
        "nsz",
        "arcp",
        "contract",
        "afn",
        "reassoc",
        "signext",
        "zeroext",
        "noundef",
        "nonnull",
        "noalias",
        "inreg",
        "returned",
    ];
    let toks = super::lex::split_top_level_whitespace(prefix.trim());
    let mut idx = 0;
    while idx < toks.len() {
        if SKIP.contains(&toks[idx]) {
            idx += 1;
        } else if (toks[idx] == "align" || toks[idx] == "dereferenceable")
            && idx + 1 < toks.len()
            && toks[idx + 1].chars().all(|c| c.is_ascii_digit())
        {
            idx += 2;
        } else {
            break;
        }
    }
    toks[idx..].join(" ")
}

fn parse_call_args(args_str: &str) -> Option<Vec<String>> {
    let s = args_str.trim();
    if s.is_empty() {
        return Some(Vec::new());
    }
    let mut out = Vec::new();
    for chunk in split_top_level(s, ',') {
        let chunk = chunk.trim();
        if chunk == "..." {
            return None;
        }
        out.push(arg_value_token(chunk)?);
    }
    Some(out)
}

fn arg_value_token(chunk: &str) -> Option<String> {
    let toks = super::lex::split_top_level_whitespace(chunk);
    // Types and parameter attributes precede the value. A constant expression
    // can itself span several tokens (e.g. `splat (float ...)`); keeping only
    // the last token silently drops its opcode when substituting the argument.
    // Keep the first complete value suffix, in its original LLVM spelling.
    (1..toks.len()).find_map(|start| {
        let value = toks[start..].join(" ");
        super::parse::parse_value(&value).ok().map(|_| value)
    })
}

fn strip_leading_word<'a>(s: &'a str, words: &[&str]) -> &'a str {
    let t = s.trim_start();
    for w in words {
        if let Some(rest) = t.strip_prefix(w) {
            if rest.starts_with(char::is_whitespace) {
                return rest;
            }
        }
    }
    s
}

fn is_name_char(c: char) -> bool {
    c.is_ascii_alphanumeric() || c == '_' || c == '.' || c == '$' || c == '-'
}

fn rename_line(
    line: &str,
    value_map: &HashMap<String, String>,
    label_map: &HashMap<String, String>,
) -> String {
    if let Some(rewritten) = rewrite_block_label_line(line, label_map) {
        return rewritten;
    }

    let bytes = line.as_bytes();
    let mut out = String::with_capacity(line.len() + 16);
    let mut i = 0;
    while i < bytes.len() {
        let c = bytes[i] as char;
        if c == '%' {
            let start = i;
            i += 1;
            let name_start = i;
            while i < bytes.len() && is_name_char(bytes[i] as char) {
                i += 1;
            }
            let name = &line[start..i];
            let bare = &line[name_start..i];
            if preceded_by_label_keyword(&out) {
                if let Some(rep) = label_map.get(bare) {
                    out.push('%');
                    out.push_str(rep);
                } else if let Some(rep) = value_map.get(name) {
                    out.push_str(rep);
                } else {
                    out.push_str(name);
                }
            } else if let Some(rep) = value_map.get(name) {
                out.push_str(rep);
            } else {
                out.push_str(name);
            }
            continue;
        }
        out.push(c);
        i += 1;
    }

    if label_map.is_empty() {
        return out;
    }
    let out = rename_bare_label_refs(&out, label_map);
    rename_phi_pred_labels(&out, label_map)
}

fn rename_single_value_in_place(line: &mut String, from: &str, to: &str) {
    let bytes = line.as_bytes();
    if !contains_bytes(bytes, from.as_bytes()) {
        if line.trim_start().as_bytes().first() == Some(&b'%') {
            if let Some(rewritten) = rewrite_block_label_line(line, &HashMap::default()) {
                *line = rewritten;
            }
        }
        return;
    }
    if block_label_id(line).is_some() {
        if line.trim_start().as_bytes().first() == Some(&b'%') {
            if let Some(rewritten) = rewrite_block_label_line(line, &HashMap::default()) {
                *line = rewritten;
            }
        }
        return;
    }
    let mut out: Option<String> = None;
    let mut last_copied = 0usize;
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] == b'%' {
            let start = i;
            i += 1;
            while i < bytes.len() && is_name_char(bytes[i] as char) {
                i += 1;
            }
            if &line[start..i] == from {
                let buf = out.get_or_insert_with(|| String::with_capacity(line.len() + 16));
                buf.push_str(&line[last_copied..start]);
                buf.push_str(to);
                last_copied = i;
            }
            continue;
        }
        i += 1;
    }
    if let Some(mut buf) = out {
        buf.push_str(&line[last_copied..]);
        *line = buf;
    }
}

fn rename_phi_pred_labels(line: &str, label_map: &HashMap<String, String>) -> String {
    if label_map.is_empty() || !is_phi_line(line) {
        return line.to_string();
    }
    let mut out = String::with_capacity(line.len());
    let mut rest = line;
    loop {
        let Some(open) = rest.find('[') else {
            out.push_str(rest);
            break;
        };
        out.push_str(&rest[..=open]);
        let after = &rest[open + 1..];
        let Some(close) = after.find(']') else {
            out.push_str(after);
            break;
        };
        let inner = &after[..close];
        let parts = split_top_level(inner, ',');
        if parts.len() == 2 {
            let val = parts[0].trim();
            let lbl = parts[1].trim();
            let lbl_bare = lbl.strip_prefix('%').unwrap_or(lbl);
            match label_map.get(lbl_bare) {
                Some(rep) => out.push_str(&format!(" {val}, %{rep} ")),
                None => out.push_str(inner),
            }
        } else {
            out.push_str(inner);
        }
        out.push(']');
        rest = &after[close + 1..];
    }
    out
}

fn rewrite_block_label_line(line: &str, label_map: &HashMap<String, String>) -> Option<String> {
    let ws_len = line.len() - line.trim_start().len();
    let (ws, rest) = line.split_at(ws_len);
    let colon = rest.find(':')?;
    let ident = &rest[..colon];
    if ident.is_empty() {
        return None;
    }
    let bare = ident.strip_prefix('%').unwrap_or(ident);
    if !bare.chars().all(is_name_char) {
        return None;
    }
    let after = &rest[colon + 1..];
    let after_trim = after.trim_start();
    if !after_trim.is_empty() && !after_trim.starts_with(';') {
        return None;
    }
    let new_bare = label_map
        .get(bare)
        .cloned()
        .unwrap_or_else(|| bare.to_string());
    let new_after = rewrite_preds_comment(after, label_map);
    Some(format!("{ws}{new_bare}:{new_after}"))
}

fn rewrite_preds_comment(after: &str, label_map: &HashMap<String, String>) -> String {
    let bytes = after.as_bytes();
    let mut out = String::with_capacity(after.len());
    let mut i = 0;
    while i < bytes.len() {
        let c = bytes[i] as char;
        if c == '%' {
            let name_start = i + 1;
            let mut j = name_start;
            while j < bytes.len() && is_name_char(bytes[j] as char) {
                j += 1;
            }
            let bare = &after[name_start..j];
            if let Some(rep) = label_map.get(bare) {
                out.push('%');
                out.push_str(rep);
            } else {
                out.push_str(&after[i..j]);
            }
            i = j;
            continue;
        }
        out.push(c);
        i += 1;
    }
    out
}

fn rename_bare_label_refs(line: &str, label_map: &HashMap<String, String>) -> String {
    if label_map.is_empty() || !line.contains("label ") {
        return line.to_string();
    }
    let mut out = String::with_capacity(line.len());
    let bytes = line.as_bytes();
    let mut i = 0;
    while i < bytes.len() {
        if line[i..].starts_with("label")
            && (i == 0 || !is_name_char(bytes[i - 1] as char))
            && line[i + 5..]
                .chars()
                .next()
                .is_some_and(|c| c.is_whitespace())
        {
            out.push_str("label");
            let mut j = i + 5;
            while j < bytes.len() && (bytes[j] as char).is_whitespace() {
                out.push(bytes[j] as char);
                j += 1;
            }
            if j < bytes.len() && bytes[j] as char != '%' {
                let s = j;
                while j < bytes.len() && is_name_char(bytes[j] as char) {
                    j += 1;
                }
                let bare = &line[s..j];
                if let Some(rep) = label_map.get(bare) {
                    out.push_str(rep);
                } else {
                    out.push_str(bare);
                }
            }
            i = j;
            continue;
        }
        out.push(bytes[i] as char);
        i += 1;
    }
    out
}

fn preceded_by_label_keyword(out: &str) -> bool {
    let trimmed = out.trim_end();
    if trimmed.len() == out.len() {
        return false;
    }
    match trimmed.rsplit(|c: char| c.is_whitespace()).next() {
        Some(w) => w == "label",
        None => false,
    }
}

fn try_inline(
    san_ll: &str,
    targets: Option<(&HashSet<String>, &str, Option<&str>)>,
) -> Option<String> {
    let items = parse_items(san_ll)?;

    let mut internal: HashMap<String, (DefSig, Vec<String>)> = HashMap::default();
    let mut has_any_func = false;
    for it in &items {
        if let Item::Func(f) = it {
            has_any_func = true;
            let sig = parse_def_header(&f.header)?;
            if sig.internal
                && targets.is_none_or(|(targets, _selected, _entry)| targets.contains(&sig.name))
            {
                if sig.params.iter().any(|p| p.is_empty()) {
                    continue;
                }
                internal.insert(sig.name.clone(), (sig, f.body.clone()));
            }
        }
    }
    if !has_any_func || internal.is_empty() {
        return None;
    }

    if internal_callgraph_has_cycle(&internal) {
        return None;
    }

    let mut any_call = false;
    for it in &items {
        if let Item::Func(f) = it {
            for line in &f.body {
                if let Some(c) = parse_call(line) {
                    if internal.contains_key(&c.callee) {
                        any_call = true;
                        break;
                    }
                }
            }
        }
        if any_call {
            break;
        }
    }
    if !any_call {
        return None;
    }

    let mut counter = next_inline_ordinal(san_ll);
    let mut out_items: Vec<Item> = Vec::with_capacity(items.len());
    for it in items {
        match it {
            Item::Raw(r) => out_items.push(Item::Raw(r)),
            Item::Func(f) => {
                let selected_pointer = targets.and_then(|(_, selected, entry_name)| {
                    let signature = parse_def_header(&f.header)?;
                    entry_name
                        .is_none_or(|entry_name| {
                            signature.name.trim_start_matches('@') == entry_name
                        })
                        .then_some(selected)
                });
                let new_body = if targets.is_some() && selected_pointer.is_none() {
                    f.body
                } else {
                    inline_body_to_fixpoint(f.body, &internal, &mut counter, selected_pointer)?
                };
                out_items.push(Item::Func(FuncBlock {
                    header: f.header,
                    body: new_body,
                }));
            }
        }
    }

    let out_items = drop_dead_internal_functions(out_items);
    Some(render(&out_items, san_ll.ends_with('\n')))
}

fn next_inline_ordinal(source: &str) -> usize {
    let bytes = source.as_bytes();
    let mut next = 0usize;
    let mut cursor = 0usize;
    while let Some(relative) = find_dot_inl(&bytes[cursor..]) {
        let start = cursor + relative + 4;
        let mut end = start;
        while end < bytes.len() && bytes[end].is_ascii_digit() {
            end += 1;
        }
        if end > start && bytes.get(end) == Some(&b'.') {
            if let Ok(ordinal) = source[start..end].parse::<usize>() {
                next = next.max(ordinal.saturating_add(1));
            }
        }
        cursor = start;
        if cursor >= source.len() {
            break;
        }
    }
    next
}

fn drop_dead_internal_functions(items: Vec<Item>) -> Vec<Item> {
    let internal_names: Vec<String> = items
        .iter()
        .filter_map(|it| match it {
            Item::Func(f) => parse_def_header(&f.header)
                .filter(|s| s.internal)
                .map(|s| s.name),
            _ => None,
        })
        .collect();
    if internal_names.is_empty() {
        return items;
    }
    let item_runs: Vec<HashSet<&str>> = items
        .iter()
        .map(|it| match it {
            Item::Raw(r) => symbol_runs(r),
            Item::Func(f) => symbol_runs(&f.body),
        })
        .collect();
    let mut live: crate::fxhash::HashSet<String> = crate::fxhash::HashSet::default();
    loop {
        let mut changed = false;
        for (item_index, it) in items.iter().enumerate() {
            let (lines, self_name): (&[String], Option<String>) = match it {
                Item::Raw(r) => (r.as_slice(), None),
                Item::Func(f) => {
                    let sig = match parse_def_header(&f.header) {
                        Some(s) => s,
                        None => continue,
                    };
                    let implicit_constructor_root = sig.static_initializer;
                    if sig.internal && !implicit_constructor_root && !live.contains(&sig.name) {
                        continue;
                    }
                    (f.body.as_slice(), Some(sig.name))
                }
            };
            for name in &internal_names {
                if Some(name) == self_name.as_ref() || live.contains(name) {
                    continue;
                }
                let mentioned = if is_run_symbol(name) {
                    item_runs[item_index].contains(name.as_str())
                } else {
                    lines_mention_symbol(lines, name)
                };
                if mentioned {
                    live.insert(name.clone());
                    changed = true;
                }
            }
        }
        if !changed {
            break;
        }
    }
    drop(item_runs);
    items
        .into_iter()
        .filter(|it| match it {
            Item::Func(f) => match parse_def_header(&f.header) {
                Some(sig) if sig.internal => sig.static_initializer || live.contains(&sig.name),
                _ => true,
            },
            _ => true,
        })
        .collect()
}

fn contains_bytes(hay: &[u8], needle: &[u8]) -> bool {
    let mut i = 0;
    while let Some(rel) = hay[i..].iter().position(|&b| b == needle[0]) {
        let at = i + rel;
        if hay[at..].starts_with(needle) {
            return true;
        }
        i = at + 1;
    }
    false
}

fn symbol_runs(lines: &[String]) -> HashSet<&str> {
    let mut runs = HashSet::default();
    for line in lines {
        let bytes = line.as_bytes();
        let mut i = 0;
        while let Some(rel) = bytes[i..].iter().position(|&b| b == b'@') {
            let at = i + rel;
            let mut end = at + 1;
            while end < bytes.len() && bytes[end] < 0x80 && is_name_char(bytes[end] as char) {
                end += 1;
            }
            runs.insert(&line[at..end]);
            i = end;
        }
    }
    runs
}

fn is_run_symbol(sym: &str) -> bool {
    let bytes = sym.as_bytes();
    bytes.first() == Some(&b'@')
        && bytes[1..]
            .iter()
            .all(|&b| b < 0x80 && is_name_char(b as char))
}

fn find_symbol_at(hay: &[u8], sym: &[u8]) -> Option<usize> {
    let mut i = 0;
    while let Some(rel) = hay[i..].iter().position(|&b| b == b'@') {
        let at = i + rel;
        if hay[at..].starts_with(sym) {
            return Some(at);
        }
        i = at + 1;
    }
    None
}

fn find_dot_inl(hay: &[u8]) -> Option<usize> {
    let mut i = 0;
    while let Some(rel) = hay[i..].iter().position(|&b| b == b'.') {
        let at = i + rel;
        if hay[at..].starts_with(b".inl") {
            return Some(at);
        }
        i = at + 1;
    }
    None
}

fn lines_mention_symbol(lines: &[String], sym: &str) -> bool {
    if sym.as_bytes().first() == Some(&b'@') {
        let sb = sym.as_bytes();
        return lines.iter().any(|l| {
            let lb = l.as_bytes();
            let mut start = 0;
            while let Some(pos) = find_symbol_at(&lb[start..], sb) {
                let after = start + pos + sb.len();
                if l[after..].chars().next().is_none_or(|c| !is_name_char(c)) {
                    return true;
                }
                start = after;
            }
            false
        });
    }
    lines.iter().any(|l| {
        let mut start = 0;
        while let Some(pos) = l[start..].find(sym) {
            let after = start + pos + sym.len();
            if l[after..].chars().next().is_none_or(|c| !is_name_char(c)) {
                return true;
            }
            start = after;
        }
        false
    })
}

fn render(items: &[Item], trailing_newline: bool) -> String {
    let mut lines: Vec<String> = Vec::new();
    for it in items {
        match it {
            Item::Raw(r) => lines.extend(r.iter().cloned()),
            Item::Func(f) => {
                lines.push(f.header.clone());
                lines.extend(f.body.iter().cloned());
                lines.push("}".to_string());
            }
        }
    }
    let mut s = lines.join("\n");
    if trailing_newline {
        s.push('\n');
    }
    s
}

fn render_fast(items: &[Item], trailing_newline: bool) -> String {
    let mut cap = 0usize;
    for it in items {
        match it {
            Item::Raw(r) => {
                for l in r {
                    cap += l.len() + 1;
                }
            }
            Item::Func(f) => {
                cap += f.header.len() + 1;
                for l in &f.body {
                    cap += l.len() + 1;
                }
                cap += 2;
            }
        }
    }
    let mut s = String::with_capacity(cap);
    let mut first = true;
    let mut push_line = |line: &str| {
        if !first {
            s.push('\n');
        }
        first = false;
        s.push_str(line);
    };
    for it in items {
        match it {
            Item::Raw(r) => {
                for l in r {
                    push_line(l);
                }
            }
            Item::Func(f) => {
                push_line(&f.header);
                for l in &f.body {
                    push_line(l);
                }
                push_line("}");
            }
        }
    }
    if trailing_newline {
        s.push('\n');
    }
    s
}

fn internal_callgraph_has_cycle(internal: &HashMap<String, (DefSig, Vec<String>)>) -> bool {
    let mut edges: HashMap<&str, Vec<String>> = HashMap::default();
    for (name, (_, body)) in internal {
        let mut callees = Vec::new();
        for line in body {
            if let Some(c) = parse_call(line) {
                if internal.contains_key(&c.callee) {
                    callees.push(c.callee.clone());
                }
            }
        }
        edges.insert(name.as_str(), callees);
    }
    #[derive(Clone, Copy, PartialEq)]
    enum Color {
        White,
        Grey,
        Black,
    }
    let mut color: HashMap<&str, Color> = internal
        .keys()
        .map(|k| (k.as_str(), Color::White))
        .collect();
    fn dfs<'a>(
        n: &'a str,
        edges: &HashMap<&'a str, Vec<String>>,
        color: &mut HashMap<&'a str, Color>,
    ) -> bool {
        color.insert(n, Color::Grey);
        if let Some(cs) = edges.get(n) {
            for c in cs {
                match color.get(c.as_str()).copied() {
                    Some(Color::Grey) => return true,
                    Some(Color::White) => {
                        let key = edges.keys().find(|k| **k == c.as_str()).copied();
                        if let Some(k) = key {
                            if dfs(k, edges, color) {
                                return true;
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
        color.insert(n, Color::Black);
        false
    }
    let names: Vec<&str> = internal.keys().map(|k| k.as_str()).collect();
    for n in names {
        if color.get(n).copied() == Some(Color::White) && dfs(n, &edges, &mut color) {
            return true;
        }
    }
    false
}

struct PreparedCallee<'a> {
    sig: &'a DefSig,
    body: &'a [String],
    is_leaf: bool,
    local_values: Vec<String>,
    local_labels: Vec<String>,
    emits_local_prefix: bool,
    explicit_entry: Option<&'a str>,
    implicit_entry: Option<String>,
}

impl<'a> PreparedCallee<'a> {
    fn new(sig: &'a DefSig, body: &'a [String]) -> Option<Self> {
        let is_leaf = is_single_block_leaf(body);
        let (local_values, local_labels) = collect_callee_locals(body)?;
        let emits_local_prefix = !is_leaf
            || local_values
                .iter()
                .any(|v| !sig.params.iter().any(|p| p == v));
        let explicit_entry = body
            .iter()
            .find(|line| {
                let line = line.trim();
                !line.is_empty() && !line.starts_with(';')
            })
            .and_then(|line| block_label_id(line));
        let implicit_entry = implicit_entry_block_id(&sig.params, body);
        Some(Self {
            sig,
            body,
            is_leaf,
            local_values,
            local_labels,
            emits_local_prefix,
            explicit_entry,
            implicit_entry,
        })
    }
}

fn find_inlinable_call_from(
    body: &[String],
    start: usize,
    callee: &str,
    selected_pointer: &str,
) -> Option<usize> {
    let callee_bytes = callee.as_bytes();
    let selected_bytes = selected_pointer.as_bytes();
    for (offset, line) in body[start..].iter().enumerate() {
        let lb = line.as_bytes();
        if !contains_bytes(lb, callee_bytes) || !contains_bytes(lb, selected_bytes) {
            continue;
        }
        if let Some(c) = parse_call(line) {
            if c.callee == callee && c.args.iter().any(|argument| argument == selected_pointer) {
                return Some(start + offset);
            }
        }
    }
    None
}

fn inline_body_single_target(
    mut body: Vec<String>,
    first_idx: usize,
    callee: &str,
    prepared: &PreparedCallee<'_>,
    counter: &mut usize,
    emitted_max: &mut usize,
    selected_pointer: &str,
) -> Option<Vec<String>> {
    let mut phi_indices: Vec<usize> = if prepared.is_leaf {
        Vec::new()
    } else {
        body.iter()
            .enumerate()
            .filter_map(|(i, line)| is_phi_line(line).then_some(i))
            .collect()
    };
    let mut budget = 100_000usize;
    let mut next_idx = Some(first_idx);
    while let Some(idx) = next_idx {
        let inserted_len = inline_one_in_place(
            &mut body,
            idx,
            prepared,
            counter,
            emitted_max,
            &mut phi_indices,
        )?;
        budget -= 1;
        if budget == 0 {
            return None;
        }
        next_idx = find_inlinable_call_from(&body, idx + inserted_len, callee, selected_pointer);
    }
    Some(body)
}

fn inline_one_in_place(
    body: &mut Vec<String>,
    idx: usize,
    prepared: &PreparedCallee<'_>,
    counter: &mut usize,
    emitted_max: &mut usize,
    phi_indices: &mut Vec<usize>,
) -> Option<usize> {
    let call = parse_call(&body[idx])?;
    if prepared.sig.params.len() != call.args.len() {
        return None;
    }
    if prepared.is_leaf {
        return inline_single_block_leaf_in_place(body, idx, &call, prepared, counter, emitted_max);
    }

    let k = *counter;
    *counter += 1;
    *emitted_max = (*emitted_max).max(k + 1);
    let prefix = format!(".inl{k}");
    let entry_label = format!("{prefix}.entry");
    let cont_label = format!("{prefix}.cont");

    let mut value_map: HashMap<String, String> =
        HashMap::with_capacity_and_hasher(prepared.local_values.len() + prepared.sig.params.len(), Default::default());
    for v in &prepared.local_values {
        value_map.insert(v.clone(), format!("%{prefix}.{}", &v[1..]));
    }
    for (p, a) in prepared.sig.params.iter().zip(call.args.iter()) {
        value_map.insert(p.clone(), a.clone());
    }

    let mut label_map: HashMap<String, String> =
        HashMap::with_capacity_and_hasher(prepared.local_labels.len() + 1, Default::default());
    for l in &prepared.local_labels {
        label_map.insert(l.clone(), format!("{prefix}.{l}"));
    }
    if let Some(id) = &prepared.implicit_entry {
        label_map.entry(id.clone()).or_insert_with(|| entry_label.clone());
    }

    let mut renamed: Vec<String> = Vec::with_capacity(prepared.body.len() + 1);
    let mut returns: Vec<(String, String)> = Vec::new();
    let entry_target = match prepared.explicit_entry {
        Some(bare) => label_map
            .get(bare)
            .cloned()
            .unwrap_or_else(|| bare.to_string()),
        None => entry_label.clone(),
    };
    let mut cur_block = entry_target.clone();
    if prepared.explicit_entry.is_none() {
        renamed.push(format!("{entry_label}:"));
    }
    for line in prepared.body {
        if let Some(bare) = block_label_id(line) {
            let mapped = label_map
                .get(bare)
                .cloned()
                .unwrap_or_else(|| bare.to_string());
            cur_block = mapped;
            renamed.push(rename_line(line, &value_map, &label_map));
            continue;
        }
        if let Some(ret) = parse_ret(line) {
            match ret {
                RetKind::Value(_ty, val) => {
                    let renamed_val = substitute_value_token(&val, &value_map);
                    returns.push((renamed_val, cur_block.clone()));
                }
                RetKind::Void => {
                    returns.push((String::new(), cur_block.clone()));
                }
            }
            let indent = leading_ws(line);
            renamed.push(format!("{indent}br label %{cont_label}"));
            continue;
        }
        renamed.push(rename_line(line, &value_map, &label_map));
    }

    let call_indent = leading_ws(&body[idx]).to_string();
    let mut return_rename: Option<(&str, String)> = None;
    let mut return_phi: Option<String> = None;
    if let Some(result) = &call.result {
        let non_void: Vec<&(String, String)> =
            returns.iter().filter(|(v, _)| !v.is_empty()).collect();
        if non_void.is_empty() {
            return None;
        }
        if non_void.len() == 1 {
            return_rename = Some((result.as_str(), non_void[0].0.clone()));
        } else {
            let ret_ty = if !call.ret_ty.is_empty() {
                call.ret_ty.as_str()
            } else {
                prepared.sig.ret_ty.as_str()
            };
            if ret_ty.is_empty() {
                return None;
            }
            let arms: Vec<String> = non_void
                .iter()
                .map(|(v, blk)| format!("[ {v}, %{blk} ]"))
                .collect();
            return_phi = Some(format!(
                "{call_indent}{result} = phi {ret_ty} {}",
                arms.join(", ")
            ));
        }
    }

    if let Some(bcall) = enclosing_block_label(&body[..idx]) {
        for &p in phi_indices.iter() {
            relabel_phi_preds_in_place(&mut body[p], &bcall, &cont_label);
        }
    }

    let mut inserted = Vec::with_capacity(renamed.len() + 3);
    inserted.push(format!("{call_indent}br label %{entry_target}"));
    inserted.extend(renamed);
    inserted.push(format!("{cont_label}:"));
    if let Some(phi_line) = return_phi {
        inserted.push(phi_line);
    }
    let inserted_len = inserted.len();
    let delta = inserted_len as isize - 1;
    for p in phi_indices.iter_mut() {
        if *p > idx {
            *p = (*p as isize + delta) as usize;
        }
    }
    for (off, line) in inserted.iter().enumerate() {
        if is_phi_line(line) {
            phi_indices.push(idx + off);
        }
    }

    body.splice(idx..idx + 1, inserted);
    if let Some((from, to)) = return_rename {
        for line in &mut body[idx + inserted_len..] {
            rename_single_value_in_place(line, from, &to);
        }
    }
    Some(inserted_len)
}

fn inline_single_block_leaf_in_place(
    body: &mut Vec<String>,
    idx: usize,
    call: &CallSite,
    prepared: &PreparedCallee<'_>,
    counter: &mut usize,
    emitted_max: &mut usize,
) -> Option<usize> {
    let k = *counter;
    *counter += 1;
    if prepared.emits_local_prefix {
        *emitted_max = (*emitted_max).max(k + 1);
    }
    let prefix = format!(".inl{k}");
    let mut value_map = HashMap::with_capacity_and_hasher(
        prepared.local_values.len() + prepared.sig.params.len(),
        Default::default(),
    );
    for value in &prepared.local_values {
        value_map.insert(value.clone(), format!("%{prefix}.{}", &value[1..]));
    }
    for (parameter, argument) in prepared.sig.params.iter().zip(&call.args) {
        value_map.insert(parameter.clone(), argument.clone());
    }

    let empty_labels = HashMap::default();
    let mut replacement = Vec::with_capacity(prepared.body.len());
    let mut returned = None;
    for line in prepared.body {
        if block_label_id(line).is_some() {
            continue;
        }
        if let Some(ret) = parse_ret(line) {
            returned = Some(match ret {
                RetKind::Value(_, value) => substitute_value_token(&value, &value_map),
                RetKind::Void => String::new(),
            });
            continue;
        }
        replacement.push(rename_line(line, &value_map, &empty_labels));
    }
    let returned = returned?;
    if call.result.is_some() && returned.is_empty() {
        return None;
    }
    let inserted_len = replacement.len();
    body.splice(idx..idx + 1, replacement);
    if let Some(result) = &call.result {
        for line in &mut body[idx + inserted_len..] {
            rename_single_value_in_place(line, result, &returned);
        }
    }
    Some(inserted_len)
}

fn relabel_phi_preds_in_place(line: &mut String, bcall: &str, cont: &str) {
    if !contains_bytes(line.as_bytes(), bcall.as_bytes()) || !is_phi_line(line) {
        return;
    }
    let mut out = String::with_capacity(line.len() + cont.len());
    let mut matched = false;
    let mut rest = line.as_str();
    loop {
        let Some(open) = rest.find('[') else {
            out.push_str(rest);
            break;
        };
        out.push_str(&rest[..=open]);
        let after = &rest[open + 1..];
        let Some(close) = after.find(']') else {
            out.push_str(after);
            break;
        };
        let inner = &after[..close];
        let parts = split_top_level(inner, ',');
        if parts.len() == 2 {
            let val = parts[0].trim();
            let lbl = parts[1].trim();
            let lbl_bare = lbl.strip_prefix('%').unwrap_or(lbl);
            if lbl_bare == bcall {
                matched = true;
                out.push(' ');
                out.push_str(val);
                out.push_str(", %");
                out.push_str(cont);
                out.push(' ');
            } else {
                out.push_str(inner);
            }
        } else {
            out.push_str(inner);
        }
        out.push(']');
        rest = &after[close + 1..];
    }
    if matched {
        *line = out;
    }
}

fn inline_body_to_fixpoint(
    mut body: Vec<String>,
    internal: &HashMap<String, (DefSig, Vec<String>)>,
    counter: &mut usize,
    selected_pointer: Option<&str>,
) -> Option<Vec<String>> {
    let mut budget = 100_000usize;
    loop {
        let Some(idx) = find_inlinable_call(&body, internal, selected_pointer) else {
            return Some(body);
        };
        body = inline_one(body, idx, internal, counter, selected_pointer.is_some())?;
        budget -= 1;
        if budget == 0 {
            return None;
        }
    }
}

fn find_inlinable_call(
    body: &[String],
    internal: &HashMap<String, (DefSig, Vec<String>)>,
    selected_pointer: Option<&str>,
) -> Option<usize> {
    for (i, line) in body.iter().enumerate() {
        if let Some(c) = parse_call(line) {
            if internal.contains_key(&c.callee)
                && selected_pointer
                    .is_none_or(|selected| c.args.iter().any(|argument| argument == selected))
            {
                return Some(i);
            }
        }
    }
    None
}

fn inline_one(
    body: Vec<String>,
    idx: usize,
    internal: &HashMap<String, (DefSig, Vec<String>)>,
    counter: &mut usize,
    preserve_caller_cfg: bool,
) -> Option<Vec<String>> {
    let call = parse_call(&body[idx])?;
    let (sig, callee_body) = internal.get(&call.callee)?;
    if sig.params.len() != call.args.len() {
        return None;
    }
    if preserve_caller_cfg && is_single_block_leaf(callee_body) {
        return inline_single_block_leaf(body, idx, &call, sig, callee_body, counter);
    }

    let k = *counter;
    *counter += 1;
    let prefix = format!(".inl{k}");
    let entry_label = format!("{prefix}.entry");
    let cont_label = format!("{prefix}.cont");

    let (local_values, local_labels) = collect_callee_locals(callee_body)?;

    let mut value_map: HashMap<String, String> = HashMap::default();
    for (p, a) in sig.params.iter().zip(call.args.iter()) {
        value_map.insert(p.clone(), a.clone());
    }
    for v in &local_values {
        if value_map.contains_key(v) {
            value_map.insert(v.clone(), format!("%{prefix}.{}", &v[1..]));
        } else {
            value_map.insert(v.clone(), format!("%{prefix}.{}", &v[1..]));
        }
    }
    for (p, a) in sig.params.iter().zip(call.args.iter()) {
        value_map.insert(p.clone(), a.clone());
    }

    let mut label_map: HashMap<String, String> = HashMap::default();
    for l in &local_labels {
        label_map.insert(l.clone(), format!("{prefix}.{l}"));
    }
    if let Some(id) = implicit_entry_block_id(&sig.params, callee_body) {
        label_map.entry(id).or_insert_with(|| entry_label.clone());
    }

    let mut renamed: Vec<String> = Vec::new();
    let mut returns: Vec<(String, String)> = Vec::new();
    let explicit_entry = callee_body
        .iter()
        .find(|line| {
            let line = line.trim();
            !line.is_empty() && !line.starts_with(';')
        })
        .and_then(|line| block_label_id(line));
    // A callee whose first block has its own label (Apple's GL compiler names it allocaBlock) is entered through that
    // label as renamed; only an unlabelled entry gets the synthesized one. Branching to the synthesized label in both
    // cases left `br label %.inlN.entry` without a target unless the callee's entry happened to be called `entry`.
    let entry_target = match explicit_entry {
        Some(bare) => label_map
            .get(bare)
            .cloned()
            .unwrap_or_else(|| bare.to_string()),
        None => entry_label.clone(),
    };
    let mut cur_block = entry_target.clone();
    if explicit_entry.is_none() {
        renamed.push(format!("{entry_label}:"));
    }
    for line in callee_body {
        if let Some(bare) = block_label_id(line) {
            let mapped = label_map
                .get(bare)
                .cloned()
                .unwrap_or_else(|| bare.to_string());
            cur_block = mapped;
            renamed.push(rename_line(line, &value_map, &label_map));
            continue;
        }
        if let Some(ret) = parse_ret(line) {
            match ret {
                RetKind::Value(_ty, _val) => {
                    let renamed_val = substitute_value_token(&_val, &value_map);
                    returns.push((renamed_val, cur_block.clone()));
                }
                RetKind::Void => {
                    returns.push((String::new(), cur_block.clone()));
                }
            }
            let indent = leading_ws(line);
            renamed.push(format!("{indent}br label %{cont_label}"));
            continue;
        }
        renamed.push(rename_line(line, &value_map, &label_map));
    }

    let bcall_label = enclosing_block_label(&body[..idx]);
    // The call's block ends in the continuation block now, so every edge it had leaves from there: phis naming it as a
    // predecessor are relabelled wherever they are, including loop headers above the call (a loop whose body was a
    // call kept its back-edge value under the old label, the emitter dropped it, and the loop never advanced: Blender
    // Eevee's light loop hung the GPU). The call's own block keeps its label for the lines before the call.
    let before: Vec<String> = body[..idx]
        .iter()
        .map(|l| relabel_phi_preds(l, bcall_label.as_deref(), &cont_label))
        .collect();
    let after: Vec<String> = body[idx + 1..].to_vec();

    let mut after_relabeled: Vec<String> = after
        .iter()
        .map(|l| relabel_phi_preds(l, bcall_label.as_deref(), &cont_label))
        .collect();

    let mut new_body: Vec<String> = Vec::with_capacity(body.len() + renamed.len() + 4);
    new_body.extend(before);
    let call_indent = leading_ws(&body[idx]);
    new_body.push(format!("{call_indent}br label %{entry_target}"));
    new_body.extend(renamed);
    new_body.push(format!("{cont_label}:"));
    if let Some(result) = &call.result {
        let non_void: Vec<&(String, String)> =
            returns.iter().filter(|(v, _)| !v.is_empty()).collect();
        if non_void.is_empty() {
            return None;
        }
        if non_void.len() == 1 {
            let mut return_value = HashMap::default();
            return_value.insert(result.clone(), non_void[0].0.clone());
            for line in &mut after_relabeled {
                *line = rename_line(line, &return_value, &HashMap::default());
            }
        } else {
            let ret_ty = if !call.ret_ty.is_empty() {
                call.ret_ty.clone()
            } else {
                sig.ret_ty.clone()
            };
            if ret_ty.is_empty() {
                return None;
            }
            let arms: Vec<String> = non_void
                .iter()
                .map(|(v, blk)| format!("[ {v}, %{blk} ]"))
                .collect();
            new_body.push(format!(
                "{call_indent}{result} = phi {ret_ty} {}",
                arms.join(", ")
            ));
        }
    }
    new_body.extend(after_relabeled);

    Some(new_body)
}

fn inline_single_block_leaf(
    body: Vec<String>,
    idx: usize,
    call: &CallSite,
    sig: &DefSig,
    callee_body: &[String],
    counter: &mut usize,
) -> Option<Vec<String>> {
    let prefix = format!(".inl{}", *counter);
    *counter += 1;
    let (local_values, _) = collect_callee_locals(callee_body)?;
    let mut value_map = HashMap::default();
    for (parameter, argument) in sig.params.iter().zip(&call.args) {
        value_map.insert(parameter.clone(), argument.clone());
    }
    for value in local_values {
        value_map.insert(value.clone(), format!("%{prefix}.{}", &value[1..]));
    }
    for (parameter, argument) in sig.params.iter().zip(&call.args) {
        value_map.insert(parameter.clone(), argument.clone());
    }

    let mut replacement = Vec::new();
    let mut returned = None;
    for line in callee_body {
        if block_label_id(line).is_some() {
            continue;
        }
        if let Some(ret) = parse_ret(line) {
            returned = Some(match ret {
                RetKind::Value(_, value) => substitute_value_token(&value, &value_map),
                RetKind::Void => String::new(),
            });
            continue;
        }
        replacement.push(rename_line(line, &value_map, &HashMap::default()));
    }
    let returned = returned?;
    let mut after = body[idx + 1..].to_vec();
    if let Some(result) = &call.result {
        if returned.is_empty() {
            return None;
        }
        let result_map = crate::fxhash::map_from([(result.clone(), returned)]);
        for line in &mut after {
            *line = rename_line(line, &result_map, &HashMap::default());
        }
    }
    let mut new_body = Vec::with_capacity(body.len() + replacement.len());
    new_body.extend_from_slice(&body[..idx]);
    new_body.extend(replacement);
    new_body.extend(after);
    Some(new_body)
}

fn is_single_block_leaf(body: &[String]) -> bool {
    body.iter()
        .filter(|line| block_label_id(line).is_some())
        .count()
        <= 1
        && body.iter().filter(|line| parse_ret(line).is_some()).count() == 1
        && !body.iter().any(|line| {
            let line = line.trim_start();
            line.starts_with("br ")
                || line.starts_with("switch ")
                || line.starts_with("indirectbr ")
                || line.starts_with("unreachable")
        })
}

fn substitute_value_token(tok: &str, value_map: &HashMap<String, String>) -> String {
    if let Some(rep) = value_map.get(tok) {
        rep.clone()
    } else {
        tok.to_string()
    }
}

enum RetKind {
    Value(String, String),
    Void,
}

fn parse_ret(line: &str) -> Option<RetKind> {
    let t = line.trim();
    let rest = t.strip_prefix("ret")?;
    if !rest.starts_with(char::is_whitespace) {
        return None;
    }
    let rest = rest.trim();
    if rest == "void" {
        return Some(RetKind::Void);
    }
    let toks = super::lex::split_top_level_whitespace(rest);
    if toks.len() < 2 {
        return None;
    }
    let val = (*toks.last()?).to_string();
    let ty = toks[..toks.len() - 1].join(" ");
    Some(RetKind::Value(ty, val))
}

fn leading_ws(line: &str) -> &str {
    &line[..line.len() - line.trim_start().len()]
}

fn block_label_id(line: &str) -> Option<&str> {
    let rest = line.trim_start();
    let colon = rest.find(':')?;
    let ident = &rest[..colon];
    if ident.is_empty() {
        return None;
    }
    let bare = ident.strip_prefix('%').unwrap_or(ident);
    if !bare.chars().all(is_name_char) {
        return None;
    }
    let after = rest[colon + 1..].trim_start();
    if !after.is_empty() && !after.starts_with(';') {
        return None;
    }
    Some(bare)
}

fn collect_callee_locals(body: &[String]) -> Option<(Vec<String>, Vec<String>)> {
    let mut values: Vec<String> = Vec::new();
    let mut labels: Vec<String> = Vec::new();
    let mut seen_v: HashSet<String> = HashSet::default();
    let mut seen_l: HashSet<String> = HashSet::default();
    for line in body {
        if let Some(bare) = block_label_id(line) {
            if seen_l.insert(bare.to_string()) {
                labels.push(bare.to_string());
            }
            continue;
        }
        if let Some(lhs) = def_lhs(line) {
            if seen_v.insert(lhs.to_string()) {
                values.push(lhs.to_string());
            }
        }
    }
    Some((values, labels))
}

fn implicit_entry_block_id(params: &[String], body: &[String]) -> Option<String> {
    for line in body {
        let t = line.trim();
        if t.is_empty() || t.starts_with(';') {
            continue;
        }
        if block_label_id(line).is_some() {
            return None;
        }
        break;
    }
    let mut ids: Vec<u32> = Vec::with_capacity(params.len());
    for p in params {
        let bare = p.strip_prefix('%')?;
        if let Ok(id) = bare.parse::<u32>() {
            ids.push(id);
        }
    }
    ids.sort_unstable();
    if ids.iter().enumerate().any(|(i, id)| *id != i as u32) {
        return None;
    }
    Some(ids.len().to_string())
}

fn def_lhs(line: &str) -> Option<&str> {
    let t = line.trim();
    let eq = t.find(" = ")?;
    let lhs = t[..eq].trim();
    lhs.starts_with('%').then_some(lhs)
}

fn enclosing_block_label(before: &[String]) -> Option<String> {
    for line in before.iter().rev() {
        if let Some(bare) = block_label_id(line) {
            return Some(bare.to_string());
        }
    }
    None
}

fn relabel_phi_preds(line: &str, bcall: Option<&str>, cont: &str) -> String {
    let Some(bcall) = bcall else {
        return line.to_string();
    };
    if !is_phi_line(line) {
        return line.to_string();
    }
    let mut out = String::with_capacity(line.len());
    let mut rest = line;
    loop {
        let Some(open) = rest.find('[') else {
            out.push_str(rest);
            break;
        };
        out.push_str(&rest[..=open]);
        let after = &rest[open + 1..];
        let Some(close) = after.find(']') else {
            out.push_str(after);
            break;
        };
        let inner = &after[..close];
        let parts = split_top_level(inner, ',');
        if parts.len() == 2 {
            let val = parts[0].trim();
            let lbl = parts[1].trim();
            let lbl_bare = lbl.strip_prefix('%').unwrap_or(lbl);
            if lbl_bare == bcall {
                out.push_str(&format!(" {val}, %{cont} "));
            } else {
                out.push_str(inner);
            }
        } else {
            out.push_str(inner);
        }
        out.push(']');
        rest = &after[close + 1..];
    }
    out
}

fn is_phi_line(line: &str) -> bool {
    if let Some(eq) = line.trim().find(" = ") {
        let rhs = line.trim()[eq + 3..].trim_start();
        return rhs.starts_with("phi ") || rhs == "phi";
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn repeated_inlining_starts_after_existing_namespace() {
        let source = "%x.inl2.value = add i32 1, 2\n.inl17.block:\n  ret void\n";
        assert_eq!(next_inline_ordinal(source), 18);
        assert_eq!(next_inline_ordinal("define void @f() { ret void }\n"), 0);
    }

    #[test]
    fn rename_is_token_accurate() {
        let mut vm = HashMap::default();
        vm.insert("%1".to_string(), "%.inl0.1".to_string());
        let line = "  %10 = add i32 %1, %11";
        let out = rename_line(line, &vm, &HashMap::default());
        assert_eq!(out, "  %10 = add i32 %.inl0.1, %11", "got: {out}");
    }

    #[test]
    fn rename_maps_label_positions() {
        let mut lm = HashMap::default();
        lm.insert("5".to_string(), ".inl0.5".to_string());
        let line = "  br label %5";
        let out = rename_line(line, &HashMap::default(), &lm);
        assert_eq!(out, "  br label %.inl0.5", "got: {out}");
    }

    #[test]
    fn no_internal_calls_is_identical() {
        let src = "\
define void @main(i32 %0) {
  %1 = add i32 %0, 1
  ret void
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn declared_not_defined_is_not_inlined() {
        let src = "\
declare i32 @helper(i32)
define i32 @main(i32 %0) {
  %1 = call i32 @helper(i32 %0)
  ret i32 %1
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn intrinsic_call_is_not_inlined() {
        let src = "\
declare float @llvm.fabs.f32(float)
define float @main(float %0) {
  %1 = call float @llvm.fabs.f32(float %0)
  ret float %1
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn indirect_call_is_not_inlined() {
        let src = "\
define i32 @main(i32 %0, ptr %fp) {
  %1 = call i32 %fp(i32 %0)
  ret i32 %1
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn call_arguments_preserve_complete_constant_expressions() {
        for (argument, expected) in [
            ("<3 x float> splat (float 0x3FA47AE140000000)", "splat (float 0x3FA47AE140000000)"),
            ("ptr addrspace(1) inttoptr (i64 16 to ptr addrspace(1))", "inttoptr (i64 16 to ptr addrspace(1))"),
            ("ptr getelementptr inbounds ([4 x i32], ptr @table, i64 0, i64 2)", "getelementptr inbounds ([4 x i32], ptr @table, i64 0, i64 2)"),
            ("ptr bitcast (ptr @table to ptr)", "bitcast (ptr @table to ptr)"),
            ("<2 x float> <float 1.0, float 2.0>", "<float 1.0, float 2.0>"),
            ("ptr addrspace(1) noundef nonnull align 16 dereferenceable(32) %buffer", "%buffer"),
            ("float noundef 1.000000e+00", "1.000000e+00"),
            ("[8 x i8] undef", "undef"),
        ] {
            assert_eq!(arg_value_token(argument).as_deref(), Some(expected), "{argument}");
        }
        assert!(arg_value_token("<3 x float> splat (float invalid)").is_none());
        assert!(arg_value_token("i32 unknown (i32 1)").is_none());
    }

    #[test]
    fn inlined_vector_splat_compiles_without_losing_the_constant() {
        let src = r#"
define internal <3 x float> @clearcoat(<3 x float> %color, <3 x float> %f0) {
entry:
  %scaled = fmul fast <3 x float> %color, %f0
  ret <3 x float> %scaled
}
define <3 x float> @main(<3 x float> %color) {
entry:
  %r = call <3 x float> @clearcoat(<3 x float> %color, <3 x float> splat (float 0x3FA47AE140000000))
  ret <3 x float> %r
}
"#;
        let out = inline_nonrecursive_internal_calls(src);
        assert!(!out.contains("call <3 x float> @clearcoat"), "{out}");
        assert!(out.contains("fmul fast <3 x float> %color, splat (float 0x3FA47AE140000000)"), "{out}");
        let bytes = crate::native::emit_vulkan_spirv(&out).expect("emit inlined splat");
        let module = crate::spirv_module::load_bytes(bytes).expect("load SPIR-V");
        assert!(module.all_inst_iter().any(|i| i.class.opcode == spirv::Op::FMul));
        assert!(module.types_global_values.iter().any(|i| {
            i.class.opcode == spirv::Op::Constant
                && i.operands == [crate::spirv_module::Operand::LiteralBit32(0.04f32.to_bits())]
        }), "inlining must retain the clearcoat reflectance");
    }

    #[test]
    fn single_return_value_callee_inlined() {
        let src = "\
define internal i32 @add1(i32 %0) {
  %1 = add i32 %0, 1
  ret i32 %1
}
define i32 @main(i32 %0) {
  %r = call i32 @add1(i32 %0)
  %2 = mul i32 %r, 2
  ret i32 %2
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(!out.contains("call i32 @add1"), "call not removed:\n{out}");
        assert!(
            out.contains(".inl0.1 = add i32 %0, 1"),
            "body not inlined:\n{out}"
        );
        assert!(
            !out.contains("%r = phi i32"),
            "redundant result phi:\n{out}"
        );
        assert!(out.contains(".inl0.cont:"), "no cont block:\n{out}");
        assert!(
            out.contains("br label %.inl0.entry"),
            "no entry branch:\n{out}"
        );
        assert!(
            out.contains("%2 = mul i32 %.inl0.1, 2"),
            "post-call result not forwarded:\n{out}"
        );
    }

    #[test]
    fn void_callee_inlined() {
        let src = "\
define internal void @sideeffect(ptr %0, i32 %1) {
  store i32 %1, ptr %0
  ret void
}
define void @main(ptr %0, i32 %1) {
  call void @sideeffect(ptr %0, i32 %1)
  ret void
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(
            !out.contains("call void @sideeffect"),
            "call not removed:\n{out}"
        );
        assert!(
            out.contains("store i32 %1, ptr %0"),
            "store not inlined:\n{out}"
        );
        assert!(!out.contains("= phi"), "void return should not phi:\n{out}");
        assert!(
            out.contains("br label %.inl0.cont"),
            "ret not turned to branch:\n{out}"
        );
    }

    #[test]
    fn two_return_callee_builds_phi() {
        let src = "\
define internal i32 @sel(i1 %0, i32 %1, i32 %2) {
  br i1 %0, label %t, label %f
t:
  ret i32 %1
f:
  ret i32 %2
}
define i32 @main(i1 %0, i32 %1, i32 %2) {
  %r = call i32 @sel(i1 %0, i32 %1, i32 %2)
  ret i32 %r
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(!out.contains("call i32 @sel"), "call not removed:\n{out}");
        assert!(out.contains("%r = phi i32"), "no merge phi:\n{out}");
        assert!(out.contains("%.inl0.t"), "missing t pred:\n{out}");
        assert!(out.contains("%.inl0.f"), "missing f pred:\n{out}");
        assert_eq!(
            out.matches("br label %.inl0.cont").count(),
            2,
            "want 2 branches to cont:\n{out}"
        );
        assert!(out.contains("[ %1, %.inl0.t ]"), "arm t wrong:\n{out}");
        assert!(out.contains("[ %2, %.inl0.f ]"), "arm f wrong:\n{out}");
    }

    #[test]
    fn transitive_inlining() {
        let src = "\
define internal i32 @inner(i32 %0) {
  %1 = add i32 %0, 1
  ret i32 %1
}
define internal i32 @outer(i32 %0) {
  %1 = call i32 @inner(i32 %0)
  %2 = mul i32 %1, 2
  ret i32 %2
}
define i32 @main(i32 %0) {
  %r = call i32 @outer(i32 %0)
  ret i32 %r
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(
            !out.contains("call i32 @outer"),
            "outer call remains:\n{out}"
        );
        assert!(
            !out.contains("call i32 @inner"),
            "inner call remains:\n{out}"
        );
        let prefixes: crate::fxhash::HashSet<&str> = out
            .match_indices(".inl")
            .filter_map(|(i, _)| out[i..].split('.').nth(1))
            .collect();
        assert!(
            prefixes.len() >= 2,
            "expected >=2 distinct inline prefixes, got {prefixes:?}:\n{out}"
        );
        assert!(
            !out.contains("define internal i32 @outer"),
            "dead @outer not swept:\n{out}"
        );
        assert!(
            !out.contains("define internal i32 @inner"),
            "dead @inner not swept:\n{out}"
        );
        assert!(out.contains("add i32"), "inner body missing:\n{out}");
        assert!(out.contains("mul i32"), "outer body missing:\n{out}");
    }

    #[test]
    fn implicit_entry_id_and_fast_fastcc_are_handled() {
        let src = "\
define internal fast fastcc float @sel(float %0, float %1, float %.a, float %.b, float %2, float %3, float %4, float %5) {
  %7 = fcmp olt float %0, %1
  br i1 %7, label %8, label %9
8:
  br label %9
9:
  %10 = phi float [ %0, %6 ], [ %1, %8 ]
  %11 = fcmp olt float %10, %.a
  br i1 %11, label %12, label %13
12:
  ret float %10
13:
  ret float %.b
}
define float @main(float %0, float %1, float %2, float %3, float %4, float %5, float %6, float %7) {
  %r = call fast fastcc float @sel(float %0, float %1, float %2, float %3, float %4, float %5, float %6, float %7)
  ret float %r
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(
            !out.contains("call fast fastcc"),
            "call not inlined:\n{out}"
        );
        assert!(
            !out.contains("[ %0, %6 ]"),
            "implicit entry id %6 left un-renamed:\n{out}"
        );
        assert!(
            out.contains(".inl0.entry"),
            "entry label not minted:\n{out}"
        );
        assert!(out.contains("%r = phi float"), "result phi missing:\n{out}");
        assert!(
            !out.contains("phi fast fastcc"),
            "cc/fast-math leaked into phi type:\n{out}"
        );
    }

    #[test]
    fn recursive_pair_bails() {
        let src = "\
define internal i32 @a(i32 %0) {
  %1 = call i32 @b(i32 %0)
  ret i32 %1
}
define internal i32 @b(i32 %0) {
  %1 = call i32 @a(i32 %0)
  ret i32 %1
}
define i32 @main(i32 %0) {
  %r = call i32 @a(i32 %0)
  ret i32 %r
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn direct_self_recursion_bails() {
        let src = "\
define internal i32 @rec(i32 %0) {
  %1 = call i32 @rec(i32 %0)
  ret i32 %1
}
define i32 @main(i32 %0) {
  %r = call i32 @rec(i32 %0)
  ret i32 %r
}
";
        assert_eq!(inline_nonrecursive_internal_calls(src), src);
    }

    #[test]
    fn multiblock_callee_labels_prefixed() {
        let src = "\
define internal i32 @clamp(i32 %0) {
  %1 = icmp slt i32 %0, 0
  br i1 %1, label %neg, label %pos
neg:
  br label %done
pos:
  br label %done
done:
  %2 = phi i32 [ 0, %neg ], [ %0, %pos ]
  ret i32 %2
}
define i32 @main(i32 %0) {
  %r = call i32 @clamp(i32 %0)
  ret i32 %r
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(!out.contains("call i32 @clamp"), "call remains:\n{out}");
        assert!(
            out.contains("phi i32 [ 0, %.inl0.neg ], [ %0, %.inl0.pos ]"),
            "inner phi not renamed:\n{out}"
        );
        assert!(out.contains(".inl0.neg:"), "neg label missing:\n{out}");
        assert!(out.contains(".inl0.done:"), "done label missing:\n{out}");
    }

    #[test]
    fn loop_header_phi_above_the_call_is_relabelled_to_cont() {
        let ll = r#"
define void @k(i32 %n) {
entry:
  br label %head

head:
  %i = phi i32 [ 0, %entry ], [ %next, %body ]
  %done = icmp eq i32 %i, %n
  br i1 %done, label %exit, label %body

body:
  %next = add i32 %i, 1
  call void @f(i32 %i)
  br label %head

exit:
  ret void
}

define internal void @f(i32 %x) {
entry:
  ret void
}
"#;
        let out = inline_nonrecursive_internal_calls(ll);
        assert!(!out.contains("[ %next, %body ]"), "the back-edge value still names the split block:\n{out}");
        assert!(out.contains(".cont ]"), "the back edge comes from the continuation block:\n{out}");
    }

    #[test]
    fn a_switch_becomes_an_else_if_chain_and_one_with_a_phi_target_stays() {
        let mut f = FuncBlock {
            header: "define void @k(i32 %t) {".to_string(),
            body: "entry:
  switch i32 %t, label %out [
    i32 12, label %hit
    i32 10, label %hit
  ]
hit:
  switch i32 %t, label %out [
    i32 3, label %merge
    i32 4, label %merge
  ]
merge:
  %p = phi i32 [ 0, %hit ], [ 0, %hit ]
  br label %out
out:
  ret void"
                .lines()
                .map(str::to_string)
                .collect(),
        };
        assert!(fold_switches_to_branches_in(&mut f));
        let text = f.body.join("\n");
        assert!(text.contains("icmp eq i32 %t, 12") && text.contains("icmp eq i32 %t, 10"), "{text}");
        assert!(text.contains("label %hit, label %out"), "the folded branch keeps both targets:\n{text}");
        assert_eq!(text.matches("switch ").count(), 1, "the switch into a phi block is left alone:\n{text}");

        let mut g = FuncBlock {
            header: "define void @k(i32 %t) {".to_string(),
            body: "entry:
  switch i32 %t, label %out [
    i32 12, label %a
    i32 10, label %a
    i32 13, label %b
  ]
a:
  br label %out
b:
  br label %out
out:
  ret void"
                .lines()
                .map(str::to_string)
                .collect(),
        };
        assert!(fold_switches_to_branches_in(&mut g));
        let text = g.body.join("\n");
        assert!(!text.contains("switch "), "{text}");
        assert!(text.contains("label %a, label %.swf1.n1") && text.contains(".swf1.n1:"), "{text}");
        assert!(text.contains("icmp eq i32 %t, 13") && text.contains("label %b, label %out"), "{text}");
    }

    #[test]
    fn a_switch_whose_default_opens_with_a_phi_folds_and_the_phi_names_the_last_test_block() {
        // MPS's depthwise convolution: case 7 falls through into case 8, and the default merges with a phi
        let mut f = FuncBlock {
            header: "define void @k(i32 %t) {".to_string(),
            body: "entry:
  switch i32 %t, label %out [
    i32 7, label %seven
    i32 8, label %eight
  ]
seven:
  br label %eight
eight:
  br label %out
out:
  %p = phi i32 [ 1, %eight ], [ %t, %entry ]
  ret void"
                .lines()
                .map(str::to_string)
                .collect(),
        };
        assert!(fold_switches_to_branches_in(&mut f));
        let text = f.body.join("\n");
        assert!(!text.contains("switch "), "{text}");
        assert!(text.contains("label %eight, label %out"), "the last test block takes the default edge:\n{text}");
        assert!(text.contains("[ %t, %.swf1.n1 ]"), "the phi names the block the default edge now comes from:\n{text}");
        assert!(!text.contains("[ %t, %entry ]"), "{text}");
    }

    #[test]
    fn a_phi_of_one_value_from_every_edge_becomes_that_value_and_a_real_merge_stays() {
        let mut f = FuncBlock {
            header: "define void @k(ptr addrspace(2) %buf, i32 %n) {".to_string(),
            body: "entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %p = phi ptr addrspace(2) [ %buf, %entry ], [ %buf, %loop ]
  %next = add i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %out, label %loop
out:
  %v = load i32, ptr addrspace(2) %p, align 4
  ret void"
                .lines()
                .map(str::to_string)
                .collect(),
        };
        assert!(fold_single_value_phis_in(&mut f));
        let text = f.body.join("\n");
        assert!(!text.contains("%p = phi") && text.contains("load i32, ptr addrspace(2) %buf"), "{text}");
        assert!(text.contains("%i = phi i32 [ 0, %entry ], [ %next, %loop ]"), "the counter is a real merge:\n{text}");
    }

    #[test]
    fn a_sample_through_a_nine_way_sampler_phi_is_made_once_per_sampler() {
        // Apple's GL resolving a sampler2D argument (Complementary's GetReflection) by a switch
        // over nine samplers
        let params: Vec<String> = (0..9).map(|k| format!("ptr addrspace(2) %s{k}")).collect();
        let cases: String = (1..9).map(|k| format!("    i32 {k}, label %c{k}\n")).collect();
        let arms: String = (1..9).map(|k| format!("c{k}:\n  br label %after\n")).collect();
        let incoming: Vec<String> = std::iter::once("[ %s0, %entry ]".to_string())
            .chain((1..9).map(|k| format!("[ %s{k}, %c{k} ]")))
            .collect();
        let mut f = FuncBlock {
            header: format!(
                "define <4 x float> @r(ptr addrspace(1) %t, {}, i32 %k) {{",
                params.join(", ")
            ),
            body: format!(
                "entry:\n  switch i32 %k, label %after [\n{cases}  ]\n{arms}after:\n  %smp = phi ptr addrspace(2) {}\n  \
                 %r = call {{ <4 x float>, i8 }} @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %smp, i32 0)\n  \
                 %v = extractvalue {{ <4 x float>, i8 }} %r, 0\n  ret <4 x float> %v",
                incoming.join(", ")
            )
            .lines()
            .map(str::to_string)
            .collect(),
        };
        assert!(split_sampler_phi_samples_in(&mut f));
        let text = f.body.join("\n");
        assert!(!text.contains("phi ptr addrspace(2)"), "{text}");
        for k in 0..9 {
            assert!(
                text.contains(&format!("ptr addrspace(2) %s{k}, i32 0)")),
                "a read of %s{k}:\n{text}"
            );
        }
        assert_eq!(text.matches(" = icmp eq i32 ").count(), 8, "{text}");
        assert!(text.contains("%r = select i1 "), "{text}");
    }

    #[test]
    fn caller_phi_pred_relabeled_to_cont() {
        let src = "\
define internal i32 @id(i32 %0) {
  ret i32 %0
}
define i32 @main(i32 %0) {
entry:
  br label %loop
loop:
  %r = call i32 @id(i32 %0)
  %next = add i32 %r, 1
  %acc = phi i32 [ 0, %entry ], [ %next, %loop ]
  br label %loop
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(
            out.contains("[ %next, %.inl0.cont ]"),
            "phi pred not relabeled to cont:\n{out}"
        );
        assert!(out.contains("[ 0, %entry ]"), "entry arm changed:\n{out}");
    }

    #[test]
    fn caller_phi_pred_before_call_value_relabeled_to_cont() {
        let src = "\
define internal i32 @helper(i32 %0) {
  ret i32 %0
}
define i32 @main(i32 %0, i1 %c) {
entry:
  br label %bcall
bcall:
  %pre = add i32 %0, 7
  %r = call i32 @helper(i32 %0)
  br i1 %c, label %taken, label %merge
taken:
  br label %merge
merge:
  %m = phi i32 [ %pre, %bcall ], [ %r, %taken ]
  ret i32 %m
}
";
        let out = inline_nonrecursive_internal_calls(src);
        assert!(!out.contains("call i32 @helper"), "call remains:\n{out}");
        assert!(
            out.contains("[ %pre, %.inl0.cont ]"),
            "before-call value's phi pred not relabeled to cont:\n{out}"
        );
        assert!(
            !out.contains("[ %pre, %bcall ]"),
            "stale %bcall phi predecessor survived:\n{out}"
        );
    }

    #[test]
    fn pointer_select_consumer_inline_is_structurally_planned() {
        let src = r#"
@fallback = internal addrspace(2) global i32 0
@fc_default = internal addrspace(2) global i8 0

define internal void @_GLOBAL__sub_I_defaults() section "air.static_init" {
entry:
  store i8 1, ptr addrspace(2) @fc_default
  ret void
}

define internal i32 @consume(ptr addrspace(2) %pointer, i1 %branch) {
entry:
  br i1 %branch, label %left, label %right
left:
  %value = load i32, ptr addrspace(2) %pointer
  ret i32 %value
right:
  ret i32 0
}

define internal i32 @unrelated(i32 %value) {
entry:
  %sum = add i32 %value, 1
  ret i32 %sum
}

define internal i32 @consume_leaf(ptr addrspace(2) %pointer) {
entry:
  %value = load i32, ptr addrspace(2) %pointer
  ret i32 %value
}

define i32 @main(ptr addrspace(2) %runtime, i1 %choose) {
entry:
  %first = select i1 %choose, ptr addrspace(2) %runtime, ptr addrspace(2) @fallback
  %selected = select i1 %choose, ptr addrspace(2) @fallback, ptr addrspace(2) %first
  %leaf = call i32 @consume_leaf(ptr addrspace(2) %selected)
  %consumed = call i32 @consume(ptr addrspace(2) %selected, i1 %choose)
  %sum = add i32 %leaf, %consumed
  %other = call i32 @unrelated(i32 %sum)
  ret i32 %other
}
"#;
        let plan = inline_pointer_select_consumers(src, Some("main"));
        let out = &plan.source;
        assert!(plan.requires_relooper);
        assert!(!out.contains("call i32 @consume"), "{out}");
        assert!(out.contains("call i32 @unrelated"), "{out}");
        assert!(out.contains("define internal i32 @unrelated"), "{out}");
        assert!(
            out.contains("define internal void @_GLOBAL__sub_I_defaults"),
            "implicit constructor root was swept:\n{out}"
        );
        assert!(out.contains(".left:"), "{out}");

        assert!(!out.contains("call i32 @consume_leaf"), "{out}");
    }

    #[test]
    fn linear_pointer_select_inlining_matches_legacy_output() {
        let src = r#"@fallback = addrspace(2) constant [4 x i32] zeroinitializer

define internal i32 @leaf_pass(ptr addrspace(2) %p) {
entry:
  %v = load i32, ptr addrspace(2) %p
  ret i32 %v
}

define internal i32 @leaf_trivial(ptr addrspace(2) %p) {
entry:
  ret i32 7
}

define internal i32 @branch_consume(ptr addrspace(2) %p, i1 %c) {
entry:
  br i1 %c, label %a, label %b
a:
  %x = load i32, ptr addrspace(2) %p
  ret i32 %x
b:
  ret i32 0
}

define internal i32 @unused_helper(i32 %x) {
entry:
  ret i32 %x
}

define i32 @main(ptr addrspace(2) %rt, i1 %c) {
entry:
  %s1 = select i1 %c, ptr addrspace(2) %rt, ptr addrspace(2) @fallback
  %s2 = select i1 %c, ptr addrspace(2) @fallback, ptr addrspace(2) %s1
  br label %loop
loop:
  %acc = phi i32 [ 0, %entry ], [ %next, %loop ]
  %t0 = call i32 @leaf_trivial(ptr addrspace(2) %s1)
  %t1 = call i32 @leaf_pass(ptr addrspace(2) %s1)
  %t2 = call i32 @branch_consume(ptr addrspace(2) %s1, i1 %c)
  %t3 = call i32 @branch_consume(ptr addrspace(2) %s2, i1 %c)
  %t4 = call i32 @leaf_pass(ptr addrspace(2) %s2)
  %sum0 = add i32 %acc, %t0
  %sum1 = add i32 %sum0, %t1
  %sum2 = add i32 %sum1, %t2
  %sum3 = add i32 %sum2, %t3
  %next = add i32 %sum3, %t4
  br i1 %c, label %loop, label %exit
exit:
  %out = phi i32 [ %next, %loop ]
  ret i32 %out
}
"#;
        let linear = inline_pointer_select_consumers_linear(src, Some("main"));
        let legacy = inline_pointer_select_consumers_legacy(src, Some("main"));
        assert_eq!(linear.requires_relooper, legacy.requires_relooper);
        assert_eq!(linear.source, legacy.source);
        let linear_all = inline_pointer_select_consumers_linear(src, None);
        let legacy_all = inline_pointer_select_consumers_legacy(src, None);
        assert_eq!(linear_all.requires_relooper, legacy_all.requires_relooper);
        assert_eq!(linear_all.source, legacy_all.source);
    }
}

#[cfg(test)]
mod b52_equiv_tests {
    use super::*;

    fn old_lines_mention_symbol(lines: &[String], sym: &str) -> bool {
        lines.iter().any(|l| {
            let mut start = 0;
            while let Some(pos) = l[start..].find(sym) {
                let after = start + pos + sym.len();
                if l[after..].chars().next().is_none_or(|c| !is_name_char(c)) {
                    return true;
                }
                start = after;
            }
            false
        })
    }

    #[test]
    fn symbol_runs_and_the_at_scan_answer_exactly_what_str_find_answered() {
        let lines: Vec<String> = [
            "  %r = call float @foo(float %x)",
            "  call void @foo.bar()",
            "x@foo",
            "@foo",
            "@foo-1 @foo$ @@foo",
            "@foo\u{e9} tail",
            "store ptr @\"quoted name\", ptr %p",
            "",
            "@",
            "@ @foo2",
            "@fo",
        ]
        .iter()
        .map(|s| s.to_string())
        .collect();
        let syms = [
            "@foo",
            "@foo.bar",
            "@foo-1",
            "@foo$",
            "@foo2",
            "@",
            "@fo",
            "@bar",
            "@\"quoted name\"",
        ];
        let mut sets: Vec<Vec<String>> = lines.iter().map(|l| vec![l.clone()]).collect();
        sets.push(lines.clone());
        let (mut hits, mut misses, mut via_runs) = (0, 0, 0);
        for set in &sets {
            let runs = symbol_runs(set);
            for sym in syms {
                let want = old_lines_mention_symbol(set, sym);
                assert_eq!(
                    lines_mention_symbol(set, sym),
                    want,
                    "at-scan {sym} in {set:?}"
                );
                if is_run_symbol(sym) {
                    assert_eq!(runs.contains(sym), want, "runs {sym} in {set:?}");
                    via_runs += 1;
                }
                if want {
                    hits += 1;
                } else {
                    misses += 1;
                }
            }
        }
        assert!(
            !is_run_symbol("@\"quoted name\"") && is_run_symbol("@foo.bar") && is_run_symbol("@")
        );
        assert!(!is_run_symbol("foo") && !is_run_symbol("@foo\u{e9}"));
        assert!(
            hits >= 10 && misses >= 10 && via_runs >= 80,
            "hits {hits}, misses {misses}, via_runs {via_runs}"
        );
    }

    #[test]
    fn contains_bytes_finds_every_placement_and_parse_call_still_parses_calls() {
        assert!(contains_bytes(b"call ", b"call "));
        assert!(contains_bytes(b"ccall x", b"call "));
        assert!(contains_bytes(b"xx tail call @f()", b"call "));
        assert!(!contains_bytes(b"call", b"call "));
        assert!(!contains_bytes(b"", b"call "));
        assert!(!contains_bytes(b"%r = add i32 %a, %b", b"call "));
        let call = parse_call("  %r = tail call float @foo(float %x)").expect("a call parses");
        assert_eq!(call.callee, "@foo");
        assert!(parse_call("  %r = fadd float %x, %y").is_none());
        assert!(parse_call("  %r = callx float @foo(float %x)").is_none());
    }

    #[test]
    fn find_dot_inl_is_the_leftmost_occurrence_str_find_gave() {
        for hay in [
            "",
            ".inl",
            "a.inl3.x",
            "..inl",
            ".in.inl",
            "x.inlq.inl7.",
            ".i",
            "no dots",
        ] {
            assert_eq!(
                find_dot_inl(hay.as_bytes()),
                hay.find(".inl"),
                "hay {hay:?}"
            );
        }
    }
}

/// Inline every internal call, then forward pointer fields of local objects: a field of an `alloca` written once in the
/// entry block with a pointer and only read afterwards has each read replaced by that pointer. This is what an optimizer's
/// scalar replacement does, and what lets the address of a sampler in an argument buffer (Blender stores one per texture in
/// its MTLShaderFragmentImpl object and reads it in `main`) reach the sample call as the buffer address it is. None when
/// nothing changes. Resource-bearing local objects need this before modeling opaque handles;
/// other shapes can also use it when retrying a module that failed as written.
pub(crate) fn inline_and_forward_object_fields(san_ll: &str) -> Option<String> {
    let inlined = try_inline(san_ll, None).unwrap_or_else(|| san_ll.to_string());
    let mut items = parse_items(&inlined)?;
    let named_types = inlined.lines().filter_map(|line| {
        let (name, definition) = line.split_once(" = type ")?;
        Some((name.to_string(), super::parse::parse_type(definition).ok()?))
    }).collect::<HashMap<_, _>>();
    let mut changed = inlined != san_ll;
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        // a second round sees the objects the first one emptied of readers (the texture env) as write-only (#419)
        // a forwarded pointer can be the base of a further field address (#449), so each round re-spells addresses first
        for _ in 0..4 {
            changed |= canonicalize_local_field_addresses_in(f, &named_types);
            if !forward_object_fields_in(f, &named_types) {
                break;
            }
            changed = true;
        }
        changed |= canonicalize_local_field_addresses_in(f, &named_types);
        if fold_switches_to_branches_in(f) {
            changed = true;
        }
        if fold_single_value_phis_in(f) {
            changed = true;
        }
        if split_sampler_phi_samples_in(f) {
            changed = true;
        }
    }
    if !changed {
        return None;
    }
    let mut out = String::with_capacity(inlined.len());
    for item in items {
        match item {
            Item::Raw(lines) => {
                for line in lines {
                    out.push_str(&line);
                    out.push('\n');
                }
            }
            Item::Func(f) => {
                out.push_str(&f.header);
                out.push('\n');
                for line in f.body {
                    out.push_str(&line);
                    out.push('\n');
                }
                out.push_str("}\n");
            }
        }
    }
    Some(out)
}

/// A switch becomes an if/else-if chain, one test block per distinct case target (`if (t == A || t == B) ... else if
/// (t == C) ...` as clang emits it). Once a helper is inlined, the arm that returned no longer ends the function, and the
/// structurizer found no merge for the switch (Blender's Eevee light loop, the inlined light-attenuation helper); the
/// two-way branch is the shape it already merges. A case target opening with a phi keeps its switch (the phi has one entry
/// per case edge), and so does a phi default when the chain would move its edge to a new block.
fn fold_switches_to_branches_in(f: &mut FuncBlock) -> bool {
    let target_has_phi = |body: &[String], target: &str| {
        let Some(at) = body.iter().position(|l| block_label_id(l) == Some(target)) else { return true };
        body[at + 1..].iter().map(|l| l.trim()).find(|l| !l.is_empty() && !l.starts_with(';')).is_some_and(|l| l.contains(" = phi "))
    };
    let mut changed = false;
    let mut i = 0;
    while i < f.body.len() {
        let line = f.body[i].trim();
        let Some(head) = line.strip_prefix("switch ").and_then(|r| r.strip_suffix('[')) else {
            i += 1;
            continue;
        };
        // `switch i32 %sel, label %default [`
        let parsed = head.split_once(", label %").and_then(|(ty_sel, default)| {
            let (ty, sel) = ty_sel.trim().split_once(' ')?;
            Some((ty.to_string(), sel.trim().to_string(), default.trim().to_string()))
        });
        let Some(end) = f.body[i + 1..].iter().position(|l| l.trim() == "]").map(|p| i + 1 + p) else { break };
        let cases: Option<Vec<(String, String)>> = f.body[i + 1..end]
            .iter()
            .map(|l| {
                let (value, target) = l.trim().split_once(", label %")?;
                let value = value.trim().split_once(' ')?.1.trim().to_string();
                Some((value, target.trim().to_string()))
            })
            .collect();
        let (Some((ty, sel, default)), Some(cases)) = (parsed, cases) else {
            i = end + 1;
            continue;
        };
        let mut groups: Vec<(String, Vec<String>)> = Vec::new();
        for (value, target) in &cases {
            match groups.iter_mut().find(|g| &g.0 == target) {
                Some(g) => g.1.push(value.clone()),
                None => groups.push((target.clone(), vec![value.clone()])),
            }
        }
        if groups.is_empty() || groups.iter().any(|g| g.0 == default || target_has_phi(&f.body, &g.0)) {
            i = end + 1;
            continue;
        }
        // A default that opens with phis takes its edge from the chain's last test block instead of the switch block,
        // so their entries for the switch block are renamed. MPS's depthwise convolution (Geekbench) inlines a switch
        // whose case 7 falls through into case 8 and whose default merges with a phi; left a switch, the structurizer
        // found no merge for it.
        let switch_block = f.body[..i]
            .iter()
            .rev()
            .find_map(|l| block_label_id(l).map(str::to_string))
            .or_else(|| (!f.body[..i].iter().any(|l| block_label_id(l).is_some())).then(|| "entry".to_string()));
        let default_phi_edge = groups.len() > 1 && target_has_phi(&f.body, &default);
        if default_phi_edge && switch_block.is_none() {
            i = end + 1;
            continue;
        }
        let indent = leading_ws(&f.body[i]).to_string();
        let tag = format!(".swf{i}");
        let mut lines = Vec::new();
        for (g, (target, values)) in groups.iter().enumerate() {
            if g > 0 {
                lines.push(format!("{tag}.n{g}:"));
            }
            let mut acc = String::new();
            for (k, value) in values.iter().enumerate() {
                let c = format!("%{tag}.g{g}c{k}");
                lines.push(format!("{indent}{c} = icmp eq {ty} {sel}, {value}"));
                if k == 0 {
                    acc = c;
                } else {
                    let o = format!("%{tag}.g{g}o{k}");
                    lines.push(format!("{indent}{o} = or i1 {acc}, {c}"));
                    acc = o;
                }
            }
            let otherwise = if g + 1 < groups.len() { format!("{tag}.n{}", g + 1) } else { default.clone() };
            lines.push(format!("{indent}br i1 {acc}, label %{target}, label %{otherwise}"));
        }
        let n = lines.len();
        f.body.splice(i..=end, lines);
        if default_phi_edge {
            if let Some(from) = &switch_block {
                let last = format!("%{tag}.n{}", groups.len() - 1);
                let from = format!("%{from} ]");
                if let Some(at) = f.body.iter().position(|l| block_label_id(l) == Some(default.as_str())) {
                    for line in f.body[at + 1..].iter_mut() {
                        let t = line.trim();
                        if t.is_empty() || t.starts_with(';') {
                            continue;
                        }
                        if !t.contains(" = phi ") {
                            break;
                        }
                        *line = line.replace(&from, &format!("{last} ]"));
                    }
                }
            }
        }
        i += n;
        changed = true;
    }
    changed
}

/// A phi whose every incoming value is the same value is that value. Forwarding leaves these behind for buffer pointers
/// (a loop's exit phi of `light_cull_buf` re-read on each path of Blender Eevee's light loop), and the emitter refuses a
/// pointer phi whose incoming pointees it cannot reconcile.
fn fold_single_value_phis_in(f: &mut FuncBlock) -> bool {
    let mut changed = false;
    for _ in 0..8 {
        let mut map: HashMap<String, String> = HashMap::default();
        let mut drop: HashSet<usize> = HashSet::default();
        for (i, line) in f.body.iter().enumerate() {
            if !is_phi_line(line) {
                continue;
            }
            let t = line.trim();
            let Some((name, rhs)) = t.split_once(" = ") else { continue };
            let mut values = Vec::new();
            let mut rest = rhs;
            while let Some(open) = rest.find('[') {
                let Some(close) = rest[open..].find(']') else { break };
                let inner = &rest[open + 1..open + close];
                let parts = split_top_level(inner, ',');
                if parts.len() != 2 {
                    values.clear();
                    break;
                }
                values.push(parts[0].trim().to_string());
                rest = &rest[open + close + 1..];
            }
            let Some(first) = values.first() else { continue };
            if first != name && (first.starts_with('%') || first.starts_with('@')) && values.iter().all(|v| v == first) {
                map.insert(name.to_string(), first.clone());
                drop.insert(i);
            }
        }
        if map.is_empty() {
            break;
        }
        let empty = HashMap::default();
        let body = std::mem::take(&mut f.body);
        f.body = body
            .into_iter()
            .enumerate()
            .filter(|(n, _)| !drop.contains(n))
            .map(|(_, line)| rename_line(&line, &map, &empty))
            .collect();
        changed = true;
    }
    changed
}

/// A sampler chosen at run time (`%s = phi ptr addrspace(2) [ %a, %x ], [ %b, %y ]`) has no one sampler state for the
/// sample call to carry, so each call that reads it is made once per incoming sampler and its result picked by an integer
/// phi over the same edges. Apple's GL front end emits this for `texture(sampler2DShadow, ...)`: the helper picks one of
/// two samplers by the compare mode it loads (BSL's and Complementary's shadow lookups). A sample has no side effect, so
/// the extra call only costs a sample. Only samplers that are parameters, globals or entry-block values are taken: those
/// dominate the call, which a value defined on the edge's own path need not.
fn split_sampler_phi_samples_in(f: &mut FuncBlock) -> bool {
    let params = parse_def_header(&f.header).map(|s| s.params).unwrap_or_default();
    let mut dominating: HashSet<String> = params.into_iter().filter(|p| !p.is_empty()).collect();
    // Only definitions in the first block dominate every later use.
    let mut entry_started = false;
    for line in &f.body {
        let t = line.trim();
        if t.is_empty() || t.starts_with(';') {
            continue;
        }
        if block_label_id(line).is_some() {
            if entry_started { break; }
            entry_started = true;
            continue;
        }
        entry_started = true;
        if ["br ", "switch ", "ret ", "unreachable", "indirectbr ", "invoke ", "resume ", "callbr "]
            .iter().any(|k| t.starts_with(k)) || t.contains(" = invoke ") || t.contains(" = callbr ") {
            break;
        }
        if let Some(lhs) = def_lhs(line) {
            dominating.insert(lhs.to_string());
        }
    }
    let mut changed = false;
    let mut i = 0;
    while i < f.body.len() {
        let line = f.body[i].trim();
        let Some((name, rhs)) = line.split_once(" = ") else {
            i += 1;
            continue;
        };
        let Some(entries) = rhs.strip_prefix("phi ptr addrspace(2) ") else {
            i += 1;
            continue;
        };
        let mut incoming: Vec<(String, String)> = Vec::new();
        let mut rest = entries;
        while let Some(open) = rest.find('[') {
            let Some(close) = rest[open..].find(']') else { break };
            let parts = split_top_level(&rest[open + 1..open + close], ',');
            if parts.len() != 2 {
                incoming.clear();
                break;
            }
            incoming.push((parts[0].trim().to_string(), parts[1].trim().to_string()));
            rest = &rest[open + close + 1..];
        }
        let mut samplers: Vec<String> = Vec::new();
        for (v, _) in &incoming {
            if !samplers.contains(v) {
                samplers.push(v.clone());
            }
        }
        let name = name.to_string();
        let operand = format!("ptr addrspace(2) {name}");
        let uses: Vec<usize> = (0..f.body.len()).filter(|&j| j != i && mentions(&f.body[j], &name)).collect();
        // Duplicate only texture sampling reads, never arbitrary AIR intrinsics.
        // Every use must be in this block, with this sampler exactly once.
        let use_ok = |j: usize| {
            let l = f.body[j].trim();
            let Some(parsed) = parse_call(l) else { return false };
            if parsed.result.is_none() || parsed.ret_ty == "void"
                || !["@air.sample_", "@air.gather_"].iter().any(|prefix| parsed.callee.starts_with(prefix))
                || parsed.args.iter().filter(|arg| *arg == &name).count() != 1 {
                return false;
            }
            let Some((_, call)) = l.split_once(" = ") else { return false };
            let call = call.strip_prefix("tail ").unwrap_or(call);
            let Some(ty) = call.strip_prefix("call ").and_then(|c| c.split_once(" @air.")).map(|(ty, _)| ty) else {
                return false;
            };
            let once = l.matches(&operand).count() == 1 && l.matches(name.as_str()).count() == 1;
            let after = l.find(&operand).map(|p| &l[p + operand.len()..]);
            j > i
                && f.body[i + 1..=j].iter().all(|b| block_label_id(b).is_none())
                && (ty.starts_with('{') || ty.starts_with('<') || !ty.contains(' '))
                && once
                && after.is_some_and(|a| a.starts_with(',') || a.starts_with(')'))
        };
        // A stage binds at most 16 Metal samplers, so a pick among them has at most that many
        // incoming samplers: Complementary's GetReflection takes a sampler2D argument that
        // Apple's GL resolves with a nine-way switch.
        if incoming.is_empty()
            || !(2..=16).contains(&samplers.len())
            || samplers.iter().any(|v| !(v.starts_with('@') || dominating.contains(v)))
            || uses.is_empty()
            || !uses.iter().all(|&j| use_ok(j))
        {
            i += 1;
            continue;
        }
        let indent = leading_ws(&f.body[i]).to_string();
        // Retry input may already use our spelling. Keep generated SSA names
        // distinct even when the pass is applied again to rewritten text.
        let mut serial = i;
        let tag = loop {
            let candidate = format!(".sph{serial}");
            let prefix = format!("%{candidate}.");
            if !f.header.contains(&prefix) && !f.body.iter().any(|line| line.contains(&prefix)) {
                break candidate;
            }
            serial += 1;
        };
        let pick_entries: Vec<String> = incoming
            .iter()
            .map(|(v, l)| format!("[ {}, {l} ]", samplers.iter().position(|s| s == v).unwrap_or(0)))
            .collect();
        f.body[i] = format!("{indent}%{tag}.pick = phi i32 {}", pick_entries.join(", "));
        for &j in uses.iter().rev() {
            let l = f.body[j].trim().to_string();
            let use_indent = leading_ws(&f.body[j]).to_string();
            let (result, call) = l.split_once(" = ").unwrap_or_default();
            let ty = call.strip_prefix("tail ").unwrap_or(call).strip_prefix("call ").and_then(|c| c.split_once(" @air."));
            let ty = ty.map(|(ty, _)| ty).unwrap_or_default();
            let mut lines = Vec::new();
            for (k, s) in samplers.iter().enumerate() {
                lines.push(format!("{use_indent}%{tag}.u{j}.s{k} = {}", call.replacen(&operand, &format!("ptr addrspace(2) {s}"), 1)));
            }
            let mut acc = format!("%{tag}.u{j}.s0");
            for k in 1..samplers.len() {
                let c = format!("%{tag}.u{j}.c{k}");
                lines.push(format!("{use_indent}{c} = icmp eq i32 %{tag}.pick, {k}"));
                let m = if k + 1 == samplers.len() { result.to_string() } else { format!("%{tag}.u{j}.m{k}") };
                lines.push(format!("{use_indent}{m} = select i1 {c}, {ty} %{tag}.u{j}.s{k}, {ty} {acc}"));
                acc = m;
            }
            f.body.splice(j..=j, lines);
        }
        changed = true;
        i += 1;
    }
    changed
}

/// A field of a local object written through one spelling of its address and read through another is still one field.
/// Metal's front end does both for ANGLE's texture environments once the helper that reads them is inlined (#449): the
/// entry stores a sampler-array element's address through `bitcast ptr (getelementptr %Envs, %envs, 0, 1, 0, 0, 1) to
/// ptr`, and the inlined helper reads it back through `getelementptr %Env, (getelementptr %array, (getelementptr %Envs,
/// %envs, 0, 1), 0, 0, 0), 0, 1`. Forwarding keys a field by the indices of one GEP on the alloca, so that read never met
/// its store and the sample call kept a sampler whose state it could not recover.
///
/// The same helper then reads the element itself as `getelementptr %"metal::sampler", (getelementptr [2 x ptr
/// addrspace(2)], %samplers, 0, 1), 0, 0`, a GEP through the one-member wrapper struct. The emitter recognises an element
/// of a byval resource array only as one GEP on the parameter: through the wrapper, the sampler load stayed unresolved
/// and the texture load was taken for an absent texture, its samples folded to zero.
///
/// Every address derived from an alloca or a byval parameter through no-op pointer bitcasts and chained constant GEPs is
/// rewritten as one GEP on that root, struct indices as i32 and array indices as i64. An address used only to load or
/// store a pointer is also extended with zero indices down to that pointer member (the first member sits at the same
/// address), so that `0, 1` and `0, 1, 0, 0, 0` name one field. A chained GEP is composed only when its first index is 0
/// and its source type has the layout of the type at that address, of one of its first members, or of a struct whose
/// first members lead to it through the GEP's own zero indices; anything else is left as written.
fn canonicalize_local_field_addresses_in(f: &mut FuncBlock, named: &HashMap<String, super::ir::LlType>) -> bool {
    use super::ir::LlType;
    struct Addr {
        root: String,
        root_ty: String,
        path: Vec<(bool, i64)>, // (struct member, index) after the leading 0
        ty: LlType,
        inbounds: bool,
    }
    fn resolve<'a>(mut ty: &'a LlType, named: &'a HashMap<String, LlType>) -> Option<&'a LlType> {
        for _ in 0..32 {
            match ty {
                LlType::Named(name) => ty = named.get(name)?,
                other => return Some(other),
            }
        }
        None
    }
    fn member(ty: &LlType, index: i64, named: &HashMap<String, LlType>) -> Option<(bool, LlType)> {
        let index = usize::try_from(index).ok()?;
        match resolve(ty, named)? {
            LlType::Struct(fields) => fields.get(index).map(|t| (true, t.clone())),
            LlType::Array(element, count) if index < *count as usize => Some((false, (**element).clone())),
            _ => None,
        }
    }
    fn same_layout(a: &LlType, b: &LlType, named: &HashMap<String, LlType>, depth: u32) -> bool {
        if a == b {
            return true;
        }
        if depth > 16 {
            return false;
        }
        match (resolve(a, named), resolve(b, named)) {
            (Some(LlType::Struct(x)), Some(LlType::Struct(y))) => {
                x.len() == y.len() && x.iter().zip(y).all(|(p, q)| same_layout(p, q, named, depth + 1))
            }
            (Some(LlType::Array(x, n)), Some(LlType::Array(y, m))) => n == m && same_layout(x, y, named, depth + 1),
            (Some(x), Some(y)) => x == y,
            _ => false,
        }
    }
    fn render(addr: &Addr) -> String {
        let mut out = format!(
            "getelementptr {}{}, ptr {}, i64 0",
            if addr.inbounds { "inbounds " } else { "" },
            addr.root_ty,
            addr.root
        );
        for (is_struct, index) in &addr.path {
            out.push_str(if *is_struct { ", i32 " } else { ", i64 " });
            out.push_str(&index.to_string());
        }
        out
    }
    fn constant_indices(text: &str) -> Option<Vec<i64>> {
        text.split(',')
            .map(|index| {
                let mut words = index.split_whitespace();
                let ty = words.next()?;
                let value = words.next()?;
                (ty.starts_with('i') && words.next().is_none()).then(|| value.parse::<i64>().ok()).flatten()
            })
            .collect()
    }
    // used, and only as the address of a pointer load or store, never as the stored value
    let pointer_access_only = |body: &[String], name: &str| {
        let mut uses = body
            .iter()
            .map(|line| super::lex::strip_comment(line).trim())
            .filter(|t| mentions(t, name) && def_lhs(t) != Some(name))
            .peekable();
        uses.peek().is_some() && uses.all(|t| {
            if let Some((_, rest)) = t.split_once(" = ") {
                if let Some(load) = rest.strip_prefix("load ") {
                    return load.starts_with("ptr") && load.rsplit_once(", ptr ").is_some_and(|(ty, address)| {
                        !mentions(ty, name) && address.split(',').next().unwrap_or("").trim() == name
                    });
                }
                return false;
            }
            t.strip_prefix("store ").and_then(|stored| stored.rsplit_once(", ptr ")).is_some_and(|(value, address)| {
                value.starts_with("ptr") && !mentions(value, name) && address.split(',').next().unwrap_or("").trim() == name
            })
        })
    };

    let mut addrs: HashMap<String, Addr> = HashMap::default();
    // byval parameters: `ptr byval([2 x ptr addrspace(2)]) %5`
    // the parameter list opens after the function's name, not inside a return type such as `ptr addrspace(2)`
    if let Some(params) = f.header.find(" @").and_then(|at| f.header[at..].find('(').map(|open| at + open)).and_then(|open| {
        matching_paren(&f.header, open).map(|close| &f.header[open + 1..close])
    }) {
        for chunk in split_top_level_commas(params) {
            let Some(at) = chunk.find("byval(") else { continue };
            let open = at + "byval".len();
            let Some(close) = matching_paren(chunk, open) else { continue };
            let ty_text = chunk[open + 1..close].trim();
            let (Some(name), Ok(ty)) = (last_local_token(chunk), super::parse::parse_type(ty_text)) else { continue };
            addrs.insert(name.to_string(), Addr {
                root: name.to_string(),
                root_ty: ty_text.to_string(),
                path: Vec::new(),
                ty,
                inbounds: true,
            });
        }
    }
    let mut rewrites: Vec<(usize, String)> = Vec::new();
    for (i, line) in f.body.iter().enumerate() {
        let t = super::lex::strip_comment(line).trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        if !name.starts_with('%') {
            continue;
        }
        if let Some(allocated) = rest.strip_prefix("alloca ") {
            // a single object: `alloca T` or `alloca T, align N`, never an element count
            let ty_text = allocated.split(", align ").next().unwrap_or(allocated).trim();
            if allocated.contains(", i32 ") || allocated.contains(", i64 ") {
                continue;
            }
            if let Ok(ty) = super::parse::parse_type(ty_text) {
                addrs.insert(name.to_string(), Addr {
                    root: name.to_string(),
                    root_ty: ty_text.to_string(),
                    path: Vec::new(),
                    ty,
                    inbounds: true,
                });
            }
            continue;
        }
        let derived = if let Some(cast) = rest.strip_prefix("bitcast ptr ") {
            let Some(base) = cast.strip_suffix(" to ptr").map(str::trim) else { continue };
            let Some(base) = addrs.get(base) else { continue };
            if base.path.is_empty() && !pointer_access_only(&f.body, name) {
                continue; // keep whole-object addresses used by lifetime markers or escaping uses
            }
            Addr { root: base.root.clone(), root_ty: base.root_ty.clone(), path: base.path.clone(), ty: base.ty.clone(), inbounds: base.inbounds }
        } else {
            let (inbounds, gep) = match rest.strip_prefix("getelementptr inbounds ") {
                Some(gep) => (true, gep),
                None => match rest.strip_prefix("getelementptr ") {
                    Some(gep) => (false, gep),
                    None => continue,
                },
            };
            // `<source type>, ptr %base, <indices>`, split at the top level: a literal struct type has commas of its own
            let parts = split_top_level_commas(gep);
            let [source_text, base, indices @ ..] = parts.as_slice() else { continue };
            let Some(base) = base.trim().strip_prefix("ptr ").and_then(|base| addrs.get(base.trim())) else { continue };
            let Ok(source) = super::parse::parse_type(source_text.trim()) else { continue };
            let Some(indices) = constant_indices(&indices.join(",")) else { continue };
            if indices.first() != Some(&0) {
                continue;
            }
            // The source type sits at the base address when it has the layout of the type there or of one of its first
            // members, or when it is a struct whose first members lead down to one of those, the GEP's own leading
            // zero indices stepping back down to it (`getelementptr %"metal::sampler", %element, 0, 0`).
            let mut wrappers = vec![source.clone()];
            while wrappers.len() < 16 {
                let Some((_, first)) = member(wrappers.last().unwrap(), 0, named) else { break };
                wrappers.push(first);
            }
            let mut path = base.path.clone();
            let mut ty = base.ty.clone();
            let mut matched = false;
            let mut skip = 0;
            'descend: for _ in 0..16 {
                for (depth, wrapper) in wrappers.iter().enumerate() {
                    if same_layout(&ty, wrapper, named, 0) {
                        if indices.len() > depth && indices[1..=depth].iter().all(|index| *index == 0) {
                            matched = true;
                            skip = depth;
                        }
                        break 'descend;
                    }
                }
                let Some((is_struct, first)) = member(&ty, 0, named) else { break };
                path.push((is_struct, 0));
                ty = first;
            }
            if !matched {
                continue;
            }
            let mut ok = true;
            for index in &indices[1 + skip..] {
                match member(&ty, *index, named) {
                    Some((is_struct, next)) => {
                        path.push((is_struct, *index));
                        ty = next;
                    }
                    None => {
                        ok = false;
                        break;
                    }
                }
            }
            if !ok {
                continue;
            }
            Addr { root: base.root.clone(), root_ty: base.root_ty.clone(), path, ty, inbounds: inbounds && base.inbounds }
        };
        let mut canonical = derived;
        if pointer_access_only(&f.body, name) {
            let mut path = canonical.path.clone();
            let mut ty = canonical.ty.clone();
            while !matches!(resolve(&ty, named), Some(LlType::Ptr(_))) {
                let Some((is_struct, first)) = member(&ty, 0, named) else { break };
                path.push((is_struct, 0));
                ty = first;
            }
            if matches!(resolve(&ty, named), Some(LlType::Ptr(_))) {
                canonical.path = path;
                canonical.ty = ty;
            }
        }
        if !canonical.path.is_empty() {
            let text = format!("{name} = {}", render(&canonical));
            if text != t {
                rewrites.push((i, format!("{}{text}", leading_ws(line))));
            }
        }
        addrs.insert(name.to_string(), canonical);
    }
    let changed = !rewrites.is_empty();
    for (i, line) in rewrites {
        f.body[i] = line;
    }
    changed
}

fn forward_object_fields_in(f: &mut FuncBlock, named_types: &HashMap<String, super::ir::LlType>) -> bool {
    let first_label = f
        .body
        .iter()
        .enumerate()
        .skip(1)
        .find(|(_, line)| super::lex::strip_comment(line).trim().ends_with(':'))
        .map(|(i, _)| i)
        .unwrap_or(f.body.len());
    let mut allocas: HashSet<String> = HashSet::default();
    for line in &f.body {
        let t = line.trim();
        if let Some((name, rest)) = t.split_once(" = ") {
            if rest.starts_with("alloca ") && name.starts_with('%') {
                allocas.insert(name.to_string());
            }
        }
    }
    if allocas.is_empty() {
        return false;
    }
    // field pointers: %g = getelementptr inbounds <T>, ptr %alloca, <indices>  ->  (alloca, indices)
    let mut field_of: HashMap<String, (String, String)> = HashMap::default();
    for line in &f.body {
        let t = line.trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        let Some(rest) = rest.strip_prefix("getelementptr inbounds ").or_else(|| rest.strip_prefix("getelementptr ")) else { continue };
        let Some(pos) = rest.find(", ptr %") else { continue };
        let after = &rest[pos + 6..];
        let (base, indices) = after.split_once(',').map(|(b, i)| (b.trim(), i.trim())).unwrap_or((after.trim(), ""));
        if allocas.contains(base) && !indices.contains('%') {
            field_of.insert(name.to_string(), (base.to_string(), indices.to_string()));
        }
    }
    // write-only allocas: once the callee is inlined, ANGLE's texture-env object only receives the addresses of the
    // texture and sampler locals and is never read. Storing an address into such an object is not an escape; counted as
    // one, the sampler local kept its load, the emitter lost the store of the sampler handle, and the shader read its
    // sampler index through a null address (a GPU MMU fault in Chrome WebGL2, #419; patch by eisda).
    let write_only: HashSet<String> = allocas
        .iter()
        .filter(|a| {
            let fields: Vec<&String> = field_of.iter().filter(|(_, (b, _))| b == *a).map(|(g, _)| g).collect();
            let mut casts: Vec<String> = Vec::new();
            for line in &f.body {
                let t = line.trim();
                if !mentions(t, a) {
                    continue;
                }
                let Some((name, rest)) = t.split_once(" = ") else { return false };
                if name == a.as_str() && rest.starts_with("alloca ") {
                    continue;
                }
                if field_of.get(name).is_some_and(|(b, _)| b == *a) {
                    continue;
                }
                if rest.starts_with("bitcast ptr ") && rest.ends_with(" to ptr") {
                    casts.push(name.to_string());
                    continue;
                }
                return false;
            }
            f.body.iter().all(|line| {
                let t = line.trim();
                let field_ok = fields.iter().all(|g| {
                    !mentions(t, g)
                        || t.split_once(" = ").is_some_and(|(n, _)| n == g.as_str())
                        || t.strip_prefix("store ").and_then(|s| s.rsplit_once(", ptr ")).is_some_and(|(v, addr)| {
                            !mentions(v, g) && addr.split(',').next().unwrap_or("").trim() == g.as_str()
                        })
                });
                let cast_ok = casts.iter().all(|c| {
                    !mentions(t, c)
                        || t.split_once(" = ").is_some_and(|(n, _)| n == c.as_str())
                        || t.contains("@llvm.lifetime.")
                });
                field_ok && cast_ok
            })
        })
        .cloned()
        .collect();
    // escapes: an alloca or one of its fields handed to anything but a store/load address or a lifetime marker
    let mut escaped: HashSet<String> = HashSet::default();
    for line in &f.body {
        let t = line.trim();
        if t.contains("call ") && !t.contains("@llvm.lifetime.") {
            for a in &allocas {
                if mentions(t, a) {
                    escaped.insert(a.clone());
                }
            }
            for (g, (a, _)) in &field_of {
                if mentions(t, g) {
                    escaped.insert(a.clone());
                }
            }
        }
        if let Some(stored) = t.strip_prefix("store ") {
            // the alloca or a field pointer stored as a value escapes, unless it lands in a write-only object
            if let Some((value, addr)) = stored.split_once(", ptr ") {
                let addr = addr.split(',').next().unwrap_or("").trim();
                if field_of.get(addr).is_some_and(|(b, _)| write_only.contains(b)) {
                    continue;
                }
                for a in &allocas {
                    if mentions(value, a) {
                        escaped.insert(a.clone());
                    }
                }
                for (g, (a, _)) in &field_of {
                    if mentions(value, g) {
                        escaped.insert(a.clone());
                    }
                }
            }
        }
    }
    // Extending the entry-only rule needs an alias proof as well as dominance.
    // Accept only direct, constant-index fields of the same aggregate type.
    // An address used by anything else can hide a clobber of any field.
    let mut nonentry_unsafe = escaped.clone();
    let mut root_types = HashMap::<String, String>::default();
    let mut field_paths = HashMap::<String, (String, Vec<i64>)>::default();
    for (field, (root, indices)) in &field_of {
        let path = indices.split(',').map(|index| {
            let words = index.split_whitespace().collect::<Vec<_>>();
            (words.len() == 2 && words[0].starts_with('i'))
                .then(|| words[1].parse::<i64>().ok()).flatten()
        }).collect::<Option<Vec<_>>>();
        if let Some(path) = path.filter(|path| path.first() == Some(&0)) {
            field_paths.insert(field.clone(), (root.clone(), path));
        } else {
            nonentry_unsafe.insert(root.clone());
        }
        if !root.trim_start_matches('%').chars().all(is_name_char)
            || !field.trim_start_matches('%').chars().all(is_name_char)
        {
            nonentry_unsafe.insert(root.clone());
        }
    }
    let paths = field_paths.values().collect::<Vec<_>>();
    for (root, path) in &paths {
        if paths.iter().any(|(other_root, other)| {
            other_root == root && other != path
                && (other.starts_with(path) || path.starts_with(other))
        }) {
            nonentry_unsafe.insert(root.clone());
        }
    }
    let mut lifetime_casts = HashSet::default();
    for line in &f.body {
        let Some((name, rest)) = line.trim().split_once(" = ") else { continue };
        if rest.starts_with("bitcast ") && (allocas.iter().any(|root| mentions(rest, root))
            || field_of.keys().any(|field| mentions(rest, field)))
            && f.body.iter().filter(|use_line| mentions(use_line, name))
                .all(|use_line| def_lhs(use_line) == Some(name)
                    || is_local_lifetime_call(use_line))
        {
            lifetime_casts.insert(name.to_string());
        }
        let Some((root, _)) = field_of.get(name) else { continue };
        let Some(gep) = rest.strip_prefix("getelementptr inbounds ")
            .or_else(|| rest.strip_prefix("getelementptr ")) else { continue };
        let Some((source_type, _)) = gep.split_once(", ptr ") else { continue };
        if !field_paths.get(name).is_some_and(|(_, path)| {
            pointer_field_type(source_type, path, named_types)
        }) {
            nonentry_unsafe.insert(root.clone());
        }
        if root_types.insert(root.clone(), source_type.to_string())
            .is_some_and(|previous| previous != source_type)
        {
            nonentry_unsafe.insert(root.clone());
        }
    }
    for line in &f.body {
        let text = line.trim();
        let lhs = def_lhs(line);
        let locals = text.split('%').skip(1).map(|tail| {
            format!("%{}", tail.chars().take_while(|c| is_name_char(*c)).collect::<String>())
        }).collect::<HashSet<_>>();
        let used_roots = locals.iter().filter_map(|name| {
            if allocas.contains(name) { Some(name.as_str()) }
            else { field_of.get(name).map(|(root, _)| root.as_str()) }
        }).collect::<HashSet<_>>();
        for root in used_roots {
            let root_used = locals.contains(root);
            let fields = locals.iter().filter(|field| field_of.get(*field).is_some_and(|(owner, _)| owner == root))
                .map(String::as_str).collect::<Vec<_>>();
            if !root_used && fields.is_empty() { continue; }
            let own_alloca = lhs == Some(root) && text.contains(" = alloca ");
            let field_definition = lhs.is_some_and(|name| field_of.get(name).is_some_and(|(owner, _)| owner == root));
            let lifetime = is_local_lifetime_call(text)
                || lhs.is_some_and(|name| lifetime_casts.contains(name));
            let field_access = !root_used && !text.contains("volatile") && !text.contains("atomic")
                && fields.iter().all(|field| {
                    // A field address may only be a load/store destination;
                    // passing or storing the address itself escapes the object.
                    let Some((_, address)) = text.rsplit_once(", ptr ") else { return false };
                    let address = address.split(',').next().unwrap_or("").trim();
                    address == *field && (text.starts_with("store ptr ")
                        || text.contains(" = load ptr,") || text.contains(" = load ptr addrspace("))
                        && !mentions(text.split_once(", ptr ").map(|(prefix, _)| prefix).unwrap_or(text), field)
                });
            if !(own_alloca || field_definition || lifetime || field_access) {
                nonentry_unsafe.insert(root.to_string());
            }
        }
    }
    let flow = local_field_flow(f);
    // stores of pointers into fields: key -> (value, line)
    let mut stores: HashMap<(String, String), Vec<(String, usize)>> = HashMap::default();
    let mut any_store: HashMap<(String, String), usize> = HashMap::default();
    let mut canonical_stores = HashMap::<(String, Vec<i64>), usize>::default();
    for (i, line) in f.body.iter().enumerate() {
        let t = line.trim();
        let Some(stored) = t.strip_prefix("store ") else { continue };
        let Some((value, addr)) = stored.rsplit_once(", ptr ") else { continue };
        let addr = addr.split(',').next().unwrap_or("").trim();
        let Some(key) = field_of.get(addr).cloned() else { continue };
        *any_store.entry(key.clone()).or_default() += 1;
        if let Some(path) = field_paths.get(addr) {
            *canonical_stores.entry(path.clone()).or_default() += 1;
        }
        // `ptr addrspace(N) %v` first: "ptr " also prefixes it, and read that way the value was "addrspace(2) %v", so a
        // buffer pointer kept in an object field was never forwarded (Blender Eevee's light_cull_buf, re-read in the light loop)
        let value = value.trim();
        let addrspace = value.split_once(") ").and_then(|(ty, v)| ty.starts_with("ptr addrspace(").then_some(v));
        if let Some(v) = addrspace.or_else(|| value.strip_prefix("ptr ")) {
            if v.starts_with('%') || v.starts_with('@') {
                stores.entry(key).or_default().push((v.trim().to_string(), i));
            }
        }
    }
    let mut value_map: HashMap<String, String> = HashMap::default();
    let mut drop: HashSet<usize> = HashSet::default();
    for (i, line) in f.body.iter().enumerate() {
        let t = line.trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        let Some(rest) = rest.strip_prefix("load ") else { continue };
        if !rest.starts_with("ptr") {
            continue;
        }
        let Some(pos) = rest.find(", ptr ") else { continue };
        let addr = rest[pos + 6..].split(',').next().unwrap_or("").trim();
        let Some(key) = field_of.get(addr) else { continue };
        if escaped.contains(&key.0) || any_store.get(key) != Some(&1) {
            continue;
        }
        let Some([(value, at)]) = stores.get(key).map(|v| v.as_slice()) else { continue };
        if *at >= i {
            continue;
        }
        if *at >= first_label && (nonentry_unsafe.contains(&key.0)
            || field_paths.get(addr).and_then(|path| canonical_stores.get(path)) != Some(&1)
            // A memory slot can reinterpret pointer address spaces. Replacing
            // its load by the stored SSA value requires the same pointer type.
            || !super::parse::parse_type_prefix(
                f.body[*at].trim().strip_prefix("store ").unwrap_or("")
            ).ok().is_some_and(|stored| {
                matches!(stored, super::ir::LlType::Ptr(_))
                    && super::parse::parse_type(&rest[..pos]).ok() == Some(stored)
            })
            || !flow.as_ref().is_some_and(|(positions, dominance)| {
                let from = positions[*at]; let to = positions[i];
                dominance[from].is_some() && dominance[to].is_some()
                    && (from == to || crate::dominators::dominates_interval(dominance, from, to))
            }))
        { continue; }
        value_map.insert(name.to_string(), value.clone());
        drop.insert(i);
    }
    if value_map.is_empty() {
        return false;
    }
    // a forwarded value may itself have been forwarded
    let resolved: HashMap<String, String> = value_map
        .keys()
        .map(|k| {
            let mut v = value_map[k].clone();
            for _ in 0..8 {
                match value_map.get(&v) {
                    Some(n) => v = n.clone(),
                    None => break,
                }
            }
            (k.clone(), v)
        })
        .collect();
    let empty = HashMap::default();
    let body = std::mem::take(&mut f.body);
    f.body = body
        .into_iter()
        .enumerate()
        .filter(|(n, _)| !drop.contains(n))
        .map(|(_, line)| rename_line(&line, &resolved, &empty))
        .collect();
    true
}

fn pointer_field_type(source: &str, path: &[i64], named: &HashMap<String, super::ir::LlType>) -> bool {
    use super::ir::LlType;
    let Ok(mut ty) = super::parse::parse_type(source) else { return false };
    for index in path.iter().skip(1) {
        let mut seen = HashSet::default();
        while let LlType::Named(name) = &ty {
            if !seen.insert(name.clone()) { return false; }
            let Some(resolved) = named.get(name) else { return false };
            ty = resolved.clone();
        }
        let Ok(index) = usize::try_from(*index) else { return false };
        ty = match ty {
            LlType::Struct(fields) => match fields.get(index) { Some(field) => field.clone(), None => return false },
            LlType::Array(element, count) if index < count as usize => *element,
            _ => return false,
        };
    }
    matches!(ty, LlType::Ptr(_))
}

fn local_field_flow(f: &FuncBlock) -> Option<(Vec<usize>, Vec<Option<(usize, usize)>>)> {
    if f.body.iter().any(|line| super::lex::strip_comment(line).trim().ends_with(':')
        && block_label_id(line).is_none())
    { return None; }
    let lines = f.body.iter().map(String::as_str).collect::<Vec<_>>();
    let blocks = super::cfg::split_source_body_blocks(&lines, "%m2v.field.entry".to_string(), &HashMap::default()).ok()?;
    if blocks.iter().any(|block| block.typed.is_none()) { return None; }
    let names = blocks.iter().enumerate().map(|(index, block)| (block.name.clone(), index)).collect::<HashMap<_, _>>();
    let successors = blocks.iter().map(|block| {
        block.typed.as_ref()?.terminator.successors().into_iter()
            .map(|name| names.get(name).copied()).collect::<Option<Vec<_>>>()
    }).collect::<Option<Vec<_>>>()?;
    let predecessors = crate::dominators::build_predecessors(&successors);
    let (_, dominance, _) = crate::dominators::dominance(&successors, &predecessors);
    let mut current = 0;
    let positions = f.body.iter().map(|line| {
        if let Some(label) = block_label_id(line) { current = *names.get(&format!("%{label}"))?; }
        Some(current)
    }).collect::<Option<Vec<_>>>()?;
    Some((positions, dominance))
}

fn is_local_lifetime_call(line: &str) -> bool {
    parse_call(super::lex::strip_comment(line)).is_some_and(|call| matches!(call.callee.as_str(),
        "@llvm.lifetime.start.p0" | "@llvm.lifetime.end.p0"
        | "@llvm.lifetime.start.p0i8" | "@llvm.lifetime.end.p0i8"))
}

/// `text` names the value `name` (not just a longer name starting with it)
fn mentions(text: &str, name: &str) -> bool {
    let mut from = 0;
    while let Some(p) = text[from..].find(name) {
        let end = from + p + name.len();
        let next = text[end..].chars().next();
        if !next.is_some_and(|c| c.is_ascii_alphanumeric() || c == '.' || c == '_') {
            return true;
        }
        from = end;
    }
    false
}

pub(crate) fn forward_builder_pointer_fields(san_ll: &str) -> std::borrow::Cow<'_, str> {
    if !contains_bytes(san_ll.as_bytes(), b"insertvalue") || !contains_bytes(san_ll.as_bytes(), b"extractvalue") {
        return std::borrow::Cow::Borrowed(san_ll);
    }
    let Some(mut items) = parse_items(san_ll) else {
        return std::borrow::Cow::Borrowed(san_ll);
    };
    let mut builders: HashMap<String, Vec<(Vec<String>, usize)>> = HashMap::default();
    for item in &items {
        if let Item::Func(f) = item {
            if let Some((name, fields)) = builder_pointer_fields(f) {
                builders.insert(name, fields);
            }
        }
    }
    if builders.is_empty() {
        return std::borrow::Cow::Borrowed(san_ll);
    }
    let mut changed = false;
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        let mut results: HashMap<String, (&Vec<(Vec<String>, usize)>, Vec<String>)> = HashMap::default();
        for line in &f.body {
            if let Some(call) = parse_call(line) {
                if let (Some(result), Some(fields)) = (call.result, builders.get(&call.callee)) {
                    results.insert(result, (fields, call.args));
                }
            }
        }
        if results.is_empty() {
            continue;
        }
        let mut value_map: HashMap<String, String> = HashMap::default();
        let mut drop = Vec::new();
        for (n, line) in f.body.iter().enumerate() {
            let Some((dst, agg, path)) = parse_extractvalue(line) else { continue };
            let Some((fields, args)) = results.get(&agg) else { continue };
            let Some((_, pos)) = fields.iter().find(|(p, _)| *p == path) else { continue };
            match args.get(*pos) {
                Some(arg) if arg.starts_with('%') => {
                    value_map.insert(dst, arg.clone());
                    drop.push(n);
                }
                _ => {}
            }
        }
        if value_map.is_empty() {
            continue;
        }
        let empty = HashMap::default();
        let body = std::mem::take(&mut f.body);
        f.body = body
            .into_iter()
            .enumerate()
            .filter(|(n, _)| !drop.contains(n))
            .map(|(_, line)| rename_line(&line, &value_map, &empty))
            .collect();
        changed = true;
    }
    if !changed {
        return std::borrow::Cow::Borrowed(san_ll);
    }
    let mut out = String::with_capacity(san_ll.len());
    for item in items {
        match item {
            Item::Raw(lines) => {
                for line in lines {
                    out.push_str(&line);
                    out.push('\n');
                }
            }
            Item::Func(f) => {
                out.push_str(&f.header);
                out.push('\n');
                for line in f.body {
                    out.push_str(&line);
                    out.push('\n');
                }
                out.push_str("}\n");
            }
        }
    }
    std::borrow::Cow::Owned(out)
}

fn builder_pointer_fields(f: &FuncBlock) -> Option<(String, Vec<(Vec<String>, usize)>)> {
    let sig = parse_def_header(&f.header)?;
    if !sig.internal {
        return None;
    }
    let mut chain: HashMap<String, (String, Vec<String>, String)> = HashMap::default();
    let mut ret = None;
    for line in &f.body {
        let t = line.trim();
        if t.is_empty() || t.starts_with(';') || t.ends_with(':') || t.starts_with("entry:") {
            continue;
        }
        if let Some(rest) = t.strip_prefix("ret ") {
            if ret.is_some() {
                return None;
            }
            ret = Some(rest.split_whitespace().last()?.to_string());
            continue;
        }
        let (dst, agg, path, val) = parse_insertvalue(t)?;
        chain.insert(dst, (agg, path, val));
    }
    let mut cur = ret?;
    let mut seen: Vec<Vec<String>> = Vec::new();
    let mut fields = Vec::new();
    while let Some((agg, path, val)) = chain.get(&cur) {
        if !seen.contains(path) {
            seen.push(path.clone());
            if let Some(pos) = sig.params.iter().position(|p| p == val) {
                if param_is_pointer(&f.header, val) {
                    fields.push((path.clone(), pos));
                }
            }
        }
        cur = agg.clone();
    }
    if cur != "poison" && cur != "undef" {
        return None;
    }
    Some((sig.name, fields))
}

fn param_is_pointer(header: &str, name: &str) -> bool {
    let Some(open) = header.find('(') else { return false };
    let params = &header[open + 1..];
    for piece in split_top_level_commas(params) {
        let piece = piece.trim().trim_end_matches(|c| c == ')' || c == '{').trim();
        if piece.split_whitespace().last() == Some(name) {
            return piece.starts_with("ptr");
        }
    }
    false
}

fn split_top_level_commas(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let (mut depth, mut quoted, mut start) = (0i32, false, 0usize);
    for (i, c) in s.char_indices() {
        match c {
            '"' => quoted = !quoted,
            '<' | '{' | '[' | '(' if !quoted => depth += 1,
            '>' | '}' | ']' | ')' if !quoted => depth -= 1,
            ',' if !quoted && depth == 0 => {
                out.push(&s[start..i]);
                start = i + 1;
            }
            _ => {}
        }
    }
    out.push(&s[start..]);
    out
}

fn parse_insertvalue(t: &str) -> Option<(String, String, Vec<String>, String)> {
    let (dst, rhs) = t.split_once(" = ")?;
    let rhs = rhs.trim().strip_prefix("insertvalue ")?;
    let parts = split_top_level_commas(rhs);
    if parts.len() < 3 {
        return None;
    }
    let agg = parts[0].split_whitespace().last()?.to_string();
    let val = parts[1].split_whitespace().last()?.to_string();
    let path: Vec<String> = parts[2..].iter().map(|p| p.trim().to_string()).collect();
    if path.iter().any(|p| p.is_empty() || !p.bytes().all(|b| b.is_ascii_digit())) {
        return None;
    }
    Some((dst.trim().to_string(), agg, path, val))
}

fn parse_extractvalue(line: &str) -> Option<(String, String, Vec<String>)> {
    if !contains_bytes(line.as_bytes(), b"extractvalue ") {
        return None;
    }
    let (dst, rhs) = line.trim().split_once(" = ")?;
    let rhs = rhs.trim().strip_prefix("extractvalue ")?;
    let parts = split_top_level_commas(rhs);
    if parts.len() < 2 {
        return None;
    }
    let agg = parts[0].split_whitespace().last()?.to_string();
    let path: Vec<String> = parts[1..]
        .iter()
        .map(|p| p.trim().to_string())
        .take_while(|p| !p.starts_with('!'))
        .collect();
    if path.is_empty() || path.iter().any(|p| !p.bytes().all(|b| b.is_ascii_digit())) {
        return None;
    }
    Some((dst.trim().to_string(), agg, path))
}

#[cfg(test)]
mod builder_forward_tests {
    use super::forward_builder_pointer_fields;

    const CI: &str = "%\"struct.coreimage::Sampler.131\" = type { ptr addrspace(1), { ptr addrspace(2) }, ptr addrspace(2), <2 x float> }\ndefine internal fastcc %\"struct.coreimage::Sampler.131\" @b(ptr addrspace(1) %0, ptr addrspace(2) %1, ptr addrspace(2) noundef align 16 %2, <2 x float> %3) {\n  %5 = insertvalue %\"struct.coreimage::Sampler.131\" poison, ptr addrspace(1) %0, 0\n  %6 = insertvalue %\"struct.coreimage::Sampler.131\" %5, ptr addrspace(2) %1, 1, 0\n  %7 = insertvalue %\"struct.coreimage::Sampler.131\" %6, ptr addrspace(2) %2, 2\n  %8 = insertvalue %\"struct.coreimage::Sampler.131\" %7, <2 x float> %3, 3\n  ret %\"struct.coreimage::Sampler.131\" %8\n}\ndefine void @k(ptr addrspace(2) %buffer0, ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %c) {\n  %9 = getelementptr i8, ptr addrspace(2) %buffer0, i64 80\n  %14 = call fastcc %\"struct.coreimage::Sampler.131\" @b(ptr addrspace(1) %t, ptr addrspace(2) %s, ptr addrspace(2) %9, <2 x float> %c)\n  %16 = extractvalue %\"struct.coreimage::Sampler.131\" %14, 1, 0\n  %17 = extractvalue %\"struct.coreimage::Sampler.131\" %14, 2\n  %18 = extractvalue %\"struct.coreimage::Sampler.131\" %14, 3\n  %170 = load <4 x float>, ptr addrspace(2) %17, align 16\n  ret void\n}\n";

    #[test]
    fn a_builder_pointer_field_reads_as_the_call_argument() {
        let out = forward_builder_pointer_fields(CI);
        assert!(out.contains("load <4 x float>, ptr addrspace(2) %9, align 16"), "{out}");
        assert!(out.contains("%170 = load"), "a longer name sharing the prefix must stay: {out}");
        assert!(!out.contains("%17 = extractvalue"), "{out}");
        assert!(!out.contains("%16 = extractvalue"), "the nested sampler pointer forwards too: {out}");
    }

    #[test]
    fn a_non_pointer_field_keeps_its_extractvalue() {
        let out = forward_builder_pointer_fields(CI);
        assert!(out.contains("%18 = extractvalue"), "only pointer fields are forwarded: {out}");
    }

    #[test]
    fn a_helper_that_computes_is_not_a_builder() {
        let src = CI.replace("  ret %\"struct", "  %x = add i32 1, 2\n  ret %\"struct");
        assert_ne!(src, CI, "the negative arm must actually change the builder");
        assert!(matches!(forward_builder_pointer_fields(&src), std::borrow::Cow::Borrowed(_)));
    }

    #[test]
    fn a_module_without_aggregates_is_borrowed() {
        let src = "define void @k() {\n  ret void\n}\n";
        assert!(matches!(forward_builder_pointer_fields(src), std::borrow::Cow::Borrowed(_)));
    }
}
