#!/usr/bin/env python3
"""The ANGLE Metal rule is on in any Chromium-based app or app that ships ANGLE, whatever it is called, and off elsewhere.

The rule is lifted into a fixture with stubs and run against app bundles made in a temp folder, one per layout real
apps use, so the matching and the NVMTL_ANGLE_METAL overrides are checked without a GPU or a browser.
"""
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
source = (ROOT / "plugin/NVMTLDevice.m").read_text()

start = source.index("static bool nvmtl_dir_has_name_ending(const char *dir, const char *ending)")
end = source.index("// Another GPU that offers Metal", start)   # the ANGLE rule ends where the hybrid GPU choice begins
region = source[start:end].replace("__attribute__((constructor)) ", "")

fixture = r"""
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>

#define LOG_NOTICE 5
// the app path the bundle check reads; "" = a process outside any .app
static const char *g_path = "";
int proc_pidpath(int, void *buf, unsigned size) {
    if (!g_path[0]) return 0;
    strncpy((char *)buf, g_path, size - 1); ((char *)buf)[size - 1] = 0;
    return (int)strlen((char *)buf);
}
static const char *g_name = "";
static const char *g_opt = nullptr;
static char g_angle[1024] = {0};
static int g_logs = 0;

const char *getprogname(void) { return g_name; }
char *getenv(const char *k) {
    if (!strcmp(k, "NVMTL_ANGLE_METAL")) return (char *)g_opt;
    if (!strcmp(k, "ANGLE_FEATURE_OVERRIDES_DISABLED")) return g_angle[0] ? g_angle : nullptr;
    return nullptr;
}
int setenv(const char *k, const char *v, int) {
    if (!strcmp(k, "ANGLE_FEATURE_OVERRIDES_DISABLED")) {
        strncpy(g_angle, v, sizeof g_angle - 1);
        g_angle[sizeof g_angle - 1] = 0;
    }
    return 0;
}
static void syslog(int, const char *, ...) { g_logs++; }
// the images dyld reports as loaded; empty = none of ANGLE's
static const char *g_images[4] = {nullptr};
uint32_t _dyld_image_count(void) { uint32_t n = 0; while (n < 4 && g_images[n]) n++; return n; }
const char *_dyld_get_image_name(uint32_t i) { return i < 4 ? g_images[i] : nullptr; }

""" + region + r"""

static void run(const char *name, const char *opt, const char *pre, const char *want, const char *path = "") {
    g_name = name;
    g_path = path;
    g_opt = opt;
    if (pre) {
        strncpy(g_angle, pre, sizeof g_angle - 1);
        g_angle[sizeof g_angle - 1] = 0;
    } else {
        g_angle[0] = 0;
    }
    g_logs = 0;
    nvmtl_angle_allow_nvidia();
    if (strcmp(g_angle, want) != 0) {
        fprintf(stderr, "%s opt=%s pre=%s -> '%s', want '%s'\n",
                name, opt ? opt : "-", pre ? pre : "-", g_angle, want);
        exit(1);
    }
}

int main(int argc, char **argv) {
    // argv: one executable path per bundle the Python side made, in the order below
    if (argc != 12) { fprintf(stderr, "want 11 paths\n"); return 2; }
    const char *chrome = argv[1], *opera = argv[2], *arc = argv[3], *electron = argv[4], *old_cef = argv[5],
               *flat = argv[6], *helper = argv[7], *named_only = argv[8], *other_fw = argv[9], *plain = argv[10],
               *plain_helper = argv[11];
    const char *on = "disableMetalOnNvidia";
    // Every layout real Chromium-based apps use is found, and the process name plays no part ("Notes" is no browser).
    run("Notes", nullptr, nullptr, on, chrome);     // GPU helper in <X> Framework/Versions/<version>/Helpers, no ANGLE file
    run("Notes", nullptr, nullptr, on, opera);      // the same with nothing at all in Libraries
    run("Notes", nullptr, nullptr, on, arc);        // GPU helper in a framework with another name, Versions/A/Helpers
    run("Notes", nullptr, nullptr, on, electron);   // GPU helper directly in Contents/Frameworks
    run("Notes", nullptr, nullptr, on, old_cef);    // no GPU helper, ANGLE in the framework's Libraries
    run("Notes", nullptr, nullptr, on, flat);       // an app that ships ANGLE itself: Contents/Frameworks/libGLESv2.dylib
    run("Notes", nullptr, nullptr, on, helper);     // run from the nested GPU helper's own executable
    // A browser's name alone turns nothing on: this bundle is called Google Chrome and ships no ANGLE.
    run("Google Chrome", nullptr, nullptr, "", named_only);
    run("Discord Helper (Renderer)", nullptr, nullptr, "", named_only);
    // Frameworks without ANGLE, an app whose only helper is not a GPU helper, and a tool outside any app stay off.
    run("Notes", nullptr, nullptr, "", other_fw);
    run("Notes", nullptr, nullptr, "", plain_helper);
    run("tool", nullptr, nullptr, "", plain);
    run("tool", nullptr, nullptr, "");
    // A process that already has ANGLE's libraries loaded is found whatever its bundle holds.
    g_images[0] = "/usr/lib/libSystem.B.dylib";
    run("tool", nullptr, nullptr, "", plain);
    g_images[1] = "/Applications/Some.app/Contents/Frameworks/Some Framework.framework/Libraries/libGLESv2.dylib";
    run("tool", nullptr, nullptr, on, plain);
    run("tool", "0", nullptr, "", plain);
    g_images[1] = nullptr;
    // The environment variable overrides both ways.
    run("tool", "1", nullptr, on, plain);
    run("Notes", "0", nullptr, "", chrome);
    // An existing ANGLE override is kept, without duplicating the rule.
    run("Notes", nullptr, "foo", "foo:disableMetalOnNvidia", chrome);
    run("Notes", nullptr, on, on, chrome);
    printf("ok\n");
    return 0;
}
"""

def bundle(root, name, files=(), folders=(), exe="Contents/MacOS/app"):
    """Make <root>/<name>.app holding the given empty files and folders (paths inside the bundle) and return the path
    of its executable."""
    app = root / f"{name}.app"
    (app / "Contents/MacOS").mkdir(parents=True)
    for rel in files:
        (app / rel).parent.mkdir(parents=True, exist_ok=True)
        (app / rel).write_bytes(b"")
    for rel in folders:
        (app / rel).mkdir(parents=True, exist_ok=True)
    return str(app / exe)


with tempfile.TemporaryDirectory() as tmp:
    exe = pathlib.Path(tmp) / "test_angle"
    subprocess.run(
        ["xcrun", "clang++", "-std=c++17", "-O0", "-x", "c++", "-o", str(exe), "-"],
        input=fixture.encode(), check=True,
    )
    t = pathlib.Path(tmp)
    fw = "Contents/Frameworks"
    chrome_fw = f"{fw}/Google Chrome Framework.framework/Versions/158.0.8127.108"
    paths = [
        bundle(t, "Chrome", files=[f"{chrome_fw}/Libraries/libvk_swiftshader.dylib"],
               folders=[f"{chrome_fw}/Helpers/Google Chrome Helper (GPU).app"]),
        bundle(t, "Opera", folders=[f"{fw}/Opera Framework.framework/Versions/142.0.6098.32/Helpers/Opera Helper (GPU).app"]),
        bundle(t, "Arc", folders=[f"{fw}/ArcCore.framework/Versions/A/Helpers/Browser Helper (GPU).app"]),
        bundle(t, "Electron", files=[f"{fw}/Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib"],
               folders=[f"{fw}/Electron Helper (GPU).app"]),
        bundle(t, "OldCef", files=[f"{fw}/Chromium Embedded Framework.framework/Libraries/libGLESv2.dylib"],
               folders=[f"{fw}/OldCef Helper.app"]),
        bundle(t, "Flat", files=[f"{fw}/libGLESv2.dylib"]),
        bundle(t, "Nested", folders=[f"{fw}/Nested Helper (GPU).app/Contents/MacOS"],
               exe=f"{fw}/Nested Helper (GPU).app/Contents/MacOS/Nested Helper (GPU)"),
        bundle(t, "Google Chrome"),
        bundle(t, "Other", folders=[f"{fw}/Sparkle.framework/Versions/B/Libraries", f"{fw}/Sparkle.framework/Versions/B/Helpers"]),
        str(t / "plain/bin/tool"),
        bundle(t, "PlainHelper", folders=[f"{fw}/PlainHelper Helper.app", f"{fw}/Updater.framework/Versions/A/Helpers/Updater.app"]),
    ]
    result = subprocess.run([str(exe), *paths], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "ok", result.stdout

print("ok: any app that ships ANGLE is found by its bundle (seven layouts), a browser name alone is not, loaded ANGLE libraries, NVMTL_ANGLE_METAL overrides")
