"""Surface shares may only name an RM client the calling connection allocated (kexts/NVRM/nvrm_root_owner.h).

Arms: a successful NVOS21 or NVOS64 root allocation is recorded; a failed one, a non-root class, a wrong size or another
escape is not; a client free forgets it, an object free does not; a handle never allocated (another process's client)
is refused; 0 is never owned; the table keeps the newest 16. A mutant whose ownership test accepts any handle must
fail the 'foreign' arm."""
import os, subprocess, tempfile, unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = os.path.join(ROOT, "kexts/NVRM/nvrm_root_owner.h")
SRC = r'''
#include <stdio.h>
#include <string.h>
#include "nvrm_root_owner.h"
static void put(unsigned char *b, unsigned off, uint32_t v) { memcpy(b + off, &v, 4); }
static void os21(unsigned char *b, uint32_t h, uint32_t cls, uint32_t st) { memset(b, 0, 32); put(b, 8, h); put(b, 12, cls); put(b, 28, st); }
static void os64(unsigned char *b, uint32_t h, uint32_t cls, uint32_t st) { memset(b, 0, 48); put(b, 8, h); put(b, 12, cls); put(b, 40, st); }
static void os00(unsigned char *b, uint32_t root, uint32_t old, uint32_t st) { memset(b, 0, 16); put(b, 0, root); put(b, 8, old); put(b, 12, st); }
int main(void) {
  uint32_t r[kNvRootSlots] = {0}; unsigned next = 0; unsigned char b[48];
  os21(b, 0xc1d00001, 0x41, 0); nvrm_root_note(r, &next, nvrm_root_allocated(0x2B, b, 32));
  os64(b, 0xc1d00002, 0x0, 0);  nvrm_root_note(r, &next, nvrm_root_allocated(0x2B, b, 48));
  os21(b, 0xc1d00003, 0x41, 0x1f); printf("failed-alloc %#x\n", nvrm_root_allocated(0x2B, b, 32));
  os21(b, 0xc1d00004, 0x80, 0);   printf("device-class %#x\n", nvrm_root_allocated(0x2B, b, 32));
  os21(b, 0xc1d00005, 0x41, 0);   printf("wrong-size %#x other-esc %#x\n", nvrm_root_allocated(0x2B, b, 40), nvrm_root_allocated(0x2A, b, 32));
  printf("own21 %d own64 %d foreign %d zero %d\n", nvrm_root_owned(r, 0xc1d00001), nvrm_root_owned(r, 0xc1d00002),
         nvrm_root_owned(r, 0xc1d0beef), nvrm_root_owned(r, 0));
  os00(b, 0xc1d00001, 0xcafe0001, 0); nvrm_root_forget(r, nvrm_root_freed(0x29, b, 16));
  printf("after-object-free %d\n", nvrm_root_owned(r, 0xc1d00001));
  os00(b, 0xc1d00001, 0xc1d00001, 0x1f); nvrm_root_forget(r, nvrm_root_freed(0x29, b, 16));
  printf("after-failed-free %d\n", nvrm_root_owned(r, 0xc1d00001));
  os00(b, 0xc1d00001, 0xc1d00001, 0); nvrm_root_forget(r, nvrm_root_freed(0x29, b, 16));
  printf("after-client-free %d other-kept %d\n", nvrm_root_owned(r, 0xc1d00001), nvrm_root_owned(r, 0xc1d00002));
  for (uint32_t i = 0; i < 20; i++) nvrm_root_note(r, &next, 0xd0000000u + i);
  int newest = 1; for (uint32_t i = 4; i < 20; i++) newest &= nvrm_root_owned(r, 0xd0000000u + i);
  printf("newest16 %d oldest-gone %d\n", newest, nvrm_root_owned(r, 0xd0000000u));
  return 0; }
'''


def run(hdr_text):
    with tempfile.TemporaryDirectory() as t:
        with open(os.path.join(t, "nvrm_root_owner.h"), "w") as f:
            f.write(hdr_text)
        s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
        with open(s, "w") as f:
            f.write(SRC)
        subprocess.run(["xcrun", "clang", "-Wall", "-Werror", "-I", t, "-o", e, s], check=True)
        return subprocess.run([e], capture_output=True, text=True, check=True).stdout


class RootOwner(unittest.TestCase):
    def check(self, out):
        self.assertIn("failed-alloc 0\n", out)
        self.assertIn("device-class 0\n", out)
        self.assertIn("wrong-size 0 other-esc 0\n", out)
        self.assertIn("own21 1 own64 1 foreign 0 zero 0\n", out)
        self.assertIn("after-object-free 1\n", out)
        self.assertIn("after-failed-free 1\n", out)
        self.assertIn("after-client-free 0 other-kept 1\n", out)
        self.assertIn("newest16 1 oldest-gone 0\n", out)

    def test_policy(self):
        with open(HDR) as f:
            self.check(run(f.read()))

    def test_mutant_accepting_any_handle_fails(self):
        with open(HDR) as f:
            text = f.read()
        anchor = "    if (!h) return 0;\n    for (unsigned i = 0; i < kNvRootSlots; i++) if (roots[i] == h) return 1;\n    return 0;\n"
        self.assertEqual(text.count(anchor), 1)
        out = run(text.replace(anchor, "    (void)roots; return h != 0;\n"))
        self.assertIn("foreign 1", out)
        with self.assertRaises(AssertionError):
            self.check(out)


if __name__ == "__main__":
    unittest.main()
