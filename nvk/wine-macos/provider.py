#!/usr/bin/env python3
"""Extract a compact Wine/CrossOver provider from a validated Wine/NVK bundle.

Wine stays an application dependency. Only the matched Vulkan/DXVK libraries,
optional vkd3d-proton pair, setup helper, license notices and provenance are
included in the driver package.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "build"))
from stage_package import dxvk_records, validate_wine_frontend
sys.path.insert(0, str(Path(__file__).resolve().parent))
from component_packages import import_component
CRITICAL = (
    "lib/libnvk_wine.dylib", "lib/libnvk_renderer.dylib",
    "bin/nvk-runtime", "dxvk/x64/d3d11.dll", "dxvk/x64/dxgi.dll",
)
NVAPI_COMMIT = "f9fdf268e888d17ae9875a4f01908164ff05f740"
NVAPI_ARCHIVE_SHA256 = "60c284223530d643c446c263f1e1a96c6de7b5ff21796219646da734d97a70d6"
NGX_ARCHIVE_SHA256 = "c210d0f81b2cc80be65192a56135ce22ee3cb46ab2eb22eb520ee78e6ad9c13f"
NGX_ARCHIVE_URL = "https://developer.download.nvidia.com/compute/nvidia-driver/redist/nvidia_driver/linux-x86_64/nvidia_driver-linux-x86_64-610.57.04-archive.tar.xz"
DLSS_FILES = {
    "nvapi64.dll": "1bcf9b68a53f35d94e9e7dfdb68244d74c6300f3979906009478c320a780e12e",
    "nvngx.dll": "52a68acc4e477eeff598b5ca01f26215dc5aa487c8f150b02c27ad099c11de0b",
    "_nvngx.dll": "bdad96fdca36050a94a221bb89eab4fc5db6e53ef799494a68957a2e2b28e283",
}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def validate_frontend(frontend, base_renderer, renderer_source=None):
    """Accept a new backend only when it derives from the explicitly selected renderer."""
    record = json.loads((frontend / "BUILD.json").read_text())
    if record["entry"]["path"] != CRITICAL[0] or record["renderer"]["path"] != CRITICAL[1]:
        raise ValueError("Unexpected frontend library layout")
    for key in ("entry", "renderer"):
        binary = frontend / record[key]["path"]
        if binary.is_symlink() or not binary.is_file() or digest(binary) != record[key]["sha256"]:
            raise ValueError("Frontend " + key + " does not match its build record")
        subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
        subprocess.run(["lipo", str(binary), "-verify_arch", "x86_64"], check=True)
    if renderer_source is None:
        if record["renderer"]["sha256"] != digest(base_renderer):
            raise ValueError("Frontend renderer must match the base provider; select --renderer-source to upgrade it")
        return record, None
    renderer_source = renderer_source.resolve(strict=True)
    subprocess.run(["codesign", "--verify", "--strict", str(renderer_source)], check=True)
    subprocess.run(["lipo", str(renderer_source), "-verify_arch", "x86_64"], check=True)
    with tempfile.TemporaryDirectory(prefix="nvk-renderer-identity-") as temporary:
        private = Path(temporary) / "libnvk_renderer.dylib"
        shutil.copyfile(renderer_source, private)
        private.chmod(0o755)
        commands = [
            ["install_name_tool", "-id", "@loader_path/libnvk_renderer.dylib", str(private)],
            ["codesign", "--force", "--sign", "-", "--timestamp=none", str(private)],
        ]
        for command in commands:
            subprocess.run(command, check=True)
        if digest(private) != record["renderer"]["sha256"]:
            raise ValueError("Frontend renderer does not derive from --renderer-source")
    return record, {"source_path": str(renderer_source), "source_sha256": digest(renderer_source),
                    "private_sha256": record["renderer"]["sha256"], "commands": commands}


def add_dlss(root, nvapi_archive, nvapi_source, ngx_archive):
    if digest(nvapi_archive) != NVAPI_ARCHIVE_SHA256 or digest(ngx_archive) != NGX_ARCHIVE_SHA256:
        raise ValueError("Unrecognized DXVK-NVAPI or NVIDIA NGX archive")
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=nvapi_source, text=True).strip()
    if revision != NVAPI_COMMIT or subprocess.check_output(
            ["git", "status", "--porcelain", "--untracked-files=no"], cwd=nvapi_source, text=True).strip():
        raise ValueError("Use the clean DXVK-NVAPI 0.9.2 source for license/provenance records")
    paths = []
    license_path = "LICENSES/NVIDIA-NGX-driver-license.txt"
    archive_root = "nvidia_driver-linux-x86_64-610.57.04-archive/"
    wanted = {archive_root + "wine/" + name: "dlss/x64/" + name for name in ("nvngx.dll", "_nvngx.dll")}
    wanted[archive_root + "LICENSE"] = license_path
    # Stream the large NVIDIA archive once; random tar member lookup repeatedly
    # decompresses hundreds of megabytes of unrelated driver files.
    for package, selection in ((nvapi_archive, {"./x64/nvapi64.dll": "dlss/x64/nvapi64.dll"}),
                               (ngx_archive, wanted)):
      pending = dict(selection)
      with tarfile.open(package, "r|*") as archive:
        for info in archive:
            if info.name not in pending:
                continue
            relative = pending.pop(info.name)
            target = root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            if not info.isfile() or info.size > 20 * 1024 * 1024:
                raise ValueError("Unexpected DLSS component archive entry")
            with archive.extractfile(info) as stream:
                target.write_bytes(stream.read())
            target.chmod(0o755 if target.suffix == ".dll" else 0o644)
            if target.suffix == ".dll" and digest(target) != DLSS_FILES[target.name]:
                raise ValueError("Unexpected DLSS component DLL: " + target.name)
            paths.append(relative)
            if not pending:
                break
      if pending:
          raise ValueError("Missing DLSS component archive entries: " + ", ".join(pending))
    nvapi_license = "LICENSES/DXVK-NVAPI-MIT.txt"
    shutil.copyfile(nvapi_source / "LICENSE", root / nvapi_license)
    paths.append(nvapi_license)
    metadata = {
        "super_resolution": "experimental", "frame_generation": "unqualified; normal hardware checks",
        "game_feature_library": "Use the game's original nvngx_dlss.dll; not redistributed here",
        "nvapi": {"version": "0.9.2", "source_revision": revision,
                  "source_url": "https://github.com/jp7677/dxvk-nvapi/tree/" + revision,
                  "archive_sha256": NVAPI_ARCHIVE_SHA256},
        "ngx": {"version": "610.57.04", "archive_url": NGX_ARCHIVE_URL,
                "archive_sha256": NGX_ARCHIVE_SHA256, "modified": False,
                "license": license_path},
        "files": {path: digest(root / path) for path in paths},
    }
    (root / "DLSS-BUILD.json").write_text(json.dumps(metadata, indent=2) + "\n")
    return {"nvapi_version": "0.9.2", "ngx_version": "610.57.04", "build_record": "DLSS-BUILD.json"}, paths + ["DLSS-BUILD.json"]


def build(base, output, vkd3d_archive=None, vkd3d_source=None, frontend=None,
          nvapi_archive=None, nvapi_source=None, ngx_archive=None, renderer_source=None,
          dxvk_archive=None, dxvk_source=None):
    base, output = base.resolve(strict=True), output.absolute()
    if output.exists() or output.is_symlink():
        raise ValueError("Output exists; choose a new directory")
    output = output.resolve()
    if base == output or base in output.parents:
        raise ValueError("Output must be outside the base runtime")
    for name, archive, checkout in (("dxvk", dxvk_archive, dxvk_source),
                                    ("vkd3d", vkd3d_archive, vkd3d_source)):
        if bool(archive) != bool(checkout):
            raise ValueError("Supply both --" + name + "-archive and --" + name + "-source")
    if renderer_source and not frontend:
        raise ValueError("--renderer-source requires --frontend")
    dlss_inputs = [nvapi_archive, nvapi_source, ngx_archive]
    if any(dlss_inputs) and not all(dlss_inputs):
        raise ValueError("Supply --nvapi-archive, --nvapi-source and --ngx-archive together")
    subprocess.run([str(base / "bin/nvk-runtime"), "check", str(base)], check=True)
    source = json.loads((base / "nvk-wine-runtime.json").read_text())
    dxvk_metadata = dxvk_records(source["dxvk"])
    if frontend:
        validate_wine_frontend(frontend.resolve(strict=True), "BUILD.json")
    else:
        if source.get("frontend_build") != "FRONTEND-BUILD.json":
            raise ValueError("Rebuild the Wine frontend to retain hybrid GPU support")
        validate_wine_frontend(base)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".wine-nvk-", dir=output.parent) as temporary:
        root = Path(temporary) / "provider"
        root.mkdir()
        paths = list(CRITICAL[:3])
        if not dxvk_archive:
            paths.extend([*CRITICAL[3:], *dxvk_metadata])
        if source.get("frontend_build"):
            if source["frontend_build"] != "FRONTEND-BUILD.json":
                raise ValueError("Unknown frontend build record")
            paths.append("FRONTEND-BUILD.json")
        if source.get("vkd3d") and not vkd3d_archive:
            paths.extend(path for path in source["files"] if path.startswith("vkd3d/") or path == "VKD3D-BUILD.json")
        if source.get("dlss") and not all(dlss_inputs):
            paths.extend(path for path in source["files"] if path.startswith("dlss/") or path == "DLSS-BUILD.json")
        licenses = base / "LICENSES"
        if not licenses.is_dir() or licenses.is_symlink():
            raise ValueError("The dependency license records are required")
        for name in ("frontend-PolyForm-Noncommercial-1.0.0.txt", "DXVK-zlib.txt", "Mesa-license.rst", "Wine-LGPL-2.1.txt"):
            if not (licenses / name).is_file():
                raise ValueError("Missing license: " + name)
        paths.extend(p.relative_to(base).as_posix() for p in sorted(licenses.glob("*")))
        for relative in paths:
            path = base / relative
            if not path.is_file() or path.is_symlink():
                raise ValueError("Missing regular runtime artifact: " + relative)
            if base not in path.resolve(strict=True).parents:
                raise ValueError("Runtime artifact resolves outside its root: " + relative)
            target = root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            # Installed inputs may carry protected macOS metadata. Deliver the
            # verified bytes and executable mode, without copying system xattrs.
            shutil.copyfile(path, target)
            target.chmod(0o755 if path.stat().st_mode & 0o111 else 0o644)
        presentation = source["presentation"]
        frontend_record = source.get("frontend_build")
        renderer_update = None
        if frontend:
            frontend = frontend.resolve(strict=True)
            record, renderer_update = validate_frontend(frontend, root / CRITICAL[1], renderer_source)
            for relative in CRITICAL[:2]:
                shutil.copyfile(frontend / relative, root / relative)
                (root / relative).chmod(0o755)
            shutil.copyfile(frontend / "BUILD.json", root / "FRONTEND-BUILD.json")
            paths.append("FRONTEND-BUILD.json")
            frontend_record = "FRONTEND-BUILD.json"
            presentation = {**presentation, **record["presentation"]}
        dxvk = source["dxvk"]
        if dxvk_archive:
            dxvk, additions = import_component(root, "dxvk", dxvk_archive.resolve(strict=True), dxvk_source.resolve(strict=True))
            paths.extend(additions)
        vkd3d = source.get("vkd3d")
        if vkd3d_archive:
            vkd3d, additions = import_component(root, "vkd3d", vkd3d_archive.resolve(strict=True), vkd3d_source.resolve(strict=True))
            paths.extend(additions)
        dlss = source.get("dlss")
        if all(dlss_inputs):
            if not vkd3d:
                raise ValueError("DLSS requires the matched vkd3d-proton component")
            if presentation.get("wine_child_options") != 1:
                raise ValueError("DLSS needs a Wine frontend with child-process option forwarding")
            dlss, additions = add_dlss(root, nvapi_archive.resolve(strict=True), nvapi_source.resolve(strict=True), ngx_archive.resolve(strict=True))
            paths.extend(additions)
        if dlss and (not vkd3d or presentation.get("wine_child_options") != 1):
            raise ValueError("DLSS requires D3D12 and Wine child-process option forwarding")
        paths = sorted(set(paths))
        # Provider-only manifests do not require a vendored Wine installation.
        # Build this helper rather than shipping an older bundle-only helper.
        helper = root / "bin/nvk-runtime"
        commands = [
            ["xcrun", "clang++", "-arch", "x86_64", "-mmacosx-version-min=15.0",
             "-std=c++17", "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
             str(REPO / "nvk/wine-macos/setup.mm"), "-framework", "Foundation", "-o", str(helper)],
            ["codesign", "--force", "--sign", "-", "--timestamp=none", str(helper)],
        ]
        for command in commands:
            subprocess.run(command, check=True)
        (root / "lib/libMoltenVK.dylib").symlink_to("libnvk_wine.dylib")
        shutil.copyfile(REPO / "nvk/wine-macos/INSTALL.md", root / "README.md")
        files = {p: digest(root / p) for p in paths}
        identity = hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()[:12]
        manifest = {
            "schema_version": 1, "kind": "provider", "runtime_id": "nvk-wine-provider-" + identity,
            "source_runtime_id": source["runtime_id"], "platform": source["platform"],
            "entry": {"path": CRITICAL[0], "sha256": files[CRITICAL[0]]},
            "renderer": {"path": CRITICAL[1], "sha256": files[CRITICAL[1]]},
            "files": files, "dxvk": dxvk, "presentation": presentation,
            "launch_defaults": {"DXVK_CONFIG": "dxvk.enableDescriptorBuffer = False",
                                "DXVK_HUD": "devinfo,fps,frametimes,scale=1.25",
                                "WINEDLLOVERRIDES": "d3d11,dxgi=n"},
            "validation": {"component_inputs": {
                               "dxvk": "Verified component archive" if dxvk_archive else "Inherited byte-for-byte",
                               "vkd3d": "Verified fork archive" if vkd3d_archive else "Inherited byte-for-byte" if vkd3d else "Absent",
                               "dlss": "Verified archives" if all(dlss_inputs) else "Inherited byte-for-byte" if dlss else "Absent"},
                           "native_libraries": "Validated frontend build" if frontend else "Inherited byte-for-byte",
                           "helper": "Rebuilt; run the setup/rollback tests on this output",
                           "external_wine_crossover": "Not qualified by packaging"},
        }
        if vkd3d:
            manifest["vkd3d"] = vkd3d
        if dlss:
            manifest["dlss"] = dlss
        if frontend_record:
            manifest["frontend_build"] = frontend_record
        (root / "nvk-wine-runtime.json").write_text(json.dumps(manifest, indent=2) + "\n")
        record = {
            "source_commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=REPO, text=True).strip(),
            "source_runtime_id": source["runtime_id"], "source_manifest_sha256": digest(base / "nvk-wine-runtime.json"),
            "source_build_sha256": digest(base / "BUILD.json"),
            "source_files": {name: digest(REPO / name) for name in
                             ("nvk/wine-macos/setup.mm", "nvk/wine-macos/provider.py",
                              "nvk/wine-macos/component_packages.py", "nvk/wine-macos/INSTALL.md")},
            "commands": [[part.replace(str(REPO), "$SOURCE").replace(str(root), "$PROVIDER")
                          for part in command] for command in commands], "files": files,
        }
        if renderer_update:
            record["renderer_update"] = renderer_update
        (root / "BUILD.json").write_text(json.dumps(record, indent=2) + "\n")
        with (root / "SHA256SUMS").open("w") as stream:
            for path in sorted(root.rglob("*")):
                if path.is_file() and not path.is_symlink() and path != root / "SHA256SUMS":
                    stream.write(digest(path) + "  " + path.relative_to(root).as_posix() + "\n")
        subprocess.run([str(helper), "check", str(root)], check=True)
        if output.exists() or output.is_symlink():
            raise ValueError("Output appeared while building; refusing to replace it")
        root.rename(output)
    return {"root": str(output), "runtime_id": manifest["runtime_id"], "bundled_wine": False}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, required=True, help="validated compact provider or full Wine/NVK runtime")
    parser.add_argument("--output", type=Path, required=True, help="new compact provider directory")
    for name in ("dxvk", "vkd3d"):
        parser.add_argument("--" + name + "-archive", type=Path, help="optional pinned " + name + " archive")
        parser.add_argument("--" + name + "-source", type=Path, help="matching clean source for license and provenance records")
    parser.add_argument("--frontend", type=Path, help="optional Wine frontend build using the same renderer")
    parser.add_argument("--renderer-source", type=Path, help="explicit verified upstream renderer for a frontend/backend upgrade")
    parser.add_argument("--nvapi-archive", type=Path, help="optional pinned DXVK-NVAPI 0.9.2 archive")
    parser.add_argument("--nvapi-source", type=Path, help="matching clean DXVK-NVAPI source for its MIT license")
    parser.add_argument("--ngx-archive", type=Path, help="pinned NVIDIA 610.57.04 archive; only the unmodified NGX pair and license are copied")
    args = parser.parse_args()
    try:
        print(json.dumps(build(args.base, args.output, args.vkd3d_archive, args.vkd3d_source, args.frontend,
                               args.nvapi_archive, args.nvapi_source, args.ngx_archive, args.renderer_source,
                               args.dxvk_archive, args.dxvk_source), indent=2))
    except (OSError, ValueError, KeyError, tarfile.TarError, subprocess.CalledProcessError) as error:
        print("STOP: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
