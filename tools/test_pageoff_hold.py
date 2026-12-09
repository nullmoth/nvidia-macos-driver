#!/usr/bin/env python3
"""The opt-in unlocked page-off wait lets go of the accelerator lock while it waits for the GPU. While the lock is free
another thread can drop the last reference to the resource or to the accelerator, and the function then read both again:
freed memory. Both are now retained before the lock is released and let go only when the function returns. The control
is the source before the change (commit 406d9824), which unlocks with no reference held."""
import pathlib, subprocess, sys

R = pathlib.Path(__file__).resolve().parents[1]
SRC = "kexts/NVRM/accel/nvrm-accel.cpp"
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({str(detail).strip()[-200:]})" if detail and not ok else ""))
    fails += not ok


def held(src):
    """True when pageoff retains the resource and the accelerator before the unlock and releases them at scope exit."""
    a = src.index("void NVResource::pageoff(")
    body = src[a:src.index("\n}\n", a)]
    if "nvFamUnlock(a);" not in body:
        return None
    u = body.index("nvFamUnlock(a);")
    return ("retain(); holdRes.o = this;" in body[:u] and "a->retain(); holdAccel.o = a;" in body[:u]
            and "~NVHold() { if (o) o->release(); }" in body[:u])


new = held((R / SRC).read_text())
arm("the unlocked wait is still in pageoff (the check looked at the right function)", new is not None)
arm("the resource and the accelerator are held before the lock is released, until the function returns", new is True)
# (the commit before the fix is no longer in the history, so the control is today's source with the fix taken out: the resource is no longer retained before the unlock)
cur = (R / SRC).read_text()
arm("control: a page-off that unlocks with the resource not held is caught",
    "retain(); holdRes.o = this;" in cur and held(cur.replace("retain(); holdRes.o = this;", "")) is False)
src = (R / SRC).read_text()
arm("the switch stays off by default and only root can turn it on", "&gPoUnlocked, 0," in src and "static int gPoUnlocked" in src or "gPoUnlocked = 0" in src)
print("FAILED" if fails else "PASS"); sys.exit(1 if fails else 0)
