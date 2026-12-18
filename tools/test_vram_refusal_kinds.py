#!/usr/bin/env python3
"""GHN-N01 (#399): every BAR1 grant refusal in NVRMFB is counted by kind - budget spent, fragmented (free bytes, no hole
fits), or a hole fits and RM's mapping failed - and each counter is a registered debug sysctl. Read from the source:
the counters sit on the refusal paths of nvAllocVram. Control: the same checks fail on the source without them."""
import pathlib, re, sys
ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = (ROOT / "kexts/NVRMFB/fb/nvrm-fb.cpp").read_text()


def problems(src):
    out = []
    start = src.find("REFUSED (#%d) — BAR1 budget spent")
    f = src[max(0, start - 600):]
    budget = f.find("REFUSED (#%d) — BAR1 budget spent")
    frag = f.find("FRAGMENTED (free bytes exist, no hole fits)")
    if budget < 0 or frag < 0:
        return ["the refusal paths of nvAllocVram were not found"]
    if "OSAddAtomic64(1, &gCntRefusedBudget)" not in f[:budget]:
        out.append("the budget refusal is not counted before its log line")
    if "OSAddAtomic64(1, hole < want ? &gCntRefusedFrag : &gCntRefusedRm)" not in f[:frag]:
        out.append("the mapping refusal is not counted by kind")
    for n in ("budget", "frag", "rm"):
        if f"sysctl_register_oid(&sysctl__debug_nvrmfb_vram_refused_{n})" not in src:
            out.append(f"debug.nvrmfb_vram_refused_{n} is not registered")
        if not re.search(rf"SYSCTL_QUAD\(_debug, OID_AUTO, nvrmfb_vram_refused_{n},", src):
            out.append(f"debug.nvrmfb_vram_refused_{n} is not declared")
    return out


bad = problems(SRC)
old = SRC.replace("        OSAddAtomic64(1, &gCntRefusedBudget);\n", "").replace(
    "            OSAddAtomic64(1, hole < want ? &gCntRefusedFrag : &gCntRefusedRm);\n", "")
ctl = problems(old)
if bad:
    print("FAIL:", *bad, sep="\n  "); sys.exit(1)
if not ctl:
    print("FAIL: the control (source without the counters) passed"); sys.exit(1)
print("PASS: BAR1 refusals counted as budget / fragmented / RM; control without the counters fails:", ctl[0])
