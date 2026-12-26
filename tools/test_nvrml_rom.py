"""The laptop VBIOS reader of NVRMLegacy (kexts/NVRMLegacy/nvrml_rom.h) against a model of an ACPI _ROM method.

The model answers as HP's firmware does: 4 KB whatever was asked, a one-byte buffer past the end. A good image must come
through whole, with the data behind its last PCI image; a damaged or foreign one must be refused, because NVIDIA's driver
does not look any further once it was handed an image. Each guard is removed in turn and the matching arm must notice."""
import os, subprocess, tempfile, unittest
from pathlib import Path

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = Path(ROOT, "kexts/NVRMLegacy/nvrml_rom.h").read_text()
INSTALLER = Path(ROOT, "package/legacyrm/install-legacyrm.sh").read_text()
PLIST = Path(ROOT, "kexts/NVRMLegacy/Info.plist").read_text()
SRC = r'''
#include <stdio.h>
#include <stdlib.h>
#include "nvrml_rom.h"
static uint8_t img[0x100000], *buf; static uint32_t len, failAt; static int endless, calls;
static int rd(void *c, uint32_t off, uint8_t *dst) {
  calls++;
  if (failAt && off >= failAt) return -1;
  if (off >= len && !endless) { dst[0] = 0; return 1; }
  if (off + 0x1000 > kNvrmlRomMax) { printf("OVERRUN\n"); exit(0); }
  memcpy(dst, img + off, 0x1000); return 0x1000;
}
static void image(uint32_t at, uint32_t blocks, int last, int ven, int dev) {
  uint8_t *p = img + at; p[0] = 0x55; p[1] = 0xaa; p[0x18] = 0x70; p[0x19] = 1;
  uint8_t *d = p + 0x170; memcpy(d, "PCIR", 4); d[4] = ven; d[5] = ven >> 8; d[6] = dev; d[7] = dev >> 8;
  d[0x10] = blocks; d[0x11] = blocks >> 8; d[0x15] = last ? 0x80 : 0;
}
static void base(void) { for (unsigned i = 0; i < sizeof img; i++) img[i] = i * 31; len = 0x2c000; failAt = 0; endless = 0; calls = 0;
  image(0, 0x74, 0, 0x10de, 0x134e); image(0x74 * 512, 0x80, 1, 0x10de, 0x134e); }
static void go(const char *n) { const char *w = "-"; memset(buf, 0, kNvrmlRomMax);
  uint32_t r = nvrml_rom_read(rd, 0, buf, 0x10de, 0x134e, &w);
  printf("%s %#x %s same=%d\n", n, r, r ? "-" : w, r && !memcmp(buf, img, r)); }
int main(void) {
  buf = malloc(kNvrmlRomMax);
  base(); go("good");
  base(); img[1] = 0; go("nosig");
  base(); image(0, 0x74, 0, 0x10de, 0x134d); go("othercard");
  base(); image(0x74 * 512, 0x80, 1, 0x8086, 0x134e); go("othervendor2");
  base(); len = 0x10000; go("cut");
  base(); image(0, 0, 0, 0x10de, 0x134e); go("zerolen");
  base(); img[0x18] = 0xff; img[0x19] = 0xff; len = 0x8000; go("pcirfar");
  base(); img[0x170] = 'X'; go("nopcir");
  base(); failAt = 1; go("failmid");
  base(); len = 0; go("empty");
  base(); endless = 1; go("endless"); printf("calls %d\n", calls);
  return 0; }
'''


def run(hdr):
    with tempfile.TemporaryDirectory() as t:
        Path(t, "nvrml_rom.h").write_text(hdr)
        s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
        Path(s).write_text(SRC)
        subprocess.run(["xcrun", "clang", "-w", "-fsanitize=address,undefined", "-I", t, "-o", e, s], check=True)
        r = subprocess.run([e], capture_output=True, text=True, timeout=30)
        return {l.split(" ")[0]: l for l in r.stdout.splitlines()} if r.returncode == 0 else {}


WANT = {
    "good": "good 0x2c000 - same=1", "nosig": "nosig 0 no option ROM signature same=0",
    "othercard": "othercard 0 the image is for another card same=0",
    "othervendor2": "othervendor2 0 the image is for another card same=0",
    "cut": "cut 0 the image is cut short same=0", "zerolen": "zerolen 0 the image is cut short same=0",
    "pcirfar": "pcirfar 0 the PCI data is outside the image same=0", "nopcir": "nopcir 0 no PCI data same=0",
    "failmid": "failmid 0 the firmware method failed same=0", "empty": "empty 0 the firmware gave no image same=0",
    "endless": "endless 0x80000 - same=1", "calls": "calls 128"}
MUTANTS = {
    "nosig": ("if (p[0] != 0x55 || p[1] != 0xaa)", "if (0)"),
    "othercard": (" || nvrml_rom_u16(d + 6) != device", ""),
    "othervendor2": ("nvrml_rom_u16(d + 4) != vendor || ", ""),
    "cut": ("!len || len > size - at", "!len"),
    "zerolen": ("!len || len > size - at", "len > size - at"),
    "pcirfar": ("pcir > size - at || size - at - pcir < 0x18", "0"),
    "nopcir": ('if (memcmp(d, "PCIR", 4))', "if (0)"),
    "failmid": ("if (got < 0) { *why = \"the firmware method failed\"; return 0; }", "if (got < 0) break;"),
    "good": ("n += (uint32_t)got;", "n += (uint32_t)got; break;"),
    "endless": ("while (n < kNvrmlRomMax)", "while (1)")}


class NvrmlRom(unittest.TestCase):
    def test_model(self):
        self.assertEqual(run(HDR), WANT)

    def test_each_guard_is_needed(self):
        for arm, (a, b) in MUTANTS.items():
            with self.subTest(arm):
                self.assertEqual(HDR.count(a), 1, a)
                self.assertNotEqual(run(HDR.replace(a, b)).get(arm), WANT[arm])

    def test_order(self):
        # The VBIOS check is probed before NVDAStartupWeb (score 200000). NVDAStartupWeb must not match on a property the
        # check sets: IOKit picks the drivers of a round before it probes any, so Apple's IONDRVFramebuffer got the card.
        rom = PLIST.split("<key>NVRMLegacyRom</key>")[1].split("</dict>")[0]
        self.assertIn("<key>IOProbeScore</key><integer>300000</integer>", rom)
        self.assertNotIn("IOPropertyMatch", INSTALLER)
        self.assertIn('[ "$ROM" -gt "${NVS:-999999999}" ]', INSTALLER)
        src = Path(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp").read_text()
        body = src.split("IOService *NVRMLegacyRom::probe")[1].split("\n}\n")[0]
        self.assertLess(body.index("supplyRom(pci)"), body.index('setProperty("nvrml-rom", "checked")'))

    def test_rm_flag_is_one_byte(self):
        # NVDAResmanWeb's NvRmIsInitialized is "movb flag, %al; ret". As an NvU32 it read as true with the card not started.
        src = Path(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp").read_text()
        self.assertIn("\nNvU8 NvRmIsInitialized(void);", src)
        wait = src.split("void NVRMLegacy::waitForRm(")[1].split("\n}\n")[0]
        self.assertLess(wait.index("!NvRmIsInitialized()"), wait.index("attachedGpu("))

    def test_start_does_not_wait(self):
        # The RM comes up when WindowServer opens the web driver, and WindowServer waits for every start() to return.
        src = Path(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp").read_text()
        start = src.split("bool NVRMLegacy::start")[1].split("\n}\n")[0]
        for call in ("IOSleep", "NvRm", "attachedGpu", "nvrm-claimed"):
            self.assertNotIn(call, start)
        for entry in ("::newUserClient", "::callPlatformFunction"):
            self.assertIn("!fReady", src.split("IOReturn NVRMLegacy" + entry)[1].split("\n}\n")[0])
        accel = Path(ROOT, "kexts/NVRM/accel/nvrm-accel.cpp").read_text()
        self.assertLess(accel.index('getProperty("nvrml-rom") && pci->getProperty("nvrm-claimed")'), accel.index("waited < 300"))

    def test_metal_by_command(self):
        # only root, only on a card the RM has, and nothing that outlives a restart
        src = Path(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp").read_text()
        body = src.split("IOReturn NVRMLegacy::setProperties(")[1].split("\n}\n")[0]
        for guard in ("clientHasPrivilege", "!fReady", "v != 1 && v != 2"):
            self.assertLess(body.index(guard), body.index("gChanValve = v"))
        accel = Path(ROOT, "kexts/NVRM/accel/nvrm-accel.cpp").read_text()
        self.assertIn('getProperty("nvrml-metal") == kOSBooleanTrue', accel)


if __name__ == "__main__":
    unittest.main()
