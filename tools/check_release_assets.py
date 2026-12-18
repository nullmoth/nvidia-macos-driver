#!/usr/bin/env python3
"""check_release_assets.py <release folder> <version> [--app-pins <1401 p1401/legacy_kits.json>]

Every driver release carries the full set of files, legacy kits included. 3.2 went out with only the main driver
and the 1401 app; its legacy kits (macOS 10.7 - 14) stayed on the 3.1 release, and users looking at the latest
release thought legacy support was gone. This check runs before a release is published and refuses a folder that
is missing anything:

  nullmoth-nvidia-<v>.tar.gz (+ .sig, .bsig), 1401-Mac-<v>.dmg, 1401-Mac-<v>.zip (+ .sig, .bsig), SHA256SUMS.txt,
  nullmoth-nvidia-legacy-<rel>-<v>.tar.gz for each of the 13 legacy releases,
  and every file listed in SHA256SUMS.txt with a matching hash.
With --app-pins, the 1401 app's legacy_kits.json must name version <v>, use this release's download URL, and pin
the same SHA-256 as the kit in the folder.

Exit 0 = complete. Exit 1 = something missing or wrong (every problem listed). `--selftest` checks both directions.
"""
import hashlib
import json
import os
import sys
import tempfile

LEGACY = ["10.7", "10.8", "10.9", "10.10", "10.11", "10.12", "10.13", "10.14", "10.15", "11", "12", "13", "14"]


def required(v):
    names = [f"nullmoth-nvidia-{v}.tar.gz", f"nullmoth-nvidia-{v}.tar.gz.sig", f"nullmoth-nvidia-{v}.tar.gz.bsig",
             f"1401-Mac-{v}.dmg", f"1401-Mac-{v}.zip", f"1401-Mac-{v}.zip.sig", f"1401-Mac-{v}.zip.bsig",
             "SHA256SUMS.txt"]
    names += [f"nullmoth-nvidia-legacy-{r}-{v}.tar.gz" for r in LEGACY]
    return names


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check(folder, v, app_pins=None):
    problems = []
    present = set(os.listdir(folder)) if os.path.isdir(folder) else set()
    if not present:
        return [f"{folder}: not a folder or empty"]
    for n in required(v):
        if n not in present:
            problems.append(f"missing {n}")
    sums = os.path.join(folder, "SHA256SUMS.txt")
    listed = {}
    if os.path.isfile(sums):
        for line in open(sums):
            parts = line.split()
            if len(parts) == 2:
                listed[parts[1].lstrip("*")] = parts[0]
        for n in required(v):
            if n != "SHA256SUMS.txt" and not n.endswith((".sig", ".bsig")) and n in present and n not in listed:
                problems.append(f"SHA256SUMS.txt does not list {n}")
        for n, h in listed.items():
            p = os.path.join(folder, n)
            if os.path.isfile(p) and sha256(p) != h:
                problems.append(f"SHA256SUMS.txt hash differs for {n}")
    if app_pins:
        try:
            pins = json.load(open(app_pins))
        except Exception as e:
            return problems + [f"cannot read app pins {app_pins}: {e}"]
        if pins.get("version") != v:
            problems.append(f"1401 app pins version {pins.get('version')!r}, release is {v!r}")
        want = f"https://github.com/nullmoth/nvidia-macos-driver/releases/download/v{v}/"
        if pins.get("base") != want:
            problems.append(f"1401 app pins base {pins.get('base')!r}, want {want!r}")
        kits = pins.get("kits", {})
        for r in LEGACY:
            k = kits.get(r)
            n = f"nullmoth-nvidia-legacy-{r}-{v}.tar.gz"
            if not k or k.get("name") != n:
                problems.append(f"1401 app pins no {n}")
            elif n in present and k.get("sha256") != sha256(os.path.join(folder, n)):
                problems.append(f"1401 app pin SHA-256 differs for {n}")
    return problems


def selftest():
    ok = True
    with tempfile.TemporaryDirectory() as d:
        v = "9.9"
        for n in required(v):
            if n != "SHA256SUMS.txt":
                open(os.path.join(d, n), "w").write(n)
        with open(os.path.join(d, "SHA256SUMS.txt"), "w") as f:
            for n in required(v):
                if n != "SHA256SUMS.txt" and not n.endswith((".sig", ".bsig")):
                    f.write(f"{sha256(os.path.join(d, n))}  {n}\n")
        pins = {"version": v, "base": f"https://github.com/nullmoth/nvidia-macos-driver/releases/download/v{v}/",
                "kits": {r: {"name": f"nullmoth-nvidia-legacy-{r}-{v}.tar.gz",
                             "sha256": sha256(os.path.join(d, f"nullmoth-nvidia-legacy-{r}-{v}.tar.gz"))} for r in LEGACY}}
        pj = os.path.join(d, "..", f"pins-{os.getpid()}.json")
        json.dump(pins, open(pj, "w"))
        arms = []
        arms.append(("a complete release passes", check(d, v, pj) == []))
        os.remove(os.path.join(d, "nullmoth-nvidia-legacy-10.13-9.9.tar.gz"))
        arms.append(("a release without one legacy kit is refused (the 3.2 shape)",
                     any("legacy-10.13" in p for p in check(d, v, pj))))
        open(os.path.join(d, "nullmoth-nvidia-legacy-10.13-9.9.tar.gz"), "w").write("nullmoth-nvidia-legacy-10.13-9.9.tar.gz")
        pins["version"] = "9.8"; pins["base"] = pins["base"].replace("v9.9", "v9.8")
        json.dump(pins, open(pj, "w"))
        arms.append(("app pins pointing at an older release are refused", len(check(d, v, pj)) >= 2))
        open(os.path.join(d, "1401-Mac-9.9.zip"), "w").write("changed")
        arms.append(("a file whose hash no longer matches SHA256SUMS is refused",
                     any("hash differs for 1401-Mac-9.9.zip" in p for p in check(d, v))))
        os.remove(pj)
    for name, passed in arms:
        print(("ok  " if passed else "FAIL"), name)
        ok &= passed
    print(f"{sum(p for _, p in arms)}/{len(arms)} arms pass")
    return 0 if ok else 1


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--selftest":
        sys.exit(selftest())
    if len(sys.argv) < 3:
        print(__doc__.strip().splitlines()[0]); sys.exit(2)
    folder, v = sys.argv[1], sys.argv[2]
    pins = sys.argv[sys.argv.index("--app-pins") + 1] if "--app-pins" in sys.argv else None
    problems = check(folder, v, pins)
    for p in problems:
        print("MISSING/WRONG:", p)
    print("release folder complete" if not problems else f"{len(problems)} problem(s): do not publish")
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
