#!/usr/bin/env python3
"""Experimental -nvrmflip256 opt-in: compiles kexts/NVRM/nvrm_flip_policy.h on the host,
checks the default copy path for an unplaced small BAR1, and verifies the boot-arg gate in NVRM.cpp."""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
nvrm = (root / "kexts/NVRM/NVRM.cpp").read_text(encoding="utf-8")
header = root / "kexts/NVRM/nvrm_flip_policy.h"
failures = []


def arm(name, ok):
    print(("ok   " if ok else "FAIL ") + name)
    if not ok:
        failures.append(name)


arm("flip policy header exists", header.exists())
if header.exists():
    harness = r'''
#include <cstdio>
#include "nvrm_flip_policy.h"
#define CHECK(name, cond) do { std::printf("%s %s\n", (cond) ? "ok  " : "FAIL", name); if (!(cond)) bad++; } while (0)
int main() {
    int bad = 0;
    CHECK("no boot-arg on unplaced 256 MB BAR1 keeps the copy path", !nvrmFlipSmallBarAllowed(false, false, 256));
    CHECK("no boot-arg on unplaced 64 MB BAR1 keeps the copy path", !nvrmFlipSmallBarAllowed(false, false, 64));
    CHECK("-nvrmflip256 allows flip on unplaced 256 MB BAR1", nvrmFlipSmallBarAllowed(true, false, 256));
    CHECK("-nvrmflip256 allows flip on unplaced 64 MB BAR1", nvrmFlipSmallBarAllowed(true, false, 64));
    CHECK("the opt-in does not cover 512 MB or larger BAR1", !nvrmFlipSmallBarAllowed(true, false, 512));
    CHECK("a placed BAR1 is outside the small-window policy", !nvrmFlipSmallBarAllowed(true, true, 256));
    return bad;
}
'''
    cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("g++")
    with tempfile.TemporaryDirectory(prefix="flip-policy-") as t:
        t = Path(t)
        (t / "t.cpp").write_text(harness)
        subprocess.run(
            [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(header.parent), str(t / "t.cpp"), "-o", str(t / "t")],
            check=True,
        )
        r = subprocess.run([str(t / "t")], capture_output=True, text=True)
        print(r.stdout, end="")
        if r.returncode:
            failures.append("flip policy harness")

gate = nvrm.find("nvrmFlipSmallBarAllowed(")
bootarg = nvrm.find('PE_parse_boot_argn("-nvrmflip256"')
fallback = nvrm.find('why = "BAR1 not placed and below 512 MB (small firmware window)"')
arm("NVRM reads the -nvrmflip256 boot-arg", bootarg >= 0)
arm("NVRM routes the small-BAR1 decision through nvrmFlipSmallBarAllowed", gate >= 0)
arm("the copy-path fallback remains the default branch", fallback >= 0 and fallback > bootarg)
arm("the opt-in is gated inside the small-BAR1 condition", "if (!s->fBar1Placed && bar1MB < 512)" in nvrm and bootarg > nvrm.find("if (!s->fBar1Placed && bar1MB < 512)"))

if failures:
    print("FAILED:", ", ".join(failures))
    sys.exit(1)
print("PASS")
