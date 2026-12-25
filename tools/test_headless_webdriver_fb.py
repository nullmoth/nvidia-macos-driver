#!/usr/bin/env python3
"""Which framebuffer NVAccel's headless check takes for the desktop when NVIDIA's web driver (Maxwell, Pascal) is loaded.
The web driver publishes an NVDA framebuffer for every output, connected or not. On a laptop whose panel is on the Intel
GPU the check must look past them; a card whose own NVDA framebuffer shows the desktop must still count as the owner.
The functions are taken out of nvrm-accel.cpp and run on the host against a small stand-in for the I/O registry.
Run: python3 tools/test_headless_webdriver_fb.py [repo root]"""
import pathlib, subprocess, sys, tempfile

sys.dont_write_bytecode = True
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / "kexts/NVRM/accel/nvrm-accel.cpp").read_text()


def func(sig):
    i = src.index(sig)
    return src[i:src.index("\n    }\n", i) + 7]


BODY = "".join(func(s) for s in ("    static bool gpuHasMetalAccelerator(", "    static bool framebufferHasDisplay(",
                                 "    static void headlessDisplayOwner("))
SKIP = 'if (s->metaCast("NVDA") && !framebufferHasDisplay(s))'
HOST = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
struct OSObject { virtual ~OSObject() {} void release() {} };
struct OSData : OSObject { std::vector<uint8_t> b; unsigned getLength() { return (unsigned)b.size(); }
                           const void *getBytesNoCopy() { return b.data(); } };
struct MetaClass { std::string n; const char *getClassName() const { return n.c_str(); } };
struct OSIterator : OSObject { std::vector<OSObject *> v; size_t i = 0;
                               OSObject *getNextObject() { return i < v.size() ? v[i++] : nullptr; } };
static int gIOServicePlane, gNmHybrid = 0;
struct IORegistryEntry : OSObject {
    MetaClass m; std::vector<std::string> supers; IORegistryEntry *parent = nullptr;
    std::vector<IORegistryEntry *> kids; std::map<std::string, OSObject *> props;
    const MetaClass *getMetaClass() const { return &m; }
    const void *metaCast(const char *c) const { if (m.n == c) return this; for (auto &s : supers) if (s == c) return this; return nullptr; }
    OSObject *getProperty(const char *k) { auto f = props.find(k); return f == props.end() ? nullptr : f->second; }
    OSIterator *getChildIterator(int) { auto *it = new OSIterator; for (auto *k : kids) it->v.push_back(k); return it; }
    IORegistryEntry *getParentEntry(int) { return parent; }
};
struct IOService : IORegistryEntry { IOService *getProvider() { return static_cast<IOService *>(parent); } };
#define OSDynamicCast(T, o) dynamic_cast<T *>(o)
static std::vector<IOService *> gFBs;
static int serviceMatching(const char *) { return 0; }
static OSIterator *getMatchingServices(int) { auto *it = new OSIterator; for (auto *f : gFBs) it->v.push_back(f); return it; }
struct A {
''' + "@BODY@" + r'''
};
static IOService *node(const char *cls, IOService *parent, std::vector<std::string> supers = {}) {
    auto *s = new IOService; s->m.n = cls; s->supers = supers; s->parent = parent; if (parent) parent->kids.push_back(s); return s; }
static IOService *pci(uint16_t ven) { auto *p = node("IOPCIDevice", nullptr); auto *d = new OSData;
    d->b = { (uint8_t)ven, (uint8_t)(ven >> 8), 0, 0 }; p->props["vendor-id"] = d; return p; }
static void nvda(IOService *gpu, int n, int shown) { for (int i = 0; i < n; i++) {
    auto *f = node("NVDA", node("IONDRVDevice", gpu), { "IONDRVFramebuffer", "IOFramebuffer" });
    if (i == shown) node("IODisplayConnect", f); gFBs.push_back(f); } }
static void intel(IOService *gpu, bool metal) { auto *c = node("AppleIntelFramebufferController", gpu);
    auto *f = node("AppleIntelFramebuffer", c, { "IOFramebuffer" }); node("IODisplayConnect", f); gFBs.push_back(f);
    if (metal) node("IntelAccelerator", gpu)->props["MetalPluginName"] = new OSData; }
static int fails = 0;
static void expect(const char *what, bool want, const char *ownerHas) {
    char owner[64] = "none found"; bool other = false; A::headlessDisplayOwner(owner, sizeof owner, &other);
    bool ok = other == want && strstr(owner, ownerHas); fails += !ok;
    printf("%s %s (owner \"%s\", other %d)\n", ok ? "ok  " : "FAIL", what, owner, other); gFBs.clear(); }
int main() {
    { auto *nv = pci(0x10de), *ig = pci(0x8086); nvda(nv, 4, -1); intel(ig, true);
      expect("laptop: empty NVDA framebuffers first, the Intel GPU owns the desktop", true, "AppleIntelFramebuffer"); }
    { auto *nv = pci(0x10de), *ig = pci(0x8086); intel(ig, true); nvda(nv, 4, -1);
      expect("laptop: Intel framebuffer first", true, "AppleIntelFramebuffer"); }
    { auto *ig = pci(0x8086); intel(ig, true); expect("laptop: a card that publishes no framebuffer at all", true, "AppleIntelFramebuffer"); }
    { auto *nv = pci(0x10de); nvda(nv, 4, 1); expect("desktop: the display on the card's own NVDA framebuffer", false, "NVDA"); }
    { auto *nv = pci(0x10de), *ig = pci(0x8086); nvda(nv, 4, 1); intel(ig, true);
      expect("a display on the card wins over an Intel GPU listed after it", false, "NVDA"); }
    { auto *nv = pci(0x10de); nvda(nv, 4, -1); expect("only GPU, no display attached yet: still withheld", false, "with no display"); }
    { auto *nv = pci(0x10de), *ig = pci(0x8086); nvda(nv, 4, -1); intel(ig, false);
      expect("an Intel GPU without Metal never takes the desktop", false, "without a Metal accelerator"); }
    return fails != 0;
}
'''


def run(body):
    with tempfile.TemporaryDirectory() as t:
        c = pathlib.Path(t) / "t.cpp"
        c.write_text(HOST.replace("@BODY@", body))
        b = subprocess.run(["xcrun", "clang++", "-std=c++17", "-Wall", "-Werror", str(c), "-o", t + "/t"], capture_output=True, text=True)
        if b.returncode:
            print(b.stderr[-3000:])
            return None, ""
        r = subprocess.run([t + "/t"], capture_output=True, text=True, timeout=20)
        return r.returncode, r.stdout


rc, out = run(BODY)
print(out, end="")
ok = rc == 0
once = BODY.count(SKIP) == 1
rc2, out2 = run(BODY.replace(SKIP, "if (false)"))
caught = once and rc2 == 1 and "FAIL laptop: empty NVDA" in out2
print(("ok   " if caught else "FAIL ") + "negative control: without the skip the laptop case fails")
sys.exit(0 if ok and caught else 1)
