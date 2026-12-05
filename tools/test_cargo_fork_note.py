#!/usr/bin/env python3
"""CLD-C7: the translator manifest reads as this project's fork, with the upstream author and licence kept.
Each arm is run against a planted bad manifest too, so a check that finds nothing is not read as a pass."""
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOML = os.path.join(ROOT, "translator", "translator", "Cargo.toml")


def problems(t):
    out = []
    if "steelbrain" in t.split("[[bin]]")[0].replace("authors", ""):
        out.append("repository or homepage still names the upstream project")
    if re.search(r"^documentation\s*=", t, re.M):
        out.append("documentation still points at docs.rs")
    if not re.search(r"^publish\s*=\s*false", t, re.M):
        out.append("publish = false is missing")
    if re.search(r"^exclude\s*=", t, re.M):
        out.append("exclude (a publishing option) is still set")
    if "Anees Iqbal" not in t or 'license = "LGPL-3.0-or-later"' not in t:
        out.append("upstream authors or licence line missing")
    return out


bad = ('[package]\nauthors = ["Anees Iqbal <x>"]\nlicense = "LGPL-3.0-or-later"\n'
       'repository = "https://github.com/steelbrain/metal2vulkan"\ndocumentation = "https://docs.rs/m"\nexclude = ["/a"]\n[[bin]]\n')
fails = 0
def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "  " + detail)); fails += 0 if ok else 1

arm("control: the planted upstream-style manifest is flagged four ways", len(problems(bad)) == 4, str(problems(bad)))
real = open(TOML).read()
arm("the real manifest has no problems", problems(real) == [], str(problems(real)))
fork = os.path.join(ROOT, "translator", "FORK.md")
ft = open(fork).read() if os.path.exists(fork) else ""
arm("FORK.md names the upstream project and its licence", "steelbrain/metal2vulkan" in ft and "LGPL-3.0-or-later" in ft)
print(f"{fails} failed"); sys.exit(1 if fails else 0)
