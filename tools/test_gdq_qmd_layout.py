#!/usr/bin/env python3
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PATCH = (ROOT / "nvk" / "nvk-gdq-ada.patch").read_text()

m_v5 = re.search(r"qmd_v5\s*=\s*\{([^}]+)\}", PATCH)
m_v3 = re.search(r"qmd_v3\s*=\s*\{([^}]+)\}", PATCH)
assert m_v5 and m_v3, "missing qmd_v5 / qmd_v3 tables in nvk-macos.patch"

v5 = [int(x) for x in re.findall(r"\d+", m_v5.group(1))]
v3 = [int(x) for x in re.findall(r"\d+", m_v3.group(1))]

expected_v5 = [128, 143, 336, 337, 339, 340, 343, 384, 415, 472, 624, 625]
expected_v3 = [142, 157, 512, 513, 515, 516, 383, 480, 511, 186, 368, 369]
assert v5 == expected_v5, f"v5 mismatch: {v5} != {expected_v5}"
assert v3 == expected_v3, f"v3 mismatch: {v3} != {expected_v3}"

assert "cls >= AMPERE_COMPUTE_A && cls < HOPPER_COMPUTE_A" in PATCH
assert "cls >= BLACKWELL_COMPUTE_A" in PATCH
MACOS_PATCH = (ROOT / "nvk" / "nvk-macos.patch").read_text()
assert "   const struct nvk_gdq_cfg *gdq = nvk_gdq_cfg();\n+   struct nvk_compute_state *cs = &cmd->state.cs;\n" in MACOS_PATCH
assert "+   cs->gdq_res_n = 0;\n }\n" in MACOS_PATCH

if len(sys.argv) > 1:
    hdr_dir = pathlib.Path(sys.argv[1])
    checks = [
        ("clc6c0qmd.h", "NVC6C0_QMDV03_00", v3),
        ("clc9c0qmd.h", "NVC9C0_QMDV03_00", v3),
        ("clcdc0qmd.h", "NVCDC0_QMDV05_00", v5),
    ]
    fields = [
        ("DEPENDENCE_COUNTER", (0, 1)),
        ("DEPENDENT_QMD0_ENABLE", (2, 2)),
        ("DEPENDENT_QMD0_ACTION", (3, 4)),
        ("DEPENDENT_QMD0_PREFETCH", (5, 5)),
        ("DISABLE_AUTO_INVALIDATE", (6, 6)),
        ("DEPENDENT_QMD0_POINTER", (7, 8)),
        ("INVALIDATE_TEXTURE_HEADER_CACHE", (9, 9)),
        ("CWD_MEMBAR_TYPE", (10, 11)),
    ]
    for fname, prefix, vals in checks:
        text = (hdr_dir / fname).read_text()
        for field, (ilo, ihi) in fields:
            m = re.search(rf"#define\s+{prefix}_{field}\s+MW\((\d+):(\d+)\)", text)
            assert m, f"missing {prefix}_{field} in {fname}"
            hi, lo = int(m.group(1)), int(m.group(2))
            assert lo == vals[ilo] and hi == vals[ihi], f"{fname} {field}: got {lo}:{hi}, table {vals[ilo]}:{vals[ihi]}"
        for off, suffix in [
            (1, "INVALIDATE_TEXTURE_SAMPLER_CACHE"),
            (2, "INVALIDATE_TEXTURE_DATA_CACHE"),
            (3, "INVALIDATE_SHADER_DATA_CACHE"),
            (4, "INVALIDATE_INSTRUCTION_CACHE"),
            (5, "INVALIDATE_SHADER_CONSTANT_CACHE"),
        ]:
            m = re.search(rf"#define\s+{prefix}_{suffix}\s+MW\((\d+):(\d+)\)", text)
            assert m, f"missing {prefix}_{suffix} in {fname}"
            hi, lo = int(m.group(1)), int(m.group(2))
            assert lo == vals[9] + off and hi == vals[9] + off, f"{fname} {suffix}: got {lo}:{hi}"

print("PASS test_gdq_qmd_layout")
