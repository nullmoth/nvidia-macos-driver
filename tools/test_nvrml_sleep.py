"""System sleep for the card behind NVRMLegacy (kexts/NVRMLegacy/nvrml_sleep.h).

A model of the 387 RM's screen counting (NVDAResmanWeb 0x5ff3f) runs the real steps: the card has to be saved and restored
exactly once, whatever number of screens it has, and nothing may touch the RM on a card that does not answer. Each guard is
removed in turn and the matching arm must notice."""
import os, subprocess, tempfile, unittest
from pathlib import Path

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
K = Path(ROOT, "kexts/NVRMLegacy")
HDR, CPP, R387 = ((K / n).read_text() for n in ("nvrml_sleep.h", "NVRMLegacy.cpp", "nvrml_r387.h"))
SRC = r'''
#include <stdio.h>
#include <string>
#include "nvrml_sleep.h"
struct Card {
  unsigned screens = 4; int state[8] = {}; int saves = 0, restores = 0; std::string log;
  bool bus = true, up = true, dies = false, kept = true, room = true, stop = true, go = true, refuse = false, display = true;
  void hw(bool wake) { if (wake) { restores++; if (dies) up = false; } else saves++; }
  unsigned rmPower(char l, unsigned a) {               // the RM's own rules
    log += 'r';
    if (!display) { log += "PANIC"; return 0; }
    if (refuse) return 0xffff;
    const bool wake = a == 5;
    if (l == 'Z') { if (screens) return 0xffff; hw(wake); return 0; }
    if (!screens) return 0;
    const unsigned i = l - 'A';
    if (i >= screens) return 0xffff;
    state[i] = wake ? 0 : 3;
    unsigned same = 0, other = 0;
    for (unsigned k = 0; k < screens; k++) (state[k] == state[i] ? same : other)++;
    const bool all = !other && state[i] == 3;
    if (same == 1 ? (all || state[i] == 0) : all) hw(wake);
    return 0;
  }
  bool canPower() { return display; }
  bool saveBus() { log += 'b'; return bus && up; }      bool restoreBus() { log += 'B'; return bus; }
  bool answers() { log += 'a'; return up; }             bool markMemory() { log += 'm'; return room; }
  bool memoryKept() { log += 'k'; return kept; }        bool channelsIdle() { log += 'c'; return stop; }  bool channelsStart() { log += 'C'; return go; }
};
static void cycle(const char *n, Card c, int times = 1) {
  const char *s = nullptr, *w = nullptr;
  for (int i = 0; i < times && !s && !w; i++) { s = nvrml_card_sleep(c); if (!s) w = nvrml_card_wake(c); }
  printf("%s=%s|%s|%d|%d|%s\n", n, s ? s : "-", w ? w : "-", c.saves, c.restores, c.log.c_str());
}
int main() {
  Card c;
  cycle("four", c); cycle("thrice", c, 3);
  c.screens = 1; cycle("one", c); c.screens = 0; cycle("none", c);
  c = Card(); c.bus = false; cycle("gone_before", c);
  c = Card(); c.display = false; cycle("no_display", c);
  printf("chips=%d%d%d%d\n", nvrml_no_display(0x118010a2, 0), nvrml_no_display(0x117000a2, 0), nvrml_no_display(0x117000a2, 1), nvrml_no_display(0x124000a1, 0));
  c = Card(); c.room = false; cycle("no_room", c);
  c = Card(); c.stop = false; cycle("no_stop", c);
  c = Card(); c.refuse = true; cycle("refused", c);
  c = Card(); c.kept = false; cycle("memory", c);
  c = Card(); c.go = false; cycle("no_start", c);
  c = Card(); c.dies = true; cycle("dies", c);
  { Card d; nvrml_card_sleep(d); d.bus = false; d.log = ""; const char *w = nvrml_card_wake(d); printf("off_bus=%s|%s\n", w ? w : "-", d.log.c_str()); }
  { Card d; nvrml_card_sleep(d); d.up = false; d.log = ""; const char *w = nvrml_card_wake(d); printf("silent=%s|%s\n", w ? w : "-", d.log.c_str()); }
  for (int s = 0; s < 3; s++) printf("gate%d=%d%d\n", s, nvrml_gate((NvrmlPm)s, false), nvrml_gate((NvrmlPm)s, true));
}'''
R8 = "r" * 9
OK = f"-|-|1|1|bmc{R8}Ba{R8}akC"
GOOD = {
    "four": OK, "one": OK, "none": "-|-|1|1|bmcrBarakC", "thrice": "-|-|3|3|" + f"bmc{R8}Ba{R8}akC" * 3,
    "gone_before": "the card does not answer before sleep|-|0|0|b", "no_display": "NVIDIA's driver cannot save a card without a display engine|-|0|0|b", "chips": "1010",
    "no_room": "no room for the memory check|-|0|0|bm",
    "no_stop": "the card did not finish its work|-|0|0|bmc", "refused": f"NVIDIA's RM refused to save the card|-|0|0|bmc{R8}",
    "memory": f"-|the card's memory was not kept|1|1|bmc{R8}Ba{R8}ak", "no_start": f"-|a GPU channel did not start again|1|1|bmc{R8}Ba{R8}akC",
    "dies": f"-|the card stopped answering while it was restored|1|1|bmc{R8}Ba{R8}a",
    "off_bus": "the card did not come back on the PCI bus|B", "silent": "the card does not answer after waking|Ba",
    "gate0": "00", "gate1": "12", "gate2": "22",
}
CUTS = {
    "no_display": ("if (!o.canPower()) return \"NVIDIA's driver cannot save a card without a display engine\";", ""), "chips": ("== 0x118", "== 0x117"),
      # arm: (text removed, replacement)
    "none": ("if (o.rmPower('Z', action) == 0) return true;", ""), "four": ("s <= 'H'", "s < 'A'"),
    "off_bus": ('if (!o.restoreBus()) return "the card did not come back on the PCI bus";', ""),
    "silent": ('if (!o.answers()) return "the card does not answer after waking";', ""),
    "dies": ('if (!o.answers()) return "the card stopped answering while it was restored";', ""),
    "memory": ('if (!o.memoryKept()) return "the card\'s memory was not kept";', ""),
    "refused": ("return taken != 0;", "return true;"), "gate1": ("&& !timedOut", ""),
}

def run(hdr):
    with tempfile.TemporaryDirectory() as d:
        Path(d, "nvrml_sleep.h").write_text(hdr); Path(d, "t.cpp").write_text(SRC)
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wno-unused", "-Werror", "-o", d + "/t", d + "/t.cpp"], check=True)
        out = subprocess.run([d + "/t"], capture_output=True, text=True, check=True).stdout
    return dict(l.split("=", 1) for l in out.splitlines())

def func(name):
    a = CPP.index(name); return CPP[a:CPP.index("\n}\n", a)]

class Sleep(unittest.TestCase):
    maxDiff = None
    def test_steps(self):
        self.assertEqual(run(HDR), GOOD)
    def test_each_guard_matters(self):
        for arm, (cut, put) in CUTS.items():
            with self.subTest(arm):
                self.assertEqual(HDR.count(cut), 1)
                self.assertNotEqual(run(HDR.replace(cut, put))[arm], GOOD[arm])
    def test_card_memory_carries_the_kept_tag(self):
        a = R387.index("NvU32 allocVram("); f = R387[a:R387.index("NvRmVidHeapControl(", a)]
        self.assertIn("v.owner = kNvrmlOwnerKept;", f)
    def test_every_way_to_the_rm_passes_the_gate(self):
        f = func("IOReturn NVRMLegacyClient::esc(")
        self.assertLess(f.index("fOwner->gate(fOwner->fLock)"), f.index("switch (cmd)")); self.assertLess(f.index("if (!card)"), f.index("switch (cmd)"))
        self.assertIn("if (gate(fAccelLock) && fAccel.ready(", func("IOReturn NVRMLegacy::callPlatformFunction("))
        f = func("IOReturn NVRMLegacyClient::clientClose(")
        self.assertLess(f.index("fOwner->gate(fOwner->fLock)"), f.index("releaseMaps(")); self.assertIn("if (card) fRm.free(", f)
        self.assertIn("fOwner->lost() ? NV_ERR_GPU_IS_LOST : NvRmUnmapMemory(", func("NV_STATUS NVRMLegacyClient::dropMap("))
    def test_the_mac_never_waits_without_a_limit(self):
        for f in map(func, ("IOReturn NVRMLegacy::setPowerState(", "void NVRMLegacy::cardSleep()\n", "void NVRMLegacy::cardWake()\n")):
            for bad in ("IOLockLock", "nvrml_card_", "NvRm", "fAccel"): self.assertNotIn(bad, f)
        self.assertNotIn("IOLockLock", func("bool NVRMLegacy::setPm("))
        self.assertIn("IOLockSleepDeadline(", func("bool NVRMLegacy::gate("))
    def test_running_channels_are_waited_for_not_stopped(self):
        f = func("bool NVRMLegacy::channelsIdle(")
        self.assertIn("NvRmIdleChannels(c.client, c.device, c.h, 1, nullptr, nullptr, nullptr, kNvrmlIdleFlags, kNvrmlIdleWait)", f)
        self.assertNotIn("NvRmControl(", f)          # the RM answers 0x40 to "off" for a channel that runs
        self.assertIn("NvU8 q[8] = { 1 };", func("bool NVRMLegacy::channelsStart("))
    def test_practice_is_for_root(self):
        f = CPP[CPP.index("IOReturn NVRMLegacy::setProperties("):]
        self.assertLess(f.index("kIOClientPrivilegeAdministrator"), f.index("practice()"))
    def test_joined_only_after_the_rm_has_the_card(self):
        self.assertEqual(CPP.count("joinPower();"), 2); self.assertIn("joinPower();", func("void NVRMLegacy::claim("))

if __name__ == "__main__":
    unittest.main()
