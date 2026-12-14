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

start = source.index("static bool nvmtl_dir_has_chromium_gl(const char *dir)")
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
    if (argc != 10) { fprintf(stderr, "want 9 paths\n"); return 2; }
    const char *chrome = argv[1], *electron = argv[2], *cef = argv[3], *flat = argv[4], *helper = argv[5],
               *named_only = argv[6], *other_fw = argv[7], *plain = argv[8], *old_chrome = argv[9];
    const char *on = "disableMetalOnNvidia";
    // Every layout that ships ANGLE is found, and the process name plays no part ("Notes" is not a browser's name).
    run("Notes", nullptr, nullptr, on, chrome);     // Chrome today: Versions/<version>/Libraries holds SwiftShader only
    run("Notes", nullptr, nullptr, on, old_chrome); // ...and with ANGLE as its own library
    run("Notes", nullptr, nullptr, on, electron);   // Electron Framework.framework/Versions/A/Libraries
    run("Notes", nullptr, nullptr, on, cef);        // Chromium Embedded Framework.framework/Libraries
    run("Notes", nullptr, nullptr, on, flat);       // Contents/Frameworks/libGLESv2.dylib
    run("Notes", nullptr, nullptr, on, helper);     // a helper bundle nested inside an app that ships ANGLE
    // A browser's name alone turns nothing on: this bundle is called Google Chrome and ships no ANGLE.
    run("Google Chrome", nullptr, nullptr, "", named_only);
    run("Discord Helper (Renderer)", nullptr, nullptr, "", named_only);
    // Frameworks without ANGLE, and a tool outside any app, stay off.
    run("Notes", nullptr, nullptr, "", other_fw);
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

def bundle(root, name, angle_at=None, extra=None, exe="Contents/MacOS/app"):
    """Make <root>/<name>.app with ANGLE's library at `angle_at` (a path inside the bundle) and return the path of
    its executable. `extra` is a folder to make without ANGLE in it."""
    app = root / f"{name}.app"
    (app / "Contents/MacOS").mkdir(parents=True)
    for rel in ([angle_at] if angle_at else []):
        f = app / rel
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_bytes(b"")
    if extra:
        (app / extra).mkdir(parents=True, exist_ok=True)
    return str(app / exe)


with tempfile.TemporaryDirectory() as tmp:
    exe = pathlib.Path(tmp) / "test_angle"
    subprocess.run(
        ["xcrun", "clang++", "-std=c++17", "-O0", "-x", "c++", "-o", str(exe), "-"],
        input=fixture.encode(), check=True,
    )
    t = pathlib.Path(tmp)
    fw = "Contents/Frameworks"
    paths = [
        bundle(t, "Chrome", f"{fw}/Google Chrome Framework.framework/Versions/158.0.8127.108/Libraries/libvk_swiftshader.dylib"),
        bundle(t, "Electron", f"{fw}/Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib"),
        bundle(t, "Cef", f"{fw}/Chromium Embedded Framework.framework/Libraries/libGLESv2.dylib"),
        bundle(t, "Flat", f"{fw}/libGLESv2.dylib"),
        bundle(t, "Nested", f"{fw}/Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib",
               exe=f"{fw}/Nested Helper (GPU).app/Contents/MacOS/Nested Helper (GPU)"),
        bundle(t, "Google Chrome"),
        bundle(t, "Other", extra=f"{fw}/Sparkle.framework/Versions/B/Libraries"),
        str(t / "plain/bin/tool"),
        bundle(t, "OldChrome", f"{fw}/Google Chrome Framework.framework/Versions/120.0.6099.71/Libraries/libGLESv2.dylib"),
    ]
    result = subprocess.run([str(exe), *paths], capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "ok", result.stdout

print("ok: any app that ships ANGLE is found by its bundle (six layouts), a browser name alone is not, loaded ANGLE libraries, NVMTL_ANGLE_METAL overrides")
