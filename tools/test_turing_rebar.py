#!/usr/bin/env python3
"""Opt-in Turing Resizable BAR unlock (nvrmturingrebar): SIZE_OVERRIDE math, eligibility guards, and NVRM.cpp wiring.
Compiles kexts/NVRM/nvrm_turing_rebar.h on the host and verifies NVRM.cpp calls it before reading rbSupported."""
import os, shutil, subprocess, sys, tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
nvrm = (root / "kexts/NVRM/NVRM.cpp").read_text(encoding="utf-8")
header = root / "kexts/NVRM/nvrm_turing_rebar.h"
failures = []


def arm(name, ok):
    print(("ok   " if ok else "FAIL ") + name)
    if not ok:
        failures.append(name)


arm("the Turing ReBAR header exists", header.exists())

if header.exists():
    harness = r'''
#include <cstdio>
#include "nvrm_turing_rebar.h"
#define CHECK(name, cond) do { std::printf("%s %s\n", (cond) ? "ok  " : "FAIL", name); if (!(cond)) bad++; } while (0)
int main() {
    int bad = 0;
    CHECK("nvrmturingrebar=0 stays off", nvrmTuringRebarTargetPow(0) == 0);
    CHECK("nvrmturingrebar=1 selects the proven 8 GB ceiling (pow 13)", nvrmTuringRebarTargetPow(1) == 13);
    CHECK("explicit powers 8..13 (256 MB .. 8 GB) are accepted",
          nvrmTuringRebarTargetPow(8) == 8 && nvrmTuringRebarTargetPow(10) == 10 &&
          nvrmTuringRebarTargetPow(12) == 12 && nvrmTuringRebarTargetPow(13) == 13);
    CHECK("out-of-range values (2..7, 14, 99) are rejected",
          nvrmTuringRebarTargetPow(2) == 0 && nvrmTuringRebarTargetPow(7) == 0 &&
          nvrmTuringRebarTargetPow(14) == 0 && nvrmTuringRebarTargetPow(99) == 0);

    CHECK("a Turing RTX 2070 Mobile signature is eligible",
          nvrmTuringRebarEligible(0x10de, 0x9001000bu, 0x02410001u, 0x00000800u, 0x00000015u));
    CHECK("non-NVIDIA vendor is rejected",
          !nvrmTuringRebarEligible(0x1002, 0x9001000bu, 0x02410001u, 0x00000800u, 0x00000015u));
    CHECK("wrong vendor block or header is rejected",
          !nvrmTuringRebarEligible(0x10de, 0xffffffffu, 0x02410001u, 0x00000800u, 0x00000015u) &&
          !nvrmTuringRebarEligible(0x10de, 0x9001000bu, 0x00000000u, 0x00000800u, 0x00000015u));
    CHECK("missing 0x60c supported bit or missing 0xbb0 ReBAR cap is rejected",
          !nvrmTuringRebarEligible(0x10de, 0x9001000bu, 0x02410001u, 0x00000000u, 0x00000015u) &&
          !nvrmTuringRebarEligible(0x10de, 0x9001000bu, 0x02410001u, 0x00000800u, 0x00000000u));

    // Verified hardware values from RTX 2070 Mobile (10de:1f14):
    // 0x610: 0x00000000 -> 0x00000b80, 0xbbc: 0x00001c00 -> 0x0003fc00
    CHECK("8 GB override produces 0x00000b80 from stock 0x00000000",
          nvrmTuringRebarOverrideValue(0x00000000u, 13) == 0x00000b80u);
    CHECK("override preserves unrelated bits outside 0x00000f80",
          nvrmTuringRebarOverrideValue(0xa5a5f07fu, 12) == 0xa5a5fb7fu);
    CHECK("out-of-range power leaves stock register untouched",
          nvrmTuringRebarOverrideValue(0x12345678u, 14) == 0x12345678u);

    CHECK("stock Turing 0xbbc=0x00001c00 (64..256 MB) is not yet unlocked for 8 GB",
          !nvrmTuringRebarAlreadyUnlocked(0x00001c00u, 13));
    CHECK("unlocked Turing 0xbbc=0x0003fc00 (up to 8 GB) is detected as already unlocked",
          nvrmTuringRebarAlreadyUnlocked(0x0003fc00u, 13));
    return bad;
}
'''
    cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    with tempfile.TemporaryDirectory(prefix="turing-rebar-") as t:
        t = Path(t)
        (t / "t.cpp").write_text(harness)
        subprocess.run([cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(header.parent),
                        str(t / "t.cpp"), "-o", str(t / "t")], check=True)
        r = subprocess.run([str(t / "t")], capture_output=True, text=True)
        print(r.stdout, end="")
        if r.returncode:
            failures.append("turing rebar harness")

arm("NVRM.cpp includes nvrm_turing_rebar.h", '#include "nvrm_turing_rebar.h"' in nvrm)
arm("NVRM.cpp parses opt-in boot-arg nvrmturingrebar", 'PE_parse_boot_argn("nvrmturingrebar"' in nvrm)
arm("NVRM.cpp calls unlockTuringRebar() right before placeLargeBar1() in startGPU()",
    "unlockTuringRebar();\n    const bool bar1Placed = placeLargeBar1();" in nvrm)
arm("NVRM.cpp unlocks SIZE_OVERRIDE inside unlockTuringRebar() before placeLargeBar1()",
    "void NVRM::unlockTuringRebar()" in nvrm and
    "nvrmTuringRebarOverrideValue(" in nvrm and
    nvrm.index("nvrmTuringRebarOverrideValue(") < nvrm.index("bool NVRM::placeLargeBar1()"))
arm("NVRM.cpp skips Turing ReBAR unlock when -nvrmsmallbar is set",
    'if (PE_parse_boot_argn("-nvrmsmallbar", nb, sizeof nb)) return;' in nvrm)

if failures:
    print("FAILED:", ", ".join(failures))
    sys.exit(1)
print("PASS")
