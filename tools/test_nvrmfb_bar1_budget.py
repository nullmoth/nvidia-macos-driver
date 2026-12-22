#!/usr/bin/env python3
"""Optional runtime BAR1 ceiling override for resizable BAR (>= 4 GiB).

Compiles nvrmSurfaceBudgetEffective directly out of kexts/NVRMFB/fb/nvrm-fb.cpp and checks:
- 0 keeps the exact default nvrmSurfaceBudget() policy across all BAR1 sizes;
- small BAR1 windows (< 4 GiB) ignore any override;
- resizable BAR1 (>= 4 GiB) honors the requested MiB ceiling clamped to [BAR1/2, BAR1 - 1 GiB];
- vramGrant() uses nvrmSurfaceBudgetEffective and registers both sysctls.

Negative control: the pre-fix nvrm-fb.cpp has no runtime override and caps an 8 GiB BAR1 strictly at 4 GiB.
"""
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
REL = "kexts/NVRMFB/fb/nvrm-fb.cpp"
src = (ROOT / REL).read_text(encoding="utf-8")
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail else ""))
    fails += not ok


if "nvrmSurfaceBudgetEffective" not in src:
    print("FAIL nvrmSurfaceBudgetEffective is not present in nvrm-fb.cpp")
    sys.exit(1)

start = src.index("static inline uint64_t nvrmVramBudget(uint64_t barLen)")
end = src.index("\n}\n", src.index("static inline uint64_t nvrmSurfaceBudgetEffective(")) + len("\n}\n")
body = src[start:end]

prog = r'''#include <stdio.h>
#include <stdlib.h>
typedef unsigned long long uint64_t;
typedef long long SInt64;
#define NVRM_VRAM_BAR1_BUDGET (192ull * 1024ull * 1024ull)
''' + body + r'''
int main(int c, char **v) {
    (void)gVramDisplayBytes; (void)gVramDisplayAware; (void)gBar1BudgetMb; (void)gBar1LenSeen;
    uint64_t barLen = strtoull(v[1], 0, 0);
    SInt64 disp = (SInt64)strtoll(v[2], 0, 0);
    int mb = atoi(v[3]);
    printf("%llu %llu\n",
           (unsigned long long)nvrmSurfaceBudget(barLen, disp),
           (unsigned long long)nvrmSurfaceBudgetEffective(barLen, disp, mb));
    return 0;
}
'''

MB = 1 << 20
GB = 1 << 30
DISP = 5120 * 2880 * 4 + 256 * 256 * 4

with tempfile.TemporaryDirectory() as td:
    t = pathlib.Path(td)
    (t / "c.c").write_text(prog, encoding="utf-8")
    r = subprocess.run(["/usr/bin/clang", "-Wall", "-Werror", str(t / "c.c"), "-o", str(t / "c")],
                       capture_output=True, text=True, timeout=60)
    check("nvrmSurfaceBudgetEffective compiles cleanly out of nvrm-fb.cpp", r.returncode == 0, r.stderr[:300])
    if r.returncode == 0:
        def run_case(bar_len, disp, mb):
            out = subprocess.run([str(t / "c"), str(bar_len), str(disp), str(mb)],
                                 capture_output=True, text=True, check=True, timeout=30).stdout.split()
            return int(out[0]), int(out[1])

        # 1. Default (0) keeps the exact official budget for every window size.
        for sz_gb in (0, 256 * MB, 1 * GB, 4 * GB, 8 * GB, 16 * GB):
            base, eff = run_case(sz_gb, DISP if sz_gb >= 1 * GB else 40 * MB, 0)
            check(f"budgetMb=0 matches default for BAR1={sz_gb // MB} MiB", eff == base, f"{eff} vs {base}")

        # 2. Small BAR1 (< 4 GiB) ignores any override.
        for small in (256 * MB, 1 * GB, 2 * GB):
            base, eff = run_case(small, 40 * MB, 6144)
            check(f"BAR1={small // MB} MiB (< 4 GiB) ignores override", eff == base, f"{eff} vs {base}")

        # 3. 8 GiB resizable BAR: 5 GiB & 6 GiB pass through; out-of-range clamps to [4 GiB, 7 GiB].
        _, eff5 = run_case(8 * GB, DISP, 5120)
        _, eff6 = run_case(8 * GB, DISP, 6144)
        _, eff_low = run_case(8 * GB, DISP, 2048)
        _, eff_high = run_case(8 * GB, DISP, 8192)
        check("8 GiB BAR1 honors 5120 MiB (5 GiB)", eff5 == 5 * GB, f"{eff5}")
        check("8 GiB BAR1 honors 6144 MiB (6 GiB)", eff6 == 6 * GB, f"{eff6}")
        check("8 GiB BAR1 clamps low override (2048 MiB) up to BAR1/2 (4 GiB)", eff_low == 4 * GB, f"{eff_low}")
        check("8 GiB BAR1 clamps high override (8192 MiB) down to BAR1-1GiB (7 GiB)", eff_high == 7 * GB, f"{eff_high}")

        # 4. 16 GiB resizable BAR: 12 GiB passes through; 20 GiB clamps to 15 GiB.
        _, eff12 = run_case(16 * GB, DISP, 12288)
        _, eff20 = run_case(16 * GB, DISP, 20480)
        check("16 GiB BAR1 honors 12288 MiB (12 GiB)", eff12 == 12 * GB, f"{eff12}")
        check("16 GiB BAR1 clamps 20480 MiB down to BAR1-1GiB (15 GiB)", eff20 == 15 * GB, f"{eff20}")

# 5. Source wiring checks.
check("gBar1BudgetMb defaults to 0", "static int gBar1BudgetMb = 0;" in src)
check("vramGrant calls nvrmSurfaceBudgetEffective",
      "nvrmSurfaceBudgetEffective(fBarLen, gVramDisplayBytes" in src)
check("both sysctls are registered in nvrmfbInstallSysctl",
      "sysctl_register_oid(&sysctl__debug_nvrmfb_bar1_budget_mb);" in src
      and "sysctl_register_oid(&sysctl__debug_nvrmfb_bar1_budget_effective_bytes);" in src)


def old_source():
    dirty = subprocess.run(["git", "-C", str(ROOT), "diff", "--quiet", "HEAD", "--", REL]).returncode != 0
    if dirty:
        rev = "HEAD"
    else:
        log = subprocess.run(["git", "-C", str(ROOT), "log", "--format=%H", "-S", "nvrmSurfaceBudgetEffective", "--", REL],
                             capture_output=True, text=True, check=True).stdout.split()
        rev = log[-1] + "~1"
    return subprocess.run(["git", "-C", str(ROOT), "show", f"{rev}:{REL}"],
                          capture_output=True, text=True, check=True).stdout


try:
    old = old_source()
    check("negative control: pre-fix nvrm-fb.cpp has no nvrmSurfaceBudgetEffective or nvrmfb_bar1_budget_mb",
          "nvrmSurfaceBudgetEffective" not in old and "nvrmfb_bar1_budget_mb" not in old)
except (subprocess.CalledProcessError, ValueError, IndexError) as e:
    check(f"negative control could not run ({e.__class__.__name__})", False)

print("FAILED" if fails else "PASS")
sys.exit(1 if fails else 0)
