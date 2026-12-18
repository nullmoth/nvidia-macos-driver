#!/usr/bin/env python3
"""package/install.sh --audio-only: the audio driver alone, for a PC with no NVIDIA card (AUD-A1).

What can be proved without root, kmutil or a PC: the arguments, that every NVIDIA-only check is skipped only in this mode,
that the audio-only branch touches nothing of an NVIDIA install, and that its rollback restores the audio kext and the
collection and leaves the GPU files alone. The collection build and the load are hardware."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "package/install.sh").read_text()
BASH = "/bin/bash"


def between(start, end):
    i = SRC.index(start)
    return SRC[i:SRC.index(end, i) + len(end)]


BRANCH = between('if [ "$AUDIO_ONLY" = 1 ]; then\n  step "3. audio driver only"', "  exit 0\nfi\n")
ARGS = between('AUDIO_ONLY=0\nwhile', "done\n")


class Parts(unittest.TestCase):
    def test_the_script_still_parses(self):
        self.assertEqual(subprocess.run([BASH, "-n", str(ROOT / "package/install.sh")], capture_output=True).returncode, 0)

    def parse(self, *args):
        with tempfile.TemporaryDirectory() as d:
            script = 'set -u\nHERE=/nowhere\n' + ARGS + 'echo "$AUDIO_ONLY $HERE"\n'
            r = subprocess.run([BASH, "-c", script, "x", *[a.replace("@D", d) for a in args]], capture_output=True, text=True)
            return r.returncode, r.stdout.strip().replace(os.path.realpath(d), "@D").replace(d, "@D"), r.stderr

    def test_arguments(self):
        self.assertEqual(self.parse()[:2], (0, "0 /nowhere"))
        self.assertEqual(self.parse("--audio-only")[:2], (0, "1 /nowhere"))
        self.assertEqual(self.parse("--payload", "@D")[:2], (0, "0 @D"))
        self.assertEqual(self.parse("--payload", "@D", "--audio-only")[:2], (0, "1 @D"))
        self.assertEqual(self.parse("--audio-only", "--payload", "@D")[:2], (0, "1 @D"))

    def test_bad_arguments_still_stop_with_2(self):
        for args in (("--payload",), ("--payload", "/does/not/exist"), ("--frobnicate",), ("--audio-only", "extra")):
            rc, _out, err = self.parse(*args)
            self.assertEqual(rc, 2, args)
            self.assertIn("STOP", err)

    def test_the_nvidia_only_checks_are_skipped_only_in_audio_only_mode(self):
        gpu = SRC.index('ioreg -r -c IOPCIDevice -d 1 | grep -q \'"vendor-id" = <de100000>\' || die "no NVIDIA GPU found on PCI"')
        head = SRC[SRC.rindex("\n", 0, SRC.rindex('if [ "$AUDIO_ONLY" = 1 ]; then', 0, gpu)) + 1:gpu]
        self.assertTrue(head.startswith('if [ "$AUDIO_ONLY" = 1 ]; then'), head)
        self.assertIn("else", head)
        tail = SRC[gpu:SRC.index('step "2. package integrity"')]
        self.assertIn('NVIDIA GPU present"\nfi\n', tail)       # the block closes before the next step
        for needle in ('VAR/NVAccel.kext" ] || die', "nullmoth-runtime-check.sh", "lacks the complete macOS"):
            i = SRC.index(needle)
            self.assertIn('AUDIO_ONLY', SRC[max(0, i - 700):i], needle)

    def test_a_full_install_is_unchanged_without_the_flag(self):
        self.assertIn('AUDIO_ONLY=0', SRC)
        # the places that test it: the accelerator folder, the card check, the accelerator loop, the two runtime-check lines,
        # the branch and the rollback
        self.assertEqual(SRC.count('"$AUDIO_ONLY" = 1'), 7)

    def test_the_branch_touches_nothing_of_an_nvidia_install(self):
        for banned in ("$GB", "$FW", "nvram", "NVRM", "NVAccel", "NVMTL", "lastgood", "os-major", "driver-version", "/Library/NullMoth/kexts",
                       "NVPrimarySelector", "boot-args"):
            self.assertNotIn(banned, BRANCH, banned)
        for needed in ("NMXAudio", "kmutil create", "kmutil inspect", "audio-only", "No changes made", "exit 0"):
            self.assertIn(needed, BRANCH, needed)

    def test_the_branch_comes_before_the_steps_that_install_the_gpu_driver(self):
        i = SRC.index('step "3. audio driver only"')
        self.assertLess(i, SRC.index('step "6. boot-args"'))
        self.assertLess(i, SRC.index('step "4. back up what is there now'))
        self.assertLess(SRC.index('LOCK_ID=$(stat'), i)    # after the install guard is taken

    def test_the_branch_needs_macos_26_and_an_hd_audio_controller_and_a_kext_in_the_package(self):
        self.assertIn('[ "$MAJ" -ge 26 ]', BRANCH)
        self.assertIn("class-code\" = <00030400>", BRANCH)
        self.assertIn("this package carries no audio driver", BRANCH)

    def test_check_mode_exits_before_anything_is_written(self):
        self.assertLess(BRANCH.index('CHECK:-0}" = 1 ]; then echo "Audio: check only'), BRANCH.index("mktemp -d \"/Library/NullMoth/backup-"))


class Rollback(unittest.TestCase):
    """rollback_install in audio-only mode, run for real on throwaway folders."""

    def run_rollback(self, audio_only, marker, setup):
        with tempfile.TemporaryDirectory() as t:
            ext, gb, bk, kcdir = (os.path.join(t, n) for n in ("ext", "gb", "bk", "kc"))
            for d in (ext, gb, bk, kcdir):
                os.makedirs(d)
            kc = os.path.join(kcdir, "aux.kc")
            setup(ext, gb, bk, kc)
            if marker:
                self.put(os.path.join(bk, "audio-only"), "")
            fn = between("rollback_install() {", "\n}\n")
            script = (f'set -u\nEXT={ext}; GB={gb}; BK={bk}; KC={kc}; NEWKC={kc}.new; KEXTS=NMXAudio; AUDIO_ONLY={1 if audio_only else 0}\n'
                      f'FW={t}/fw; FWOLD={t}/fwold\n{fn}\nrollback_install; echo rc=$?\n')
            r = subprocess.run([BASH, "-c", script], capture_output=True, text=True)
            state = {n: sorted(os.listdir(os.path.join(t, n))) for n in ("ext", "gb", "kc")}
            def read(p):
                if not os.path.exists(p):
                    return None
                with open(p) as fh:
                    return fh.read()
            kcbody = read(kc)
            audio = read(os.path.join(ext, "NMXAudio.kext", "v"))
            return r.stdout.strip(), r.stderr, state, kcbody, audio

    @staticmethod
    def put(path, body):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as fh:
            fh.write(body)

    def test_an_update_goes_back_to_the_old_audio_kext_and_collection_and_leaves_the_gpu_files(self):
        def setup(ext, gb, bk, kc):
            self.put(f"{bk}/NMXAudio.kext/v", "old")
            self.put(f"{bk}/AuxiliaryKernelExtensions.kc", "oldkc")
            self.put(f"{ext}/NMXAudio.kext/v", "new")
            self.put(f"{ext}/NVRM.kext/v", "gpu")
            self.put(f"{gb}/NVMTLDriver.bundle/v", "gpu")
            self.put(kc, "newkc")
            self.put(kc + ".new", "half")
        out, err, state, kcbody, audio = self.run_rollback(True, True, setup)
        self.assertIn("rc=0", out, err)
        self.assertEqual((audio, kcbody), ("old", "oldkc"))
        self.assertEqual(state["ext"], ["NMXAudio.kext", "NVRM.kext"])
        self.assertEqual(state["gb"], ["NVMTLDriver.bundle"])
        self.assertEqual(state["kc"], ["aux.kc"])          # the half-built collection is gone

    def test_a_first_install_leaves_neither_the_audio_kext_nor_a_collection(self):
        def setup(ext, gb, bk, kc):
            self.put(f"{ext}/NMXAudio.kext/v", "new")
            self.put(kc, "newkc")
        out, err, state, kcbody, audio = self.run_rollback(True, True, setup)
        self.assertIn("rc=0", out, err)
        self.assertEqual((state["ext"], state["kc"]), ([], []))

    def test_a_later_process_finding_the_marker_takes_the_audio_only_path_too(self):
        def setup(ext, gb, bk, kc):
            self.put(f"{ext}/NMXAudio.kext/v", "new")
            self.put(f"{gb}/NVMTLDriver.bundle/v", "gpu")
            self.put(kc, "newkc")
        out, err, state, _kc, _a = self.run_rollback(False, True, setup)    # AUDIO_ONLY unset, as after a crash
        self.assertIn("rc=0", out, err)
        self.assertEqual(state["gb"], ["NVMTLDriver.bundle"])

    def test_the_audio_only_path_returns_before_the_full_restore_that_deletes_gpu_files(self):
        fn = between("rollback_install() {", "\n}\n")
        self.assertLess(fn.index('audio-only'), fn.index('rm -rf /Library/NullMoth/kexts'))
        self.assertIn("return \"$failed\"", fn[:fn.index('rm -rf /Library/NullMoth/kexts')])


if __name__ == "__main__":
    unittest.main()
