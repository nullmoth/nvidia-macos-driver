#!/usr/bin/env python3
"""NVK's nouveau backend needs the macOS libdrm beside libvulkan_nouveau.dylib. This checks the pieces that carry it, offline:

  - build/build_nvk.sh: NVK_NOUVEAU defaults to off (the chain, the meson options and the output are the default build's), only 0 and 1 are
    accepted, and 1 stops at once without the libdrm source and build directories;
  - package/stage_nouveau_libdrm.sh puts libdrm.2.dylib and its licence into a package tree AND lists both in SHA256SUMS (sums_complete.sh
    passes), and refuses a library that is arm64-only, has another install name, or lacks drmNmxMmap;
  - a libdrm file left out of SHA256SUMS fails sums_complete.sh (the control that the completeness check sees it);
  - install.sh's libdrm block places the file beside an NVK that weakly loads @rpath/libdrm.2.dylib, and does nothing for an NVK that does not.
Needs a Mac with clang (it builds x86_64 test libraries)."""
import hashlib, re, shutil, subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "package"


def sh(*a, env=None, check=False):
    return subprocess.run([str(x) for x in a], capture_output=True, text=True, env=env)


def cc(out, src, *flags, arch="x86_64"):
    c = out.with_suffix(".c"); c.write_text(src)
    r = subprocess.run(["clang", "-arch", arch, "-dynamiclib", str(c), "-o", str(out), *flags], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


class BuildScript(unittest.TestCase):
    def test_default_off_and_switch_validated(self):
        s = (ROOT / "build/build_nvk.sh").read_text()
        self.assertIn("NOUV=${NVK_NOUVEAU:-0}", s)
        self.assertEqual(len(re.findall(r"nvk-nouveau-macos", s.split("NOUV=${NVK_NOUVEAU:-0}", 1)[1])) >= 1, True)
        # the patch name appears only on the NVK_NOUVEAU=1 branch of the chain
        self.assertEqual(len(re.findall(r'^(?!#).*CHAIN=.*nvk-nouveau-macos', s, re.M)), 1)
        for v, msg in (("2", "NVK_NOUVEAU must be 0 or 1"), ("1", "NVK_NOUVEAU=1 needs NVK_LIBDRM_SRC")):
            r = sh("bash", ROOT / "build/build_nvk.sh", "/nonexistent", "/nonexistent", "/tmp/nmx-nvk-test-out",
                   env={"NVK_NOUVEAU": v, "PATH": "/usr/bin:/bin"})
            self.assertNotEqual(r.returncode, 0)
            self.assertIn(msg, r.stdout + r.stderr)


class Staging(unittest.TestCase):
    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); self.addCleanup(shutil.rmtree, self.t)
        self.root = self.t / "pkg"; self.root.mkdir()
        (self.root / "SHA256SUMS").write_text("")
        self.good = self.t / "libdrm.2.dylib"
        cc(self.good, "int drmNmxMmap(void){return 1;}\nint drmGetDevices2(void){return 0;}\n", "-install_name", "@rpath/libdrm.2.dylib")

    def listed(self, rel):
        h = hashlib.sha256((self.root / rel).read_bytes()).hexdigest()
        return f"{h}  ./{rel}" in (self.root / "SHA256SUMS").read_text().splitlines()

    def test_staging_lists_the_library_and_licence_and_sums_are_complete(self):
        r = sh("bash", PKG / "stage_nouveau_libdrm.sh", self.root, self.good)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertTrue(self.listed("Library/NullMoth/nouveau/libdrm.2.dylib"))
        self.assertTrue(self.listed("licenses/libdrm-MIT-LICENSE.txt"))
        r = sh("bash", PKG / "sums_complete.sh", self.root)
        self.assertEqual(r.returncode, 0, r.stdout)

    def test_an_unlisted_libdrm_fails_the_completeness_check(self):
        d = self.root / "Library/NullMoth/nouveau"; d.mkdir(parents=True); shutil.copy(self.good, d)
        r = sh("bash", PKG / "sums_complete.sh", self.root)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("libdrm.2.dylib", r.stdout)

    def test_bad_libraries_are_refused_and_nothing_is_staged(self):
        cases = {
            "arm64": ("int drmNmxMmap(void){return 1;}\n", ["-install_name", "@rpath/libdrm.2.dylib"], "arm64"),
            "install name": ("int drmNmxMmap(void){return 1;}\n", ["-install_name", "/usr/local/lib/libdrm.2.dylib"], "x86_64"),
            "no drmNmxMmap": ("int drmGetDevices2(void){return 0;}\n", ["-install_name", "@rpath/libdrm.2.dylib"], "x86_64"),
        }
        for name, (src, flags, arch) in cases.items():
            bad = self.t / f"bad-{arch}-{len(name)}.dylib"; cc(bad, src, *flags, arch=arch)
            r = sh("bash", PKG / "stage_nouveau_libdrm.sh", self.root, bad)
            self.assertNotEqual(r.returncode, 0, name)
            self.assertFalse((self.root / "Library/NullMoth/nouveau").exists(), name)


class InstallBlock(unittest.TestCase):
    """Runs the block of install.sh that places libdrm, on a scratch /Library/GPUBundles."""
    @classmethod
    def block(cls):
        s = (PKG / "install.sh").read_text()
        m = re.search(r'^NVD="\$HERE/Library/NullMoth/nouveau/libdrm\.2\.dylib"\n.*?^fi\n', s, re.S | re.M)
        assert m, "the libdrm block is not in install.sh"
        # it sits after the nvmtl copy and before the recursive permissions on nvmtl
        assert s.index(m.group(0)) < s.index('chown -R root:wheel "$GB/NVMTLDriver.bundle" "$GB/nvmtl"')
        assert s.index(m.group(0)) > s.index('ditto "$HERE/Library/GPUBundles/$b" "$GB/$b"')
        return m.group(0)

    def setUp(self):
        self.t = Path(tempfile.mkdtemp()); self.addCleanup(shutil.rmtree, self.t)
        self.here = self.t / "pkg"; self.gb = self.t / "GB"
        (self.here / "Library/NullMoth/nouveau").mkdir(parents=True); (self.gb / "nvmtl").mkdir(parents=True)
        cc(self.here / "Library/NullMoth/nouveau/libdrm.2.dylib", "int drmNmxMmap(void){return 1;}\n", "-install_name", "@rpath/libdrm.2.dylib")
        self.lib = self.gb / "nvmtl/libvulkan_nouveau.dylib"

    def run_block(self):
        script = 'die(){ echo "DIE $*"; exit 9; }; ok(){ echo "OK $*"; }; BK=none\nHERE=%s; GB=%s\n%s' % (self.here, self.gb, self.block())
        return sh("bash", "-c", script)

    def test_placed_beside_an_nvk_that_weakly_loads_libdrm(self):
        stub = self.t / "libdrm.dylib"
        cc(stub, "int drmGetDevices2(void){return 0;}\n", "-install_name", "@rpath/libdrm.2.dylib")
        cc(self.lib, "extern int drmGetDevices2(void) __attribute__((weak_import));\nint f(void){return drmGetDevices2?1:0;}\n",
           "-L" + str(self.t), "-Wl,-weak-ldrm", "-Wl,-rpath,@loader_path")
        r = self.run_block()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("OK placed libdrm.2.dylib", r.stdout)
        self.assertEqual((self.gb / "nvmtl/libdrm.2.dylib").read_bytes(), (self.here / "Library/NullMoth/nouveau/libdrm.2.dylib").read_bytes())

    def test_nothing_is_placed_beside_an_nvk_that_does_not_mention_libdrm(self):
        cc(self.lib, "int f(void){return 0;}\n")
        r = self.run_block()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertFalse((self.gb / "nvmtl/libdrm.2.dylib").exists())
        self.assertNotIn("OK", r.stdout)

    def test_nothing_happens_without_the_staged_file(self):
        (self.here / "Library/NullMoth/nouveau/libdrm.2.dylib").unlink()
        cc(self.lib, "int f(void){return 0;}\n")
        r = self.run_block()
        self.assertEqual(r.returncode, 0); self.assertFalse((self.gb / "nvmtl/libdrm.2.dylib").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
