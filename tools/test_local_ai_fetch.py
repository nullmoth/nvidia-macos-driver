#!/usr/bin/env python3
import hashlib
import http.server
import importlib.util
import io
import json
import os
import pty
import shutil
import subprocess
import tempfile
import threading
import unittest
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("installer_fixture", REPO / "tools/primary_install_fixture.py")
FIXTURE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(FIXTURE)
DEFAULT_DIGEST = object()


def make_release_zip(tag, extra_entries=None, include_install=True, include_license=True):
    buf = io.BytesIO()
    top = f"Hackintosh-cuda-{tag}"
    with zipfile.ZipFile(buf, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        if include_install:
            script = (
                "#!/bin/bash\n"
                "{\n"
                "  printf 'ran\\n'\n"
                "  for arg in \"$@\"; do\n"
                "    printf 'arg:%s\\n' \"$arg\"\n"
                "  done\n"
                "} > \"$AI_TEST_MARKER\"\n"
            ).encode("utf-8")
            info = zipfile.ZipInfo(f"{top}/install.sh")
            info.external_attr = 0o100755 << 16
            zf.writestr(info, script, compress_type=zipfile.ZIP_DEFLATED)
        if include_license:
            info = zipfile.ZipInfo(f"{top}/LICENSE")
            info.external_attr = 0o100644 << 16
            zf.writestr(info, b"PolyForm Noncommercial 1.0.0\n", compress_type=zipfile.ZIP_DEFLATED)
        if extra_entries:
            for name, data in extra_entries.items():
                info = zipfile.ZipInfo(name)
                info.external_attr = 0o100644 << 16
                zf.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
    return buf.getvalue()


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


class FixtureRequestHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.requests.append(self.path)
        entry = self.server.routes.get(self.path)
        if entry is None:
            body = b"not found"
            self.send_response(404)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        status, content_type, body = entry
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, format, *args):
        return


class LocalFixtureServer(http.server.ThreadingHTTPServer):
    allow_reuse_address = True

    def __init__(self):
        super().__init__(("127.0.0.1", 0), FixtureRequestHandler)
        self.routes = {}
        self.requests = []


class LocalAIFetchTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="nullmoth-ai-fetch-")
        self.root = Path(self.temp.name).resolve()
        self.ai_tmp = self.root / "tmp"
        self.ai_tmp.mkdir()
        self.marker = self.root / "installed-marker.txt"
        self.server = LocalFixtureServer()
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.download_prefix = f"{self.base_url}/downloads/"
        self.script = REPO / "package/ai_install.sh"

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)
        self.temp.cleanup()

    def set_json(self, path, payload):
        self.server.routes[path] = (200, "application/json", json.dumps(payload).encode("utf-8"))

    def set_bytes(self, path, data):
        self.server.routes[path] = (200, "application/zip", data)

    def build_rewritten_script(self):
        fake_root = self.root / "fake-system"
        fake_bin = fake_root / "bin"
        fake_bin.mkdir(parents=True, exist_ok=True)
        (fake_root / "Library").mkdir(exist_ok=True)
        id_tool = fake_bin / "id"
        id_tool.write_text("#!/bin/bash\nprintf '%s\\n' \"${FAKE_UID:-501}\"\n")
        id_tool.chmod(0o755)
        chown_tool = fake_bin / "chown"
        chown_tool.write_text("#!/bin/bash\nexit 0\n")
        chown_tool.chmod(0o755)
        source = self.script.read_text()
        source = source.replace(
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
            f"PATH={fake_bin}:/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
        )
        source = source.replace("/Library/", f"{fake_root}/Library/")
        script_copy = fake_root / "ai_install.sh"
        script_copy.write_text(source)
        script_copy.chmod(0o755)
        return fake_root, script_copy

    def run_fetch(self, *args, script=None, extra_env=None, include_api=True):
        if self.marker.exists():
            self.marker.unlink()
        env = dict(os.environ)
        env["AI_TEST_MARKER"] = str(self.marker)
        env["NULLMOTH_AI_TMP"] = str(self.ai_tmp)
        if include_api:
            env["NULLMOTH_AI_API"] = self.base_url
            env["NULLMOTH_AI_DOWNLOAD_PREFIX"] = self.download_prefix
        else:
            env.pop("NULLMOTH_AI_API", None)
            env.pop("NULLMOTH_AI_DOWNLOAD_PREFIX", None)
        if extra_env:
            env.update(extra_env)
        target = script or self.script
        if script is None and os.geteuid() == 0:
            _, target = self.build_rewritten_script()
            env["FAKE_UID"] = "501"
        return subprocess.run(
            ["/bin/bash", str(target), *args],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )

    def register_release(self, route, tag, zip_bytes, digest=DEFAULT_DIGEST, url=None, extra_assets=None):
        asset_name = f"Hackintosh-cuda-{tag}.zip"
        asset_url = url if url is not None else f"{self.download_prefix}{asset_name}"
        asset = {
            "name": asset_name,
            "size": len(zip_bytes),
            "browser_download_url": asset_url,
        }
        if digest is DEFAULT_DIGEST:
            asset["digest"] = f"sha256:{sha256_hex(zip_bytes)}"
        elif digest != "OMIT":
            asset["digest"] = digest
        assets = list(extra_assets) if extra_assets else []
        assets.append(asset)
        self.set_json(route, {"tag_name": tag, "prerelease": False, "assets": assets})
        self.set_bytes(f"/downloads/{asset_name}", zip_bytes)

    def assert_tmp_clean(self):
        self.assertEqual(list(self.ai_tmp.iterdir()), [])

    def test_latest_happy_path_and_temp_cleanup(self):
        zip_bytes = make_release_zip("v0.2.8")
        other_asset = {
            "name": "CUDASlotInfo-1.2.0.zip",
            "size": 23273,
            "digest": "sha256:" + "a" * 64,
            "browser_download_url": f"{self.download_prefix}CUDASlotInfo-1.2.0.zip",
        }
        self.register_release("/releases/latest", "v0.2.8", zip_bytes, extra_assets=[other_asset])
        result = self.run_fetch()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("/releases/latest", self.server.requests)
        self.assertIn("/downloads/Hackintosh-cuda-v0.2.8.zip", self.server.requests)
        self.assertNotIn("/downloads/CUDASlotInfo-1.2.0.zip", self.server.requests)
        self.assertIn("v0.2.8", result.stdout)
        self.assertIn(f"{len(zip_bytes)} bytes", result.stdout)
        self.assertIn("GeekAudio", result.stdout)
        self.assertIn("PolyForm Noncommercial 1.0.0", result.stdout)
        self.assertIn("https://github.com/GeekAudio/Hackintosh-cuda", result.stdout)
        self.assertIn("get-models.sh", result.stdout)
        self.assertIn("llama-infer-fast", result.stdout)
        self.assertEqual(self.marker.read_text(), "ran\n")
        self.assert_tmp_clean()

    def test_version_happy_path_and_invalid_tag_refused(self):
        zip_bytes = make_release_zip("v0.2.7")
        self.register_release("/releases/tags/v0.2.7", "v0.2.7", zip_bytes)
        result = self.run_fetch("--version", "v0.2.7")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("/releases/tags/v0.2.7", self.server.requests)
        self.assertEqual(self.marker.read_text(), "ran\n")
        self.assert_tmp_clean()

        self.server.requests.clear()
        for bad_tag in ("0.2.7", "v0.2.7-rc1", "../evil", "v0..7"):
            bad = self.run_fetch("--version", bad_tag)
            self.assertNotEqual(bad.returncode, 0, bad_tag)
            self.assertEqual(self.server.requests, [])
            self.assert_tmp_clean()

    def test_wrong_digest_refused_before_unzip_with_matching_negative_control(self):
        zip_bytes = make_release_zip("v0.2.8")
        self.register_release("/releases/latest", "v0.2.8", zip_bytes, digest="sha256:" + "0" * 64)
        bad = self.run_fetch()
        self.assertNotEqual(bad.returncode, 0, bad.stdout + bad.stderr)
        self.assertIn("SHA-256 mismatch", bad.stderr)
        self.assertFalse(self.marker.exists())
        self.assert_tmp_clean()

        corrupt = b"not a zip archive at all"
        self.register_release("/releases/latest", "v0.2.8", corrupt, digest="sha256:" + "1" * 64)
        bad_corrupt = self.run_fetch()
        self.assertNotEqual(bad_corrupt.returncode, 0)
        self.assertIn("SHA-256 mismatch", bad_corrupt.stderr)
        self.assertNotIn("zip integrity", bad_corrupt.stderr)
        self.assert_tmp_clean()

        self.register_release("/releases/latest", "v0.2.8", zip_bytes)
        good = self.run_fetch()
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertEqual(self.marker.read_text(), "ran\n")
        self.assert_tmp_clean()

    def test_missing_and_malformed_digest_refused(self):
        zip_bytes = make_release_zip("v0.2.8")
        for digest_value in ("OMIT", None, "", "sha256:" + "A" * 64, "md5:" + "0" * 32):
            self.server.requests.clear()
            self.register_release("/releases/latest", "v0.2.8", zip_bytes, digest=digest_value)
            result = self.run_fetch()
            self.assertNotEqual(result.returncode, 0, repr(digest_value))
            self.assertNotIn("/downloads/Hackintosh-cuda-v0.2.8.zip", self.server.requests)
            self.assertFalse(self.marker.exists())
            self.assert_tmp_clean()

    def test_asset_url_outside_allowed_prefix_refused(self):
        zip_bytes = make_release_zip("v0.2.8")
        bad_url = f"{self.base_url}/other/Hackintosh-cuda-v0.2.8.zip"
        self.set_bytes("/other/Hackintosh-cuda-v0.2.8.zip", zip_bytes)
        self.register_release("/releases/latest", "v0.2.8", zip_bytes, url=bad_url)
        result = self.run_fetch()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("/other/Hackintosh-cuda-v0.2.8.zip", self.server.requests)
        self.assertFalse(self.marker.exists())
        self.assert_tmp_clean()

    def test_zip_with_parent_traversal_or_escape_refused(self):
        for bad_entry in (
            "Hackintosh-cuda-v0.2.8/../escape.txt",
            "../escape.txt",
            "/tmp/absolute-escape.txt",
            "OtherDir/install.sh",
        ):
            zip_bytes = make_release_zip("v0.2.8", extra_entries={bad_entry: b"bad"})
            self.register_release("/releases/latest", "v0.2.8", zip_bytes)
            result = self.run_fetch()
            self.assertNotEqual(result.returncode, 0, bad_entry)
            self.assertFalse(self.marker.exists(), bad_entry)
            self.assert_tmp_clean()

    def test_zero_multiple_and_mismatched_assets_refused(self):
        zip_bytes = make_release_zip("v0.2.8")
        digest = f"sha256:{sha256_hex(zip_bytes)}"
        self.set_json(
            "/releases/latest",
            {
                "tag_name": "v0.2.8",
                "prerelease": False,
                "assets": [
                    {
                        "name": "CUDASlotInfo-1.2.0.zip",
                        "size": 100,
                        "digest": digest,
                        "browser_download_url": f"{self.download_prefix}CUDASlotInfo-1.2.0.zip",
                    }
                ],
            },
        )
        zero = self.run_fetch()
        self.assertNotEqual(zero.returncode, 0)
        self.assertFalse(self.marker.exists())
        self.assert_tmp_clean()

        second_asset = {
            "name": "Hackintosh-cuda-v0.2.7.zip",
            "size": len(zip_bytes),
            "digest": digest,
            "browser_download_url": f"{self.download_prefix}Hackintosh-cuda-v0.2.7.zip",
        }
        self.register_release("/releases/latest", "v0.2.8", zip_bytes, extra_assets=[second_asset])
        multiple = self.run_fetch()
        self.assertNotEqual(multiple.returncode, 0)
        self.assertFalse(self.marker.exists())
        self.assert_tmp_clean()

        self.set_json(
            "/releases/latest",
            {
                "tag_name": "v0.2.8",
                "prerelease": False,
                "assets": [second_asset],
            },
        )
        mismatched = self.run_fetch()
        self.assertNotEqual(mismatched.returncode, 0)
        self.assertFalse(self.marker.exists())
        self.assert_tmp_clean()

    def test_root_without_stage_or_remove_refused(self):
        _, script_copy = self.build_rewritten_script()
        for args in ((), ("--version", "v0.2.8")):
            self.server.requests.clear()
            result = self.run_fetch(*args, script=script_copy, extra_env={"FAKE_UID": "0"})
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("ai_install.sh", result.stderr)
            self.assertEqual(self.server.requests, [])
            self.assert_tmp_clean()

    def test_check_and_rollback_use_the_installed_copy_without_downloading(self):
        zip_bytes = make_release_zip("v0.2.8")
        self.register_release("/releases/latest", "v0.2.8", zip_bytes)
        inference = self.root / "inference"
        env = {"HACKINTOSH_CUDA_INFERENCE_HOME": str(inference)}

        missing = self.run_fetch("--check", extra_env=env)
        self.assertEqual(missing.returncode, 1, missing.stdout + missing.stderr)
        self.assertIn("not installed", missing.stderr)
        self.assertFalse(self.marker.exists())
        self.assertEqual(self.server.requests, [])

        current = inference / "v0.2.8"
        current.mkdir(parents=True)
        (current / "install.sh").write_text(
            "#!/bin/bash\n{ printf 'installed\\n'; for arg in \"$@\"; do printf 'arg:%s\\n' \"$arg\"; done; } > \"$AI_TEST_MARKER\"\n"
        )
        (inference / "current").symlink_to("v0.2.8")

        checked = self.run_fetch("--check", extra_env=env)
        self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
        self.assertEqual(self.marker.read_text(), "installed\narg:--check\n")

        rolled = self.run_fetch("--rollback", "v0.2.7", extra_env=env)
        self.assertEqual(rolled.returncode, 0, rolled.stdout + rolled.stderr)
        self.assertEqual(self.marker.read_text(), "installed\narg:--rollback\narg:v0.2.7\n")
        self.assertEqual(self.server.requests, [])

        combined = self.run_fetch("--version", "v0.2.8", "--check", extra_env=env)
        self.assertEqual(combined.returncode, 1, combined.stdout + combined.stderr)
        self.assertEqual(self.server.requests, [])
        self.assert_tmp_clean()

    def test_failed_install_prints_removal_steps(self):
        failing = make_release_zip("v0.2.8")
        buf = io.BytesIO()
        with zipfile.ZipFile(io.BytesIO(failing)) as src, zipfile.ZipFile(buf, "w") as dst:
            for item in src.infolist():
                data = src.read(item.filename)
                if item.filename.endswith("/install.sh"):
                    data = b"#!/bin/bash\necho 'CUDA0 was not available' >&2\nexit 1\n"
                dst.writestr(item, data)
        self.register_release("/releases/latest", "v0.2.8", buf.getvalue())
        result = self.run_fetch()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("did not install", result.stdout)
        self.assertIn("Hackintosh-cuda-Inference", result.stdout)
        self.assertIn("--remove", result.stdout)
        self.assertNotIn("Local AI is installed", result.stdout)
        self.assert_tmp_clean()

    def test_root_stage_and_remove_refuse_symlinks(self):
        fake_root, script_copy = self.build_rewritten_script()
        staged = self.run_fetch("--stage", script=script_copy, extra_env={"FAKE_UID": "0"}, include_api=False)
        self.assertEqual(staged.returncode, 0, staged.stdout + staged.stderr)
        ai_dir = fake_root / "Library/NullMoth/ai"
        self.assertTrue((ai_dir / "ai_install.sh").is_file())
        self.assertTrue((ai_dir / "ai_install.sh").stat().st_mode & 0o111)
        self.assertTrue((ai_dir / "enabled").is_file())

        removed = self.run_fetch("--remove", script=script_copy, extra_env={"FAKE_UID": "0"}, include_api=False)
        self.assertEqual(removed.returncode, 0, removed.stdout + removed.stderr)
        self.assertFalse(ai_dir.exists())
        self.assertIn("Hackintosh-cuda-Inference", removed.stdout)

        outside = self.root / "outside-target"
        outside.mkdir()
        keep_file = outside / "keep.txt"
        keep_file.write_text("keep")
        ai_dir.symlink_to(outside)

        bad_stage = self.run_fetch("--stage", script=script_copy, extra_env={"FAKE_UID": "0"}, include_api=False)
        self.assertNotEqual(bad_stage.returncode, 0)
        self.assertFalse((outside / "enabled").exists())

        bad_remove = self.run_fetch("--remove", script=script_copy, extra_env={"FAKE_UID": "0"}, include_api=False)
        self.assertNotEqual(bad_remove.returncode, 0)
        self.assertTrue(keep_file.is_file())


class LocalAIInstallerTests(FIXTURE.Install):
    def setUp(self):
        super().setUp()
        helper_src = (REPO / "package/ai_install.sh").read_text()
        helper_src = helper_src.replace(
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
            f"PATH={self.bin}:/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
        )
        helper_src = helper_src.replace("/Library/", f"{self.root}/Library/")
        self.ai_payload = self.payload / "ai_install.sh"
        self.ai_payload.write_text(helper_src)
        self.ai_payload.chmod(0o755)
        self.refresh_manifest()
        self.ai_dir = self.root / "Library/NullMoth/ai"

    def refresh_manifest(self):
        rows = [
            hashlib.sha256(p.read_bytes()).hexdigest() + "  " + str(p.relative_to(self.payload))
            for p in self.payload.rglob("*")
            if p.is_file() and p.name != "SHA256SUMS"
        ]
        (self.payload / "SHA256SUMS").write_text("\n".join(rows) + "\n")

    def run_install_args(self, *args, answer=None, **env):
        cmd = ["/bin/bash", str(self.script), *args]
        run_env = dict(self.env, **env)
        if answer is None:
            return subprocess.run(cmd, env=run_env, capture_output=True, text=True, timeout=30)
        master, slave = pty.openpty()
        try:
            os.write(master, (answer + "\n").encode("utf-8"))
            return subprocess.run(
                cmd,
                env=run_env,
                stdin=slave,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=30,
            )
        finally:
            os.close(master)
            os.close(slave)

    def test_local_ai_yes_stages_helper_and_marker(self):
        result = self.run_install_args("--local-ai=yes")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        staged_script = self.ai_dir / "ai_install.sh"
        self.assertTrue(staged_script.is_file())
        self.assertTrue(staged_script.stat().st_mode & 0o111)
        self.assertEqual(staged_script.read_bytes(), self.ai_payload.read_bytes())
        self.assertTrue((self.ai_dir / "enabled").is_file())
        self.assertIn("Local AI is staged. After the restart, run:", result.stdout)

    def test_local_ai_env_opt_in_stages(self):
        result = self.run_install_args(NULLMOTH_AI="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.ai_dir / "ai_install.sh").is_file())
        self.assertTrue((self.ai_dir / "enabled").is_file())

    def test_default_and_no_do_not_stage(self):
        result = self.run_install_args()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.ai_dir.exists())

        result_no = self.run_install_args("--local-ai=no")
        self.assertEqual(result_no.returncode, 0, result_no.stdout + result_no.stderr)
        self.assertFalse(self.ai_dir.exists())

    def test_interactive_prompt_default_no_and_yes(self):
        declined = self.run_install_args(answer="")
        self.assertEqual(declined.returncode, 0, declined.stdout + declined.stderr)
        self.assertIn("[y/N]", declined.stdout)
        self.assertFalse(self.ai_dir.exists())

        accepted = self.run_install_args(answer="y")
        self.assertEqual(accepted.returncode, 0, accepted.stdout + accepted.stderr)
        self.assertIn("[y/N]", accepted.stdout)
        self.assertTrue((self.ai_dir / "ai_install.sh").is_file())
        self.assertTrue((self.ai_dir / "enabled").is_file())

    def test_existing_marker_is_kept_on_update_without_asking(self):
        self.ai_dir.mkdir(parents=True)
        (self.ai_dir / "enabled").write_text("enabled\n")
        (self.ai_dir / "ai_install.sh").write_text("old helper\n")

        noninteractive = self.run_install_args()
        self.assertEqual(noninteractive.returncode, 0, noninteractive.stdout + noninteractive.stderr)
        self.assertEqual((self.ai_dir / "ai_install.sh").read_bytes(), self.ai_payload.read_bytes())
        self.assertTrue((self.ai_dir / "enabled").is_file())

        (self.ai_dir / "ai_install.sh").write_text("old helper again\n")
        interactive = self.run_install_args(answer="")
        self.assertEqual(interactive.returncode, 0, interactive.stdout + interactive.stderr)
        self.assertNotIn("[y/N]", interactive.stdout)
        self.assertEqual((self.ai_dir / "ai_install.sh").read_bytes(), self.ai_payload.read_bytes())
        self.assertTrue((self.ai_dir / "enabled").is_file())

    def test_explicit_no_removes_staged_helper(self):
        self.ai_dir.mkdir(parents=True)
        (self.ai_dir / "enabled").write_text("enabled\n")
        (self.ai_dir / "ai_install.sh").write_text("staged helper\n")

        result = self.run_install_args("--local-ai=no")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.ai_dir.exists())
        self.assertIn("Hackintosh-cuda-Inference", result.stdout)

        self.ai_dir.mkdir(parents=True)
        (self.ai_dir / "enabled").write_text("enabled\n")
        result_env = self.run_install_args(NULLMOTH_AI="0")
        self.assertEqual(result_env.returncode, 0, result_env.stdout + result_env.stderr)
        self.assertFalse(self.ai_dir.exists())

    def test_stage_failure_prints_note_and_keeps_driver_installed(self):
        outside = self.root / "symlink-target"
        outside.mkdir()
        self.ai_dir.parent.mkdir(parents=True, exist_ok=True)
        self.ai_dir.symlink_to(outside)

        result = self.run_install_args("--local-ai=yes")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("NOTE: Local AI is not staged; the driver itself is installed.", result.stdout)
        self.assertFalse((outside / "enabled").exists())


class LocalAIUninstallerTests(FIXTURE.Install):
    def setUp(self):
        super().setUp()
        shutil.rmtree(self.root / "Library/Extensions/NVMeFix.kext")
        (self.root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc").unlink()
        source = (REPO / "package/uninstall.sh").read_text().replace(
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
            f"PATH={self.bin}:/usr/bin:/bin:/usr/sbin:/sbin; export PATH",
        )
        for prefix in ("/Library/", "/System/", "/Users/Shared/"):
            source = source.replace(prefix, str(self.root) + prefix)
        self.uninstall = self.root / "uninstall.sh"
        self.uninstall.write_text(source)
        self.ai_dir = self.root / "Library/NullMoth/ai"

    def test_uninstall_removes_staged_ai_and_prints_user_copy_note(self):
        self.ai_dir.mkdir(parents=True)
        (self.ai_dir / "enabled").write_text("enabled\n")
        (self.ai_dir / "ai_install.sh").write_text("staged\n")
        result = subprocess.run(
            ["/bin/bash", str(self.uninstall)],
            env=self.env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.ai_dir.exists())
        self.assertIn("Hackintosh-cuda-Inference", result.stdout)

    def test_uninstall_refuses_symlink_at_ai_dir(self):
        outside = self.root / "keep-outside"
        outside.mkdir()
        marker = outside / "stay.txt"
        marker.write_text("stay")
        self.ai_dir.parent.mkdir(parents=True, exist_ok=True)
        self.ai_dir.symlink_to(outside)
        result = subprocess.run(
            ["/bin/bash", str(self.uninstall)],
            env=self.env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(marker.is_file())
        self.assertIn("skipping removal", result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
