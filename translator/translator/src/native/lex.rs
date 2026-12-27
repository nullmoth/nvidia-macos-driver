pub(super) struct TopLevelSplit<'a> {
    s: &'a str,
    sep: char,
    pos: usize,
    done: bool,
}

impl<'a> Iterator for TopLevelSplit<'a> {
    type Item = &'a str;

    fn next(&mut self) -> Option<Self::Item> {
        if self.done {
            return None;
        }
        let mut depth = 0i32;
        let mut in_string = false;
        let mut escaped = false;
        let start = self.pos;
        for (rel, c) in self.s[start..].char_indices() {
            if in_string {
                if escaped {
                    escaped = false;
                } else if c == '\\' {
                    escaped = true;
                } else if c == '"' {
                    in_string = false;
                }
                continue;
            }
            if c == '"' {
                in_string = true;
                continue;
            }
            match c {
                '<' | '[' | '{' | '(' => depth += 1,
                '>' | ']' | '}' | ')' => depth -= 1,
                _ if c == self.sep && depth == 0 => {
                    let abs = start + rel;
                    self.pos = abs + c.len_utf8();
                    return Some(self.s[start..abs].trim());
                }
                _ => {}
            }
        }
        self.done = true;
        Some(self.s[start..].trim())
    }
}

pub(super) fn split_top_level_iter(s: &str, sep: char) -> TopLevelSplit<'_> {
    TopLevelSplit {
        s,
        sep,
        pos: 0,
        done: false,
    }
}

pub(super) fn split_top_level(s: &str, sep: char) -> Vec<&str> {
    split_top_level_iter(s, sep).collect()
}

// Attachments are not operands. Leave the original instruction and all module
// metadata intact; only skip attachments in comma-separated operand parsers.
pub(super) fn split_instruction_operands(s: &str) -> Vec<&str> {
    split_top_level(instruction_without_attachments(s), ',')
}

pub(super) fn instruction_without_attachments(s: &str) -> &str {
    let s = strip_comment(s);
    for part in split_top_level_iter(s, ',') {
        let Some((kind, node)) = part.split_once(char::is_whitespace) else {
            continue;
        };
        if kind.starts_with('!')
            && kind.len() > 1
            && kind[1..].chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '_' | '.' | '-'))
            && node.trim_start().starts_with('!')
        {
            let offset = part.as_ptr() as usize - s.as_ptr() as usize;
            let prefix = s[..offset].trim_end();
            return prefix.strip_suffix(',').unwrap_or(prefix).trim_end();
        }
    }
    s
}

pub(super) struct TopLevelWhitespaceSpans<'a> {
    s: &'a str,
    pos: usize,
}

impl<'a> Iterator for TopLevelWhitespaceSpans<'a> {
    type Item = (usize, usize);

    fn next(&mut self) -> Option<Self::Item> {
        let mut depth = 0i32;
        let mut start = None;
        let mut in_string = false;
        let mut escaped = false;
        let base = self.pos;
        for (rel, c) in self.s[base..].char_indices() {
            let i = base + rel;
            if in_string {
                if escaped {
                    escaped = false;
                } else if c == '\\' {
                    escaped = true;
                } else if c == '"' {
                    in_string = false;
                }
                continue;
            }
            if c == '"' {
                if start.is_none() {
                    start = Some(i);
                }
                in_string = true;
                continue;
            }
            match c {
                '<' | '[' | '{' | '(' => {
                    if start.is_none() {
                        start = Some(i);
                    }
                    depth += 1;
                }
                '>' | ']' | '}' | ')' => depth -= 1,
                c if c.is_whitespace() && depth == 0 => {
                    if let Some(st) = start.take() {
                        self.pos = i + c.len_utf8();
                        return Some((st, i));
                    }
                }
                _ => {
                    if start.is_none() {
                        start = Some(i);
                    }
                }
            }
        }
        self.pos = self.s.len();
        start.map(|st| (st, self.s.len()))
    }
}

pub(super) fn split_top_level_whitespace_spans(s: &str) -> TopLevelWhitespaceSpans<'_> {
    TopLevelWhitespaceSpans { s, pos: 0 }
}

pub(super) fn split_top_level_whitespace_iter(s: &str) -> impl Iterator<Item = &str> {
    split_top_level_whitespace_spans(s).map(move |(st, en)| &s[st..en])
}

pub(super) fn split_top_level_whitespace(s: &str) -> Vec<&str> {
    split_top_level_whitespace_iter(s).collect()
}

const INLINE_TOKEN_CAP: usize = 8;

/// Stores top-level whitespace token byte spans inline for common operands
/// (up to 8 tokens) and spills to a `Vec` only for unusually long inputs.
pub(super) enum TokenSpans {
    Inline {
        buf: [(usize, usize); INLINE_TOKEN_CAP],
        len: usize,
    },
    Heap(Vec<(usize, usize)>),
}

impl TokenSpans {
    pub(super) fn from_str(s: &str) -> Self {
        let mut buf = [(0usize, 0usize); INLINE_TOKEN_CAP];
        let mut len = 0usize;
        let mut iter = split_top_level_whitespace_spans(s);
        while let Some(span) = iter.next() {
            if len < INLINE_TOKEN_CAP {
                buf[len] = span;
                len += 1;
            } else {
                let mut vec = Vec::with_capacity(INLINE_TOKEN_CAP * 2);
                vec.extend_from_slice(&buf[..INLINE_TOKEN_CAP]);
                vec.push(span);
                vec.extend(iter);
                return Self::Heap(vec);
            }
        }
        Self::Inline { buf, len }
    }

    pub(super) fn as_slice(&self) -> &[(usize, usize)] {
        match self {
            Self::Inline { buf, len } => &buf[..*len],
            Self::Heap(vec) => vec.as_slice(),
        }
    }
}

pub(super) fn strip_comment(s: &str) -> &str {
    let mut in_string = false;
    let mut escaped = false;
    for (i, c) in s.char_indices() {
        if in_string {
            if escaped {
                escaped = false;
            } else if c == '\\' {
                escaped = true;
            } else if c == '"' {
                in_string = false;
            }
            continue;
        }
        if c == '"' {
            in_string = true;
            continue;
        }
        if c == ';' {
            return &s[..i];
        }
    }
    s
}

pub(super) fn matching_paren(s: &str, open: usize) -> Option<usize> {
    matching_delim(s, open, '(', ')')
}

pub(super) fn matching_angle(s: &str, open: usize) -> Option<usize> {
    matching_delim(s, open, '<', '>')
}

pub(super) fn matching_delim(s: &str, open: usize, left: char, right: char) -> Option<usize> {
    if s[open..].chars().next()? != left {
        return None;
    }
    let mut depth = 0i32;
    for (rel, c) in s[open..].char_indices() {
        if c == left {
            depth += 1;
        } else if c == right {
            depth -= 1;
            if depth == 0 {
                return Some(open + rel);
            }
        }
    }
    None
}

pub(super) fn parse_u32(s: &str) -> Result<u32, String> {
    s.parse()
        .map_err(|e| format!("native emitter: expected u32 integer `{s}`: {e}"))
}

pub(super) fn parse_float_literal(s: &str) -> Result<f64, String> {
    let looks_float = s.contains('.') || s.contains('e') || s.contains('E');
    if !looks_float {
        return Err(format!("native emitter: not a decimal float literal `{s}`"));
    }
    s.parse()
        .map_err(|e| format!("native emitter: expected float `{s}`: {e}"))
}

pub(super) fn parse_float32_hex_literal(s: &str) -> Option<u32> {
    let hex = s.strip_prefix("f0x")?;
    if hex.len() != 8 {
        return None;
    }
    u32::from_str_radix(hex, 16).ok()
}

pub(super) fn parse_half_literal(s: &str) -> Option<u16> {
    let hex = s.strip_prefix("0xH")?;
    u16::from_str_radix(hex, 16).ok()
}

pub(super) fn parse_bfloat_literal(s: &str) -> Option<u16> {
    let hex = s.strip_prefix("0xR")?;
    u16::from_str_radix(hex, 16).ok()
}

pub(super) fn parse_hex_literal(s: &str) -> Option<u64> {
    let hex = s.strip_prefix("0x")?;
    u64::from_str_radix(hex, 16).ok()
}

pub(super) fn parse_i64_literal(s: &str) -> Result<i64, String> {
    if !s.starts_with('-') {
        return Err(format!("native emitter: not a signed integer `{s}`"));
    }
    s.parse()
        .map_err(|e| format!("native emitter: expected signed integer `{s}`: {e}"))
}

pub(super) fn parse_u64_literal(s: &str) -> Result<u64, String> {
    if let Some(hex) = s.strip_prefix("0x") {
        u64::from_str_radix(hex, 16)
            .map_err(|e| format!("native emitter: expected hex integer `{s}`: {e}"))
    } else {
        s.parse()
            .map_err(|e| format!("native emitter: expected integer `{s}`: {e}"))
    }
}

pub(super) fn parse_float_special_literal(s: &str) -> Option<u32> {
    let s = s.trim();
    let s = s.strip_prefix('+').unwrap_or(s);
    match s {
        "qnan" => Some(0x7FC0_0000),
        "-qnan" => Some(0xFFC0_0000),
        "snan" => Some(0x7F80_0001),
        "-snan" => Some(0xFF80_0001),
        "inf" => Some(0x7F80_0000),
        "-inf" => Some(0xFF80_0000),
        "nan" => Some(0x7FC0_0000),
        "-nan" => Some(0xFFC0_0000),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn float32_bit_literal_requires_exact_width() {
        assert_eq!(parse_float32_hex_literal("f0x358637BD"), Some(0x3586_37bd));
        assert_eq!(parse_float32_hex_literal("f0x00000000"), Some(0));
        assert_eq!(parse_float32_hex_literal("f0x1234567"), None);
        assert_eq!(parse_float32_hex_literal("f0x123456789"), None);
        assert_eq!(parse_float32_hex_literal("f0x1234567g"), None);
    }

    #[test]
    fn instruction_operands_exclude_only_top_level_attachments() {
        assert_eq!(
            split_instruction_operands("[ %a, %entry ], [ %b, %loop ], !dbg !41, !custom !{i32 1}"),
            vec!["[ %a, %entry ]", "[ %b, %loop ]"]
        );
        assert_eq!(
            split_instruction_operands(r#"{ i32, i8 } %"v, !dbg !41", 1, !dbg !42 ; note"#),
            vec![r#"{ i32, i8 } %"v, !dbg !41""#, "1"]
        );
        assert_eq!(split_instruction_operands("i32 %v, not_an_index"), vec!["i32 %v", "not_an_index"]);
        assert_eq!(split_instruction_operands("i32 %v, !malformed"), vec!["i32 %v", "!malformed"]);
    }

    #[test]
    fn split_top_level_respects_nesting_and_strings() {
        assert_eq!(split_top_level("a, b, c", ','), vec!["a", "b", "c"]);
        assert_eq!(
            split_top_level("<2 x i32>, i8, [4 x i8]", ','),
            vec!["<2 x i32>", "i8", "[4 x i8]"]
        );
        assert_eq!(split_top_level("f(a, b), c", ','), vec!["f(a, b)", "c"]);
        assert_eq!(
            split_top_level(r#"%"a,b", i8"#, ','),
            vec![r#"%"a,b""#, "i8"]
        );
        assert_eq!(split_top_level(r#""a\",b""#, ','), vec![r#""a\",b""#]);
        assert_eq!(split_top_level("", ','), vec![""]);
        assert_eq!(split_top_level("  x  ", ','), vec!["x"]);
    }

    #[test]
    fn split_top_level_whitespace_groups_bracketed_and_quoted() {
        assert_eq!(split_top_level_whitespace("i32 %0"), vec!["i32", "%0"]);
        assert_eq!(
            split_top_level_whitespace("<2 x i32> %v"),
            vec!["<2 x i32>", "%v"]
        );
        assert_eq!(
            split_top_level_whitespace(r#"%"a b" %c"#),
            vec![r#"%"a b""#, "%c"]
        );
        assert_eq!(split_top_level_whitespace("   a   b   "), vec!["a", "b"]);
        assert!(split_top_level_whitespace("").is_empty());
    }

    #[test]
    fn strip_comment_ignores_semicolons_in_strings() {
        assert_eq!(strip_comment("add i32 %a ; a comment").trim(), "add i32 %a");
        assert_eq!(strip_comment(r#"call @"a;b"()"#), r#"call @"a;b"()"#);
        assert_eq!(strip_comment(r#""x\";y""#), r#""x\";y""#);
        assert_eq!(strip_comment("plain text"), "plain text");
    }

    #[test]
    fn matching_delim_finds_balanced_close_or_none() {
        assert_eq!(matching_paren("(a (b) c)", 0), Some(8));
        assert_eq!(matching_angle("<2 x <4 x i8>>", 0), Some(13));
        assert_eq!(matching_paren("(a (b)", 0), None);
        assert_eq!(matching_paren("[a]", 0), None);
        assert_eq!(matching_paren("ptr (x)", 4), Some(6));
    }

    #[test]
    fn literal_parsers_cover_prefixes_and_errors() {
        assert_eq!(parse_half_literal("0xH3C00"), Some(0x3C00));
        assert_eq!(parse_half_literal("3.0"), None);
        assert_eq!(parse_bfloat_literal("0xR3F80"), Some(0x3F80));
        assert_eq!(parse_bfloat_literal("0xH3C00"), None);
        assert_eq!(parse_hex_literal("0xFF"), Some(255));
        assert_eq!(parse_hex_literal("255"), None);
        assert_eq!(parse_u32("42").unwrap(), 42);
        assert!(parse_u32("-1").is_err());
        assert!(parse_u32("4.0").is_err());
        assert_eq!(parse_i64_literal("-7").unwrap(), -7);
        assert!(parse_i64_literal("7").is_err());
        assert_eq!(parse_u64_literal("0x10").unwrap(), 16);
        assert_eq!(parse_u64_literal("16").unwrap(), 16);
        assert!(parse_u64_literal("nope").is_err());
        assert_eq!(parse_float_literal("1.5").unwrap(), 1.5);
        assert_eq!(parse_float_literal("1e3").unwrap(), 1000.0);
        assert!(parse_float_literal("10").is_err());
    }

    #[test]
    fn token_spans_and_iterators_match_allocating_helpers() {
        let samples = [
            "",
            "   ",
            "i32 %0",
            "ptr  addrspace(1)  %p",
            "ptr\taddrspace(2)\n%p",
            "<4 x float> zeroinitializer",
            r#"%"a b" %c"#,
            "t0 t1 t2 t3 t4 t5 t6 t7 t8 t9 t10 t11",
            ") a b c",
        ];
        for sample in samples {
            let expected = split_top_level_whitespace(sample);
            let via_iter: Vec<&str> = split_top_level_whitespace_iter(sample).collect();
            assert_eq!(via_iter, expected, "iter mismatch for {sample:?}");
            let spans = TokenSpans::from_str(sample);
            let via_spans: Vec<&str> = spans
                .as_slice()
                .iter()
                .map(|&(st, en)| &sample[st..en])
                .collect();
            assert_eq!(via_spans, expected, "spans mismatch for {sample:?}");
        }

        let comma_samples = [
            "",
            "a",
            "a,",
            ",a",
            "a, b, c",
            "<2 x i32>, i8, [4 x i8]",
            r#"%"a,b", i8, !dbg !41"#,
            r#""a\",b""#,
        ];
        for sample in comma_samples {
            let via_iter: Vec<&str> = split_top_level_iter(sample, ',').collect();
            assert_eq!(via_iter, split_top_level(sample, ','), "{sample:?}");
        }
    }

    #[test]
    fn instruction_without_attachments_matches_testdata_shaders() {
        for shader in [
            include_str!("../testdata/m42_mesh.ll"),
            include_str!("../testdata/mesh_object.ll"),
        ] {
            for line in shader.lines() {
                let got = instruction_without_attachments(line);
                let s = strip_comment(line);
                let mut expected = s;
                for part in split_top_level(s, ',') {
                    let Some((kind, node)) = part.split_once(char::is_whitespace) else {
                        continue;
                    };
                    if kind.starts_with('!')
                        && kind.len() > 1
                        && kind[1..]
                            .chars()
                            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '_' | '.' | '-'))
                        && node.trim_start().starts_with('!')
                    {
                        let offset = part.as_ptr() as usize - s.as_ptr() as usize;
                        let prefix = s[..offset].trim_end();
                        expected = prefix.strip_suffix(',').unwrap_or(prefix).trim_end();
                        break;
                    }
                }
                assert_eq!(got, expected, "line: {line}");
            }
        }
    }
}
