"""Who may map card memory, read its addresses, and pin how many pages (kexts/NVRM/nvrm_caller_policy.h).

The header is pure, so it is compiled and run here. Covers the range predicate (overflow, zero size, a range that
straddles the framebuffer edge), the unprivileged-beyond-framebuffer test and the admit decision (a privileged caller still maps; boot-arg off admits all), and the pinned-page
accounting: pin until refused, free, pin again, two callers, and the reserve kept for root and the window server."""
import os, subprocess, tempfile, unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SRC = r'''
#include <stdio.h>
#include "nvrm_caller_policy.h"
#define GIB ((uint64_t)1 << 30)
int main(void) {
  /* uid */
  printf("uid0 %d uid88 %d uid501 %d\n", nvrm_uid_privileged(0), nvrm_uid_privileged(88), nvrm_uid_privileged(501));
  /* range: fb at 0x1000..0x2000 */
  printf("in %d edge %d straddle %d wrap %d zero %d nobase %d\n",
         nvrm_range_inside(0x1000, 0x1000, 0x1800, 0x100), nvrm_range_inside(0x1000, 0x1000, 0x1f00, 0x100),
         nvrm_range_inside(0x1000, 0x1000, 0x1f00, 0x200), nvrm_range_inside(0x1000, 0x1000, ~(uint64_t)0 - 8, 0x20),
         nvrm_range_inside(0x1000, 0x1000, 0x1800, 0), nvrm_range_inside(0, 0, 0x1800, 1));
  /* observe predicate */
  printf("obs-unpriv-regs %d obs-unpriv-fb %d obs-root-regs %d obs-notbar %d\n",
         nvrm_bar_map_unprivileged_beyond_fb(1, 0, 0), nvrm_bar_map_unprivileged_beyond_fb(1, 1, 0),
         nvrm_bar_map_unprivileged_beyond_fb(1, 0, 1), nvrm_bar_map_unprivileged_beyond_fb(0, 0, 0));
  /* admit: enforce=1 refuses an unprivileged register mapping only; root and the window server map it; enforce=0 refuses nothing */
  printf("adm-unpriv-regs %d adm-unpriv-fb %d adm-root-regs %d adm-ws-regs %d adm-notbar %d adm-observe %d\n",
         nvrm_bar_map_admit(1, 0, nvrm_uid_privileged(501), 1), nvrm_bar_map_admit(1, 1, nvrm_uid_privileged(501), 1),
         nvrm_bar_map_admit(1, 0, nvrm_uid_privileged(0), 1), nvrm_bar_map_admit(1, 0, nvrm_uid_privileged(88), 1),
         nvrm_bar_map_admit(0, 0, nvrm_uid_privileged(501), 1), nvrm_bar_map_admit(1, 0, nvrm_uid_privileged(501), 0));
  /* cap: 2 GiB RAM -> 1 GiB floor; 64 GiB -> 16 GiB */
  printf("cap2g %llu cap64g %llu\n", (unsigned long long)nvrm_pin_cap_pages(2 * GIB), (unsigned long long)nvrm_pin_cap_pages(64 * GIB));
  uint64_t cap = nvrm_pin_cap_pages(8 * GIB), live = 0; /* 8 GiB RAM: cap 2 GiB = 524288 pages */
  int n = 0; while (nvrm_pin_admit(live, 1024, cap, 0)) { live += 1024; n++; }
  printf("user-stops-at %llu of %llu (3/4 = %llu)\n", (unsigned long long)live, (unsigned long long)cap, (unsigned long long)(cap - cap / 4));
  printf("root-still-admitted %d\n", nvrm_pin_admit(live, 1024, cap, 1));
  live -= 1024; printf("after-free-user-admitted %d\n", nvrm_pin_admit(live, 1024, cap, 0));
  printf("huge-add %d overflow-add %d\n", nvrm_pin_admit(0, cap * 2, cap, 1), nvrm_pin_admit(~(uint64_t)0 - 5, 100, cap, 1));
  /* hard ceiling, 8 GiB RAM = 2097152 pages: an unprivileged total stops at 3/4 (1572864); root is never stopped */
  printf("hard-user-at %d hard-user-over %d hard-root-over %d\n", nvrm_pin_hard_admit(1572864, 8 * GIB, 0),
         nvrm_pin_hard_admit(1572865, 8 * GIB, 0), nvrm_pin_hard_admit(2097152, 8 * GIB, 1));
  printf("syscap2g %llu syscap24g %llu syscap-ovr %llu\n",
         (unsigned long long)nvrm_sysmem_cap_pages(2 * GIB, 0),
         (unsigned long long)nvrm_sysmem_cap_pages(24 * GIB, 0),
         (unsigned long long)nvrm_sysmem_cap_pages(24 * GIB, 4096));
  uint64_t scap = nvrm_sysmem_cap_pages(24 * GIB, 0), slive = 0;
  while (nvrm_sysmem_admit(slive, 2048, scap, 0)) { slive += 2048; }
  printf("sys-user-stops-at %llu of %llu (3/4 = %llu)\n",
         (unsigned long long)slive, (unsigned long long)scap, (unsigned long long)(scap - scap / 4));
  printf("sys-priv-admitted %d\n", nvrm_sysmem_admit(slive, 2048, scap, 1));
  slive -= 2048;
  printf("sys-after-free-user %d\n", nvrm_sysmem_admit(slive, 2048, scap, 0));
  printf("sys-overflow %d\n", nvrm_sysmem_admit(~(uint64_t)0 - 5, 100, scap, 1));
  return 0; }
'''


class CallerPolicy(unittest.TestCase):
    def test_policy(self):
        with tempfile.TemporaryDirectory() as t:
            s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
            with open(s, "w") as f:
                f.write(SRC)
            subprocess.run(["xcrun", "clang", "-w", "-I", os.path.join(ROOT, "kexts/NVRM"), "-o", e, s], check=True)
            out = subprocess.run([e], capture_output=True, text=True, check=True).stdout
        self.assertIn("uid0 1 uid88 1 uid501 0", out)
        self.assertIn("in 1 edge 1 straddle 0 wrap 0 zero 0 nobase 0", out)
        self.assertIn("obs-unpriv-regs 1 obs-unpriv-fb 0 obs-root-regs 0 obs-notbar 0", out)
        self.assertIn("adm-unpriv-regs 0 adm-unpriv-fb 1 adm-root-regs 1 adm-ws-regs 1 adm-notbar 1 adm-observe 1", out)
        self.assertIn("cap2g 262144 cap64g 4194304", out)
        self.assertIn("user-stops-at 393216 of 524288 (3/4 = 393216)", out)
        self.assertIn("root-still-admitted 1", out)
        self.assertIn("after-free-user-admitted 1", out)
        self.assertIn("huge-add 0 overflow-add 0", out)
        # the ceiling nvrmpincap cannot switch off: an ordinary process cannot wire past 3/4 of RAM
        self.assertIn("hard-user-at 1 hard-user-over 0 hard-root-over 1", out)
        self.assertIn("syscap2g 262144 syscap24g 2097152 syscap-ovr 1048576", out)
        self.assertIn("sys-user-stops-at 1572864 of 2097152 (3/4 = 1572864)", out)
        self.assertIn("sys-priv-admitted 1", out)
        self.assertIn("sys-after-free-user 1", out)
        self.assertIn("sys-overflow 0", out)


if __name__ == "__main__":
    unittest.main()
