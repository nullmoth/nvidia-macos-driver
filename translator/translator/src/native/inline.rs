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
    let Some(items) = parse_items(san_ll) else {
        return PointerConsumerInlining {
            source: san_ll.to_string(),
            requires_relooper: false,
        };
    };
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
    for item in &items {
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
        for call in function
            .body
            .iter()
            .filter_map(|line| parse_call(line))
            .filter(|call| eligible_callees.contains(&call.callee))
        {
            for argument in call.args {
                if pointer_selects.contains(&argument)
                    && !selected_consumers.contains(&(argument.clone(), call.callee.clone()))
                {
                    selected_consumers.push((argument, call.callee.clone()));
                }
            }
        }
    }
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
    let internal = pre_words.contains(&"internal") || pre_words.contains(&"private") || name.starts_with("@gld.");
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
    if call_prefix_has_forbidden_paren(&after_call[..at]) {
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

fn call_prefix_has_forbidden_paren(prefix: &str) -> bool {
    let mut in_quotes = false;
    for (idx, ch) in prefix.char_indices() {
        match ch {
            '"' => in_quotes = !in_quotes,
            '(' if !in_quotes => {
                let before = &prefix[..idx];
                let allowed = ["addrspace", "dereferenceable", "dereferenceable_or_null", "align"]
                    .iter()
                    .any(|kw| {
                        before.strip_suffix(kw).is_some_and(|head| {
                            head.chars().next_back().is_none_or(|c| {
                                c.is_ascii_whitespace() || matches!(c, '{' | '<' | '[' | ',')
                            })
                        })
                    });
                if !allowed {
                    return true;
                }
            }
            _ => {}
        }
    }
    false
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
        } else if toks[idx].starts_with("dereferenceable(")
            || toks[idx].starts_with("dereferenceable_or_null(")
            || toks[idx].starts_with("align(")
        {
            idx += 1;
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
    let last = *toks.last()?;
    if last.starts_with('%') {
        return Some(last.to_string());
    }
    Some(last.to_string())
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

    let out = rename_bare_label_refs(&out, label_map);
    rename_phi_pred_labels(&out, label_map)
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
/// nothing changes. Only used to retry a module that failed as written.
pub(crate) fn inline_and_forward_object_fields(san_ll: &str) -> Option<String> {
    let inlined = try_inline(san_ll, None).unwrap_or_else(|| san_ll.to_string());
    let mut items = parse_items(&inlined)?;
    let mut named_types = HashMap::default();
    let mut packed_types = HashSet::default();
    for line in inlined.lines() {
        let Some((name, definition)) = line.split_once(" = type ") else { continue };
        let def = super::lex::strip_comment(definition).trim();
        if def.starts_with("<{") {
            packed_types.insert(name.trim().to_string());
        }
        if let Ok(ty) = super::parse::parse_type(def) {
            named_types.insert(name.trim().to_string(), ty);
        }
    }
    let mut changed = inlined != san_ll;
    for item in &mut items {
        let Item::Func(f) = item else { continue };
        // a second round sees the objects the first one emptied of readers (the texture env) as write-only (#419)
        // a forwarded pointer can be the base of a further field address (#449), so each round re-spells addresses first
        for _ in 0..4 {
            changed |= canonicalize_local_field_addresses_in(f, &named_types, &packed_types);
            let mut progressed = expand_local_struct_memcpys_in(f, &named_types, &packed_types);
            if progressed {
                changed = true;
                changed |= canonicalize_local_field_addresses_in(f, &named_types, &packed_types);
            }
            if fold_single_value_phis_in(f) {
                changed = true;
                progressed = true;
            }
            if forward_object_fields_in(f, &named_types) {
                changed = true;
                progressed = true;
            }
            if !progressed {
                break;
            }
        }
        changed |= canonicalize_local_field_addresses_in(f, &named_types, &packed_types);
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
        if incoming.is_empty()
            || !(2..=8).contains(&samplers.len())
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
fn resolve_named_type<'a>(
    mut ty: &'a super::ir::LlType,
    named: &'a HashMap<String, super::ir::LlType>,
) -> Option<&'a super::ir::LlType> {
    for _ in 0..32 {
        match ty {
            super::ir::LlType::Named(name) => ty = named.get(name)?,
            other => return Some(other),
        }
    }
    None
}

fn type_member(
    ty: &super::ir::LlType,
    index: i64,
    named: &HashMap<String, super::ir::LlType>,
) -> Option<(bool, super::ir::LlType)> {
    let index = usize::try_from(index).ok()?;
    match resolve_named_type(ty, named)? {
        super::ir::LlType::Struct(fields) => fields.get(index).map(|t| (true, t.clone())),
        super::ir::LlType::Array(element, count) if index < *count as usize => {
            Some((false, (**element).clone()))
        }
        _ => None,
    }
}

fn same_layout_ty(
    a: &super::ir::LlType,
    b: &super::ir::LlType,
    named: &HashMap<String, super::ir::LlType>,
    depth: u32,
) -> bool {
    use super::ir::LlType;
    if a == b {
        return true;
    }
    if depth > 16 {
        return false;
    }
    match (resolve_named_type(a, named), resolve_named_type(b, named)) {
        (Some(LlType::Struct(x)), Some(LlType::Struct(y))) => {
            x.len() == y.len()
                && x.iter()
                    .zip(y)
                    .all(|(p, q)| same_layout_ty(p, q, named, depth + 1))
        }
        (Some(LlType::Array(x, n)), Some(LlType::Array(y, m))) => {
            n == m && same_layout_ty(x, y, named, depth + 1)
        }
        (Some(x), Some(y)) => x == y,
        _ => false,
    }
}

fn type_layout_size_align(
    ty: &super::ir::LlType,
    named: &HashMap<String, super::ir::LlType>,
    packed: &HashSet<String>,
    depth: u32,
) -> Option<(u64, u64)> {
    use super::ir::LlType;
    if depth > 16 {
        return None;
    }
    match ty {
        LlType::Named(name) => {
            if packed.contains(name) {
                return None;
            }
            type_layout_size_align(named.get(name)?, named, packed, depth + 1)
        }
        LlType::Ptr(_) => Some((8, 8)),
        LlType::Int(8) => Some((1, 1)),
        LlType::Int(16) => Some((2, 2)),
        LlType::Int(32) => Some((4, 4)),
        LlType::Int(64) => Some((8, 8)),
        LlType::Float => Some((4, 4)),
        LlType::Array(elem, count) => {
            let (sz, al) = type_layout_size_align(elem, named, packed, depth + 1)?;
            Some((sz.checked_mul(*count as u64)?, al))
        }
        LlType::Struct(fields) => {
            if fields.is_empty() {
                return None;
            }
            let mut offset = 0u64;
            let mut max_align = 1u64;
            for field in fields {
                let (sz, al) = type_layout_size_align(field, named, packed, depth + 1)?;
                let rem = offset % al;
                if rem != 0 {
                    offset = offset.checked_add(al - rem)?;
                }
                offset = offset.checked_add(sz)?;
                max_align = max_align.max(al);
            }
            let rem = offset % max_align;
            if rem != 0 {
                offset = offset.checked_add(max_align - rem)?;
            }
            Some((offset, max_align))
        }
        _ => None,
    }
}

fn byte_offset_path(
    ty: &super::ir::LlType,
    offset: u64,
    named: &HashMap<String, super::ir::LlType>,
    packed: &HashSet<String>,
    depth: u32,
) -> Option<(Vec<(bool, i64)>, super::ir::LlType)> {
    use super::ir::LlType;
    if depth > 16 {
        return None;
    }
    if offset == 0 {
        return Some((Vec::new(), ty.clone()));
    }
    match ty {
        LlType::Named(name) => {
            if packed.contains(name) {
                return None;
            }
            byte_offset_path(named.get(name)?, offset, named, packed, depth + 1)
        }
        LlType::Struct(fields) => {
            let mut cur = 0u64;
            for (idx, field) in fields.iter().enumerate() {
                let (sz, al) = type_layout_size_align(field, named, packed, depth + 1)?;
                let rem = cur % al;
                if rem != 0 {
                    cur = cur.checked_add(al - rem)?;
                }
                let end = cur.checked_add(sz)?;
                if offset >= cur && offset < end {
                    let (mut sub, leaf) =
                        byte_offset_path(field, offset - cur, named, packed, depth + 1)?;
                    let mut path = Vec::with_capacity(1 + sub.len());
                    path.push((true, idx as i64));
                    path.append(&mut sub);
                    return Some((path, leaf));
                }
                cur = end;
            }
            None
        }
        LlType::Array(elem, count) => {
            let (sz, _) = type_layout_size_align(elem, named, packed, depth + 1)?;
            if sz == 0 {
                return None;
            }
            let idx = offset / sz;
            if idx >= *count as u64 {
                return None;
            }
            let (mut sub, leaf) = byte_offset_path(elem, offset % sz, named, packed, depth + 1)?;
            let mut path = Vec::with_capacity(1 + sub.len());
            path.push((false, idx as i64));
            path.append(&mut sub);
            Some((path, leaf))
        }
        _ => None,
    }
}

fn zero_pointer_path(
    ty: &super::ir::LlType,
    named: &HashMap<String, super::ir::LlType>,
) -> Option<(Vec<(bool, i64)>, super::ir::LlType)> {
    let mut path = Vec::new();
    let mut cur = ty.clone();
    for _ in 0..16 {
        if matches!(resolve_named_type(&cur, named), Some(super::ir::LlType::Ptr(_))) {
            return Some((path, cur));
        }
        let (is_struct, first) = type_member(&cur, 0, named)?;
        path.push((is_struct, 0));
        cur = first;
    }
    None
}

fn render_gep_indices(path: &[(bool, i64)]) -> String {
    let mut out = String::from("i64 0");
    for (is_struct, index) in path {
        out.push_str(if *is_struct { ", i32 " } else { ", i64 " });
        out.push_str(&index.to_string());
    }
    out
}

fn strip_gep_metadata<'a>(parts: &'a [&'a str]) -> &'a [&'a str] {
    let mut end = parts.len();
    while end > 0 && parts[end - 1].trim().starts_with('!') {
        end -= 1;
    }
    &parts[..end]
}

fn strip_gep_prefix(rest: &str) -> Option<(bool, &str)> {
    let mut tail = rest.strip_prefix("getelementptr ")?;
    let mut inbounds = false;
    loop {
        if let Some(after) = tail.strip_prefix("inbounds ") {
            inbounds = true;
            tail = after;
        } else if let Some(after) = tail.strip_prefix("nuw ").or_else(|| tail.strip_prefix("nusw ")) {
            tail = after;
        } else {
            break;
        }
    }
    Some((inbounds, tail))
}

fn ll_type_to_ir(
    ty: &super::ir::LlType,
    named: &HashMap<String, super::ir::LlType>,
) -> Option<String> {
    use super::ir::LlType;
    match resolve_named_type(ty, named)? {
        LlType::Ptr(0) => Some("ptr".to_string()),
        LlType::Ptr(as_num) => Some(format!("ptr addrspace({as_num})")),
        LlType::Int(bits) => Some(format!("i{bits}")),
        LlType::Float => Some("float".to_string()),
        _ => None,
    }
}

fn flatten_leaf_fields(
    ty: &super::ir::LlType,
    named: &HashMap<String, super::ir::LlType>,
    packed: &HashSet<String>,
    prefix: &mut Vec<(bool, i64)>,
    out: &mut Vec<(Vec<(bool, i64)>, super::ir::LlType)>,
    depth: u32,
) -> bool {
    use super::ir::LlType;
    if depth > 16 || out.len() > 32 {
        return false;
    }
    match ty {
        LlType::Named(name) => {
            if packed.contains(name) {
                return false;
            }
            let Some(resolved) = named.get(name) else { return false };
            flatten_leaf_fields(resolved, named, packed, prefix, out, depth + 1)
        }
        LlType::Struct(fields) => {
            if fields.is_empty() {
                return false;
            }
            for (idx, field) in fields.iter().enumerate() {
                prefix.push((true, idx as i64));
                if !flatten_leaf_fields(field, named, packed, prefix, out, depth + 1) {
                    prefix.pop();
                    return false;
                }
                prefix.pop();
            }
            true
        }
        LlType::Array(elem, count) => {
            let count = *count as usize;
            if count == 0 || count > 32 {
                return false;
            }
            for idx in 0..count {
                prefix.push((false, idx as i64));
                if !flatten_leaf_fields(elem, named, packed, prefix, out, depth + 1) {
                    prefix.pop();
                    return false;
                }
                prefix.pop();
            }
            true
        }
        LlType::Ptr(_) | LlType::Int(8 | 16 | 32 | 64) | LlType::Float => {
            if out.len() >= 32 {
                return false;
            }
            out.push((prefix.clone(), ty.clone()));
            true
        }
        _ => false,
    }
}

fn canonicalize_local_field_addresses_in(
    f: &mut FuncBlock,
    named: &HashMap<String, super::ir::LlType>,
    packed: &HashSet<String>,
) -> bool {
    use super::ir::LlType;
    struct Addr {
        root: String,
        root_ty: String,
        path: Vec<(bool, i64)>, // (struct member, index) after the leading 0
        ty: LlType,
        inbounds: bool,
    }
    fn render(addr: &Addr) -> String {
        format!(
            "getelementptr {}{}, ptr {}, {}",
            if addr.inbounds { "inbounds " } else { "" },
            addr.root_ty,
            addr.root,
            render_gep_indices(&addr.path)
        )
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
            Addr { root: base.root.clone(), root_ty: base.root_ty.clone(), path: base.path.clone(), ty: base.ty.clone(), inbounds: base.inbounds }
        } else {
            let Some((inbounds, gep)) = strip_gep_prefix(rest) else { continue };
            // `<source type>, ptr %base, <indices>`, split at the top level: a literal struct type has commas of its own
            let parts = split_top_level_commas(gep);
            let [source_text, base, raw_indices @ ..] = parts.as_slice() else { continue };
            let Some(base) = base.trim().strip_prefix("ptr ").and_then(|base| addrs.get(base.trim())) else { continue };
            let Ok(source) = super::parse::parse_type(source_text.trim()) else { continue };
            let raw_indices = strip_gep_metadata(raw_indices);
            let Some(indices) = constant_indices(&raw_indices.join(",")) else { continue };
            if source == LlType::Int(8) && indices.len() == 1 && indices[0] >= 0 && !base.root_ty.contains("<{") {
                let Some((mut sub_path, sub_ty)) = byte_offset_path(&base.ty, indices[0] as u64, named, packed, 0) else {
                    continue;
                };
                let mut path = base.path.clone();
                path.append(&mut sub_path);
                Addr { root: base.root.clone(), root_ty: base.root_ty.clone(), path, ty: sub_ty, inbounds: inbounds && base.inbounds }
            } else {
                if indices.first() != Some(&0) {
                    continue;
                }
                // The source type sits at the base address when it has the layout of the type there or of one of its first
                // members, or when it is a struct whose first members lead down to one of those, the GEP's own leading
                // zero indices stepping back down to it (`getelementptr %"metal::sampler", %element, 0, 0`).
                let mut wrappers = vec![source.clone()];
                while wrappers.len() < 16 {
                    let Some((_, first)) = type_member(wrappers.last().unwrap(), 0, named) else { break };
                    wrappers.push(first);
                }
                let mut path = base.path.clone();
                let mut ty = base.ty.clone();
                let mut matched = false;
                let mut skip = 0;
                'descend: for _ in 0..16 {
                    for (depth, wrapper) in wrappers.iter().enumerate() {
                        if same_layout_ty(&ty, wrapper, named, 0) {
                            if indices.len() > depth && indices[1..=depth].iter().all(|index| *index == 0) {
                                matched = true;
                                skip = depth;
                            }
                            break 'descend;
                        }
                    }
                    let Some((is_struct, first)) = type_member(&ty, 0, named) else { break };
                    path.push((is_struct, 0));
                    ty = first;
                }
                if !matched {
                    continue;
                }
                let mut ok = true;
                for index in &indices[1 + skip..] {
                    match type_member(&ty, *index, named) {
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
            }
        };
        let mut canonical = derived;
        if pointer_access_only(&f.body, name) {
            if let Some((mut sub_path, ptr_ty)) = zero_pointer_path(&canonical.ty, named) {
                canonical.path.append(&mut sub_path);
                canonical.ty = ptr_ty;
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

fn resolve_alias_map<'a>(mut cur: &'a str, aliases: &'a HashMap<String, String>) -> &'a str {
    for _ in 0..8 {
        match aliases.get(cur) {
            Some(next) => cur = next.as_str(),
            None => break,
        }
    }
    cur
}

fn owner_of_local<'a>(
    name: &'a str,
    allocas: &'a HashSet<String>,
    field_of: &'a HashMap<String, (String, String)>,
    bitcast_alias: &'a HashMap<String, String>,
) -> Option<&'a str> {
    let base = resolve_alias_map(name, bitcast_alias);
    if allocas.contains(base) {
        Some(base)
    } else {
        field_of.get(base).map(|(root, _)| root.as_str())
    }
}

/// Expands a non-volatile constant-length `@llvm.memcpy` between two local pointer-bearing structs of matching
/// layout into field-by-field GEPs, loads, and stores so field forwarding can see through aggregate copies.
fn expand_local_struct_memcpys_in(
    f: &mut FuncBlock,
    named: &HashMap<String, super::ir::LlType>,
    packed: &HashSet<String>,
) -> bool {
    use super::ir::LlType;
    let mut roots: HashMap<String, (String, LlType)> = HashMap::default();
    let mut allocas: HashSet<String> = HashSet::default();
    if let Some(params) = f
        .header
        .find(" @")
        .and_then(|at| f.header[at..].find('(').map(|open| at + open))
        .and_then(|open| matching_paren(&f.header, open).map(|close| &f.header[open + 1..close]))
    {
        for chunk in split_top_level_commas(params) {
            let Some(at) = chunk.find("byval(") else { continue };
            let open = at + "byval".len();
            let Some(close) = matching_paren(chunk, open) else { continue };
            let ty_text = chunk[open + 1..close].trim();
            if ty_text.contains("<{") {
                continue;
            }
            if let (Some(name), Ok(ty)) = (last_local_token(chunk), super::parse::parse_type(ty_text)) {
                roots.insert(name.to_string(), (ty_text.to_string(), ty));
            }
        }
    }
    let mut aliases: HashMap<String, String> = HashMap::default();
    for line in &f.body {
        let t = super::lex::strip_comment(line).trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        if !name.starts_with('%') {
            continue;
        }
        if let Some(allocated) = rest.strip_prefix("alloca ") {
            let ty_text = allocated.split(", align ").next().unwrap_or(allocated).trim();
            if allocated.contains(", i32 ") || allocated.contains(", i64 ") || ty_text.contains("<{") {
                continue;
            }
            if let Ok(ty) = super::parse::parse_type(ty_text) {
                allocas.insert(name.to_string());
                roots.insert(name.to_string(), (ty_text.to_string(), ty));
            }
        } else if let Some(cast) = rest.strip_prefix("bitcast ptr ") {
            if let Some(src) = cast.strip_suffix(" to ptr").map(str::trim) {
                let mut cur = src;
                for _ in 0..8 {
                    match aliases.get(cur) {
                        Some(next) => cur = next.as_str(),
                        None => break,
                    }
                }
                if roots.contains_key(cur) {
                    aliases.insert(name.to_string(), cur.to_string());
                }
            }
        }
    }
    if allocas.is_empty() {
        return false;
    }
    let header = &f.header;
    let mut serial = 0usize;
    let mut next_prefix = |body: &[String]| -> String {
        loop {
            let prefix = format!("%.mc{serial}.");
            serial += 1;
            if !header.contains(&prefix) && !body.iter().any(|l| l.contains(&prefix)) {
                return prefix;
            }
        }
    };
    let mut changed = false;
    let mut i = 0;
    while i < f.body.len() {
        let line = f.body[i].clone();
        let Some(call) = parse_call(super::lex::strip_comment(&line)) else {
            i += 1;
            continue;
        };
        if call.result.is_some()
            || !call.callee.starts_with("@llvm.memcpy.")
            || call.args.len() != 4
            || call.args[3] != "false"
        {
            i += 1;
            continue;
        }
        let Ok(len) = call.args[2].parse::<u64>() else {
            i += 1;
            continue;
        };
        let dst_root = resolve_alias_map(&call.args[0], &aliases).to_string();
        let src_root = resolve_alias_map(&call.args[1], &aliases).to_string();
        if dst_root == src_root || !allocas.contains(&dst_root) {
            i += 1;
            continue;
        }
        let (Some((dst_ty_text, dst_ty)), Some((src_ty_text, src_ty))) =
            (roots.get(&dst_root), roots.get(&src_root))
        else {
            i += 1;
            continue;
        };
        if !same_layout_ty(dst_ty, src_ty, named, 0)
            || type_layout_size_align(dst_ty, named, packed, 0).map(|(sz, _)| sz) != Some(len)
        {
            i += 1;
            continue;
        }
        let mut prefix_path = Vec::new();
        let mut leaves = Vec::new();
        if !flatten_leaf_fields(dst_ty, named, packed, &mut prefix_path, &mut leaves, 0)
            || leaves.is_empty()
            || !leaves
                .iter()
                .any(|(_, t)| matches!(resolve_named_type(t, named), Some(LlType::Ptr(_))))
        {
            i += 1;
            continue;
        }
        let Some(ir_tys): Option<Vec<String>> = leaves
            .iter()
            .map(|(_, t)| ll_type_to_ir(t, named))
            .collect()
        else {
            i += 1;
            continue;
        };
        let indent = leading_ws(&line).to_string();
        let pfx = next_prefix(&f.body);
        let mut expanded = Vec::with_capacity(leaves.len() * 4);
        for (k, ((path, _), ir_ty)) in leaves.iter().zip(ir_tys.iter()).enumerate() {
            let idx_str = render_gep_indices(path);
            expanded.push(format!(
                "{indent}{pfx}s{k} = getelementptr inbounds {src_ty_text}, ptr {src_root}, {idx_str}"
            ));
            expanded.push(format!("{indent}{pfx}v{k} = load {ir_ty}, ptr {pfx}s{k}"));
            expanded.push(format!(
                "{indent}{pfx}d{k} = getelementptr inbounds {dst_ty_text}, ptr {dst_root}, {idx_str}"
            ));
            expanded.push(format!("{indent}store {ir_ty} {pfx}v{k}, ptr {pfx}d{k}"));
        }
        let added = expanded.len();
        f.body.splice(i..=i, expanded);
        i += added;
        changed = true;
    }
    changed
}

fn forward_object_fields_in(f: &mut FuncBlock, named_types: &HashMap<String, super::ir::LlType>) -> bool {
    let mut entry_seen = false;
    let mut first_label = f.body.len();
    for (i, line) in f.body.iter().enumerate() {
        let t = super::lex::strip_comment(line).trim();
        if t.is_empty() {
            continue;
        }
        if t.ends_with(':') {
            if entry_seen {
                first_label = i;
                break;
            }
            entry_seen = true;
            continue;
        }
        entry_seen = true;
    }
    let mut allocas: HashSet<String> = HashSet::default();
    // Single-object allocas whose offset-0 member chain reaches a pointer field:
    // bare `%alloca` loads/stores target the same canonical field as a zero-index GEP.
    let mut alloca_zero_key: HashMap<String, (String, String, Vec<i64>, String)> = HashMap::default();
    let mut def_line: HashMap<String, usize> = HashMap::default();
    for (i, line) in f.body.iter().enumerate() {
        let t = super::lex::strip_comment(line).trim();
        if let Some((name, rest)) = t.split_once(" = ") {
            if name.starts_with('%') {
                def_line.insert(name.to_string(), i);
                if let Some(allocated) = rest.strip_prefix("alloca ") {
                    allocas.insert(name.to_string());
                    let ty_text = allocated.split(", align ").next().unwrap_or(allocated).trim();
                    if !allocated.contains(", i32 ") && !allocated.contains(", i64 ") {
                        if let Ok(ty) = super::parse::parse_type(ty_text) {
                            if let Some((path, _)) = zero_pointer_path(&ty, named_types) {
                                let indices = render_gep_indices(&path);
                                let mut full_path = Vec::with_capacity(1 + path.len());
                                full_path.push(0);
                                full_path.extend(path.iter().map(|(_, idx)| *idx));
                                alloca_zero_key.insert(
                                    name.to_string(),
                                    (name.to_string(), indices, full_path, ty_text.to_string()),
                                );
                            }
                        }
                    }
                }
            }
        }
    }
    if allocas.is_empty() {
        return false;
    }
    // field pointers: %g = getelementptr [inbounds] <T>, ptr %alloca, <indices> -> (alloca, indices)
    // plus no-op `bitcast ptr %x to ptr` aliases of allocas or field pointers.
    let mut field_of: HashMap<String, (String, String)> = HashMap::default();
    let mut field_source_type: HashMap<String, String> = HashMap::default();
    let mut bitcast_alias: HashMap<String, String> = HashMap::default();
    for line in &f.body {
        let t = super::lex::strip_comment(line).trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        if !name.starts_with('%') {
            continue;
        }
        if let Some(cast) = rest.strip_prefix("bitcast ptr ") {
            if let Some(src) = cast.strip_suffix(" to ptr").map(str::trim) {
                let mut cur = src;
                for _ in 0..8 {
                    match bitcast_alias.get(cur) {
                        Some(next) => cur = next.as_str(),
                        None => break,
                    }
                }
                if allocas.contains(cur) || field_of.contains_key(cur) {
                    bitcast_alias.insert(name.to_string(), cur.to_string());
                }
            }
            continue;
        }
        let Some((_, gep)) = strip_gep_prefix(rest) else { continue };
        let parts = split_top_level_commas(gep);
        let [source_text, base_part, raw_indices @ ..] = parts.as_slice() else { continue };
        let Some(base_raw) = base_part.trim().strip_prefix("ptr ").map(str::trim) else { continue };
        let mut base = base_raw;
        for _ in 0..8 {
            match bitcast_alias.get(base) {
                Some(next) => base = next.as_str(),
                None => break,
            }
        }
        let clean_indices = strip_gep_metadata(raw_indices)
            .iter()
            .map(|s| s.trim())
            .collect::<Vec<_>>()
            .join(", ");
        if allocas.contains(base) && !clean_indices.is_empty() && !clean_indices.contains('%') {
            field_of.insert(name.to_string(), (base.to_string(), clean_indices));
            field_source_type.insert(name.to_string(), source_text.trim().to_string());
        }
    }
    let resolve_field_key = |addr: &str| -> Option<(String, String)> {
        let base = resolve_alias_map(addr, &bitcast_alias);
        if let Some(key) = field_of.get(base) {
            return Some(key.clone());
        }
        alloca_zero_key
            .get(base)
            .map(|(root, indices, _, _)| (root.clone(), indices.clone()))
    };
    let is_store_dest_only = |t: &str, target: &str| -> bool {
        t.strip_prefix("store ")
            .and_then(|s| s.rsplit_once(", ptr "))
            .is_some_and(|(v, addr)| {
                !mentions(v, target) && addr.split(',').next().unwrap_or("").trim() == target
            })
    };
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
                let t = super::lex::strip_comment(line).trim();
                if !mentions(t, a) {
                    continue;
                }
                if is_store_dest_only(t, a.as_str()) || is_local_lifetime_call(t) {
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
                let t = super::lex::strip_comment(line).trim();
                let field_ok = fields.iter().all(|g| {
                    !mentions(t, g)
                        || t.split_once(" = ").is_some_and(|(n, _)| n == g.as_str())
                        || is_store_dest_only(t, g.as_str())
                });
                let cast_ok = casts.iter().all(|c| {
                    !mentions(t, c)
                        || t.split_once(" = ").is_some_and(|(n, _)| n == c.as_str())
                        || t.contains("@llvm.lifetime.")
                        || is_store_dest_only(t, c.as_str())
                });
                field_ok && cast_ok
            })
        })
        .cloned()
        .collect();
    // escapes: an alloca or one of its fields handed to anything but a store/load address or a lifetime marker
    let mut escaped: HashSet<String> = HashSet::default();
    for line in &f.body {
        let t = super::lex::strip_comment(line).trim();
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
            for (c, target) in &bitcast_alias {
                if mentions(t, c) {
                    let owner = field_of.get(target).map(|(a, _)| a).unwrap_or(target);
                    escaped.insert(owner.clone());
                }
            }
        }
        if let Some(stored) = t.strip_prefix("store ") {
            // the alloca or a field pointer stored as a value escapes, unless it lands in a write-only object
            if let Some((value, addr)) = stored.rsplit_once(", ptr ") {
                let addr = addr.split(',').next().unwrap_or("").trim();
                if resolve_field_key(addr).is_some_and(|(b, _)| write_only.contains(&b)) {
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
                for (c, target) in &bitcast_alias {
                    if mentions(value, c) {
                        let owner = field_of.get(target).map(|(a, _)| a).unwrap_or(target);
                        escaped.insert(owner.clone());
                    }
                }
            }
        }
    }
    // Extending the entry-only rule needs an alias proof as well as dominance.
    // Accept only direct, constant-index fields (including offset-0 bare-alloca pointer accesses)
    // of the same aggregate type with disjoint paths. Non-pointer fields at disjoint paths cannot
    // alias a pointer field as long as their loads/stores match their declared field type.
    let mut nonentry_unsafe = escaped.clone();
    let mut root_types = HashMap::<String, String>::default();
    let mut field_paths = HashMap::<String, (String, Vec<i64>)>::default();
    let mut field_tys = HashMap::<String, super::ir::LlType>::default();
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
    let mut bare_root_accessed: HashSet<String> = HashSet::default();
    for line in &f.body {
        let t = super::lex::strip_comment(line).trim();
        let addr_opt = if let Some(stored) = t.strip_prefix("store ") {
            stored.rsplit_once(", ptr ").map(|(_, a)| a.split(',').next().unwrap_or("").trim())
        } else if let Some((_, rest)) = t.split_once(" = ") {
            rest.strip_prefix("load ").and_then(|r| r.rsplit_once(", ptr ")).map(|(_, a)| a.split(',').next().unwrap_or("").trim())
        } else {
            None
        };
        if let Some(addr) = addr_opt {
            let base = resolve_alias_map(addr, &bitcast_alias);
            if allocas.contains(base) {
                bare_root_accessed.insert(base.to_string());
            }
        }
    }
    let mut paths: Vec<(String, Vec<i64>)> = field_paths.values().cloned().collect();
    for root in &bare_root_accessed {
        if let Some((_, _, zero_path, ty_text)) = alloca_zero_key.get(root) {
            paths.push((root.clone(), zero_path.clone()));
            if root_types.insert(root.clone(), ty_text.clone()).is_some_and(|prev| prev != *ty_text) {
                nonentry_unsafe.insert(root.clone());
            }
        } else {
            nonentry_unsafe.insert(root.clone());
        }
    }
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
        let t = super::lex::strip_comment(line).trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        if rest.starts_with("bitcast ") && (allocas.iter().any(|root| mentions(rest, root))
            || field_of.keys().any(|field| mentions(rest, field)))
            && f.body.iter().filter(|use_line| mentions(use_line, name))
                .all(|use_line| def_lhs(use_line) == Some(name)
                    || is_local_lifetime_call(use_line))
        {
            lifetime_casts.insert(name.to_string());
        }
        let Some((root, _)) = field_of.get(name) else { continue };
        let Some(source_type) = field_source_type.get(name) else {
            nonentry_unsafe.insert(root.clone());
            continue;
        };
        if let Some(ty) = field_paths.get(name).and_then(|(_, path)| {
            field_type_at(source_type, path, named_types)
        }) {
            field_tys.insert(name.to_string(), ty);
        } else {
            nonentry_unsafe.insert(root.clone());
        }
        if root_types.insert(root.clone(), source_type.clone())
            .is_some_and(|previous| previous != *source_type)
        {
            nonentry_unsafe.insert(root.clone());
        }
    }

    let accessed_type_matches_field = |addr_base: &str, accessed_ty: &super::ir::LlType| -> bool {
        if let Some(fty) = field_tys.get(addr_base) {
            same_layout_ty(fty, accessed_ty, named_types, 0)
                || (matches!(resolve_named_type(fty, named_types), Some(super::ir::LlType::Ptr(_)))
                    && matches!(accessed_ty, super::ir::LlType::Ptr(_)))
        } else {
            alloca_zero_key.contains_key(addr_base)
                && matches!(accessed_ty, super::ir::LlType::Ptr(_))
        }
    };
    for line in &f.body {
        let text = super::lex::strip_comment(line).trim();
        let lhs = def_lhs(text);
        let locals = text.split('%').skip(1).map(|tail| {
            format!("%{}", tail.chars().take_while(|c| is_name_char(*c)).collect::<String>())
        }).collect::<HashSet<_>>();
        let used_roots = locals
            .iter()
            .filter_map(|name| owner_of_local(name, &allocas, &field_of, &bitcast_alias))
            .collect::<HashSet<_>>();
        for root in used_roots {
            let root_tokens: Vec<&str> = locals
                .iter()
                .filter(|name| owner_of_local(name, &allocas, &field_of, &bitcast_alias) == Some(root))
                .map(String::as_str)
                .collect();
            if root_tokens.is_empty() { continue; }
            let own_alloca = lhs == Some(root) && text.contains(" = alloca ");
            let field_definition = lhs.is_some_and(|name| field_of.get(name).is_some_and(|(owner, _)| owner == root));
            let alias_definition = lhs.is_some_and(|name| {
                bitcast_alias
                    .get(name)
                    .is_some_and(|target| owner_of_local(target, &allocas, &field_of, &bitcast_alias) == Some(root))
            });
            let lifetime = is_local_lifetime_call(text)
                || lhs.is_some_and(|name| lifetime_casts.contains(name));
            let field_access = !text.contains("volatile") && !text.contains("atomic") && {
                if let Some(stored) = text.strip_prefix("store ") {
                    stored.rsplit_once(", ptr ").is_some_and(|(val_part, addr_part)| {
                        let address = addr_part.split(',').next().unwrap_or("").trim();
                        let addr_base = resolve_alias_map(address, &bitcast_alias);
                        if owner_of_local(address, &allocas, &field_of, &bitcast_alias) == Some(root) {
                            root_tokens.iter().all(|tok| !mentions(val_part, tok))
                                && super::parse::parse_type_prefix(stored.trim()).ok().is_some_and(|ty| {
                                    accessed_type_matches_field(addr_base, &ty)
                                })
                        } else {
                            resolve_field_key(address).is_some_and(|(b, _)| write_only.contains(&b))
                        }
                    })
                } else if let Some((_, rest)) = text.split_once(" = ") {
                    rest.strip_prefix("load ").and_then(|load| load.rsplit_once(", ptr ")).is_some_and(|(ty_part, addr_part)| {
                        let address = addr_part.split(',').next().unwrap_or("").trim();
                        let addr_base = resolve_alias_map(address, &bitcast_alias);
                        owner_of_local(address, &allocas, &field_of, &bitcast_alias) == Some(root)
                            && super::parse::parse_type(ty_part.trim()).ok().is_some_and(|ty| {
                                accessed_type_matches_field(addr_base, &ty)
                            })
                    })
                } else {
                    false
                }
            };
            if !(own_alloca || field_definition || alias_definition || lifetime || field_access) {
                nonentry_unsafe.insert(root.to_string());
            }
        }
    }
    let flow = local_field_flow(f);
    let params: HashSet<String> = parse_def_header(&f.header)
        .map(|sig| sig.params.into_iter().filter(|p| !p.is_empty()).collect())
        .unwrap_or_default();
    let resolve_field_path = |addr: &str| -> Option<(String, Vec<i64>)> {
        let base = resolve_alias_map(addr, &bitcast_alias);
        if let Some(p) = field_paths.get(base) {
            return Some(p.clone());
        }
        alloca_zero_key
            .get(base)
            .map(|(root, _, path, _)| (root.clone(), path.clone()))
    };
    struct FieldStore {
        line: usize,
        value: Option<String>,
        ty: Option<super::ir::LlType>,
    }
    let mut all_stores: HashMap<(String, String), Vec<FieldStore>> = HashMap::default();
    let mut canonical_stores = HashMap::<(String, Vec<i64>), usize>::default();
    for (i, line) in f.body.iter().enumerate() {
        let t = super::lex::strip_comment(line).trim();
        let Some(stored) = t.strip_prefix("store ") else { continue };
        let Some((value, addr)) = stored.rsplit_once(", ptr ") else { continue };
        let addr = addr.split(',').next().unwrap_or("").trim();
        let Some(key) = resolve_field_key(addr) else { continue };
        if let Some(path) = resolve_field_path(addr) {
            *canonical_stores.entry(path).or_default() += 1;
        }
        let stored_ty = super::parse::parse_type_prefix(stored).ok();
        // `ptr addrspace(N) %v` first: "ptr " also prefixes it, and read that way the value was "addrspace(2) %v", so a
        // buffer pointer kept in an object field was never forwarded (Blender Eevee's light_cull_buf, re-read in the light loop)
        let value = value.trim();
        let addrspace = value.split_once(") ").and_then(|(ty, v)| ty.starts_with("ptr addrspace(").then_some(v));
        let ptr_val = addrspace
            .or_else(|| value.strip_prefix("ptr "))
            .map(str::trim)
            .filter(|v| v.starts_with('%') || v.starts_with('@'))
            .map(str::to_string);
        all_stores.entry(key).or_default().push(FieldStore {
            line: i,
            value: ptr_val,
            ty: stored_ty,
        });
    }
    let value_dominates = |val: &str, load_line: usize| -> bool {
        if val.starts_with('@') || params.contains(val) {
            return true;
        }
        let Some(&def_at) = def_line.get(val) else { return false };
        if def_at < first_label && load_line > def_at {
            return true;
        }
        let Some((positions, dominance)) = flow.as_ref() else { return false };
        let from = positions[def_at];
        let to = positions[load_line];
        if from == to {
            def_at < load_line
        } else {
            dominance[from].is_some()
                && dominance[to].is_some()
                && crate::dominators::dominates_interval(dominance, from, to)
        }
    };
    let mut value_map: HashMap<String, String> = HashMap::default();
    let mut drop: HashSet<usize> = HashSet::default();
    for (i, line) in f.body.iter().enumerate() {
        let t = super::lex::strip_comment(line).trim();
        let Some((name, rest)) = t.split_once(" = ") else { continue };
        let Some(rest) = rest.strip_prefix("load ") else { continue };
        if !rest.starts_with("ptr") {
            continue;
        }
        let Some(pos) = rest.find(", ptr ") else { continue };
        let addr = rest[pos + 6..].split(',').next().unwrap_or("").trim();
        let Some(key) = resolve_field_key(addr) else { continue };
        if escaped.contains(&key.0) {
            continue;
        }
        let Some(ss) = all_stores.get(&key) else { continue };
        if ss.is_empty() {
            continue;
        }
        let load_ty = super::parse::parse_type(rest[..pos].trim()).ok();
        let forwarded = if ss.len() == 1 && ss[0].line < first_label {
            (ss[0].line < i
                && matches!(load_ty, Some(super::ir::LlType::Ptr(_)))
                && ss[0].ty == load_ty
                && resolve_field_path(addr)
                    .is_none_or(|path| canonical_stores.get(&path) == Some(&1)))
                .then(|| ss[0].value.clone())
                .flatten()
        } else if nonentry_unsafe.contains(&key.0)
            || resolve_field_path(addr).and_then(|path| canonical_stores.get(&path)) != Some(&ss.len())
            || !matches!(load_ty, Some(super::ir::LlType::Ptr(_)))
        {
            None
        } else if let Some((positions, dominance)) = flow.as_ref() {
            let store_blk = positions[ss[0].line];
            let load_blk = positions[i];
            let one_block = ss.iter().all(|s| positions[s.line] == store_blk);
            if one_block && dominance[store_blk].is_some() && dominance[load_blk].is_some() {
                let chosen = if load_blk == store_blk {
                    ss.iter().filter(|s| s.line < i).max_by_key(|s| s.line)
                } else if crate::dominators::dominates_interval(dominance, store_blk, load_blk) {
                    ss.iter().max_by_key(|s| s.line)
                } else {
                    None
                };
                chosen.and_then(|st| {
                    (st.ty == load_ty).then(|| st.value.clone()).flatten()
                })
            } else if let Some(first_val) = ss[0].value.as_deref() {
                let same_everywhere = ss
                    .iter()
                    .all(|s| s.value.as_deref() == Some(first_val) && s.ty == load_ty);
                (same_everywhere && value_dominates(first_val, i))
                    .then(|| first_val.to_string())
            } else {
                None
            }
        } else {
            None
        };
        if let Some(value) = forwarded {
            value_map.insert(name.to_string(), value);
            drop.insert(i);
        }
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

fn field_type_at(
    source: &str,
    path: &[i64],
    named: &HashMap<String, super::ir::LlType>,
) -> Option<super::ir::LlType> {
    use super::ir::LlType;
    let mut ty = super::parse::parse_type(source).ok()?;
    for index in path.iter().skip(1) {
        let mut seen = HashSet::default();
        while let LlType::Named(name) = &ty {
            if !seen.insert(name.clone()) { return None; }
            ty = named.get(name)?.clone();
        }
        let index = usize::try_from(*index).ok()?;
        ty = match ty {
            LlType::Struct(fields) => fields.get(index)?.clone(),
            LlType::Array(element, count) if index < count as usize => *element,
            _ => return None,
        };
    }
    Some(ty)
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

#[cfg(test)]
mod object_field_forward_tests {
    use super::inline_and_forward_object_fields;

    #[test]
    fn angle_texture_env_offset_zero_bare_alloca_and_two_level_indirection_forward() {
        let src = r#"%"metal::texture2d" = type { ptr addrspace(1) }
%"metal::sampler" = type { ptr addrspace(2) }
%ANGLETextureEnv = type { ptr, ptr }
define internal <4 x float> @sample_helper(ptr %env, <2 x float> %uv) {
  %tp = load ptr, ptr %env, align 8
  %tex = load ptr addrspace(1), ptr %tp, align 8
  %sp_gep = getelementptr inbounds %ANGLETextureEnv, ptr %env, i64 0, i32 1
  %sp = load ptr, ptr %sp_gep, align 8
  %samp = load ptr addrspace(2), ptr %sp, align 8
  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv)
  ret <4 x float> %c
}
define <4 x float> @main0(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp, <2 x float> %uv) {
entry:
  %tex_local = alloca %"metal::texture2d", align 8
  %samp_local = alloca %"metal::sampler", align 8
  %env = alloca %ANGLETextureEnv, align 8
  store ptr addrspace(1) %u_tex, ptr %tex_local, align 8
  store ptr addrspace(2) %u_samp, ptr %samp_local, align 8
  store ptr %tex_local, ptr %env, align 8
  %env_s = getelementptr inbounds %ANGLETextureEnv, ptr %env, i64 0, i32 1
  store ptr %samp_local, ptr %env_s, align 8
  %r = call <4 x float> @sample_helper(ptr %env, <2 x float> %uv)
  ret <4 x float> %r
}
"#;
        let out = inline_and_forward_object_fields(src).expect("forwarded");
        assert!(
            out.contains("@air.sample_texture_2d.v4f32(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp"),
            "both texture (offset-0 bare alloca) and sampler must forward:
{out}"
        );
    }

    #[test]
    fn helper_returning_addrspace_texture_pointer_is_inlined_and_forwarded() {
        let src = r#"%Env = type { ptr addrspace(1), ptr addrspace(2) }
define internal ptr addrspace(1) @get_tex(ptr %env) {
  %t = load ptr addrspace(1), ptr %env, align 8
  ret ptr addrspace(1) %t
}
define <4 x float> @main0(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp, <2 x float> %uv) {
  %env = alloca %Env, align 8
  %f0 = getelementptr inbounds %Env, ptr %env, i64 0, i32 0
  store ptr addrspace(1) %u_tex, ptr %f0, align 8
  %t = call ptr addrspace(1) @get_tex(ptr %env)
  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %u_samp, <2 x float> %uv)
  ret <4 x float> %c
}
"#;
        let out = inline_and_forward_object_fields(src).expect("inlined and forwarded");
        assert!(!out.contains("call ptr addrspace(1) @get_tex"), "helper must be inlined:
{out}");
        assert!(
            out.contains("@air.sample_texture_2d.v4f32(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp"),
            "texture must forward after inlining addrspace-returning helper:
{out}"
        );
    }

    #[test]
    fn byte_offset_gep_and_bitcast_of_alloca_canonicalize_and_forward() {
        let src = r#"%"metal::texture2d" = type { ptr addrspace(1) }
%"metal::sampler" = type { ptr addrspace(2) }
%Env = type { %"metal::texture2d", %"metal::sampler" }
define <4 x float> @main0(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp, <2 x float> %uv) {
  %env = alloca %Env, align 8
  %c = bitcast ptr %env to ptr
  store ptr addrspace(1) %u_tex, ptr %c, align 8
  %s_byte = getelementptr inbounds i8, ptr %env, i64 8
  store ptr addrspace(2) %u_samp, ptr %s_byte, align 8
  %t_gep = getelementptr inbounds %Env, ptr %env, i64 0, i32 0, i32 0, !dbg !10
  %t = load ptr addrspace(1), ptr %t_gep, align 8
  %s_gep = getelementptr inbounds %Env, ptr %env, i64 0, i32 1, i32 0
  %s = load ptr addrspace(2), ptr %s_gep, align 8
  %r = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv)
  ret <4 x float> %r
}
"#;
        let out = inline_and_forward_object_fields(src).expect("forwarded");
        assert!(
            out.contains("@air.sample_texture_2d.v4f32(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp"),
            "bitcast-of-alloca, byte-offset GEP, and !dbg metadata must forward:
{out}"
        );
    }

    #[test]
    fn non_entry_mixed_struct_and_null_init_then_store_forward_across_blocks() {
        let src = r#"%MixedEnv = type { ptr addrspace(1), i32, ptr addrspace(2) }
define <4 x float> @main0(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp, i1 %flag, <2 x float> %uv) {
entry:
  %env = alloca %MixedEnv, align 8
  %f1 = getelementptr inbounds %MixedEnv, ptr %env, i64 0, i32 1
  store i32 7, ptr %f1, align 4
  br i1 %flag, label %init, label %exit

init:
  %f0 = getelementptr inbounds %MixedEnv, ptr %env, i64 0, i32 0
  store ptr addrspace(1) null, ptr %f0, align 8
  store ptr addrspace(1) %u_tex, ptr %f0, align 8
  %f2 = getelementptr inbounds %MixedEnv, ptr %env, i64 0, i32 2
  store ptr addrspace(2) %u_samp, ptr %f2, align 8
  br label %use

use:
  %g0 = getelementptr inbounds %MixedEnv, ptr %env, i64 0, i32 0
  %t = load ptr addrspace(1), ptr %g0, align 8
  %g2 = getelementptr inbounds %MixedEnv, ptr %env, i64 0, i32 2
  %s = load ptr addrspace(2), ptr %g2, align 8
  %r = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv)
  ret <4 x float> %r

exit:
  ret <4 x float> zeroinitializer
}
"#;
        let out = inline_and_forward_object_fields(src).expect("forwarded");
        assert!(
            out.contains("@air.sample_texture_2d.v4f32(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp"),
            "non-entry mixed struct with null-init + real store must forward to dominated block:
{out}"
        );
    }

    #[test]
    fn local_struct_memcpy_expands_and_forwards_texture_field() {
        let src = r#"%"metal::texture2d" = type { ptr addrspace(1) }
%"metal::sampler" = type { ptr addrspace(2) }
%Env = type { %"metal::texture2d", %"metal::sampler" }
define <4 x float> @main0(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp, <2 x float> %uv) {
  %src = alloca %Env, align 8
  %dst = alloca %Env, align 8
  store ptr addrspace(1) %u_tex, ptr %src, align 8
  %s_src = getelementptr inbounds %Env, ptr %src, i64 0, i32 1, i32 0
  store ptr addrspace(2) %u_samp, ptr %s_src, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %dst, ptr align 8 %src, i64 16, i1 false)
  %t_dst = getelementptr inbounds %Env, ptr %dst, i64 0, i32 0, i32 0
  %t = load ptr addrspace(1), ptr %t_dst, align 8
  %s_dst = getelementptr inbounds %Env, ptr %dst, i64 0, i32 1, i32 0
  %s = load ptr addrspace(2), ptr %s_dst, align 8
  %r = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv)
  ret <4 x float> %r
}
"#;
        let out = inline_and_forward_object_fields(src).expect("expanded and forwarded");
        assert!(!out.contains("@llvm.memcpy"), "local struct memcpy must be expanded:
{out}");
        assert!(
            out.contains("@air.sample_texture_2d.v4f32(ptr addrspace(1) %u_tex, ptr addrspace(2) %u_samp"),
            "texture and sampler must forward through local memcpy:
{out}"
        );
    }

    #[test]
    fn negative_control_conflicting_branch_stores_are_not_forwarded() {
        let src = r#"%Env = type { ptr addrspace(1), ptr addrspace(2) }
define <4 x float> @main0(ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(2) %s, i1 %cond, <2 x float> %uv) {
entry:
  %env = alloca %Env, align 8
  %f0 = getelementptr inbounds %Env, ptr %env, i64 0, i32 0
  br i1 %cond, label %a, label %b

a:
  store ptr addrspace(1) %t0, ptr %f0, align 8
  br label %merge

b:
  store ptr addrspace(1) %t1, ptr %f0, align 8
  br label %merge

merge:
  %t = load ptr addrspace(1), ptr %f0, align 8
  %r = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv)
  ret <4 x float> %r
}
"#;
        let out = inline_and_forward_object_fields(src).unwrap_or_else(|| src.to_string());
        assert!(
            out.contains("%t = load ptr addrspace(1), ptr %f0"),
            "conflicting texture stores across branches must NOT be forwarded:\n{out}"
        );
    }

    #[test]
    fn negative_control_entry_aggregate_clobber_and_addrspace_mismatch_are_not_forwarded() {
        let agg_clobber = r#"%Env = type { ptr addrspace(1), ptr addrspace(2) }
define <4 x float> @main0(ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(2) %s, <2 x float> %uv) {
entry:
  %env = alloca %Env, align 8
  store ptr addrspace(1) %t0, ptr %env, align 8
  store %Env { ptr addrspace(1) undef, ptr addrspace(2) undef }, ptr %env, align 8
  %t = load ptr addrspace(1), ptr %env, align 8
  %r = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x float> %uv)
  ret <4 x float> %r
}
"#;
        let out = inline_and_forward_object_fields(agg_clobber).unwrap_or_else(|| agg_clobber.to_string());
        assert!(
            out.contains("%t = load ptr addrspace(1), ptr %env"),
            "entry aggregate store must prevent forwarding:\n{out}"
        );

        let as_mismatch = r#"%Env = type { ptr addrspace(1), ptr addrspace(2) }
define ptr addrspace(2) @main0(ptr addrspace(1) %t0) {
entry:
  %env = alloca %Env, align 8
  store ptr addrspace(1) %t0, ptr %env, align 8
  %wrong = load ptr addrspace(2), ptr %env, align 8
  ret ptr addrspace(2) %wrong
}
"#;
        let out2 = inline_and_forward_object_fields(as_mismatch).unwrap_or_else(|| as_mismatch.to_string());
        assert!(
            out2.contains("%wrong = load ptr addrspace(2), ptr %env"),
            "mismatched pointer address-space load must NOT be forwarded:\n{out2}"
        );
    }

    #[test]
    fn e2e_angle_offset_zero_texture_env_repro_translates_to_valid_spirv() {
        let src = r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "spirv-unknown-vulkan1.2"

%"metal::texture2d" = type { ptr addrspace(1) }
%"metal::sampler" = type { ptr addrspace(2) }
%ANGLETextureEnv = type { ptr, ptr }
%ANGLETextureEnvs = type { %ANGLETextureEnv }

define internal fastcc <4 x float> @sample_helper(ptr %env, ptr addrspace(2) %samp, <2 x float> %uv) {
  %tp_gep = getelementptr inbounds %ANGLETextureEnv, ptr %env, i64 0, i32 0
  %tp = load ptr, ptr %tp_gep, align 8
  %tex_gep = getelementptr inbounds %"metal::texture2d", ptr %tp, i64 0, i32 0
  %tex = load ptr addrspace(1), ptr %tex_gep, align 8
  %res = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %samp, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.000000e+00, float 0.000000e+00, i32 0)
  %col = extractvalue { <4 x float>, i8 } %res, 0
  ret <4 x float> %col
}

define <4 x float> @main0(<2 x float> %0, ptr byval([2 x ptr addrspace(1)]) %1, ptr addrspace(2) %2) {
entry:
  %src = alloca %ANGLETextureEnvs, align 8
  %envs = alloca %ANGLETextureEnvs, align 8
  %tex1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %1, i64 0, i64 1
  store ptr %tex1, ptr %src, align 8
  %src_s = getelementptr inbounds i8, ptr %src, i64 8
  store ptr addrspace(2) %2, ptr %src_s, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %envs, ptr align 8 %src, i64 16, i1 false)
  %env0 = getelementptr inbounds %ANGLETextureEnvs, ptr %envs, i64 0, i32 0
  %r = call fastcc <4 x float> @sample_helper(ptr %env0, ptr addrspace(2) %2, <2 x float> %0)
  ret <4 x float> %r
}

declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

!air.fragment = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}

!0 = !{ptr @main0, !1, !2}
!1 = !{!7}
!2 = !{!3, !4, !8}
!3 = !{i32 0, !"air.fragment_input", !"user(uv)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 2, !"air.sample", !"air.arg_type_name", !"array<texture2d<float, sample>, 2>", !"air.arg_name", !"tex"}
!5 = !{i32 2, i32 7, i32 0}
!6 = !{!"Metal", i32 3, i32 2, i32 0}
!7 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!8 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"samp"}
"#;
        let pre_err = crate::translate_native_no_retry(src, crate::passes::Stage::Fragment)
            .expect_err("initial translation must fail with texture pointer placeholder");
        assert!(
            pre_err.contains("the texture operand is a pointer placeholder for a field of a local object"),
            "unexpected initial error: {pre_err}"
        );
        let retry = inline_and_forward_object_fields(src).expect("retry must inline and forward");
        let spv = crate::translate_native_no_retry(&retry, crate::passes::Stage::Fragment)
            .unwrap_or_else(|e| panic!("retry translation failed: {e}\n{retry}"));
        let scratch = std::env::temp_dir().join(format!("m2v_nm794_e2e_{}", std::process::id()));
        let val = crate::tools::spirv_val_bytes(&spv, &scratch);
        let _ = std::fs::remove_dir_all(&scratch);
        val.expect("translated SPIR-V must pass spirv-val");
        let asm = crate::disassemble(&spv).expect("disassemble");
        assert!(
            asm.contains("OpImageSampleImplicitLod"),
            "real texture sample must survive (not folded to zero):\n{asm}"
        );
    }
}
