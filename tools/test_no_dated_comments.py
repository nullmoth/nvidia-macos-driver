#!/usr/bin/env python3
"""CLD-C2: comments in the driver sources carry no 'measured MM-DD' diary voice and no emoji markers.
A planted line must be flagged first, so a scan that finds nothing is not read as a pass."""
import os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DATED = re.compile(r"(measured|seen) \d{2}-\d{2}|\(\d{2}-\d{2}\)")
GLYPH = re.compile("[" + "".join(chr(0x2b00 + 0x50 if k == 0 else 0x2600 + (0xd4 if k == 1 else 0xa0)) for k in range(3)) + "]")


def hits(text):
    return [l for l in text.splitlines() if DATED.search(l) or GLYPH.search(l)]


fails = 0
def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "  " + detail)); fails += 0 if ok else 1

arm("control: a dated line and a marker line are both flagged",
    len(hits("// measured 11-02: x\n// fine\n// " + chr(0x2600 + 0xd4) + " no\n")) == 2)
files = subprocess.run(["git", "-C", ROOT, "ls-files", "plugin", "kexts", "package", "tools", "build"],
                       capture_output=True, text=True, check=True).stdout.split()
arm("control: the scan reads a real number of files", len(files) > 50, str(len(files)))
found = []
for f in files:
    if f == "tools/test_no_dated_comments.py" or not f.endswith((".c", ".m", ".h", ".cpp", ".plist", ".sh", ".py")):
        continue
    try:
        text = open(os.path.join(ROOT, f), encoding="utf-8", errors="replace").read()
    except OSError:
        continue
    found += [f"{f}: {l.strip()[:90]}" for l in hits(text)]
arm("no dated or marker comment remains in the driver sources", not found, "; ".join(found[:5]))
print(f"{fails} failed"); sys.exit(1 if fails else 0)
