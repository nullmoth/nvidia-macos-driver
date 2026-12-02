"""Import pinned DXVK and VKD3D packages without rebuilding their DLLs.

The driver checks pinned archives and build records, then imports a complete
DLL pair, its license and any source patch.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile


DXVK_FILES = {
    "runtime_paths": ("src", "include", "subprojects", "meson.build", "meson_options.txt"),
    "dlls": ("d3d11.dll", "dxgi.dll"),
    "licenses": {"LICENSE": "LICENSES/DXVK-zlib.txt"},
    "record": "DXVK-BUILD.json",
}
DXVK_32_REVISION = "1011dd97474a1c8c2608f3466429e4df45b36b7c"

DXVK_32_HUD_PACKAGE = {
    **DXVK_FILES,
    "version": "3.2+nvk-hud",
    "prefix": "dxvk-3.2-hud/",
    "archive_sha256": "c1dd04f6f897db7c13e3c207f8858e92f5bca6bef5c2dc2e936c22405f6085a1",
    "upstream_revision": DXVK_32_REVISION,
    "source_revision": DXVK_32_REVISION,
    "overlay": Path(__file__).with_name("dxvk-3.2-hud.patch"),
    "built_dlls": {
        "x64/d3d11.dll": "8e8430c96fe9e0bf27b3cf579115b4f8239c856d57e6e668a934d783467a58f8",
        "x64/dxgi.dll": "b0123f58a0edd9bb1dfde2f768ef77b06d22acd614a56511864c7e1ae7b4fa94",
    },
}

DXVK_311_PACKAGE = {
    **DXVK_FILES,
    "version": "3.1.1+nvk-shared-fallback", "fork_version": "3.1.1-nvk.1",
    "prefix": "dxvk-nvk-3.1.1-1/",
    "archive_sha256": "b7cb40774f1209e8b014a2ae9c2faed374ff4ebeec2dbb7f49cf3589c6aed88e",
    "upstream_revision": "b1a1c99ab52b687cf950d62c88bc2fa316b41663",
    "source_revision": "e1c9938a60e1fbdb89a265e1087b2395ca17933e",
    "packaging_revision": "c8add916913a407b71482fe85e86bf8e68bf538f",
}

PACKAGES = {
    "dxvk": {
        **DXVK_FILES,
        "version": "3.2",
        "prefix": "dxvk-3.2/",
        "archive_sha256": "17449ed21602377971289eb2984750699825ac1bac3bbfa2426b2bba0f355692",
        "upstream_revision": DXVK_32_REVISION,
        "source_revision": DXVK_32_REVISION,
        "packaging_revision": "669cf1591f041f90c67f5486f0c2fb78620b57e6",
        "upstream_release": {
            "url": "https://github.com/doitsujin/dxvk/releases/download/v3.2/dxvk-3.2.tar.gz",
            "sha256": "17449ed21602377971289eb2984750699825ac1bac3bbfa2426b2bba0f355692",
            "size": 18662088,
        },
        "upstream_dlls": {
            "x64/d3d11.dll": "9e521b5bf5d65f1873b3163bca8002cf0c9c50ab44477e9627c5dcb6a36ab2ba",
            "x64/dxgi.dll": "c9d8198e15ce6415901868fc1a6ba301ffd2ceea328d2367686253895ef9836c",
        },
    },
    "vkd3d": {
        "version": "3.1", "fork_version": "3.1-nvk.2",
        "prefix": "vkd3d-nvk-3.1-nvk.2/",
        "archive_sha256": "b2943e7391a0174ff68a73338577b8f943e2810fbb64fa74adf5bd16153b0f5d",
        "upstream_revision": "4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1",
        "source_revision": "495c43e17029bd12b70be0b76d09ef8529bf8264",
        "runtime_paths": ("libs", "include", "khronos", "subprojects", "meson.build", "meson_options.txt"),
        "dlls": ("d3d12.dll", "d3d12core.dll"),
        "licenses": {name: "LICENSES/vkd3d-proton-" + name + ".txt"
                     for name in ("LICENSE", "COPYING", "AUTHORS")},
        "record": "VKD3D-BUILD.json",
    },
}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def dxvk_records(identity, files):
    """Validate the DXVK identity and return the records the provider must carry."""
    if not isinstance(identity, dict):
        raise ValueError("Missing DXVK identity")
    record = DXVK_FILES["record"]
    patch = "dxvk/source-changes.patch"
    version = identity.get("version")
    if version == DXVK_311_PACKAGE["version"]:
        return record, patch
    if version == "3.2" and identity.get("modified") is False and "patch" not in identity:
        return (record,)
    spec = DXVK_32_HUD_PACKAGE
    pinned_fields = ("archive_sha256", "source_revision", "upstream_revision")
    if (version != spec["version"] or identity.get("modified") is not True
            or identity.get("patch") != patch or identity.get("build_record") != record
            or identity.get("packaging_revision") != spec["source_revision"]
            or any(identity.get(key) != spec[key] for key in pinned_fields)):
        raise ValueError("Wine/NVK needs a qualified DXVK pair")
    expected = {"dxvk/" + name: value for name, value in spec["built_dlls"].items()}
    expected[patch] = sha256(spec["overlay"].read_bytes())
    if not isinstance(files, dict) or any(files.get(name) != value for name, value in expected.items()):
        raise ValueError("DXVK HUD pair or source patch mismatch")
    return record, patch


def git(source, *args, **kwargs):
    return subprocess.check_output(["git", *args], cwd=source, **kwargs)


def read_package(archive, spec):
    """Read pinned regular files and verify the fork packages' internal manifest."""
    if digest(archive) != spec["archive_sha256"]:
        raise ValueError("Unrecognized " + spec["version"] + " archive")
    files = {}
    with tarfile.open(archive) as package:
        for member in package:
            if member.isdir():
                continue
            name = member.name.removeprefix(spec["prefix"])
            path = Path(name)
            if (not member.name.startswith(spec["prefix"]) or not name
                    or path.is_absolute() or ".." in path.parts or path.as_posix() != name
                    or any(part.startswith("._") or part == ".DS_Store" for part in path.parts)
                    or not member.isfile() or member.size > 64 * 1024 * 1024 or name in files):
                raise ValueError("Invalid component archive entry: " + member.name)
            with package.extractfile(member) as stream:
                files[name] = stream.read()
    if "upstream_release" in spec:
        return files
    sums = {}
    for line in files["SHA256SUMS"].decode().splitlines():
        value, name = line.split("  ", 1)
        if name in sums:
            raise ValueError("Duplicate component checksum: " + name)
        sums[name] = value
    if sums != {name: sha256(data) for name, data in files.items() if name != "SHA256SUMS"}:
        raise ValueError("Component archive checksums are incomplete or mismatched")
    return files


def dxvk_build(files, source, spec, revision):
    """Verify the DXVK binaries and their upstream or patched source."""
    if "overlay" in spec:
        build = json.loads(files["BUILD.json"])
        patch = files["source-changes.patch"]
        if (revision != spec["source_revision"] or build.get("source_revision") != revision
                or build.get("runtime_modified") is not True
                or patch != spec["overlay"].read_bytes()
                or build.get("runtime_patch_sha256") != sha256(patch)):
            raise ValueError("DXVK HUD source/build identity mismatch")
        hashes = {name: sha256(files[name]) for name in spec["built_dlls"]}
        if hashes != spec["built_dlls"] or hashes != build.get("files"):
            raise ValueError("DXVK HUD compiler output mismatch")
        subprocess.run(["git", "apply", "--check", "--index"], cwd=source, input=patch, check=True)
        return build
    if "upstream_release" in spec:
        if revision not in (spec["upstream_revision"], spec["packaging_revision"]):
            raise ValueError("DXVK source/build identity mismatch")
        hashes = {"x64/" + name: sha256(files["x64/" + name]) for name in spec["dlls"]}
        if hashes != spec["upstream_dlls"]:
            raise ValueError("DXVK upstream artifact hash mismatch")
        return {"source_revision": spec["upstream_revision"], "runtime_modified": False,
                "upstream_release": spec["upstream_release"], "files": hashes}
    release = json.loads(files["RELEASE.json"])
    build = json.loads(files["DXVK-BUILD.json"])
    if (revision != spec["packaging_revision"] or release.get("documentation_commit") != revision
            or release.get("equivalent_code_commit") != spec["source_revision"]
            or release.get("build_source_base") != spec["upstream_revision"]
            or build.get("source_revision") != spec["upstream_revision"]
            or build.get("source_diff_sha256") != sha256(files["source-changes.patch"])
            or build.get("source_diff", "").encode() != files["source-changes.patch"]
            or build.get("source_files") != release.get("code_hashes_verified")):
        raise ValueError("DXVK source/build identity mismatch")
    changed = git(source, "diff", "--name-only", spec["upstream_revision"], spec["source_revision"],
                  "--", *spec["runtime_paths"], text=True).splitlines()
    if not changed or set(changed) != set(build["source_files"]):
        raise ValueError("DXVK source file coverage mismatch")
    for name, expected in build["source_files"].items():
        if digest(source / name) != expected:
            raise ValueError("DXVK runtime patch differs from source: " + name)
    for name in spec["dlls"]:
        original = "x64/" + name
        expected = sha256(files[original])
        if (release["dlls"].get(original) != expected
                or build["dlls"]["dxvk/" + original].get("packaged_sha256") != expected):
            raise ValueError("DXVK compiler output mismatch: " + original)
    return build


def vkd3d_build(files, source, spec, revision):
    metadata = json.loads(files["BUILD.json"])
    build = metadata["build"]
    if (metadata.get("version") != spec["fork_version"]
            or metadata.get("packaging_revision") != revision
            or metadata.get("runtime_source_revision") != spec["source_revision"]
            or metadata.get("upstream_revision") != spec["upstream_revision"]
            or metadata.get("runtime_modified") is not True
            or build.get("source_revision") != spec["source_revision"]
            or build.get("upstream_revision") != spec["upstream_revision"]
            or build.get("runtime_modified") is not True
            or build.get("runtime_patch_sha256") != sha256(files["source-changes.patch"])):
        raise ValueError("VKD3D source/build identity mismatch")
    for name in (*spec["licenses"], "source-changes.patch", *("x64/" + n for n in spec["dlls"])):
        if metadata["files"].get(name) != sha256(files[name]):
            raise ValueError("VKD3D artifact hash mismatch: " + name)
    for name in spec["dlls"]:
        original = "x64/" + name
        if build["files"].get(original) != sha256(files[original]):
            raise ValueError("VKD3D compiler output mismatch: " + original)
    return build


def verify_patch(files, source, spec, component):
    # Git's abbreviated object IDs and hunk context can differ across clones.
    # Apply the delivered patch privately and compare the actual runtime trees.
    changed = git(source, "diff", "--name-only", spec["upstream_revision"], spec["source_revision"],
                  "--", *spec["runtime_paths"], text=True).splitlines()
    with tempfile.TemporaryDirectory(prefix=component + "-patch-") as temporary:
        env = {**os.environ, "GIT_INDEX_FILE": str(Path(temporary) / "index")}
        git(source, "read-tree", spec["upstream_revision"], env=env)
        subprocess.run(["git", "apply", "--cached", "--whitespace=nowarn"], cwd=source,
                       env=env, input=files["source-changes.patch"], check=True)
        actual = git(source, "diff", "--cached", "--name-only", spec["upstream_revision"], env=env, text=True).splitlines()
        if not changed or set(actual) != set(changed) or git(
                source, "diff", "--cached", "--name-only", spec["source_revision"], "--", *spec["runtime_paths"], env=env):
            raise ValueError(component + " runtime patch differs from source")


def import_component(root, component, archive, source):
    """Verify the archive, source, any patch, licenses and complete x64 DLL pair."""
    spec = PACKAGES[component]
    if component == "dxvk":
        archive_hash = digest(archive)
        for alternate in (DXVK_32_HUD_PACKAGE, DXVK_311_PACKAGE):
            if archive_hash == alternate["archive_sha256"]:
                spec = alternate
                break
    files = read_package(archive, spec)
    revision = git(source, "rev-parse", "HEAD", text=True).strip()
    if git(source, "status", "--porcelain", "--untracked-files=no", text=True).strip():
        raise ValueError("Use the clean matching " + component + " fork source")
    if git(source, "diff", "--name-only", spec["source_revision"], revision, "--", *spec["runtime_paths"]):
        raise ValueError(component + " runtime source changed since the recorded build")
    build = {"dxvk": dxvk_build, "vkd3d": vkd3d_build}[component](files, source, spec, revision)
    overlay = "overlay" in spec
    modified = overlay or spec["upstream_revision"] != spec["source_revision"]
    if modified and not overlay:
        verify_patch(files, source, spec, component)
    for name in spec["licenses"]:
        if "upstream_release" in spec:
            files[name] = git(source, "show", spec["upstream_revision"] + ":" + name)
        if files[name] != (source / name).read_bytes():
            raise ValueError(component + " license/source mismatch: " + name)
    entries = {"x64/" + name: component + "/x64/" + name for name in spec["dlls"]}
    entries.update(spec["licenses"])
    if modified:
        entries["source-changes.patch"] = component + "/source-changes.patch"
    for name in spec["dlls"]:
        data = files["x64/" + name]
        offset = int.from_bytes(data[60:64], "little")
        if (len(data) < 64 or data[:2] != b"MZ" or data[offset:offset+6] != b"PE\0\0\x64\x86"
                or data[offset+24:offset+26] != b"\x0b\x02"):
            raise ValueError("Expected an x64 " + component + " DLL: " + name)
    # Validate everything before writing any artifacts to the caller's stage.
    hashes = {relative: sha256(files[name]) for name, relative in entries.items()}
    record = {key: spec[key] for key in ("version", "source_revision", "upstream_revision", "archive_sha256")}
    if "fork_version" in spec:
        record["fork_version"] = spec["fork_version"]
    source_repo = "doitsujin/dxvk" if overlay or "upstream_release" in spec else "HighDelay/" + component + "-nvk"
    record.update(modified=modified, packaging_revision=revision, files=hashes, build=build,
                  source_url="https://github.com/" + source_repo + "/tree/" + spec["source_revision"])
    if component == "vkd3d":
        record["binding_policy"] = "Descriptor sets for NVK on Wine Darwin; other drivers/hosts unchanged"
    for name, relative in entries.items():
        target = root / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(files[name])
        target.chmod(0o755 if name.endswith(".dll") else 0o644)
    (root / spec["record"]).write_text(json.dumps(record, indent=2) + "\n")
    identity = {key: value for key, value in record.items() if key not in ("files", "build", "source_url")}
    identity["build_record"] = spec["record"]
    if modified:
        identity["patch"] = component + "/source-changes.patch"
    return identity, [*hashes, spec["record"]]
