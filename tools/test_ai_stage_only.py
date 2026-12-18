#!/usr/bin/env python3
"""The root install only stages Local AI: package/install.sh runs ai_install.sh --stage-only, so the per-user step
(unpack, the package's own installer, a GPU test, no time limit) can never block or fail the driver install while the
kernel still runs the previous kexts. The install.sh section and ai_install.sh itself run in a temp tree with
stand-in commands; nothing outside the temp folder is written.
Run: python3 tools/test_ai_stage_only.py [repo root]"""
import hashlib
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import zipfile

sys.dont_write_bytecode = True
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += 0 if ok else 1


def run(cmd, env, limit=10):
    """Run cmd in its own process group; past `limit` seconds kill the whole group and return rc None."""
    p = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, start_new_session=True)
    try:
        out, _ = p.communicate(timeout=limit)
        return p.returncode, out
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        out, _ = p.communicate()
        return None, out


inst = (root / "package/install.sh").read_text()
a, b = inst.find("# Local AI: Hackintosh-cuda"), inst.find("# Optional, off by default: a copy of the driver bundle")
arm("install.sh has its Local AI section where the test expects it", 0 < a < b)
section = inst[a:b]
NAME = "Hackintosh-cuda-v3.3.0"

with tempfile.TemporaryDirectory() as t:
    t = pathlib.Path(t)
    pkg = t / "pkg"
    (pkg / "ai").mkdir(parents=True)
    (pkg / "ai" / f"{NAME}.zip").write_bytes(b"zip")
    log = t / "calls.log"
    # A stand-in ai_install.sh: with --stage-only it returns at once; without it, it does what the per-user step can do
    # on a mismatched kernel - never return. STANDIN_RC sets its exit code.
    (pkg / "ai_install.sh").write_text(
        '#!/bin/bash\necho "args:$*" >> "$CALLS"\n'
        '[ "${1:-}" = --stage-only ] || { sleep 600; exit 0; }\nexit "${STANDIN_RC:-0}"\n')

    def section_run(text, **extra):
        log.write_text("")
        sh = t / "section.sh"
        sh.write_text('set -u\nstep() { echo "== $*"; }\nHERE=' + str(pkg) + "\n" + text)
        env = {k: v for k, v in os.environ.items() if k != "NULLMOTH_AI"}
        env.update(CALLS=str(log), **extra)
        return run(["/bin/bash", str(sh)], env)

    rc, out = section_run(section)
    arm("an update's install runs ai_install.sh with --stage-only and returns", rc == 0 and log.read_text().strip() == "args:--stage-only", f"rc={rc} {log.read_text()!r}")
    arm("it tells the user to run the per-user step after the restart", "After the restart, run: /Library/NullMoth/ai/ai_install.sh" in out, out)
    rc, out = section_run(section, STANDIN_RC="1")
    arm("a failed staging never fails the install and says the driver is installed",
        rc == 0 and "Local AI is not staged; the driver itself is installed" in out and "After the restart" not in out, f"rc={rc} {out!r}")
    rc, out = section_run(section, NULLMOTH_AI="0")
    arm("NULLMOTH_AI=0 runs nothing", rc == 0 and log.read_text() == "" and "skipped" in out, f"rc={rc} {out!r}")
    # Mutant: the call as it was (no --stage-only). The stand-in then blocks the run, which the bound catches.
    mutant = section.replace('ai_install.sh" --stage-only', 'ai_install.sh"')
    arm("mutant: the mutant really drops --stage-only", mutant != section)
    rc, out = section_run(mutant)
    arm("mutant: the old call blocks the install, and this test sees it", rc is None, f"rc={rc}")

    # The real ai_install.sh as root: --stage-only copies and stops before any per-user step.
    bin_ = t / "bin"
    bin_.mkdir()
    for name, body in (("id", 'echo 0'), ("chown", 'exit 0'), ("sudo", 'echo "sudo $*" >> "$CALLS"; sleep 600'),
                       ("kextstat", 'echo "com.nullmoth.NVRM"'), ("stat", 'echo someone'),
                       ("dscl", f'echo "NFSHomeDirectory: {t}"')):
        (bin_ / name).write_text(f"#!/bin/bash\n{body}\n")
        (bin_ / name).chmod(0o755)
    real = t / "real"
    (real / "ai").mkdir(parents=True)
    z = real / "ai" / f"{NAME}.zip"
    with zipfile.ZipFile(z, "w") as zf:
        zf.writestr(f"{NAME}/install.sh", "exit 0\n")
    dest = t / "dest"
    src = (root / "package/ai_install.sh").read_text()
    subs = (("PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH", f"PATH={bin_}:/usr/bin:/bin:/usr/sbin:/sbin; export PATH"),
            ("ZIP_SHA=@AI_ZIP_SHA256@", "ZIP_SHA=" + hashlib.sha256(z.read_bytes()).hexdigest()),
            ("DEST=/Library/NullMoth/ai", f"DEST={dest}"),
            ('chmod 755 /Library/NullMoth "$DEST"', 'chmod 755 "$DEST"'),
            ("/usr/sbin/kextstat", "kextstat"))
    for old, new in subs:
        arm(f"ai_install.sh holds the anchor the test rewrites: {old[:40]}", src.count(old) == 1)
        src = src.replace(old, new)
    (real / "ai_install.sh").write_text(src)
    env = dict(os.environ, CALLS=str(log))
    log.write_text("")
    rc, out = run(["/bin/bash", str(real / "ai_install.sh"), "--stage-only"], env)
    arm("ai_install.sh --stage-only as root stages the package and exits 0",
        rc == 0 and (dest / f"{NAME}.zip").read_bytes() == z.read_bytes() and (dest / "ai_install.sh").exists(), f"rc={rc} {out!r}")
    arm("ai_install.sh --stage-only never runs anything as the user", "sudo" not in log.read_text(), log.read_text())
    # Positive control: without --stage-only the same stand-ins do reach the per-user step, so the arm above can fail.
    log.write_text("")
    rc, out = run(["/bin/bash", str(real / "ai_install.sh")], env, limit=5)
    arm("control: without --stage-only the per-user step is reached (and here never returns)", rc is None and "sudo -u someone" in log.read_text(), f"rc={rc} {log.read_text()!r}")
sys.exit(1 if fails else 0)
