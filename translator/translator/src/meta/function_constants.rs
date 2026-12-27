#[derive(Clone, Debug, PartialEq, Eq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
pub struct FunctionConstant {
    pub index: u32,
    pub name: String,
    pub type_name: String,
    pub abi_type_encoding: String,
}

pub fn parse_function_constants(ll: &str) -> Vec<FunctionConstant> {
    declared_function_constants(ll, |_| true)
}

pub(crate) fn function_constants_without_a_supplied_value(ll: &str) -> Vec<FunctionConstant> {
    declared_function_constants(ll, declares_no_value)
}

fn declared_function_constants(ll: &str, keep: impl Fn(&str) -> bool) -> Vec<FunctionConstant> {
    let mut out: Vec<FunctionConstant> = Vec::new();
    let mut seen_low: u128 = 0;
    let mut seen_high: Option<crate::fxhash::HashSet<u32>> = None;
    let mut last_line_start: Option<usize> = None;
    for (pos, _) in ll.match_indices(".MTL_FC_INIT_") {
        let line_start = ll[..pos].rfind('\n').map_or(0, |n| n + 1);
        if last_line_start == Some(line_start) {
            continue;
        }
        last_line_start = Some(line_start);
        let mut line_end = ll[pos..].find('\n').map_or(ll.len(), |n| pos + n);
        if line_end < ll.len() && line_end > line_start && ll.as_bytes()[line_end - 1] == b'\r' {
            line_end -= 1;
        }
        let t = ll[line_start..line_end].trim_start();
        if !t.starts_with('@') {
            continue;
        }
        let Some(eq) = t.find(" = ") else {
            continue;
        };
        let Some((base, marker)) = t[1..eq].trim().split_once(".MTL_FC_INIT_") else {
            continue;
        };
        let digit_len = marker.bytes().take_while(|b| b.is_ascii_digit()).count();
        let Ok(index) = marker[..digit_len].parse::<u32>() else {
            continue;
        };
        let already_seen = if index < 128 {
            (seen_low & (1u128 << index)) != 0
        } else {
            seen_high.as_ref().is_some_and(|set| set.contains(&index))
        };
        if already_seen {
            continue;
        }
        let declared = fc_global_decl_type_and_initializer(&t[eq + 3..]);
        if !keep(declared.map_or("", |(_, initializer)| initializer)) {
            continue;
        }
        let abi_type_encoding = marker[digit_len..]
            .strip_prefix('_')
            .unwrap_or_default()
            .to_string();
        if index < 128 {
            seen_low |= 1u128 << index;
        } else {
            seen_high.get_or_insert_with(Default::default).insert(index);
        }
        out.push(FunctionConstant {
            index,
            name: base.to_string(),
            type_name: declared
                .map(|(type_name, _)| type_name.to_string())
                .unwrap_or_default(),
            abi_type_encoding,
        });
    }
    out.sort_by_key(|f| f.index);
    out
}

fn declares_no_value(initializer: &str) -> bool {
    initializer
        .strip_prefix("undef")
        .is_some_and(|rest| !rest.starts_with(|c: char| c.is_alphanumeric() || c == '_'))
}

fn fc_global_decl_type_and_initializer(decl: &str) -> Option<(&str, &str)> {
    let after = decl
        .split_once(" constant ")
        .or_else(|| decl.split_once(" global "))
        .map(|(_, after)| after)?;
    let s = after.trim_start();
    let (type_name, rest) = if s.starts_with('<') {
        let end = s[1..].find('>')? + 1;
        (&s[..=end], &s[end + 1..])
    } else {
        let token = s.split_whitespace().next()?;
        (token, &s[token.len()..])
    };
    Some((type_name, rest.trim_start()))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn reference_declared_function_constants(
        ll: &str,
        keep: impl Fn(&str) -> bool,
    ) -> Vec<FunctionConstant> {
        let mut out: Vec<FunctionConstant> = Vec::new();
        for line in ll.lines() {
            let t = line.trim_start();
            if !t.starts_with('@') || !t.contains(".MTL_FC_INIT_") {
                continue;
            }
            let Some(eq) = t.find(" = ") else {
                continue;
            };
            let Some((base, marker)) = t[1..eq].trim().split_once(".MTL_FC_INIT_") else {
                continue;
            };
            let digits: String = marker.chars().take_while(|c| c.is_ascii_digit()).collect();
            let Ok(index) = digits.parse::<u32>() else {
                continue;
            };
            let abi_type_encoding = marker
                .strip_prefix(&digits)
                .and_then(|suffix| suffix.strip_prefix('_'))
                .unwrap_or_default()
                .to_string();
            if out.iter().any(|f| f.index == index) {
                continue;
            }
            let declared = decl_type_and_initializer_ref(&t[eq + 3..]);
            if !keep(declared.as_ref().map_or("", |(_, initializer)| initializer)) {
                continue;
            }
            out.push(FunctionConstant {
                index,
                name: base.to_string(),
                type_name: declared.map(|(type_name, _)| type_name).unwrap_or_default(),
                abi_type_encoding,
            });
        }
        out.sort_by_key(|f| f.index);
        out
    }

    fn decl_type_and_initializer_ref(decl: &str) -> Option<(String, &str)> {
        let after = decl
            .split(" constant ")
            .nth(1)
            .or_else(|| decl.split(" global ").nth(1))?;
        let s = after.trim_start();
        let (type_name, rest) = if let Some(rest) = s.strip_prefix('<') {
            let end = rest.find('>')?;
            (format!("<{}>", &rest[..end]), &rest[end + 1..])
        } else {
            let token = s.split_whitespace().next()?;
            (token.to_string(), &s[token.len()..])
        };
        Some((type_name, rest.trim_start()))
    }

    #[test]
    fn declared_function_constants_matches_reference_including_duplicates_and_vectors() {
        let ll = "@fc_dup.MTL_FC_INIT_0_b = internal addrspace(2) global i8 0, align 1\r\n\
@fc_dup_undef.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section \"air.fc_initializer\", align 1\n\
@fc_vec.MTL_FC_INIT_12_Dv4_j = internal addrspace(2) externally_initialized constant <4 x i32> undef, section \"air.fc_initializer\", align 16 ; note .MTL_FC_INIT_99_b\n\
@fc_high.MTL_FC_INIT_200_j = internal addrspace(2) externally_initialized constant i32 undef, section \"air.fc_initializer\", align 4\n\
@fc_high_dup.MTL_FC_INIT_200_j = internal addrspace(2) externally_initialized constant i32 undef, section \"air.fc_initializer\", align 4\n\
@fc_bad.MTL_FC_INIT_abc_b = internal addrspace(2) constant i8 undef\n\
@fc_no_eq.MTL_FC_INIT_9_b";
        assert_eq!(
            parse_function_constants(ll),
            reference_declared_function_constants(ll, |_| true)
        );
        assert_eq!(
            function_constants_without_a_supplied_value(ll),
            reference_declared_function_constants(ll, declares_no_value)
        );
        for fixture in [
            include_str!("../testdata/m42_mesh.ll"),
            include_str!("../testdata/mesh_object.ll"),
        ] {
            assert_eq!(
                parse_function_constants(fixture),
                reference_declared_function_constants(fixture, |_| true)
            );
            assert!(parse_function_constants(fixture).is_empty());
        }
    }

    #[test]
    fn benchmark_parse_function_constants_many_declarations() {
        let mut ll = String::new();
        for i in (0..256u32).rev() {
            ll.push_str(&format!(
                "@fc_{i}.MTL_FC_INIT_{i}_Dv2_j = internal addrspace(2) externally_initialized constant <2 x i32> undef, section \"air.fc_initializer\", align 8\n"
            ));
        }
        let iters = 200;
        let t_ref = std::time::Instant::now();
        let mut expected = Vec::new();
        for _ in 0..iters {
            expected = reference_declared_function_constants(&ll, |_| true);
        }
        let ref_elapsed = t_ref.elapsed();

        let t_opt = std::time::Instant::now();
        let mut actual = Vec::new();
        for _ in 0..iters {
            actual = parse_function_constants(&ll);
        }
        let opt_elapsed = t_opt.elapsed();
        assert_eq!(actual, expected);
        eprintln!(
            "parse_function_constants (256 FCs x {iters}): ref={ref_elapsed:?}, opt={opt_elapsed:?}"
        );
    }
}
