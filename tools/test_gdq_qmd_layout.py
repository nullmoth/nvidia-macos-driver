#!/usr/bin/env python3
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PATCH = (ROOT / "nvk" / "nvk-gdq-ada.patch").read_text()


def table(name):
    m = re.search(rf"qmd_{name}\s*=\s*\{{([^}}]+)\}}", PATCH)
    assert m, f"missing qmd_{name} table in nvk-gdq-ada.patch"
    fields = dict(re.findall(r"\.(\w+)\s*=\s*(\w+)", m.group(1)))
    return {k: (v == "true") if v in ("true", "false") else int(v) for k, v in fields.items()}


v5, v3, v2 = table("v5"), table("v3"), table("v2")

expected = {
    "v5": dict(actions=True, dep_ctr_lo=128, dep_ctr_hi=143, dep_en=336, dep_act_lo=337, dep_act_hi=339, dep_pref=340,
               no_autoinv=343, dep_ptr_lo=384, dep_ptr_hi=415, inv_base=472, membar_lo=624, membar_hi=625),
    "v3": dict(actions=True, dep_ctr_lo=142, dep_ctr_hi=157, dep_en=512, dep_act_lo=513, dep_act_hi=515, dep_pref=516,
               no_autoinv=383, dep_ptr_lo=480, dep_ptr_hi=511, inv_base=186, membar_lo=368, membar_hi=369),
    "v2": dict(actions=False, dep_en=141, dep_type=142, dep_ptr_lo=480, dep_ptr_hi=511, inv_base=186,
               membar_lo=368, membar_hi=369),
}
for name, got in (("v5", v5), ("v3", v3), ("v2", v2)):
    assert got == expected[name], f"{name} mismatch: {got} != {expected[name]}"

assert "cls >= AMPERE_COMPUTE_A && cls < HOPPER_COMPUTE_A" in PATCH
assert "cls >= BLACKWELL_COMPUTE_A" in PATCH
assert "cls == TURING_COMPUTE_A" in PATCH
assert "gdq->res && qb->actions &&" in PATCH
assert "gdq->noinv >= 2 && qb->actions" in PATCH
MACOS_PATCH = (ROOT / "nvk" / "nvk-macos.patch").read_text()
assert "   const struct nvk_gdq_cfg *gdq = nvk_gdq_cfg();\n+   struct nvk_compute_state *cs = &cmd->state.cs;\n" in MACOS_PATCH
assert "+   cs->gdq_res_n = 0;\n }\n" in MACOS_PATCH


def field(text, prefix, name):
    m = re.search(rf"#define\s+{prefix}_{name}\s+MW\((\d+):(\d+)\)", text)
    assert m, f"missing {prefix}_{name}"
    return int(m.group(2)), int(m.group(1))


def value(text, prefix, name):
    m = re.search(rf"#define\s+{prefix}_{name}\s+(0x[0-9a-fA-F]+)", text)
    assert m, f"missing {prefix}_{name}"
    return int(m.group(1), 16)


invalidates = [(1, "INVALIDATE_TEXTURE_SAMPLER_CACHE"), (2, "INVALIDATE_TEXTURE_DATA_CACHE"),
               (3, "INVALIDATE_SHADER_DATA_CACHE"), (4, "INVALIDATE_INSTRUCTION_CACHE"),
               (5, "INVALIDATE_SHADER_CONSTANT_CACHE")]

if len(sys.argv) > 1:
    hdr_dir = pathlib.Path(sys.argv[1])
    for fname, prefix, t in [("clc6c0qmd.h", "NVC6C0_QMDV03_00", v3), ("clc9c0qmd.h", "NVC9C0_QMDV03_00", v3),
                             ("clcdc0qmd.h", "NVCDC0_QMDV05_00", v5), ("clc5c0qmd.h", "NVC5C0_QMDV02_03", v2)]:
        text = (hdr_dir / fname).read_text()
        checks = [("DEPENDENT_QMD_POINTER" if not t["actions"] else "DEPENDENT_QMD0_POINTER", "dep_ptr_lo", "dep_ptr_hi"),
                  ("INVALIDATE_TEXTURE_HEADER_CACHE", "inv_base", "inv_base"),
                  ("CWD_MEMBAR_TYPE", "membar_lo", "membar_hi")]
        if t["actions"]:
            checks += [("DEPENDENCE_COUNTER", "dep_ctr_lo", "dep_ctr_hi"),
                       ("DEPENDENT_QMD0_ENABLE", "dep_en", "dep_en"),
                       ("DEPENDENT_QMD0_ACTION", "dep_act_lo", "dep_act_hi"),
                       ("DEPENDENT_QMD0_PREFETCH", "dep_pref", "dep_pref"),
                       ("DISABLE_AUTO_INVALIDATE", "no_autoinv", "no_autoinv")]
            assert value(text, prefix, "DEPENDENT_QMD0_ACTION_QMD_SCHEDULE") == 1
            assert value(text, prefix, "DEPENDENT_QMD0_ACTION_QMD_DECREMENT_DEPENDENCE") == 4
        else:
            checks += [("DEPENDENT_QMD_SCHEDULE_ENABLE", "dep_en", "dep_en"),
                       ("DEPENDENT_QMD_TYPE", "dep_type", "dep_type")]
            assert value(text, prefix, "DEPENDENT_QMD_TYPE_GRID") == 1
            assert value(text, prefix, "DEPENDENT_QMD_SCHEDULE_ENABLE_TRUE") == 1
        for name, lo_key, hi_key in checks:
            assert field(text, prefix, name) == (t[lo_key], t[hi_key]), f"{fname} {name}: {field(text, prefix, name)}"
        for off, name in invalidates:
            assert field(text, prefix, name) == (t["inv_base"] + off,) * 2, f"{fname} {name}"

print("PASS test_gdq_qmd_layout")
