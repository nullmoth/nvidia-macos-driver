"""Who may allocate a GPU channel through NVRMLegacy (kexts/NVRMLegacy/nvrml_policy.h).

The header is pure, so it is compiled and run here. Arms: root and the window server get channels and can never ask for
a privileged one; an ordinary account is refused by default, allowed with the physical-mode deny bit at nvrmlchan=1,
allowed as asked (minus the privileged bit) at nvrmlchan=2; non-channel classes are not channels. A mutant header
with the default refusal removed must fail the ordinary-account arm, so the arm is shown to detect what it guards."""
import os, subprocess, tempfile, unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = os.path.join(ROOT, "kexts/NVRMLegacy/nvrml_policy.h")
SRC = r'''
#include <stdio.h>
#include "nvrml_policy.h"
static void arm(const char *name, uint32_t uid, uint32_t valve, uint32_t in) {
  uint32_t f = in; int ok = nvrml_channel_admit(uid, valve, &f);
  printf("%s %d %#x\n", name, ok, f);
}
int main(void) {
  printf("cls a06f %d c06f %d a06c %d c0b5 %d\n", nvrml_is_channel_class(0xa06f), nvrml_is_channel_class(0xc06f),
         nvrml_is_channel_class(0xa06c), nvrml_is_channel_class(0xc0b5));
  arm("root", 0, 0, 0);
  arm("root-asks-priv", 0, 0, 0x20);
  arm("ws-asks-priv", 88, 0, 0x21);
  arm("user-default", 501, 0, 0);
  arm("user-asks-priv-default", 501, 0, 0x20);
  arm("system-daemon-default", 65, 0, 0);
  arm("user-valve1", 501, 1, 0x20);
  arm("user-valve2", 501, 2, 0x21);
  arm("user-valve3", 501, 3, 0);
  printf("open root %d ws %d user %d daemon %d user-valve1 %d user-valve2 %d user-valve3 %d\n", nvrml_client_admit(0, 0),
         nvrml_client_admit(88, 0), nvrml_client_admit(501, 0), nvrml_client_admit(65, 0), nvrml_client_admit(501, 1),
         nvrml_client_admit(501, 2), nvrml_client_admit(501, 3));
  return 0; }
'''


def run(hdr_text):
    with tempfile.TemporaryDirectory() as t:
        with open(os.path.join(t, "nvrml_policy.h"), "w") as f:
            f.write(hdr_text)
        s, e = os.path.join(t, "p.c"), os.path.join(t, "p")
        with open(s, "w") as f:
            f.write(SRC)
        subprocess.run(["xcrun", "clang", "-w", "-I", t, "-o", e, s], check=True)
        return subprocess.run([e], capture_output=True, text=True, check=True).stdout


class NvrmlPolicy(unittest.TestCase):
    def check(self, out):
        self.assertIn("cls a06f 1 c06f 1 a06c 0 c0b5 0", out)
        self.assertIn("root 1 0\n", out)
        # the privileged-channel bit (0x20) is cleared for everyone, root included
        self.assertIn("root-asks-priv 1 0\n", out)
        self.assertIn("ws-asks-priv 1 0x1\n", out)
        # an ordinary account, or a system daemon that is not the window server, gets no channel by default
        self.assertIn("user-default 0 0\n", out)
        self.assertIn("user-asks-priv-default 0 0\n", out)
        self.assertIn("system-daemon-default 0 0\n", out)
        # nvrmlchan=1: allowed, privileged bit gone, deny-physical-mode bit (0x80) set
        self.assertIn("user-valve1 1 0x80\n", out)
        # nvrmlchan=2: allowed as asked, still without the privileged bit
        self.assertIn("user-valve2 1 0x1\n", out)
        # an unknown valve value is a refusal, not an opening
        self.assertIn("user-valve3 0 0\n", out)
        # the connection itself: root and the window server only, unless the development boot-arg opens it
        self.assertIn("open root 1 ws 1 user 0 daemon 0 user-valve1 1 user-valve2 1 user-valve3 0\n", out)

    def test_policy(self):
        with open(HDR) as f:
            self.check(run(f.read()))

    def test_mutant_open_connection_fails(self):
        with open(HDR) as f:
            text = f.read()
        anchor = "    return nvrml_uid_privileged(uid) || valve == 1 || valve == 2;\n"
        self.assertEqual(text.count(anchor), 1)
        out = run(text.replace(anchor, "    return 1;\n"))
        with self.assertRaises(AssertionError):
            self.check(out)

    def test_the_kext_asks_before_it_makes_a_client(self):
        with open(os.path.join(ROOT, "kexts/NVRMLegacy/NVRMLegacy.cpp")) as f:
            src = f.read()
        gate, make = src.index("if (!nvrml_client_admit(uid, gChanValve))"), src.index("NVRMLegacyClient *c = OSTypeAlloc(NVRMLegacyClient);")
        self.assertLess(gate, make)

    def test_mutant_without_default_refusal_fails(self):
        with open(HDR) as f:
            text = f.read()
        anchor = "    return 0;\n}\n"
        self.assertEqual(text.count(anchor), 1)
        out = run(text.replace(anchor, "    return 1;\n}\n"))
        with self.assertRaises(AssertionError):
            self.check(out)
        self.assertIn("user-default 1 0\n", out)


if __name__ == "__main__":
    unittest.main()
