"""Which screens NVRMLegacy may take out of the display power vote (kexts/NVRMLegacy/nvrml_screens.h).

Only a card whose framebuffers all failed to open may be taken out; a working screen, one that can still come up, or a
controller that lists anything else must be left alone. Each guard is removed in turn and the matching arm must notice."""
import os, subprocess, tempfile, unittest
from pathlib import Path

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = Path(ROOT, "kexts/NVRMLegacy/nvrml_screens.h").read_text()
CPP = Path(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp").read_text()
SRC = r'''
#include <stdio.h>
#include "nvrml_screens.h"
static int o[8]; static NvrmlScreen s[4]; static const void *fb[4], *sl[8];
static void base() { for (int i = 0; i < 4; i++) { s[i] = { true, false, &o[7] }; fb[i] = &o[i]; } for (int i = 0; i < 8; i++) sl[i] = i < 4 ? &o[i] : nullptr; }
static void go(const char *n, unsigned c = 4, unsigned k = 4) { printf("%s=%d\n", n, nvrml_screens_check(s, fb, c, sl, k)); }
int main() {
  base(); go("four_dead");
  base(); sl[4] = sl[1]; sl[1] = nullptr; go("gap", 4, 5);
  base(); go("none", 0, 0);
  base(); s[2].opened = true; go("in_use");
  base(); s[3].dead = false; go("not_tried");
  base(); s[1].controller = &o[6]; go("two_controllers");
  base(); for (auto &x : s) x.controller = nullptr; go("no_controller");
  base(); sl[3] = &o[6]; go("foreign_screen");
  base(); sl[2] = nullptr; go("not_listed");
  base(); go("no_list", 4, 0);
}'''
GOOD = dict(four_dead=0, gap=0, none=1, in_use=2, not_tried=3, two_controllers=4, no_controller=4, foreign_screen=4, not_listed=4, no_list=4)
CUTS = {"in_use": "if (s[i].opened) return kScreensInUse;", "not_tried": "if (!s[i].dead) return kScreensNotTried;",
        "foreign_screen": "if (!ours) return kScreensOdd;", "two_controllers": "if (!s[i].controller || s[i].controller != s[0].controller) return kScreensOdd;"}

def run(hdr, strict=("-Wall", "-Werror")):
    with tempfile.TemporaryDirectory() as d:
        Path(d, "nvrml_screens.h").write_text(hdr); Path(d, "t.cpp").write_text(SRC)
        subprocess.run(["clang++", "-std=c++17", *strict, "-o", d + "/t", d + "/t.cpp"], check=True)
        out = subprocess.run([d + "/t"], capture_output=True, text=True, check=True).stdout
    return {k: int(v) for k, v in (l.split("=") for l in out.split())}

class Screens(unittest.TestCase):
    def test_verdicts(self):
        self.assertEqual(run(HDR), GOOD)
    def test_each_guard_matters(self):
        for arm, cut in CUTS.items():
            with self.subTest(arm):
                self.assertEqual(HDR.count(cut), 1)
                self.assertNotEqual(run(HDR.replace(cut, "{}"), ())[arm], GOOD[arm])
    def test_unhook_only_after_the_check_inside_both_gates(self):
        f = CPP[CPP.index("IOReturn NVRMLegacy::releaseScreens()"):CPP.index("IOReturn NVRMLegacy::setProperties(")]
        order = ["NvrmlGate::close(sys)", "NvrmlGate::close(own)", "v = nvrml_screens_check(", "if (v == kScreensRelease) for", "IOFB_unhook(c, fb[i])", "NvrmlGate::open(own)", "NvrmlGate::open(sys)"]
        at = [f.index(x) for x in order]
        self.assertEqual(at, sorted(at)); self.assertEqual(f.count("IOFB_unhook("), 1)
    def test_root_only(self):
        f = CPP[CPP.index("IOReturn NVRMLegacy::setProperties("):]
        self.assertLess(f.index("kIOClientPrivilegeAdministrator"), f.index("releaseScreens()"))

if __name__ == "__main__":
    unittest.main()
