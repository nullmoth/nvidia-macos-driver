#!/usr/bin/env python3
"""install.sh / uninstall.sh never publish a kernel collection that silently drops another driver's kexts.

kmutil is replaced by a stand-in whose "collection" is a text file of bundle ids: built from a repository alone it leaves
out com.apple.* ids (what was measured on macOS 26.7.1 for the older-card kits' kexts) unless a kext is named with -p.
Arms: nothing lost -> one build; a kit kext lost -> second build names every kext and keeps it; still lost -> the
install stops; a non-Apple kext left out -> a note, the install goes on; the uninstaller's leftover check passes with
another NullMoth kext installed (it used to stop on any com.nullmoth name). Run: python3 tools/test_kc_keeps_kexts.py"""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INS = open(os.path.join(HERE, "package/install.sh")).read()
UNI = open(os.path.join(HERE, "package/uninstall.sh")).read()
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += 0 if ok else 1


def cut(src, start, end):
    assert src.count(start) == 1, start[:50]
    i = src.index(start)
    return src[i:src.index(end, i) + len(end)]


HELPER = cut(INS, "kexts_lost() {", "\n}\n")
BLOCK = cut(INS, 'NEWKC="$KC.nullmoth-install-new"; rm -f "$NEWKC"\nkmutil create', 'mv -f "$NEWKC" "$KC" || die "cannot publish the new kernel collection (restore from $BK)"\n')
FAKE = r'''#!/bin/bash
# stand-in kmutil: "create ... --repository DIR [-p KEXT]... -A OUT" and "inspect ... -A FILE"
cmd=$1; shift; repo=""; out=""; named=" "
while [ $# -gt 0 ]; do case "$1" in --repository) repo=$2; shift;; -A) out=$2; shift;; -p) named="$named$2 "; shift;; esac; shift; done
if [ "$cmd" = inspect ]; then cat "$out"; exit $?; fi
echo create >> "$FAKELOG"
: > "$out"
for x in "$repo"/*.kext; do id=$(cat "$x/Contents/id")
  case "$id" in com.apple.*) case "$named" in *" $x "*) [ "${FAKE_NEVER:-}" = "$id" ] || echo "$id" >> "$out";; esac;;
    *) [ "${FAKE_SKIP:-}" = "$id" ] || echo "$id" >> "$out";; esac
done
exit 0
'''


def world(t, kexts, old):
    ext = os.path.join(t, "EXT")
    for name, bid in kexts:
        os.makedirs(os.path.join(ext, name + ".kext/Contents"))
        open(os.path.join(ext, name + ".kext/Contents/id"), "w").write(bid)
        open(os.path.join(ext, name + ".kext/Contents/Info.plist"), "w").write("")
    os.makedirs(os.path.join(t, "bin"))
    open(os.path.join(t, "bin/kmutil"), "w").write(FAKE)
    os.chmod(os.path.join(t, "bin/kmutil"), 0o755)
    open(os.path.join(t, "aux.kc"), "w").write("".join(i + "\n" for i in old))
    return ext


def run_install(kexts, old, env=None):
    with tempfile.TemporaryDirectory() as t:
        ext = world(t, kexts, old)
        script = (f'set -u\nEXT="{ext}"; KC="{t}/aux.kc"; T="{t}"; BK="{t}/bk"; KB=b; KS=s; KEXTS="NVRM NVAccel"; INSTALLING=0\n'
                  'die() { echo "DIE: $*"; exit 7; }\nok() { echo "OK $*"; }\nprimary_bundle_id() { echo "com.nullmoth.$1"; }\n'
                  # PlistBuddy stand-in: the id file
                  'mkdir -p "$T/pb"; printf \'#!/bin/bash\\ncat "$(dirname "$3")/id"\\n\' > "$T/pb/PlistBuddy"; chmod 755 "$T/pb/PlistBuddy"\n'
                  + HELPER.replace("/usr/libexec/PlistBuddy", '"$T/pb/PlistBuddy"') + BLOCK.replace("/usr/libexec/PlistBuddy", '"$T/pb/PlistBuddy"')
                  + '\necho "PUBLISHED $(tr "\\n" " " < "$KC")"\n')
        e = dict(os.environ, PATH=t + "/bin:" + os.environ["PATH"], FAKELOG=t + "/log", **(env or {}))
        r = subprocess.run(["/bin/bash", "-c", script], capture_output=True, text=True, env=e)
        builds = open(t + "/log").read().count("create") if os.path.exists(t + "/log") else 0
        return r.returncode, r.stdout + r.stderr, builds


OURS = [("NVRM", "com.nullmoth.NVRM"), ("NVAccel", "com.nullmoth.NVAccel")]
rc, out, n = run_install(OURS + [("Other", "org.example.Other")], ["com.nullmoth.NVRM", "org.example.Other"])
arm("nothing lost: one build, published", rc == 0 and n == 1 and "org.example.Other" in out.split("PUBLISHED")[-1], out)
KIT = OURS + [("GeForce", "com.apple.GeForce")]
rc, out, n = run_install(KIT, ["com.nullmoth.NVRM", "com.apple.GeForce"])
arm("a kit's kext left out by the first build is kept by the second", rc == 0 and n == 2 and "com.apple.GeForce" in out.split("PUBLISHED")[-1], out)
rc, out, n = run_install(KIT, ["com.nullmoth.NVRM", "com.apple.GeForce"], {"FAKE_NEVER": "com.apple.GeForce"})
arm("a kit's kext that cannot be kept stops the install (nothing published)", rc == 7 and "PUBLISHED" not in out and "GeForce" in out, out)
rc, out, n = run_install(OURS + [("Other", "org.example.Other")], ["com.nullmoth.NVRM", "org.example.Other"], {"FAKE_SKIP": "org.example.Other"})
arm("a non-Apple kext macOS leaves out is a note, the install goes on", rc == 0 and "note: macOS left Other.kext" in out and "PUBLISHED" in out, out)
rc, out, n = run_install(KIT, ["com.nullmoth.NVRM"])
arm("negative: a kext the old collection did not hold is not asked for", rc == 0 and n == 1, out)
mut = BLOCK.replace('LOST=$(kexts_lost "$KC" "$INS")', 'LOST=""')
# the mutant drops the guard: the kit's kext is silently lost (what the arms above catch)
_B = BLOCK
BLOCK = mut
rc, out, n = run_install(KIT, ["com.nullmoth.NVRM", "com.apple.GeForce"])
BLOCK = _B
arm("mutant: without the guard the kit's kext is silently dropped", rc == 0 and "com.apple.GeForce" not in out.split("PUBLISHED")[-1], out)

# uninstall.sh: the leftover check names only what this removal takes out
OURS = cut(UNI, "ours_listed() {", "\n}\n")
def leftover(ids):
    script = ('KEXTS="NVRM NVAccel NVRMFB NVRMAGDC NVPrimarySelector NMXAudio NMIntelFB NMGopFB NMTrustList"\n'
              'die() { echo "DIE: $*"; exit 7; }\nINS="$1"\n' + OURS
              + 'l=$(ours_listed "$INS") && die "the removal collection still lists $l"\necho PASSED\n')
    r = subprocess.run(["/bin/bash", "-c", script, "x", "\n".join(ids)], capture_output=True, text=True)
    return r.returncode, r.stdout
arm("uninstall.sh uses ours_listed for the staged and the published collection, and no check for any com.nullmoth name",
    UNI.count('l=$(ours_listed "$INS") && die') == 1 and UNI.count('l=$(ours_listed "$FINAL_INS") && die') == 1
    and "grep -Eq 'com\\.nullmoth|" not in UNI)
rc, out = leftover(["com.nullmoth.NMSMN", "com.nullmoth.NVRMLegacy", "com.nullmoth.NMXGPU", "org.example.Other"])
arm("uninstall: other NullMoth kexts (Ryzen power, the kit bridge, the AMD/Intel driver) do not stop the removal", rc == 0 and "PASSED" in out, out)
for bad in ("com.nullmoth.NVRM", "com.nullmoth.NVRMFB", "org.hackintosh.experimental.NVPrimarySelector", "com.nullmoth.NMTrustList"):
    rc, out = leftover(["com.nullmoth.NMSMN", bad])
    arm(f"uninstall: {bad} still in the collection stops the removal", rc == 7 and bad in out, out)
arm("uninstall.sh takes the code-signing list out with the driver", " NMTrustList\"" in UNI.split("EXT=/Library/Extensions")[0])

# uninstall.sh: the removal collection keeps an older-card kit's kexts (Apple identifiers) the same way the installer does
UHELP = cut(UNI, "kexts_lost() {", "\n}\n") + cut(UNI, "others_lost() {", "\n}\n") + cut(UNI, "ours_listed() {", "\n}\n")
UBLOCK = cut(UNI, '  mkdir -p "$RB/repo" || die', '$(kexts_lost "$KC" "$INS")\nLOSTEOF\n')


def run_uninstall(kexts, old, env=None, block=UBLOCK):
    with tempfile.TemporaryDirectory() as t:
        ext = world(t, kexts, old)
        script = (f'set -u\nEXT="{ext}"; KC="{t}/aux.kc"; T="{t}"; KB=b; KS=s; KARG=(); KEXTS="NVRM NVAccel NMTrustList"\n'
                  'die() { echo "DIE: $*"; exit 7; }\n'
                  'mkdir -p "$T/pb"; printf \'#!/bin/bash\\ncat "$(dirname "$3")/id"\\n\' > "$T/pb/PlistBuddy"; chmod 755 "$T/pb/PlistBuddy"\n'
                  + UHELP.replace("/usr/libexec/PlistBuddy", '"$T/pb/PlistBuddy"') + 'RB=$(mktemp -d "$T/rb.XXXX")\n'
                  + block.replace("/usr/libexec/PlistBuddy", '"$T/pb/PlistBuddy"') + '\necho "STAGED $(tr "\\n" " " < "$NEWKC")"\n')
        e = dict(os.environ, PATH=t + "/bin:" + os.environ["PATH"], FAKELOG=t + "/log", **(env or {}))
        r = subprocess.run(["/bin/bash", "-c", script], capture_output=True, text=True, env=e)
        builds = open(t + "/log").read().count("create") if os.path.exists(t + "/log") else 0
        return r.returncode, r.stdout + r.stderr, builds


DRV = [("NVRM", "com.nullmoth.NVRM"), ("NVAccel", "com.nullmoth.NVAccel")]
KIT = DRV + [("GeForceKepler", "com.apple.GeForce"), ("Other", "org.example.Other")]
HELD = ["com.nullmoth.NVRM", "com.nullmoth.NVAccel", "com.apple.GeForce", "org.example.Other"]
rc, out, n = run_uninstall(DRV + [("Other", "org.example.Other")], ["com.nullmoth.NVRM", "com.nullmoth.NVAccel", "org.example.Other"])
arm("uninstall: nothing but the driver leaves the collection: one build", rc == 0 and n == 1 and "org.example.Other" in out.split("STAGED")[-1]
    and "com.nullmoth" not in out.split("STAGED")[-1], out)
rc, out, n = run_uninstall(KIT, HELD)
arm("uninstall: a kit's kext left out by the first build is kept by the second, and the removal goes on",
    rc == 0 and n == 2 and "com.apple.GeForce" in out.split("STAGED")[-1] and "com.nullmoth" not in out.split("STAGED")[-1], out)
rc, out, n = run_uninstall(KIT, HELD, {"FAKE_NEVER": "com.apple.GeForce"})
arm("uninstall: a kit's kext that cannot be kept stops the removal", rc == 7 and "STAGED" not in out and "GeForceKepler" in out, out)
i = UBLOCK.index("  # SECOND-BUILD-BEGIN"); j = UBLOCK.index("  # SECOND-BUILD-END")
rc, out, n = run_uninstall(KIT, HELD, block=UBLOCK[:i] + UBLOCK[j:])
arm("mutant: without the second build the removal stops on the kit's kext (what happened before)", rc == 7 and "GeForceKepler" in out, out)
sys.exit(1 if fails else 0)
