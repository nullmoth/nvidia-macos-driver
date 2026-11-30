/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>   // the decode service finds the GPU in the I/O registry (#175)
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#ifdef I
#undef I
#endif
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <notify.h>
#include <mach-o/dyld.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include <pthread.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <time.h>
#include "nvmtl_avail.h"
#include "nvmtl_sample_positions.h"
#include "nvmtl_log_failure.h"
#include "nvmtl_failed_air.h"
#include "nvmtl_env_knobs.h"
#include "nvmtl_shared_wc.h"
#include "nvmtl_app_profile.h"
#import "nvmtl_osver_install.h"
#include "nvmtl_os_major.h"
#include "nvmtl_claims.h"
#include "nvmtl_gpu_policy.h"
#include "nvmtl_card_select.h"
extern uint64_t nvmtl_card_registry_id;   // nvmtl_vk.c
// The application profile matched for this process (nvmtl_app_profile.h), or NULL. Set once by nvmtl_conf_settle
// (NVMTLObjects.m), which reads nvrm610.conf and applies the profile before any knob is read.
static const nvmtl_app_profile *g_app_profile;
static void nvmtl_conf_settle(void);
// Set by the last compute pipeline creation on this thread: 1 when the profile's kernel edit was applied to its module.
static __thread int g_app_edit_last;
// Marks a pipeline state whose module carried the kernel edit, so a variant later built for it can say what it did.
static char g_app_edit_ps_key;
#include <CommonCrypto/CommonDigest.h>
#include <sys/sysctl.h>
#import <libproc.h>
#import <mach-o/dyld.h>
#ifndef NVMTL_RELEASE
#define NVMTL_RELEASE 0
#endif
#if NVMTL_RELEASE
#include <fcntl.h>
static inline int nvmtl_rel_devpath(const char *p) {
    return p && (!strncmp(p, "/tmp/nvmtl-", 11) || !strncmp(p, "/private/tmp/nvmtl-", 19));
}
static inline int nvmtl_rel_access(const char *p, int m) { return nvmtl_rel_devpath(p) ? -1 : access(p, m); }
// Files a release plugin writes (a log a process opted into, a report) are created without following a link: the default
// log is a fixed name in a folder every user can write, where a link planted by someone else would send this process's
// writes into any file its user can write. Reads are unchanged.
static inline FILE *nvmtl_rel_fopen(const char *p, const char *m) {
    if (nvmtl_rel_devpath(p)) return NULL;
    if (m[0] != 'a' && m[0] != 'w') return fopen(p, m);
    const int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (m[0] == 'a' ? O_APPEND : O_TRUNC), 0644);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, m[0] == 'a' ? "a" : "w");
    if (!f) close(fd);
    return f;
}
// Function-like on purpose: an object-like `#define access` also renamed every Objective-C `-access` method in this
// one-TU plugin, so release builds answered -[MTLBinding access] with nothing (selector nvmtl_rel_access in the
// shipped binary). Apple's OpenCL then read every image as read-only and refused write-only images (-38).
#define access(p, m) nvmtl_rel_access(p, m)
#define fopen(p, m) nvmtl_rel_fopen(p, m)
#endif
int nvmtl_vk_init(void);
static uint32_t nvmtl_gl_uniform_index(id function);
static void nvmtl_gl_uniform_inherit(id function, id source);
void nvmtl_gl_caps_enable(void);
uint16_t nvmtl_vk_set_accelerator(mach_port_t accelerator);
uint16_t nvmtl_vk_vendor(void);
const char *nvmtl_vk_device_name(void);
void nvmtl_vk_counts(uint64_t *bm, uint64_t *bg, uint64_t *im, uint64_t *ig, size_t *bytes);
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned);
static void nvmtl_ic_flush_pressure(int critical);

static int nvmtl_sample_payload_abi(id value) {
    if (![value isKindOfClass:[NSDictionary class]]) return 0;
    const unsigned long long expected[] = {NVMTL_SAMPLE_POSITION_OFFSET, NVMTL_SAMPLE_POSITION_BYTES, NVMTL_MAX_SAMPLE_POSITIONS, sizeof(nvmtl_sample_position)};
    NSArray *keys = @[@"offset", @"size", @"positions", @"stride"];
    for (NSUInteger i = 0; i < keys.count; ++i) {
        id number = value[keys[i]];
        if (![number isKindOfClass:[NSNumber class]]) return 0;
        const char *type = [number objCType];
        if (!type || !type[0] || type[1] || !strchr("cCsSiIlLqQ", type[0])) return 0;
        if ([number longLongValue] < 0 || [number unsignedLongLongValue] != expected[i]) return 0;
    }
    return 1;
}

#define NVLOG_SITES    512
#define NVLOG_VERBATIM 8
#define NVLOG_EVERY    4096
static struct { const char *fmt; uint64_t n; int8_t rel_skip; } g_nvlog_sites[NVLOG_SITES];
static os_unfair_lock g_nvlog_lock = OS_UNFAIR_LOCK_INIT;
static int nvlog_dropped(const char *fmt, uint64_t *rep) {
    *rep = 0;
#if NVMTL_RELEASE
    const int rel_quiet = !nvmtl_process_env_on();
#else
    const int rel_quiet = 0;
#endif
    uint32_t h = (uint32_t)(((uintptr_t)fmt >> 4) * 2654435761u) & (NVLOG_SITES - 1u);
    os_unfair_lock_lock(&g_nvlog_lock);
    int idx = -1;
    for (uint32_t probe = 0; probe < NVLOG_SITES; probe++) {
        uint32_t s = (h + probe) & (NVLOG_SITES - 1u);
        if (g_nvlog_sites[s].fmt == fmt) { idx = (int)s; break; }
        if (!g_nvlog_sites[s].fmt) {
            g_nvlog_sites[s].fmt = fmt;
            g_nvlog_sites[s].rel_skip = (int8_t)((!strstr(fmt, "%s") && !strstr(fmt, "-> %") && !nvmtl_log_failure(fmt)) ? 1 : 0);
            idx = (int)s;
            break;
        }
    }
    if (idx < 0) { os_unfair_lock_unlock(&g_nvlog_lock); return 0; }
    if (rel_quiet && g_nvlog_sites[idx].rel_skip) { os_unfair_lock_unlock(&g_nvlog_lock); return 1; }
    uint64_t n = ++g_nvlog_sites[idx].n;
    os_unfair_lock_unlock(&g_nvlog_lock);
    if (n <= NVLOG_VERBATIM) return 0;
    if (n % NVLOG_EVERY == 0) { *rep = n; return 0; }
    return 1;
}
const char *nvmtl_log_path(void) {
#if NVMTL_RELEASE
    // A release plugin writes no log unless this process opted into its own knobs (NVMTL_PROCESS_ENV=1).
    if (!nvmtl_process_env_on()) return "/private/tmp/nvmtl-off.log";
#endif
    // A diagnostic probe needs its own file even when the system log is writable.
    // Otherwise the per-run fault watcher reads an empty file and misses GPU faults.
    const char *requested = getenv("NVMTL_LOG_PATH");
    if (requested && *requested) return requested;
    static char path[1024]; static int decided;
    if (!decided) {
        decided = 1;
        FILE *f = fopen("/tmp/nvmtl.log", "a");
        if (f) { fclose(f); snprintf(path, sizeof path, "/tmp/nvmtl.log"); }
        else { const char *t = getenv("TMPDIR"); snprintf(path, sizeof path, "%s/nvmtl.log", (t && *t) ? t : "/private/tmp"); }
    }
    return path;
}
static void nvlog_line(const char *t);
void nvlog(const char *fmt, ...) {
    uint64_t rep; if (nvlog_dropped(fmt, &rep)) return;
    char b[512]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    char t[640];
    if (rep) snprintf(t, sizeof t, "%s   [logged %llu times now]", b, (unsigned long long)rep);
    else     snprintf(t, sizeof t, "%s", b);
    nvlog_line(t);
}
// A periodic census line: the same format every window, so the repeat limiter above would drop it after a few windows
// (a run's gameplay windows were lost that way). It goes to the log every time; the caller keeps its own period.
void nvlog_every(const char *fmt, ...) {
    char t[640]; va_list a; va_start(a, fmt); vsnprintf(t, sizeof t, fmt, a); va_end(a);
    nvlog_line(t);
}
static void nvlog_line(const char *t) {
#if NVMTL_RELEASE
    if (nvmtl_log_failure(t)) syslog(LOG_ERR, "NullMoth: %s", t);
    if (!nvmtl_process_env_on()) return;   // the file below is written only for a process that opted in
#else
    syslog(LOG_NOTICE, "NVMTL: %s", t);
#endif
    FILE *f = fopen(nvmtl_log_path(), "a"); if (f) { fprintf(f, "pid %d NVMTL: %s\n", getpid(), t); fclose(f); }
}

#define NVMTL_OOM_STREAK      32
#define NVMTL_OOM_COOLDOWN_NS (250ull * 1000ull * 1000ull)
static _Atomic uint64_t g_oom_streak, g_oom_until;
static int nvmtl_alloc_blocked(void) {
    if (atomic_load(&g_oom_streak) < NVMTL_OOM_STREAK) return 0;
    if (clock_gettime_nsec_np(CLOCK_MONOTONIC) >= atomic_load(&g_oom_until)) {
        atomic_store(&g_oom_streak, NVMTL_OOM_STREAK - 1);
        return 0;
    }
    return 1;
}
static void nvmtl_alloc_ok(void) { atomic_store(&g_oom_streak, 0); }
static void nvmtl_alloc_failed(const char *what) {
    uint64_t n = atomic_fetch_add(&g_oom_streak, 1) + 1;
    atomic_store(&g_oom_until, clock_gettime_nsec_np(CLOCK_MONOTONIC) + NVMTL_OOM_COOLDOWN_NS);
    if (n < NVMTL_OOM_STREAK) return;
    uint64_t bm = 0, bg = 0, im = 0, ig = 0; size_t bytes = 0;
    nvmtl_vk_counts(&bm, &bg, &im, &ig, &bytes);
    uint64_t cb = 0, cs = 0, ca = 0; nvmtl_vk_cmd_counts(&cb, &cs, &ca);
    nvlog("ALLOCATION FAILING (%s) - throttling %llu ms. buffers made %llu freed %llu LIVE %llu | "
          "images made %llu freed %llu LIVE %llu | holding %llu MB of VkDeviceMemory | cmdbufs begun %llu submitted %llu abandoned %llu",
          what, (unsigned long long)(NVMTL_OOM_COOLDOWN_NS / 1000000ull),
          (unsigned long long)bm, (unsigned long long)bg, (unsigned long long)(bm - bg),
          (unsigned long long)im, (unsigned long long)ig, (unsigned long long)(im - ig),
          (unsigned long long)(bytes >> 20), (unsigned long long)cb, (unsigned long long)cs, (unsigned long long)ca);
}
@interface MTLIOAccelDevice : NSObject
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end
@protocol MTLDeviceSPI <NSObject> @end
@interface NVMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI>
@end
#import "NVMTLObjects.h"
#import "NVMTLLibraryLoad.h"
#include "nvmtl_obj_memo.h"
void nvmtl_vendor_compile_airs(NSDictionary<NSString *, NSString *> *airs,
                               NSDictionary<NSString *, NSString *> *stages);
void nvmtl_vendor_attach_sass(id device, id pipelineState, id function);
int  nvmtl_vendor_dispatch_sass(id pipelineState, nvk_cmdbuf *c,
                                const uint32_t threads[3], const uint32_t tg[3]);
id   nvmtl_vendor_apple_pipeline(id device, id function);
id   nvmtl_sass_kernel_for_function(id function);
id   nvmtl_sass_kernel_for_linked(id function, NSDictionary *mods, NSDictionary *fc);
BOOL nvmtl_sass_tables_wanted(void);
int  nvmtl_sass_dispatch(id encoder, MTLSize grid, MTLSize group, uint32_t kind, BOOL hasFallback);
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib(NSData *lib, NSDictionary **stages, NSDictionary **airs);
void nvmtl_vendor_compile_airs(NSDictionary<NSString *, NSString *> *airs,
                               NSDictionary<NSString *, NSString *> *stages);
#include <fcntl.h>
#include <sys/stat.h>
NSDictionary<NSString *, NSData *> *nvmtl_translate_metallib_k(NSData *lib, NSData *knownKey, NSDictionary **stages, NSDictionary **airs);
NSData *nvmtl_lib_sha256(NSData *lib);
NSData *nvmtl_libkey_for_file(NSString *path, NSData *lib, const struct stat *before);
int nvmtl_stat_same(const struct stat *a, const struct stat *b);
static char gNVMTLLibKeyAssoc, gNVMTLLibFileAssoc;
NSArray<NSString *> *nvmtl_externs_of_airs(NSDictionary<NSString *, NSString *> *airs);
void nvmtl_pretranslate_library(NVMTLLibrary *lib);
NSSet<NSString *> *nvmtl_mtlb_extern_names(NSData *raw);
@interface NSObject (NVMTLExternSPI)
- (id)newExternFunctionWithName:(NSString *)name;
- (id)nvmtlAppleTwinOf:(id)lib;
@end
static nvk_queue *nvmtl_device_queue(void) {
    static nvk_queue q; static int made = 0;
    if (!made) { if (nvmtl_vk_queue_create(&q)) { nvlog("device queue FAILED"); return NULL; } made = 1; }
    return &q;
}
static bool nvmtl_accel_armed(void)
{
    int v = 0; size_t n = sizeof v;
    if (sysctlbyname("debug.nvaccelfb", &v, &n, NULL, 0) != 0) return false;
    return v != 0;
}
#include <dlfcn.h>
#include <libgen.h>
// The video libraries tile and untile frames in the Blackwell (GB20x) layout. Earlier GPUs' NVDEC/NVENC use the classic
// one: on an RTX 3070 Laptop (issue #65, measured against Apple's software codecs) H.264 decode showed shifted macroblock
// rows and a green stripe, and both encoders produced torn pictures. The decoder's only difference is its untiling mode
// (1 = Blackwell, 0 = classic), so earlier GPUs load libnvdec_h264_t2d.dylib, the same library with mode 0 (51 dB on
// GA104). The encoders are not registered on them, so apps use Apple's encoder until they are fixed for those GPUs.
// Set from the I/O registry where no Metal device (and so no Vulkan device name) exists: -1 = unknown, use the name.
static int g_video_blackwell = -1;
// One string from the per-generation profile NVRM publishes on the GPU's PCI device ("nvrm-gpu-profile": chip,
// generation, engine classes, scan-out model, video layout). False when the driver is older than the profile or the key
// is missing; callers then keep their previous rule.
static bool nvmtl_gpu_profile_string(CFStringRef key, char *out, size_t n)
{
    bool ok = false;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(NVMTL_IO_MAIN_PORT, IOServiceMatching("IOPCIDevice"), &it) != KERN_SUCCESS) return false;
    for (io_object_t o; !ok && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFTypeRef d = IORegistryEntryCreateCFProperty(o, CFSTR("nvrm-gpu-profile"), kCFAllocatorDefault, 0);
        if (!d) continue;
        if (CFGetTypeID(d) == CFDictionaryGetTypeID()) {
            CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, key);
            if (v && CFGetTypeID(v) == CFStringGetTypeID()) ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)n, kCFStringEncodingUTF8);
        }
        CFRelease(d);
    }
    IOObjectRelease(it);
    return ok;
}
// True when the generation the driver published is this one, whatever family follows it. The TU11x cards publish
// "Turing GTX 16" where the TU10x ones publish plain "Turing", so an exact compare left every GTX 16 card without a
// hardware encoder. Both GTX 16 chips encode on the Turing libraries: measured on a GTX 1650 (TU117), H.264 and HEVC
// 5 of 5 frames with no errors, although its profile lists no encoder class (the library allocates the class itself).
static bool nvmtl_gen_is(const char *gen, const char *name)
{
    size_t n = strlen(name);
    return !strncmp(gen, name, n) && (gen[n] == '\0' || gen[n] == ' ');
}
static bool nvmtl_video_is_blackwell(void)
{
    if (g_video_blackwell >= 0) return g_video_blackwell == 1;
    char layout[32];
    if (nvmtl_gpu_profile_string(CFSTR("video-layout"), layout, sizeof layout)) {
        g_video_blackwell = !strcmp(layout, "blackwell");
        return g_video_blackwell == 1;
    }
    return strstr(nvmtl_vk_device_name(), "NVK GB") != NULL;
}
// The H.264 encoder library built for this card's generation, or NULL when we ship none for it (then the app keeps
// Apple's encoder, which is what every non-Blackwell card got before these libraries existed).
// The setup a card's NVENC expects differs per generation: Turing and Ampere write the same picture setup apart from
// the class byte, and Blackwell differs in the plane offsets, the input layout and the padding. Each library is
// checked byte-for-byte against NVIDIA's own output on that generation before it ships.
// The HEVC encoder library for this card's generation. Turing and Ampere write the same HEVC setup apart from the
// class byte, checked byte-for-byte against NVIDIA's own output on each; Blackwell differs in the layout as it does
// for H.264.
static const char *nvmtl_nvenc_hevc_library_for_this_gpu(void)
{
    char gen[32];
    if (!nvmtl_gpu_profile_string(CFSTR("generation"), gen, sizeof gen))
        return nvmtl_video_is_blackwell() ? "libnvenc_hevc.dylib" : NULL;
    if (nvmtl_gen_is(gen, "Blackwell")) return "libnvenc_hevc.dylib";
    if (nvmtl_gen_is(gen, "Ampere")) return "libnvenc_hevc_ga10x.dylib";
    if (nvmtl_gen_is(gen, "Turing")) return "libnvenc_hevc_tu10x.dylib";
    return NULL;
}
static const char *nvmtl_nvenc_library_for_this_gpu(void)
{
    char gen[32];
    if (!nvmtl_gpu_profile_string(CFSTR("generation"), gen, sizeof gen)) {
        // No profile: fall back to the name test, which only recognises Blackwell.
        return nvmtl_video_is_blackwell() ? "libnvenc_h264.dylib" : NULL;
    }
    if (nvmtl_gen_is(gen, "Blackwell")) return "libnvenc_h264.dylib";
    if (nvmtl_gen_is(gen, "Ampere")) return "libnvenc_h264_ga10x.dylib";
    if (nvmtl_gen_is(gen, "Turing")) return "libnvenc_h264_tu10x.dylib";
    return NULL;
}
static bool nvmtl_is_sandboxed(void)
{
    typedef int (*sandbox_check_fn)(pid_t, const char *, int, ...);
    static sandbox_check_fn sbc = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sbc = (sandbox_check_fn)dlsym(RTLD_DEFAULT, "sandbox_check");
    });
    return sbc ? (sbc(getpid(), NULL, 0) != 0) : false;
}
static bool nvmtl_is_decode_service(const char *me)
{
    return me && strncmp(me, "VTDecoderXPCService", 19) == 0;
}
// Apple's sandboxed apps (Safari's WebKit GPU process, QuickTime Player, Preview) hand decoding to VTDecoderXPCService,
// where the decoder is registered; inside them the in-process registration fails on the sandbox (#349). Chromium and
// Electron decode in their own GPU process and ask VideoToolbox for a hardware decoder there, so skipping it left
// Discord with no H.264 decoder at all and its videos stopped playing on 2.5.4. Only Apple's own processes delegate.
static bool nvmtl_decode_is_delegated(const char *me)
{
    if (!nvmtl_is_sandboxed() || nvmtl_is_decode_service(me)) return false;
    CFBundleRef main = CFBundleGetMainBundle();
    CFStringRef ident = main ? CFBundleGetIdentifier(main) : NULL;
    return ident && CFStringHasPrefix(ident, CFSTR("com.apple."));
}
// nitro-perf: Apple System Settings extensions and non-media system UI utilities never encode/decode video via
// VideoToolbox (which rejects registration inside them with -12908), yet synchronously dlopen'ing 5 codec dylibs +
// opening an RM handle on the main UI thread adds ~150-200 ms to every Settings pane launch.
// NVMTL_FORCE_CODECS=1 restores registration in those processes; media apps & VT XPC services are untouched.
static bool nvmtl_skip_codec_in_ui(const char *me)
{
    if (getenv("NVMTL_FORCE_CODECS")) return false;
    if (nvmtl_is_decode_service(me)) return false;
    if (me && strncmp(me, "VTEncoderXPCService", 19) == 0) return false;
    if (me && (!strcmp(me, "screencapture") || !strcmp(me, "screencaptureui"))) return true;
    CFBundleRef main = CFBundleGetMainBundle();
    CFStringRef ident = main ? CFBundleGetIdentifier(main) : NULL;
    char bid[256] = "";
    if (ident && CFStringGetCString(ident, bid, sizeof bid, kCFStringEncodingUTF8) && !strncmp(bid, "com.apple.", 10)) {
        const char *tail = bid + 10;
        if (strstr(tail, "Settings") || strstr(tail, "Preference") || !strcmp(tail, "systempreferences") ||
            strstr(tail, "Widget") || strstr(tail, "IntentsExtension") || strstr(tail, "ThumbnailExtension") ||
            strstr(tail, "iconservices") || strstr(tail, "QuickLook")) return true;
        static const char *const ui_ids[] = {
            "dock", "dock.extra", "dock.helper", "Spotlight", "SpotlightNetHelper",
            "Terminal", "ActivityMonitor", "finder", "WindowManager", "WallpaperAgent",
            "controlcenter", "notificationcenterui", "UserNotificationCenter",
            "loginwindow", "CursorUIViewService", "CoreServicesUIAgent",
            "ViewBridgeAuxiliary", "systemuiserver", "TextInputMenuAgent",
            "AccessibilityVisualsAgent", "UniversalAccessAuthWarn", "screencaptureui",
            "screencapture",
            "appkit.xpc.openAndSavePanelService", "OSDUIHelper", "talagent",
            "universalaccessd", "UserEventAgent", "sharingd", "studentd",
            "SecurityPrivacyExtension", "PowerPreferences", NULL
        };
        for (int i = 0; ui_ids[i]; i++) if (!strcmp(tail, ui_ids[i])) return true;
    }
    return false;
}
static void nvmtl_nvdec_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC")) { nvlog("nvdec: NVMTL_NO_NVDEC set - not registering in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (nvmtl_skip_codec_in_ui(me)) return;
        if (nvmtl_decode_is_delegated(me)) {
            nvlog("nvdec: %s is a sandboxed Apple process - not registering in-process H.264 decoder (delegates to VTDecoderXPCService)", me);
            return;
        }
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        if (!reg) { nvlog("nvdec: VideoToolbox is not loaded in %s - not registering", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvdec_register, &di) || !di.dli_fname) { nvlog("nvdec: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), nvmtl_video_is_blackwell() ? "libnvdec_h264.dylib" : "libnvdec_h264_t2d.dylib");
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvdec: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVDecH264_CreateInstance");
        if (!fac) { nvlog("nvdec: %s has no NVDecH264_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.avc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: H.264 decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// A client that asks for low-latency rate control (FFmpeg's low_delay, Sunshine) gets -12902 from an encoder that does not
// declare the key as a selection property. NVMTL_ENCODER_LLRC=1 declares it for the built-in encoders; it is off by
// default because those libraries are closed and what they do with the property when VideoToolbox sets it is unmeasured.
static NSDictionary *nvmtl_encoder_registration_info(NSString *ident, NSString *name)
{
    NSMutableDictionary *d = [@{ @"CMClassImplementationID": ident, @"CMClassImplementationName": name,
                                 @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES } mutableCopy];
    const char *on = getenv("NVMTL_ENCODER_LLRC");
    if (on && *on && *on != '0')
        d[@"SupportedSelectionProperties"] = @{ @"EnableLowLatencyRateControl": @[ @YES, @NO ] };
    return d;
}
static void nvmtl_nvenc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVENC")) { nvlog("nvenc: NVMTL_NO_NVENC set - not registering in %s", me); return; }
        const char *lib = nvmtl_nvenc_library_for_this_gpu();
        if (!lib) { nvlog("nvenc: no encoder library for %s - H.264 encode stays on Apple's encoder", nvmtl_vk_device_name()); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (nvmtl_skip_codec_in_ui(me)) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!reg) { nvlog("nvenc: VideoToolbox is not loaded in %s - not registering", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvenc_register, &di) || !di.dli_fname) { nvlog("nvenc: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), lib);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvenc: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVEncH264_CreateInstance");
        if (!fac) { nvlog("nvenc: %s has no NVEncH264_CreateInstance", path); return; }
        NSDictionary *info = nvmtl_encoder_registration_info(@"com.nvmtl.videoencoder.avc.nvenc", @"NVIDIA NVENC H.264");
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: H.264 encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// libnvencvt (vendor/nvenc) registers H.264, HEVC and AV1 encoders and the decoders for H.264, HEVC, VP9, AV1 and MPEG
// beside ours and lets VTRating decide which one an app gets. It is the only hardware encoder on Ada, which
// nvmtl_nvenc_register above turns away, and the only VP9 and AV1 decoder on Ada and consumer Ampere. It reports H.264
// encoding at about 5 ms where the library we ship takes about 12.
// NVMTL_NVENCVT, from nvrm610.conf or the environment: unset = automatic on Ada and Ampere, 0 = never, 1 = every
// process and any card the library accepts (GTX 16 included), a list of process names = only those.
// This loads code into every app that encodes, so the library and the directory holding it must be
// ours and nobody else's. The firmware taught this: it used to sit in /Users/Shared, which is mode
// 1777, and the only permission step was a chmod that adds read bits and never takes write away, so
// a directory left there by any user was adopted as-is. A path anyone can write is not a path you can
// trust. lstat, not stat: a symlink must not be followed into something else.
static bool nvmtl_loadable_root_only(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) return false;
    char dir[1024]; strlcpy(dir, path, sizeof dir);
    char *d = dirname(dir);
    struct stat ds;                                  // a writable directory lets the file be swapped
    if (!d || lstat(d, &ds) != 0 || !S_ISDIR(ds.st_mode)) return false;
    return ds.st_uid == 0 && !(ds.st_mode & (S_IWGRP | S_IWOTH));
}
// Whether libnvencvt registers in the process `me` on a card of generation `gen` (the profile's string, NULL when the
// driver publishes none) under the selector `sel`. Automatic is limited to the generations the library was measured on.
static bool nvmtl_nvencvt_selected(const char *sel, const char *me, const char *gen)
{
    if (sel && !strcmp(sel, "0")) return false;
    if (!sel || !*sel) return gen && (nvmtl_gen_is(gen, "Ada") || nvmtl_gen_is(gen, "Ampere"));
    if (!strcmp(sel, "1")) return true;
    char list[512]; strlcpy(list, sel, sizeof list);   // a process list, so one app can be moved over at a time
    for (char *t = strtok(list, ", :"); t; t = strtok(NULL, ", :")) if (!strcmp(t, me)) return true;
    return false;
}
// decodersOnly is the decode service (VTDecoderXPCService): it decodes for the sandboxed Apple clients and never encodes.
/* Hardware AV1 and VP9 decoding on AMD and Intel GPUs through Vulkan video decode (RADV, ANV): libnmxvt.dylib registers VideoToolbox
   decoders. Off unless NMXVT=1 in the environment or nmxvt=1 on the boot line, only for the AMD/Intel vendor, never in WindowServer,
   and only a root-owned library inside a root-owned directory is loaded. */
static void nvmtl_nmxvt_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("NMXVT");
        int on = (e && !strcmp(e, "1")) ? 1 : 0;
        char bootargs[1024] = {0}; size_t n = sizeof bootargs - 1;
        if (!on && sysctlbyname("kern.bootargs", bootargs, &n, NULL, 0) == 0) {
            for (char *t = strtok(bootargs, " "); t; t = strtok(NULL, " ")) if (!strcmp(t, "nmxvt=1")) on = 1;
        }
        if (!on) return;
        if (!strcmp(getprogname(), "WindowServer")) return;
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nmxvt_register, &di) || !di.dli_fname) { nvlog("nmxvt: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnmxvt.dylib", dirname(dir));
        if (!nvmtl_loadable_root_only(path))   /* not beside the plugin: where the AMD/Intel package puts it */
            snprintf(path, sizeof path, "/Library/NullMoth/gpu-userland/video/libnmxvt.dylib");
        if (!nvmtl_loadable_root_only(path)) { nvlog("nmxvt: %s is absent, or is not a root-owned file inside a root-owned directory - REFUSED", path); return; }
        setenv("NMXVT", "1", 1);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nmxvt: dlopen %s FAILED: %s", path, dlerror()); return; }
        typedef int32_t (*RegFn)(int);
        RegFn r = (RegFn)dlsym(h, "NMXVT_Register");
        if (!r) { nvlog("nmxvt: %s has no NMXVT_Register", path); return; }
        int32_t st = r(1100);
        nvlog("nmxvt: AV1 and VP9 decoders %s in %s (%d)", st ? "NOT registered" : "REGISTERED", getprogname(), (int)st);
    });
}
static void nvmtl_nvencvt_register(bool decodersOnly)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        char gen[32] = "";
        bool haveGen = nvmtl_gpu_profile_string(CFSTR("generation"), gen, sizeof gen);
        if (!nvmtl_nvencvt_selected(getenv("NVMTL_NVENCVT"), me, haveGen ? gen : NULL)) return;
        if (!strcmp(me, "WindowServer")) return;     // the codec registrars all stay out of it
        if (nvmtl_skip_codec_in_ui(me)) return;
        bool decOnly = decodersOnly;
        if (!decOnly && getenv("NVMTL_NO_NVENC")) {
            decOnly = true;
            nvlog("nvencvt: NVMTL_NO_NVENC set - registering decoders only in %s (keeping HW decode)", me);
        }
        if (decOnly && getenv("NVMTL_NO_NVDEC")) {
            nvlog("nvencvt: NVMTL_NO_NVDEC set - not registering decoders in %s", me);
            return;
        }
        if (decOnly && nvmtl_decode_is_delegated(me)) {
            nvlog("nvencvt: %s is a sandboxed Apple process - not registering in-process decoders (delegates to VTDecoderXPCService)", me);
            return;
        }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvencvt_register, &di) || !di.dli_fname) { nvlog("nvencvt: dladdr failed - not registering"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnvencvt.dylib", dirname(dir));
        if (!nvmtl_loadable_root_only(path)) {
            nvlog("nvencvt: %s is absent, or is not a root-owned file inside a root-owned directory - REFUSED", path);
            return;
        }
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvencvt: dlopen %s FAILED: %s", path, dlerror()); return; }
        typedef int32_t (*RegFn)(int);
        const char *entry = decOnly ? "NVEncVT_RegisterDecoders" : "NVEncVT_Register";
        RegFn r = (RegFn)dlsym(h, entry);
        if (!r) { nvlog("nvencvt: %s has no %s", path, entry); return; }
        int rating = 1100;                           // above our own 1000, so the opt-in one wins where it is asked for
        const char *rv = getenv("NVMTL_NVENCVT_RATING");
        if (rv) { int v = atoi(rv); if (v > 0) rating = v; }
        int32_t st = r(rating);
        nvlog("nvencvt: %s %s in %s (%s -> %d, rating %d, %s)", decOnly ? "decoders" : "codecs",
              st ? "NOT registered" : "REGISTERED", me, entry, (int)st, rating, path);
    });
}
static void nvmtl_nvdec_hevc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC_HEVC")) { nvlog("nvdec: NVMTL_NO_NVDEC_HEVC set - not registering HEVC in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (nvmtl_skip_codec_in_ui(me)) return;
        if (nvmtl_decode_is_delegated(me)) {
            nvlog("nvdec: %s is a sandboxed Apple process - not registering in-process HEVC decoder (delegates to VTDecoderXPCService)", me);
            return;
        }
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        if (!reg) { nvlog("nvdec: VideoToolbox is not loaded in %s - not registering HEVC", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvdec_hevc_register, &di) || !di.dli_fname) { nvlog("nvdec: dladdr failed - not registering HEVC"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/libnvdec_hevc.dylib", dirname(dir));
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvdec: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVDecHEVC_CreateInstance");
        if (!fac) { nvlog("nvdec: %s has no NVDecHEVC_CreateInstance", path); return; }
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.hevc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: HEVC decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// GH #175: with Chrome's GPU sandbox on, decoding runs in VTDecoderXPCService. Metal maps this bundle there (the
// process holds the bundle's mappings but never creates a Metal device), but the decoders were registered only when a Metal
// device came up, so that process never had them and H.264 fell to AppleH264SW. The decoder libraries open NVRM
// themselves (IOKit; nothing from the Vulkan device), as NVIDIA's own decoder is a per-process capability needing no
// render device. So in that one process register them at load, telling Blackwell apart by the GPU's PCI device id
// instead of the Vulkan device name.
static void nvmtl_nvdec_hevc_register(void);
__attribute__((constructor)) static void nvmtl_nvdec_in_decode_service(void)
{
    const char *me = getprogname();
    if (!nvmtl_is_decode_service(me)) return;
    nvmtl_conf_settle();   // nvrm610.conf's NVMTL_NO_NVDEC and NVMTL_NVENCVT apply here as in every other process
    if (getenv("NVMTL_NO_NVDEC")) return;
    // Register libnvencvt synchronously first so VTDecoderXPCService never races ahead onto Apple's software VCPHEVC
    // decoder on the very first HEIC tile / video XPC request (libnvencvt links only Apple frameworks + IOKit).
    // NVMTL_SYNC_VTDEC_OFF=1 restores the old async-only registration order.
    if (!getenv("NVMTL_SYNC_VTDEC_OFF")) nvmtl_nvencvt_register(true);
    // Off the loader's thread for the remaining legacy decoder libraries.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint32_t dev = 0;
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(NVMTL_IO_MAIN_PORT, IOServiceMatching("IOPCIDevice"), &it) == KERN_SUCCESS) {
            for (io_object_t o; !dev && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
                CFDataRef v = IORegistryEntryCreateCFProperty(o, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
                CFDataRef c = IORegistryEntryCreateCFProperty(o, CFSTR("class-code"), kCFAllocatorDefault, 0);
                CFDataRef d = IORegistryEntryCreateCFProperty(o, CFSTR("device-id"), kCFAllocatorDefault, 0);
                uint32_t vv = 0, cc = 0, dd = 0;
                if (v && CFDataGetLength(v) >= 4) CFDataGetBytes(v, CFRangeMake(0, 4), (UInt8 *)&vv);
                if (c && CFDataGetLength(c) >= 4) CFDataGetBytes(c, CFRangeMake(0, 4), (UInt8 *)&cc);
                if (d && CFDataGetLength(d) >= 4) CFDataGetBytes(d, CFRangeMake(0, 4), (UInt8 *)&dd);
                if ((vv & 0xffff) == 0x10de && (cc >> 16) == 0x03) dev = dd & 0xffff;
                if (v) CFRelease(v); if (c) CFRelease(c); if (d) CFRelease(d);
            }
            IOObjectRelease(it);
        }
        if (!dev) { nvlog("nvdec: no NVIDIA GPU in the I/O registry - not registering in %s", me); return; }
        char layout[32];
        if (nvmtl_gpu_profile_string(CFSTR("video-layout"), layout, sizeof layout)) g_video_blackwell = !strcmp(layout, "blackwell");
        else g_video_blackwell = dev >= 0x2b00 && dev < 0x3000;   // no profile (older NVRM): the GB20x device-id block
        nvlog("nvdec: decode service, GPU 10de:%04x (%s): registering the decoders at load", dev,
              g_video_blackwell ? "Blackwell" : "before Blackwell");
        nvmtl_nvdec_register();
        nvmtl_nvdec_hevc_register();
        // Safari's GPU process, QuickTime and FaceTime decode here. Our own H.264 decoder hands out buffers with fixed
        // attributes, and in these clients the picture comes out green; libnvencvt reads the client's attributes. It is
        // rated above ours, so where it applies it is the one chosen.
        nvmtl_nvencvt_register(true);
    });
}
static void nvmtl_nvenc_hevc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVENC_HEVC")) { nvlog("nvenc: NVMTL_NO_NVENC_HEVC set - not registering HEVC in %s", me); return; }
        const char *lib = nvmtl_nvenc_hevc_library_for_this_gpu();
        if (!lib) { nvlog("nvenc: no HEVC encoder library for %s - HEVC encode stays on Apple's encoder", nvmtl_vk_device_name()); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (nvmtl_skip_codec_in_ui(me)) return;
        typedef int32_t (*RegFn)(uint32_t, CFDictionaryRef, void *);
        RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!reg) { nvlog("nvenc: VideoToolbox is not loaded in %s - not registering HEVC", me); return; }
        Dl_info di;
        if (!dladdr((const void *)nvmtl_nvenc_hevc_register, &di) || !di.dli_fname) { nvlog("nvenc: dladdr failed - not registering HEVC"); return; }
        char dir[1024], path[1200];
        strlcpy(dir, di.dli_fname, sizeof dir);
        snprintf(path, sizeof path, "%s/%s", dirname(dir), lib);
        void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (!h) { nvlog("nvenc: dlopen %s FAILED: %s", path, dlerror()); return; }
        void *fac = dlsym(h, "NVEncHEVC_CreateInstance");
        if (!fac) { nvlog("nvenc: %s has no NVEncHEVC_CreateInstance", path); return; }
        NSDictionary *info = nvmtl_encoder_registration_info(@"com.nvmtl.videoencoder.hevc.nvenc", @"NVIDIA NVENC HEVC");
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: HEVC encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// ANGLE refuses Metal on NVIDIA (disableMetalOnNvidia), and Chromium on macOS has no other GL backend, so without this
// the GPU process exits at start-up and the app draws everything on the CPU. Chrome, Chromium, Brave, Edge and Discord
// get it by default, and so do Electron apps (matched by name or by the Electron framework in the bundle): without it their GPU
// process draws through ANGLE's OpenGL path and Apple's OpenGL layer, which keeps the GPU process main thread busy.
// NVMTL_ANGLE_METAL=0 turns the rule off in every process. An existing
// ANGLE override is kept; no sandbox setting is changed.
// Matched three ways: by process name, by the frameworks in the app bundle, and by ANGLE's own libraries
// (libGLESv2.dylib, libEGL.dylib) already loaded in the process. The loaded-library check covers Chromium-based apps
// whose names and bundles the first two miss (Vivaldi, Opera, Arc and other CEF hosts). It is an addition, not a
// replacement: a process that creates its Metal device before ANGLE is loaded is still matched by the first two.
static bool nvmtl_angle_chrome_family(void)
{
    const char *me = getprogname();
    if (!me) return false;

    // 1. By process name. "Helper" and "Edge" alone also match unrelated apps (every app's own helper tools,
    // "EdgeView"), so Edge is matched by its full name and helpers through the framework check below.
    if (strstr(me, "Chrome") != NULL ||
        strstr(me, "Chromium") != NULL ||
        strstr(me, "Electron") != NULL ||
        strstr(me, "Brave") != NULL ||
        strncmp(me, "Microsoft Edge", 14) == 0 ||
        strstr(me, "Discord") != NULL) {
        return true;
    }

    // 2. By the frameworks the app bundle ships.
    char path[PATH_MAX];
    if (proc_pidpath(getpid(), path, sizeof(path)) > 0) {
        char app_path[PATH_MAX];
        strlcpy(app_path, path, sizeof(app_path));

        char *p = strstr(app_path, ".app");
        if (p != NULL) {
            *(p + 4) = '\0'; // Truncate to the root directory of .app

            char check_buf[PATH_MAX];

            snprintf(check_buf, sizeof(check_buf), "%s/Contents/Frameworks/libEGL.dylib", app_path);
            if (access(check_buf, F_OK) == 0) return true;

            snprintf(check_buf, sizeof(check_buf), "%s/Contents/Frameworks/Chromium Embedded Framework.framework", app_path);
            if (access(check_buf, F_OK) == 0) return true;

            snprintf(check_buf, sizeof(check_buf), "%s/Contents/Frameworks/Electron Framework.framework", app_path);
            if (access(check_buf, F_OK) == 0) return true;

            snprintf(check_buf, sizeof(check_buf), "%s/Contents/Frameworks/libffmpeg.dylib", app_path);
            if (access(check_buf, F_OK) == 0) return true;
        }
    }

    // 3. By ANGLE's libraries in the process.
    const uint32_t n = _dyld_image_count();
    for (uint32_t i = 0; i < n; i++) {
        const char *img = _dyld_get_image_name(i);
        if (!img) continue;
        const char *base = strrchr(img, '/');
        base = base ? base + 1 : img;
        if (!strcmp(base, "libGLESv2.dylib") || !strcmp(base, "libEGL.dylib")) return true;
    }
    return false;
}
__attribute__((constructor)) static void nvmtl_angle_allow_nvidia(void)
{
    const char *opt = getenv("NVMTL_ANGLE_METAL");
    if (opt && !strcmp(opt, "0")) return;
    const char *me = getprogname();
    if (!(opt && !strcmp(opt, "1")) && !nvmtl_angle_chrome_family()) return;
    const char *key = "ANGLE_FEATURE_OVERRIDES_DISABLED", *rule = "disableMetalOnNvidia";
    const char *cur = getenv(key);
    if (cur && strstr(cur, rule)) return;
    // One line per process, outside nvlog's release failure filter: a field report must show whether the rule was
    // active in this process.
    syslog(LOG_NOTICE, "NullMoth: angle: Metal allowed in %s (%s; NVMTL_ANGLE_METAL=0 disables)", me ? me : "?",
           (opt && !strcmp(opt, "1")) ? "NVMTL_ANGLE_METAL=1" : "Chrome family");
    char v[1024];
    if (cur && *cur) snprintf(v, sizeof v, "%s:%s", cur, rule); else snprintf(v, sizeof v, "%s", rule);
    setenv(key, v, 1);
}
// Another GPU that offers Metal (an integrated GPU macOS still drives): an IOAccelerator that names a Metal plugin and is
// not one of ours.
static bool nvmtl_other_metal_gpu(void)
{
    bool found = false;
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(NVMTL_IO_MAIN_PORT, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) return false;
    io_service_t s;
    while (!found && (s = IOIteratorNext(it))) {
        io_name_t cls = {0};
        IOObjectGetClass(s, cls);
        CFTypeRef mp = IORegistryEntryCreateCFProperty(s, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0);
        if (mp) { if (strncmp(cls, "NV", 2)) found = true; CFRelease(mp); }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}
// Per-process GPU choice on a hybrid laptop (nvmtl_gpu_policy.h). Inactive unless the hybrid switch is on.
static bool nvmtl_gpu_policy_allows(const char *me)
{
    int lv = 0; size_t ln = sizeof lv;
    if (sysctlbyname("debug.nmhybrid", &lv, &ln, NULL, 0) != 0 || lv <= 0) return true;
    char text[4096] = {0};
    // Read only a regular file owned by root and not writable by group or others, opened without following a link,
    // as the DLSS kernel cache is: the policy decides which processes get the GPU.
    int pfd = open("/Library/GPUBundles/nvmtl-gpu-policy.txt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (pfd >= 0) {
        struct stat pst;
        if (fstat(pfd, &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_uid == 0 && !(pst.st_mode & (S_IWGRP | S_IWOTH))) {
            ssize_t n = read(pfd, text, sizeof text - 1); text[n > 0 ? n : 0] = 0;
        } else nvlog("  gpu policy file ignored: not a root-owned regular file closed to other writers");
        close(pfd);
    }
    int apple = 0;
    int pref = nmp_parse(text, me, &apple);
    int autosw = -1;
    @autoreleasepool {
        id v = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"NSSupportsAutomaticGraphicsSwitching"];
        if ([v respondsToSelector:@selector(boolValue)]) autosw = [v boolValue] ? 1 : 0;
    }
    const char *why = "";
    int give = nmp_decide(lv, apple, pref, autosw, nvmtl_other_metal_gpu(), &why);
    nvlog("  gpu policy for %s: %s (%s)", me, give ? "NVIDIA device" : "no NVIDIA device", why);
    return give != 0;
}
static bool nvmtl_process_is_allowed(void)
{
    const char *me = getprogname();
    if (!me) return false;
    // A headless NVIDIA GPU (the display is on the Intel or AMD GPU) is a Metal device for apps only: WindowServer stays
    // on the GPU that owns the display, as on Apple's two-GPU Macs. The list below cannot express this: "*" matches
    // WindowServer before its "!WindowServer" line is reached.
    { int hv = 0; size_t hn = sizeof hv;
      if (!strcmp(me, "WindowServer") && (nvmtl_vk_vendor() != 0x10de ||
                                          (sysctlbyname("debug.nvaccel_headless", &hv, &hn, NULL, 0) == 0 && hv))) {
          nvlog("  headless GPU: no device for WindowServer (it composites on the GPU that owns the display)"); return false; } }
    if (getenv("NVMTL_ENABLE")) return true;
    if (!strcmp(me, "mtlprobe") || !strcmp(me, "nvmtltest") || !strcmp(me, "nvmtlrender")) return true;
    FILE *f = fopen("/Library/GPUBundles/nvmtl-allow.txt", "r");
    if (!f) f = fopen("/Library/Extensions/nvmtl-allow.txt", "r");
    if (!f) { nvlog("  no allow-list readable from this process: no device for %s (cannot read nvmtl-allow.txt)", me); return false; }
    char line[256]; bool ok = false;
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        char *p = line; while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (*p == '-') { p++; while (*p == ' ' || *p == '\t') p++; if (!strcmp(p, me)) { nvlog("  denied by list: no device for %s", me); fclose(f); return false; } continue; }
        bool armedOnly = false;
        if (*p == '!') { armedOnly = true; p++; while (*p == ' ' || *p == '\t') p++; }
        if (strcmp(p, "*") && strcmp(p, me)) continue;
        if (armedOnly && !nvmtl_accel_armed()) {
            nvlog("  '%s' is armed-only and debug.nvaccelfb reads 0 -- no device (arm it with sysctl -w debug.nvaccelfb=1)", me);
            break;
        }
        ok = true; break;
    }
    fclose(f);
    if (ok) nvlog("  allow-listed: %s", me);
    // a list that was read but grants nothing to this process said so nowhere, so a field log showed only the final
    // refusal and could not tell an empty or replaced list from a deny rule
    else nvlog("  no rule in nvmtl-allow.txt matches %s: no device (the list was read; it needs a '*' or '%s' line)", me, me);
    if (ok && !nvmtl_gpu_policy_allows(me)) return false;
    return ok;
}

#include "nvmtl_dlss.h"
static BOOL nvmtl_m4_enabled(void);   // NVMTLMetal4.m, later in this translation unit
static id<MTLCommandBuffer> nvmtl_m4_underlying(id cb);
void nvmtl_m4_note_buffer(id buf, uint64_t addr, uint64_t length);
int nvmtl_m4_note_current(_Atomic uint64_t note[3], uint64_t addr, uint64_t length);
void nvmtl_m4_note_buffer_cached(id buf, uint64_t addr, uint64_t length, _Atomic uint64_t note[3]);
#include "nvmtl_mfx_native_profile.inc"

// NVMTL_WS_RT_GATE_MB=<n>: while ray tracing is available, the working-set answer is raised to at least n MB. Black-box
// behaviour of the game, found by changing the reported recommendedMaxWorkingSetSize and watching whether the ray tracing
// options appear: below roughly 6 GB they stay off, above it they are offered (exact figure: see the measurements table). The same figure also coincides with the
// game's low-memory sizing, so one number serves both. The procedure to re-measure the threshold on a given card is in
// docs/RT-WORKING-SET-GATE.md.
// Default 0: off.
static uint64_t nvmtl_rt_gate_working_set(uint64_t ws)
{
    static long long floor_mb = -1;
    if (floor_mb < 0) { const char *e = getenv("NVMTL_WS_RT_GATE_MB"); floor_mb = (e && *e) ? atoll(e) : 0; }
    if (floor_mb <= 0 || ws >= ((uint64_t)floor_mb << 20) || !nvmtl_vk_rt_available()) return ws;
    // The floor is a figure for 8 GB and larger cards. A card with less than 1 GB of memory above it (a 6 GB card) keeps
    // its own answer: telling the game it may use more than the card holds would let it place ray tracing it cannot fit.
    uint64_t card = nvmtl_vk_vram_bytes();
    if (card < ((uint64_t)floor_mb << 20) + (1024ull << 20)) {
        static int refused;
        if (!refused++) nvlog("working set: the %lld MB ray tracing floor is not applied on this %llu MB card (it needs %lld MB)",
                              floor_mb, (unsigned long long)(card >> 20), floor_mb + 1024);
        return ws;
    }
    static int said;
    if (!said++) nvlog("working set: answered %lld MB instead of %llu MB while ray tracing is available (NVMTL_WS_RT_GATE_MB)", floor_mb, (unsigned long long)(ws >> 20));
    return (uint64_t)floor_mb << 20;
}
@implementation NVMTLDevice
@dynamic depth24Stencil8PixelFormatSupported, headless, location, locationNumber, lowPower, maxArgumentBufferSamplerCount, maxTransferRate, peerCount, peerGroupID, peerIndex, registryID, removable, sparseTileSizeInBytes, supportsPlacementSparse;
+ (void)load {
    char me[1200], ts[40] = "?"; time_t now = time(NULL); struct tm tm;
    if (localtime_r(&now, &tm)) strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S%z", &tm);
    nvlog("NVMTLDevice +load in pid %d (static class, image-owned) image %s at %s", getpid(),
          nvmtl_image_ident((const void *)nvmtl_image_ident, me, sizeof me), ts);
}
/* nvmultigpu=1 (boot argument, or NVMTL_MULTIGPU=1 in the conf): more than one NVIDIA card is accelerated. Off, every function
   below answers "yes, use this accelerator" and the plugin behaves as it always did. */
static int nvmtl_multi_gpu_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_MULTIGPU"); on = (e && !strcmp(e, "1")) ? 1 : 0;
        char bootargs[1024] = {0}; size_t n = sizeof bootargs - 1;
        if (!on && sysctlbyname("kern.bootargs", bootargs, &n, NULL, 0) == 0) {
            for (char *t = strtok(bootargs, " "); t; t = strtok(NULL, " ")) if (!strcmp(t, "nvmultigpu=1")) on = 1;
        }
    }
    return on;
}
static int cmp_u64(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
/* Is `port` the accelerator this process should use? With several NVIDIA cards and nvmultigpu=1 the process takes the card
   its assignment (NVMTL_CARD) or the primary names, tells NVK which one through NVK_ACCEL_ID, and refuses the rest. */
/* vendor, device id and PCI location of the GPU behind an NMXAccel, read from its PCI parent in the registry */
static void nvmtl_nmx_pci(io_service_t accel, uint16_t *vid, uint16_t *did, unsigned *bus, unsigned *dev, unsigned *fn, int *have_loc)
{
    *vid = *did = 0; *bus = *dev = *fn = 0; *have_loc = 0;
    io_registry_entry_t pci = 0;
    if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) != KERN_SUCCESS) return;
    CFTypeRef d;
    if ((d = IORegistryEntryCreateCFProperty(pci, CFSTR("vendor-id"), kCFAllocatorDefault, 0))) {
        if (CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength(d) >= 2) { const UInt8 *p = CFDataGetBytePtr(d); *vid = (uint16_t)(p[0] | (p[1] << 8)); } CFRelease(d); }
    if ((d = IORegistryEntryCreateCFProperty(pci, CFSTR("device-id"), kCFAllocatorDefault, 0))) {
        if (CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength(d) >= 2) { const UInt8 *p = CFDataGetBytePtr(d); *did = (uint16_t)(p[0] | (p[1] << 8)); } CFRelease(d); }
    if ((d = IORegistryEntryCreateCFProperty(pci, CFSTR("pcidebug"), kCFAllocatorDefault, 0))) {
        char buf[32] = {0};
        if (CFGetTypeID(d) == CFStringGetTypeID() && CFStringGetCString((CFStringRef)d, buf, sizeof buf, kCFStringEncodingUTF8))
            *have_loc = nvmtl_pci_loc_parse(buf, bus, dev, fn);
        CFRelease(d);
    }
    IOObjectRelease(pci);
}
static BOOL nvmtl_card_wanted(mach_port_t port)
{
    const BOOL nv = port && IOObjectConformsTo(port, "NVAccel"), nmx = port && IOObjectConformsTo(port, "NMXAccel");
    if (!nvmtl_multi_gpu_on() || !(nv || nmx)) return YES;
    uint64_t mine = 0;
    if (IORegistryEntryGetRegistryEntryID(port, &mine) != KERN_SUCCESS) return YES;
    /* every Metal accelerator of either class, NVIDIA's and the AMD/Intel ones NMXGPU drives, in one order */
    unsigned long long ids[16]; unsigned n = 0; int nvidia = 0;
    for (int cls = 0; cls < 2; cls++) {
        io_iterator_t it = 0;
        if (IOServiceGetMatchingServices(NVMTL_IO_MAIN_PORT, IOServiceMatching(cls ? "NMXAccel" : "NVAccel"), &it) != KERN_SUCCESS) continue;
        for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
            uint64_t id = 0; if (!cls) nvidia++;
            if (n < 16 && IORegistryEntryGetRegistryEntryID(s, &id) == KERN_SUCCESS) ids[n++] = id;
        }
        IOObjectRelease(it);
    }
    const int ordinal = nvmtl_card_ordinal(ids, n, mine);
    int prim = -1;
    if (nv) {
        CFTypeRef v = IORegistryEntryCreateCFProperty(port, CFSTR("NVAccelPrimary"), kCFAllocatorDefault, 0);
        if (v) { if (CFGetTypeID(v) == CFBooleanGetTypeID()) prim = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0; CFRelease(v); }
    } else prim = nvmtl_card_nmx_primary(nvidia);
    const int wanted = nvmtl_card_for(getenv("NVMTL_CARD"), getprogname());
    const int ok = nvmtl_card_accept(1, wanted, prim, ordinal);
    nvlog("nvmultigpu: %s accelerator %llu is card %d of %u, primary=%d, assignment=%d: %s", nv ? "NVIDIA" : "AMD/Intel",
          (unsigned long long)mine, ordinal, n, prim, wanted, ok ? "this process's device" : "left to another process");
    if (ok) {
        char b[32]; snprintf(b, sizeof b, "%llu", (unsigned long long)mine);
        if (nv) setenv("NVK_ACCEL_ID", b, 1);
        else {   /* RADV and ANV choose among the GPUs they find: name this one by its PCI ids (Mesa's device-select layer) */
            uint16_t vid = 0, did = 0; unsigned bus = 0, dev = 0, fn = 0; int have_loc = 0;
            nvmtl_nmx_pci(port, &vid, &did, &bus, &dev, &fn, &have_loc);
            int same = 0;   /* GPUs of the same model: "vendor:device" cannot tell them apart, the PCI location can */
            io_iterator_t it = 0;
            if (vid && IOServiceGetMatchingServices(NVMTL_IO_MAIN_PORT, IOServiceMatching("NMXAccel"), &it) == KERN_SUCCESS) {
                for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
                    uint16_t v2 = 0, d2 = 0; unsigned b2, e2, f2; int h2;
                    nvmtl_nmx_pci(s, &v2, &d2, &b2, &e2, &f2, &h2);
                    if (v2 == vid && d2 == did) same++;
                }
                IOObjectRelease(it);
            }
            if (nvmtl_gpu_use_pci_tag(same, have_loc)) {
                char tag[32]; nvmtl_pci_tag(tag, sizeof tag, bus, dev, fn);
                unsetenv("MESA_VK_DEVICE_SELECT"); setenv("DRI_PRIME", tag, 1);
                nvlog("nvmultigpu: %d GPUs of model %04x:%04x, this one is %s", same, vid, did, tag);
            } else if (vid && did) { char sel[32]; snprintf(sel, sizeof sel, "%04x:%04x", vid, did); setenv("MESA_VK_DEVICE_SELECT", sel, 1); }
        }
        nvmtl_card_registry_id = mine;
    }
    return ok ? YES : NO;
}
static void nvmtl_fill_pool_args(uint8_t *a, int second)
{
    memset(a, 0, 2440);
    a[0x005] = 0x04; a[0x008] = 0x01; a[0x00a] = 0x01; a[0x00c] = 0x01; a[0x01a] = 0x01;
    a[0x020] = 0x01; a[0x021] = 0x01; a[0x023] = 0x01; a[0x024] = 0x40; a[0x05a] = 0x01;
    a[0x105] = 0x10;
    if (second) { a[0x000] = 0x40; a[0x012] = 0x01; a[0x052] = 0x01; a[0x06a] = 0x04; }
}
static void nvmtl_install_hw_resource_pools(id dev)
{
    if (!getenv("NVMTL_HWPOOL")) { nvlog("  hw resource pools: NVMTL_HWPOOL unset, leaving slot 2 NULL"); return; }
    Class POOL = objc_getClass("MTLIOAccelResourcePool");
    Class RES  = objc_getClass("MTLIOAccelPooledResource");
    if (!POOL || !RES) { nvlog("  hw resource pools: MTLIOAccelResourcePool/PooledResource missing"); return; }
    SEL init = NSSelectorFromString(@"initWithDevice:resourceClass:resourceArgs:resourceArgsSize:options:");
    id (*mk)(id, SEL, id, Class, const void *, unsigned long, unsigned long) = (void *)objc_msgSend;
    static uint8_t args[3][2440];
    __unsafe_unretained id pools[3] = {0};
    for (int i = 0; i < 3; i++) {
        nvmtl_fill_pool_args(args[i], i == 1);
        pools[i] = mk([POOL alloc], init, dev, RES, args[i], 2440, 0);
        nvlog("  pool %d -> %p", i, (__bridge void *)pools[i]);
        if (!pools[i]) { nvlog("  hw resource pools: pool %d came back nil, NOT installing", i); return; }
    }
    void (*set)(id, SEL, __unsafe_unretained id *, int) = (void *)objc_msgSend;
    set(dev, NSSelectorFromString(@"setHwResourcePool:count:"), pools, 3);
    nvlog("  hw resource pools: installed 3 (slot 2 + count)");
}
/* A refusal before [super initWithAcceleratorPort:] must not free the object. Under ARC, returning nil from an init
   releases self, and -[_MTLDevice dealloc] then releases dispatch objects that only the superclass's init creates: a NULL
   dispatch_release on Metal's device queue, which killed the program inside MTLCopyAllDevices. The uninitialized object
   is kept instead (one per refused accelerator, a few hundred bytes, once per process). After super init has run, a
   plain nil is safe and is used. */
static id nvmtl_refuse_before_init(id obj)
{
    (void)CFBridgingRetain(obj);
    return nil;
}
- (instancetype)initWithAcceleratorPort:(mach_port_t)port {
    nvlog("-[NVMTLDevice initWithAcceleratorPort:%u] in %s", port, getprogname());
    {   /* the 2.x driver is built for macOS 15 and 26 only: on any later macOS, or when the version cannot be
           read, it creates no device, before touching the accelerator */
        char v[32] = {0}, d[32] = {0}; size_t n = sizeof v - 1, dn = sizeof d - 1;
        if (sysctlbyname("kern.osproductversion", v, &n, NULL, 0) != 0) v[0] = 0;
        if (sysctlbyname("kern.osrelease", d, &dn, NULL, 0) != 0) d[0] = 0;
        int major = nvmtl_os_major_from(v, d);   // "10.16" for a program built before macOS 11: resolved from Darwin
#if defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED < 150000
        /* a test build for an older floor: its lowest system is the floor it was built for (the loader refuses anything
           older), so the lower bound moves to that floor's major version. The version key does not exist before
           macOS 10.13.4; only a build whose floor is below 10.14 accepts an unreadable version. */
        const int lowest = __MAC_OS_X_VERSION_MIN_REQUIRED >= 110000 ? __MAC_OS_X_VERSION_MIN_REQUIRED / 10000 : 10;
        const int unreadable = major == 0 && __MAC_OS_X_VERSION_MIN_REQUIRED < 101400;
        if (!unreadable && (major < lowest || major > 26)) { nvlog("  macOS %s is not supported by this build: no device", v[0] ? v : "unknown"); return nvmtl_refuse_before_init(self); }
#else
        if (major < 15 || major > 26) { nvlog("  macOS %s is not supported by this driver: no device", v[0] ? v : "unknown"); return nvmtl_refuse_before_init(self); }
#endif
    }
    if (!nvmtl_card_wanted(port)) return nvmtl_refuse_before_init(self);   // nvmultigpu=1 only: this process drives another card
    self = [super initWithAcceleratorPort:port];
    if (!self) { nvlog("  super initWithAcceleratorPort: returned nil"); return nil; }
    {   /* one GPU per process: the plugin runs a single Vulkan device, so a second Metal device on another vendor's
           accelerator (a PC with an NVIDIA card and an AMD or Intel GPU) is refused rather than given the wrong GPU */
        uint16_t mine = nvmtl_vk_set_accelerator(port), live = nvmtl_vk_vendor();
        if (mine && mine != live) { nvlog("  accelerator vendor %04x, but this process runs Metal on %04x: no second device", mine, live); return nil; }
        nvlog("  GPU vendor %04x (%s)", live, live == 0x1002 ? "AMD, RADV" : live == 0x8086 ? "Intel, ANV" : "NVIDIA, NVK");
    }
    if (!nvmtl_process_is_allowed()) { nvlog("  not allow-listed: no device for %s", getprogname()); return nil; }
    nvlog("MTLIOAccelDevice's initWithAcceleratorPort: -> %p", (__bridge void *)self);
    gNVMTLMainDevice = self;
    nvmtl_install_hw_resource_pools(self);
    [self nvmtlProbeGPUPass];
    if (nvmtl_vk_init()) {
        nvlog("  NVK did not come up in this process - refusing to be the Metal device for %s", getprogname());
        return nil;
    }
    nvmtl_gl_caps_enable();
    { static dispatch_source_t g_mp_src; static dispatch_once_t g_mp_once;
      dispatch_once(&g_mp_once, ^{
          g_mp_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
              DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
              dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
          if (g_mp_src) {
              dispatch_source_set_event_handler(g_mp_src, ^{
                  extern void nvmtl_vk_memory_pressure(int level);
                  extern void nvmtl_air_text_memo_flush(void);
                  const unsigned long f = dispatch_source_get_data(g_mp_src);
                  if (f & DISPATCH_MEMORYPRESSURE_CRITICAL) {
                      nvmtl_vk_memory_pressure(2);
                      nvmtl_air_text_memo_flush();
                      nvmtl_ic_flush_pressure(1);
                  } else if (f & DISPATCH_MEMORYPRESSURE_WARN) {
                      nvmtl_vk_memory_pressure(1);
                      nvmtl_air_text_memo_flush();
                      nvmtl_ic_flush_pressure(0);
                  } else if (f & DISPATCH_MEMORYPRESSURE_NORMAL) {
                      nvmtl_vk_memory_pressure(0);
                  }
              });
              dispatch_resume(g_mp_src);
          }
      }); }
    if (nvmtl_vk_vendor() == 0x1002 || nvmtl_vk_vendor() == 0x8086) nvmtl_nmxvt_register();
    if (nvmtl_vk_vendor() == 0x10de) {   /* NVDEC/NVENC are NVIDIA engines reached through NVRM */
        nvmtl_nvdec_register();
        nvmtl_nvenc_register();
        nvmtl_nvdec_hevc_register();
        nvmtl_nvenc_hevc_register();
        nvmtl_nvencvt_register(false);   // last, so the external codecs register above ours
    }
    SEL il = sel_registerName("initLimits");
    if ([self respondsToSelector:il]) {
        ((void (*)(id, SEL))objc_msgSend)(self, il);
        #define NVMTL_U(n) ((unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(self, sel_registerName(n)))
        nvlog("limits: -initLimits (featureProfile %lu) -> maxTextureWidth2D %lu, maxComputeTextures %lu, maxComputeBuffers %lu",
              NVMTL_U("featureProfile"), NVMTL_U("maxTextureWidth2D"), NVMTL_U("maxComputeTextures"), NVMTL_U("maxComputeBuffers"));
        #undef NVMTL_U
    } else nvlog("limits: -initLimits not found - every table-served limit stays 0 (CoreImage will refuse renders)");
    return self;
}

- (void)nvmtlProbeGPUPass {
    if (access("/Library/GPUBundles/nvmtl-gpupass-probe", F_OK) != 0) return;
    static int done = 0; if (done) return; done = 1;
    if (nvmtl_vk_init()) { nvlog("gpupass probe: Vulkan is down in this process — cannot answer"); return; }
    NSString *p = @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib";
    NSData *d = [NSData dataWithContentsOfFile:p];
    if (!d) { nvlog("gpupass probe: cannot read CoreDisplay's metallib"); return; }
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib(d, NULL, NULL);
    nvlog("gpupass probe: %lu functions translated from CoreDisplay's metallib", (unsigned long)fns.count);
    NSData *v = fns[@"ViewportToNDC"];
    if (!v) { nvlog("gpupass probe: NO ViewportToNDC — the vertex half is missing"); return; }
    for (NSString *fname in @[@"GPUPass", @"ColorFill", @"TextureCopy"]) {
        NSData *f = fns[fname];
        if (!f) { nvlog("gpupass probe: no %s in the translated set", fname.UTF8String); continue; }
        nvk_pipeline pipe; memset(&pipe, 0, sizeof pipe);
        int rc = nvmtl_vk_pipeline_create_depth(v.bytes, v.length, f.bytes, f.length, 1, 0, &pipe);
        nvlog("gpupass probe: ViewportToNDC + %s -> %s   (%lu + %lu bytes of SPIR-V)",
              fname.UTF8String, rc ? "*** vkCreateGraphicsPipelines FAILED ***" : "*** PIPELINE BUILT ***",
              (unsigned long)v.length, (unsigned long)f.length);
    }
}
- (NSString *)vendorName {
    static NSMutableSet *seen; static dispatch_once_t once; dispatch_once(&once, ^{ seen = [NSMutableSet new]; });
    Dl_info i = {0}; const char *who = dladdr(__builtin_return_address(0), &i) && i.dli_fname ? i.dli_fname : "?";
    NSString *v = nvmtl_vk_vendor() == 0x1002 ? @"AMD" : nvmtl_vk_vendor() == 0x8086 ? @"Intel" : @"NVIDIA";
    @synchronized(seen) { NSString *k = @(who); if (![seen containsObject:k]) { [seen addObject:k]; nvlog("vendorName -> %s (asked by %s)", v.UTF8String, who); } }
    return v;
}
- (NSString *)name {
    static int vk = 0; if (!vk) { vk = 1; nvmtl_vk_init(); }
    const char *vkname = nvmtl_vk_device_name();
    NSString *full = [NSString stringWithUTF8String:(vkname ? vkname : "NVIDIA GPU")];
    NSRange cut = [full rangeOfString:@" (NVK "];
    NSString *marketing = (cut.location != NSNotFound) ? [full substringToIndex:cut.location] : full;
    return [NSString stringWithFormat:@"%@ (NVMTL over %@)", marketing, full];
}
- (id<MTLCommandQueue>)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)n {
    if (nvmtl_vk_init()) { nvlog("newCommandQueue: Vulkan/NVK is down — no queue"); return nil; }
    NVMTLCommandQueue *q = [NVMTLCommandQueue new];
    q->_capacityCount = n ? n : 64;
    q->_dev = self;
    if (nvmtl_vk_queue_create(&q->_q)) { nvlog("newCommandQueue: command pool FAILED"); return nil; }
    nvlog("newCommandQueue -> %p (NVK command pool)", (__bridge void *)q); return q; }

static void nvmtl_zero_new_buffer(NVMTLBuffer *b, NSUInteger len);
static __thread int gZeroSkip;
// NVMTL_MANAGED_SYSMEM=1: a Managed buffer lives in mapped system memory (no VRAM copy + shadow pair). This was a bare
// getenv() on every call, so any value - "0" included - switched it on, nothing said whether it had, and a release
// plugin forgets the variable unless the process also sets NVMTL_PROCESS_ENV=1 (or the conf file sets it), which made a
// run with it look identical to a run without it. Now read once, only "1" enables it, and it says so: once when read,
// and once when the first Managed buffer is actually placed by it (an app that makes no Managed buffers is unaffected).
static int nvmtl_managed_sysmem(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_MANAGED_SYSMEM");
        on = e && e[0] == '1';
        if (e || on) nvlog("buffers: Managed buffers %s (NVMTL_MANAGED_SYSMEM=%s)", on ? "go to mapped system memory" : "keep VRAM + shadow", e ? e : "unset");
    }
    return on;
}
// NVMTL_SHARED_VRAM=1: a Shared buffer between NVMTL_SHARED_VRAM_MIN and NVMTL_SHARED_VRAM_MAX bytes (defaults 4096 and
// 64 MiB) is kept in VRAM for the GPU, with its system-memory side as contents (nvmtl_shared_wc.h). Off by default.
static int nvmtl_shared_vram_wants(NSUInteger len) {
    static int on = -1; static size_t lo = 4096, hi = (size_t)64 << 20;
    if (on < 0) {
        const char *e = getenv("NVMTL_SHARED_VRAM"), *a = getenv("NVMTL_SHARED_VRAM_MIN"), *z = getenv("NVMTL_SHARED_VRAM_MAX");
        on = e && e[0] == '1';
        if (a && *a) lo = (size_t)strtoull(a, NULL, 0);
        if (z && *z) hi = (size_t)strtoull(z, NULL, 0);
        nvlog("buffers: Shared buffers of %zu..%zu bytes %s (NVMTL_SHARED_VRAM=%s)", lo, hi, on ? "get a VRAM working copy" : "stay in system memory", e ? e : "unset");
    }
    return nvmtl_swc_wants(on, 1, len, lo, hi);
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    if (nvmtl_vk_init()) return nil;
    if (nvmtl_alloc_blocked()) return nil;
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
    b->_ropt = opt & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
    int swc = b->_storage == MTLStorageModeShared && nvmtl_shared_vram_wants(len);
    int hv = ((b->_storage == MTLStorageModeShared) && !swc) || (b->_storage == MTLStorageModeManaged && nvmtl_managed_sysmem());
    if (b->_storage == MTLStorageModeManaged && hv) {
        static _Atomic int said;
        if (!atomic_exchange(&said, 1)) nvlog("buffers: first Managed buffer (%lu bytes) placed in system memory by NVMTL_MANAGED_SYSMEM=1", (unsigned long)len);
    }
    if (nvmtl_vk_buffer_create(len, (hv && b->_storage == MTLStorageModeShared) ? 2 : hv, &b->_b)) {
        if (hv) { nvmtl_alloc_failed("newBufferWithLength"); nvlog("newBufferWithLength: FAILED"); return nil; }
        nvlog("newBufferWithLength:%lu private: VRAM refused - placing it in system memory", (unsigned long)len);
        if (nvmtl_vk_buffer_create(len, 1, &b->_b)) { nvmtl_alloc_failed("newBufferWithLength"); nvlog("newBufferWithLength: FAILED"); return nil; }
    }
    nvmtl_alloc_ok();
    if (swc && b->_b.map) swc = 0;   // VRAM refused and the buffer landed in system memory: it is the plain Shared case
    if (swc) {
        nvmtl_swc *s = (nvmtl_swc *)calloc(1, sizeof *s);
        if (s && nvmtl_swc_init(s, len) == 0 && nvmtl_vk_buffer_create(len, 1, &b->_shadow) == 0 && b->_shadow.map) b->_swc = s;
        else {
            nvlog("newBufferWithLength:%lu shared: VRAM working copy refused - placing it in system memory", (unsigned long)len);
            if (s) { nvmtl_swc_free(s); free(s); }
            if (b->_shadow.buf) nvmtl_vk_buffer_destroy(&b->_shadow);
            memset(&b->_shadow, 0, sizeof b->_shadow); nvmtl_vk_buffer_destroy(&b->_b);
            if (nvmtl_vk_buffer_create(len, 2, &b->_b)) { nvmtl_alloc_failed("newBufferWithLength"); return nil; }
        }
    }
    if (b->_storage == MTLStorageModeManaged && !b->_b.map && nvmtl_vk_buffer_create(len, 1, &b->_shadow)) {
        nvlog("newBufferWithLength:%lu managed: shadow refused - placing it in system memory", (unsigned long)len);
        memset(&b->_shadow, 0, sizeof b->_shadow); nvmtl_vk_buffer_destroy(&b->_b);
        if (nvmtl_vk_buffer_create(len, 1, &b->_b)) { nvmtl_alloc_failed("newBufferWithLength"); return nil; }
    }
    if (!gZeroSkip) nvmtl_zero_new_buffer(b, len);
    nvlog("newBufferWithLength:%lu storage %d -> %p%s", (unsigned long)len, (int)b->_storage, (__bridge void *)b, b->_b.map ? "" : (b->_swc ? " VRAM working copy" : " VRAM")); return b; }

- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)len options:(MTLResourceOptions)opt {
    int priv = (((opt >> MTLResourceStorageModeShift) & 0xF) == MTLStorageModePrivate);
    MTLResourceOptions o2 = priv ? ((opt & ~(MTLResourceOptions)(0xF << MTLResourceStorageModeShift)) | MTLResourceStorageModeShared) : opt;
    gZeroSkip = bytes != NULL;
    id<MTLBuffer> b = [self newBufferWithLength:len options:o2];
    gZeroSkip = 0;
    if (b && b.contents && bytes) memcpy(b.contents, bytes, len);
    if (b && priv) ((NVMTLBuffer *)b)->_storage = MTLStorageModePrivate;
    if (b && bytes && ((NVMTLBuffer *)b)->_shadow.map) [b didModifyRange:NSMakeRange(0, len)];
    return b; }

static int nvmtl_depthfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect)
{
    switch (f) {
    case MTLPixelFormatDepth16Unorm: *vk = VK_FORMAT_D16_UNORM; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 0;
    case MTLPixelFormatDepth32Float: *vk = VK_FORMAT_D32_SFLOAT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 0;
    case MTLPixelFormatStencil8: *vk = VK_FORMAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatDepth24Unorm_Stencil8: *vk = VK_FORMAT_D24_UNORM_S8_UINT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatDepth32Float_Stencil8: *vk = VK_FORMAT_D32_SFLOAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatX32_Stencil8: *vk = VK_FORMAT_D32_SFLOAT_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    case MTLPixelFormatX24_Stencil8: *vk = VK_FORMAT_D24_UNORM_S8_UINT; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return 0;
    default: return -1;
    }
}
static int nvmtl_pixfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8)
{
    *a8 = 0;
    switch (f) {
    case MTLPixelFormatA8Unorm:          *vk = 9  ;               *bpp = 1;  *a8 = 1; return 0;
    // Apple's private ARGB8 format: AppleMetalOpenGLRenderer asks for it when a GL_RGBA8 texture is uploaded as GL_BGRA +
    // GL_UNSIGNED_INT_8_8_8_8 (bytes A,R,G,B; Unity 5's ARGB32 textures). Stored as RGBA8, the view swizzle reorders it
    // (a8 = 2). WAS nil, so the GL texture was "unloadable" and sampled as zero: Homeworld: Deserts of Kharak's UI sprites.
    case (MTLPixelFormat)84:             *vk = 37 ;         *bpp = 4;  *a8 = 2; return 0;
    case MTLPixelFormatR8Unorm:          *vk = 9  ;               *bpp = 1;  return 0;
    case MTLPixelFormatR8Unorm_sRGB:     *vk = 15 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR8Snorm:          *vk = 10 ;               *bpp = 1;  return 0;
    case MTLPixelFormatR8Uint:           *vk = 13 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR8Sint:           *vk = 14 ;                *bpp = 1;  return 0;
    case MTLPixelFormatR16Unorm:         *vk = 70 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR16Snorm:         *vk = 71 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR16Uint:          *vk = 74 ;               *bpp = 2;  return 0;
    case MTLPixelFormatR16Sint:          *vk = 75 ;               *bpp = 2;  return 0;
    case MTLPixelFormatR16Float:         *vk = 76 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Unorm:         *vk = 16 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Unorm_sRGB:    *vk = 16 ;  *bpp = 2;  return 0;
    case MTLPixelFormatRG8Snorm:         *vk = 17 ;             *bpp = 2;  return 0;
    case MTLPixelFormatRG8Uint:          *vk = 20 ;              *bpp = 2;  return 0;
    case MTLPixelFormatRG8Sint:          *vk = 21 ;              *bpp = 2;  return 0;
    case MTLPixelFormatR32Uint:          *vk = 98 ;               *bpp = 4;  return 0;
    case MTLPixelFormatR32Sint:          *vk = 99 ;               *bpp = 4;  return 0;
    case MTLPixelFormatR32Float:         *vk = 100 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Unorm:        *vk = 77 ;           *bpp = 4;  return 0;
    case MTLPixelFormatRG16Snorm:        *vk = 78 ;           *bpp = 4;  return 0;
    case MTLPixelFormatRG16Uint:         *vk = 81 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Sint:         *vk = 82 ;            *bpp = 4;  return 0;
    case MTLPixelFormatRG16Float:        *vk = 83 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Unorm:       *vk = 37 ;         *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Unorm_sRGB:  *vk = 43 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Snorm:       *vk = 38 ;         *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Uint:        *vk = 41 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGBA8Sint:        *vk = 42 ;          *bpp = 4;  return 0;
    case MTLPixelFormatBGRA8Unorm:       *vk = 44 ;         *bpp = 4;  return 0;
    case MTLPixelFormatBGRA8Unorm_sRGB:  *vk = 50 ;          *bpp = 4;  return 0;
    case MTLPixelFormatRGB10A2Unorm:     *vk = 64 ; *bpp = 4; return 0;
    case MTLPixelFormatRGB10A2Uint:      *vk = 68 ; *bpp = 4; return 0;
    case MTLPixelFormatBGR10A2Unorm:     *vk = 58 ; *bpp = 4; return 0;
    case MTLPixelFormatRG11B10Float:     *vk = 122 ; *bpp = 4; return 0;
    // Apple's extended-range formats have no Vulkan twin. CoreAnimation renders video and wide-colour layers into them
    // (PBGRAXb is BGRA10_XR); without them Apple TV aborted on every video (#309). Each maps to a format of the same size
    // that holds the values this driver's readers expect: the 64-bit ones to half floats (the whole -0.75..1.25 range,
    // blendable), the 32-bit ones to 10:10:10:2 unorm (10-bit precision, values above 1.0 clamp). The bytes are not
    // Apple's XR bit layout, which only a CPU reading raw texels would see.
    case MTLPixelFormatBGRA10_XR:        *vk = 97 ; *bpp = 8; return 0;
    case MTLPixelFormatBGRA10_XR_sRGB:   *vk = 97 ; *bpp = 8; return 0;
    case MTLPixelFormatBGR10_XR:         *vk = 58 ; *bpp = 4; return 0;
    case MTLPixelFormatBGR10_XR_sRGB:    *vk = 58 ; *bpp = 4; return 0;
    case MTLPixelFormatRGB9E5Float:      *vk = 123 ;  *bpp = 4; return 0;
    case MTLPixelFormatRG32Uint:         *vk = 101 ;           *bpp = 8;  return 0;
    case MTLPixelFormatRG32Sint:         *vk = 102 ;           *bpp = 8;  return 0;
    case MTLPixelFormatRG32Float:        *vk = 103 ;         *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Unorm:      *vk = 91 ;     *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Snorm:      *vk = 92 ;     *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Uint:       *vk = 95 ;      *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Sint:       *vk = 96 ;      *bpp = 8;  return 0;
    case MTLPixelFormatRGBA16Float:      *vk = 97 ;    *bpp = 8;  return 0;
    case MTLPixelFormatRGBA32Uint:       *vk = 107 ;     *bpp = 16; return 0;
    case MTLPixelFormatRGBA32Sint:       *vk = 108 ;     *bpp = 16; return 0;
    case MTLPixelFormatRGBA32Float:      *vk = 109 ;   *bpp = 16; return 0;
    case MTLPixelFormatBC1_RGBA:         *vk = 133 ;   *bpp = 8;  return 0;
    case MTLPixelFormatBC1_RGBA_sRGB:    *vk = 134 ;    *bpp = 8;  return 0;
    case MTLPixelFormatBC2_RGBA:         *vk = 135 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC2_RGBA_sRGB:    *vk = 136 ;         *bpp = 16; return 0;
    case MTLPixelFormatBC3_RGBA:         *vk = 137 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC3_RGBA_sRGB:    *vk = 138 ;         *bpp = 16; return 0;
    case MTLPixelFormatBC4_RUnorm:       *vk = 139 ;        *bpp = 8;  return 0;
    case MTLPixelFormatBC4_RSnorm:       *vk = 140 ;        *bpp = 8;  return 0;
    case MTLPixelFormatBC5_RGUnorm:      *vk = 141 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC5_RGSnorm:      *vk = 142 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC6H_RGBUfloat:   *vk = 143 ;      *bpp = 16; return 0;
    case MTLPixelFormatBC6H_RGBFloat:    *vk = 144 ;      *bpp = 16; return 0;
    case MTLPixelFormatBC7_RGBAUnorm:    *vk = 145 ;        *bpp = 16; return 0;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB: *vk = 146 ;       *bpp = 16; return 0;
    case MTLPixelFormatInvalid:          *vk = 37 ;         *bpp = 4;  return 0;
    default: break;
    }
    static MTLPixelFormat seen[32]; static int nseen;
    int dup = 0; for (int i = 0; i < nseen; i++) if (seen[i] == f) dup = 1;
    if (!dup) { if (nseen < 32) seen[nseen++] = f; nvlog("pixel format %lu is NOT carried by this driver yet (compressed / depth-stencil / packed YUV) — nil", (unsigned long)f); }
    return -1;
}
int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8) { return nvmtl_pixfmt(f, vk, bpp, a8); }
int nvmtl_depthfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *aspect) { return nvmtl_depthfmt(f, vk, aspect); }

static NSString *nvmtl_varying_key(id v) {
    if (![v isKindOfClass:[NSDictionary class]]) return nil;
    id s = ((NSDictionary *)v)[@"user_semantic"]; if ([s isKindOfClass:[NSString class]]) return s;
    id n = ((NSDictionary *)v)[@"name"]; return [n isKindOfClass:[NSString class]] ? n : nil;
}
static int nvmtl_varying_one_location(id v) {
    id t = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"type_name"] : nil;
    return ![t isKindOfClass:[NSString class]] || ([(NSString *)t rangeOfString:@"x"].location == NSNotFound && [(NSString *)t rangeOfString:@"["].location == NSNotFound);
}
static NSData *nvmtl_varying_link(NVMTLFunction *vf, NVMTLFunction *ff) {
    NSDictionary *vr = nvmtl_function_reflection(vf), *fr = nvmtl_function_reflection(ff);
    NSArray *vv = [vr isKindOfClass:[NSDictionary class]] ? vr[@"varyings"] : nil, *fv = [fr isKindOfClass:[NSDictionary class]] ? fr[@"varyings"] : nil;
    if (![fv isKindOfClass:[NSArray class]] || !fv.count) return nil;
    if (![vv isKindOfClass:[NSArray class]]) { static int said; if (!said++) nvlog("varylink: %s has no reflected varyings - %s keeps its own Locations", vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?"); return nil; }
    enum { NL = 128 };
    uint8_t used[NL] = { 0 }, have[NL] = { 0 }; uint32_t remap[NL]; for (uint32_t i = 0; i < NL; i++) remap[i] = i;
    NSMutableDictionary<NSString *, NSNumber *> *out = [NSMutableDictionary new];
    for (id v in vv) {
        NSNumber *l = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"location"] : nil;
        if (![l isKindOfClass:[NSNumber class]] || l.unsignedIntValue >= NL || !nvmtl_varying_one_location(v)) { static int said; if (!said++) nvlog("varylink: a vertex varying of %s is not one Location in 0..127 - pipeline keeps its Locations", vf->_fname.UTF8String ?: "?"); return nil; }
        used[l.unsignedIntValue] = 1; NSString *k = nvmtl_varying_key(v); if (k) out[k] = l;
    }
    uint32_t next = 0; int change = 0, unmatched = 0;
    for (id f in fv) {
        NSNumber *l = [f isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)f)[@"location"] : nil;
        if (![l isKindOfClass:[NSNumber class]] || l.unsignedIntValue >= NL || !nvmtl_varying_one_location(f)) { static int said; if (!said++) nvlog("varylink: a fragment varying of %s is not one Location in 0..127 - pipeline keeps its Locations", ff->_fname.UTF8String ?: "?"); return nil; }
        uint32_t L = l.unsignedIntValue, T; NSString *k = nvmtl_varying_key(f); NSNumber *to = k ? out[k] : nil;
        if (to) T = to.unsignedIntValue;
        else { while (next < NL && used[next]) next++; if (next >= NL) return nil; T = next; used[next] = 1; unmatched++; }
        if (have[L]) return nil;
        have[L] = 1; remap[L] = T; if (T != L) change = 1;
    }
    if (!change) return nil;
    const uint32_t *w = (const uint32_t *)ff->_spirv.bytes; size_t n = ff->_spirv.length / 4;
    if (n < 5 || w[0] != 0x07230203u) return nil;
    NSMutableData *md = [ff->_spirv mutableCopy]; uint32_t *m = (uint32_t *)md.mutableBytes;
    NSMutableIndexSet *inputs = [NSMutableIndexSet indexSet]; int memberLoc = 0;
    for (size_t i = 5; i < n; ) { uint32_t op = m[i] & 0xffffu, wc = m[i] >> 16; if (!wc || i + wc > n) return nil;
        if (op == 59  && wc >= 4 && m[i + 3] == 1 ) [inputs addIndex:m[i + 2]];
        if (op == 72  && wc >= 5 && m[i + 3] == 30 ) memberLoc = 1;
        i += wc; }
    if (memberLoc) { static int said; if (!said++) nvlog("varylink: %s decorates Locations on block members - not linked (said once)", ff->_fname.UTF8String ?: "?"); return nil; }
    int moved = 0;
    for (size_t i = 5; i < n; ) { uint32_t op = m[i] & 0xffffu, wc = m[i] >> 16;
        if (op == 71  && wc >= 4 && m[i + 2] == 30  && [inputs containsIndex:m[i + 1]]) {
            uint32_t L = m[i + 3];
            if (L >= NL || !have[L]) { static int said; if (!said++) nvlog("varylink: %s reads Input Location %u that its reflection does not name - not linked", ff->_fname.UTF8String ?: "?", L); return nil; }
            if (remap[L] != L) { m[i + 3] = remap[L]; moved++; } }
        i += wc; }
    static unsigned told; if (told++ < 8 || told % 4096 == 0)
        nvlog("varylink: %s -> %s: %d fragment input(s) moved onto the vertex output of the same name, %d written by no vertex output (#%u)",
              vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?", moved, unmatched, told);
    return md;
}
static BOOL nvmtl_desc_fbo(MTLTextureDescriptor *d) {
    SEL s = sel_registerName("framebufferOnly");
    return d && [d respondsToSelector:s] && ((BOOL (*)(id, SEL))objc_msgSend)(d, s);
}
// BGR10A2Unorm (VkFormat 58) cannot be a storage image on NVIDIA; a writable private texture of it is created as
// R10G10B10A2 (VkFormat 64): same bits per channel, storage-capable. YES when the format was swapped. Without this a
// kernel's stores to such a texture went to the dummy storage image (Cyberpunk's tonemapped output is BGR10A2).
static inline BOOL nvmtl_bgr10_storage_remap(MTLTextureDescriptor *d, uint32_t *vkf)
{
    if (!d || !vkf || *vkf != 58u || d.pixelFormat != MTLPixelFormatBGR10A2Unorm) return NO;
    if (!(d.usage & MTLTextureUsageShaderWrite) || d.storageMode != MTLStorageModePrivate) return NO;
    if (getenv("NVMTL_NO_BGR10_REMAP")) return NO;
    *vkf = 64u;
    { static int said; if (!said++) nvlog("texture: writable BGR10A2Unorm is held as R10G10B10A2 so kernels can store to it"); }
    return YES;
}
// GBGR422 / BGRG422 (on by default, NVMTL_YUV422=0 turns them off): a full-width RGBA8 image holding what Metal's sampler returns, with the packed bytes
// kept beside it (nvmtl_yuv422.h). Sampling works for any shader; the texture is filled by replaceRegion and read by
// getBytes. Blits, views, render targets and IOSurface backing are refused, each with a log line.
// ---- sparse heaps and textures (NVMTL_SPARSE_TEXTURES=1; nvmtl_sparse_map.h) ----
// A sparse heap is one VkDeviceMemory carved into 64 KiB pages. A sparse texture owns no memory until updateTextureMapping binds
// tile blocks to pages; its mip tail is bound to a contiguous run of pages when it is made.
id nvmtl_sparse_heap_texture(NVMTLHeap *heap, MTLTextureDescriptor *d) {
    if ((d.textureType != MTLTextureType2D && d.textureType != MTLTextureType2DArray) || d.sampleCount > 1) {
        nvlog("sparse heap: only single-sample 2D and 2D-array textures are carried (type %lu, %lu samples) -> nil", (unsigned long)d.textureType, (unsigned long)d.sampleCount); return nil; }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8) || a8) { nvlog("sparse heap: pixel format %lu is not carried -> nil", (unsigned long)d.pixelFormat); return nil; }
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)NVMTL_SINCE(10.15, NSUInteger, d.hazardTrackingMode, 0) << MTLResourceHazardTrackingModeShift) | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fmt = d.pixelFormat;
    const uint32_t layers = d.textureType == MTLTextureType2DArray ? (uint32_t)d.arrayLength : 1u;
    if (nvmtl_vk_image_create_sparse((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1), layers, &t->_i)) return nil;
    t->_q = nvmtl_device_queue(); t->_usage = d.usage; t->_stex = t->_i.storage == 1;
    nvmtl_texture_desc_swizzle(t, d);
    const nvmtl_vk_sparse_info *si = t->_i.sparse;
    if (si->tail_size && si->first_tail < si->mips) {
        const uint32_t pages = (uint32_t)((si->tail_size + NVMTL_SPARSE_BLOCK_BYTES - 1) / NVMTL_SPARSE_BLOCK_BYTES);
        int first;
        @synchronized (heap) { first = nvmtl_page_alloc_run(&heap->_pool, pages); heap->_used = (NSUInteger)heap->_pool.used * NVMTL_SPARSE_BLOCK_BYTES; }
        if (first < 0) { nvlog("sparse heap: no room for the %u-page mip tail -> nil", pages); nvmtl_vk_image_destroy(&t->_i); return nil; }
        t->_sparseTailFirst = first; t->_sparseTailPages = pages;
        if (nvmtl_vk_image_sparse_bind(&t->_i, heap->_hm.mem, NULL, 0, (uint64_t)first * NVMTL_SPARSE_BLOCK_BYTES, 1) != 0) {
            t->_sparseTailPages = 0;
            @synchronized (heap) { for (uint32_t k = 0; k < pages; k++) nvmtl_page_free(&heap->_pool, (uint32_t)first + k); heap->_used = (NSUInteger)heap->_pool.used * NVMTL_SPARSE_BLOCK_BYTES; }
            nvmtl_vk_image_destroy(&t->_i); return nil; }
    }
    t->_sparseHeap = heap; t->_sparseTiles = [NSMutableDictionary new];
    nvlog("sparse heap: %lux%lu texture, %u level(s), block %ux%u, tail from level %u -> %p", (unsigned long)d.width, (unsigned long)d.height, si->mips, si->gran[0], si->gran[1], si->first_tail, (__bridge void *)t);
    return t;
}
void nvmtl_sparse_update(id<MTLTexture> tex, MTLSparseTextureMappingMode mode, MTLRegion r, NSUInteger mip, NSUInteger slice) {
    NVMTLTexture *t = [(id)tex isKindOfClass:[NVMTLTexture class]] ? (NVMTLTexture *)tex : nil;
    NVMTLHeap *heap = t ? t->_sparseHeap : nil; const nvmtl_vk_sparse_info *si = t ? t->_i.sparse : NULL;
    if (!heap || !si) { nvlog("updateTextureMapping: not a texture of a sparse heap - ignored"); return; }
    const uint32_t org[3] = { (uint32_t)r.origin.x, (uint32_t)r.origin.y, 0 }, size[3] = { (uint32_t)r.size.width, (uint32_t)r.size.height, 1 };
    if (r.origin.x > UINT32_MAX || r.origin.y > UINT32_MAX || r.size.width > UINT32_MAX || r.size.height > UINT32_MAX || r.origin.z || r.size.depth > 1 || mip > 31 || slice >= si->layers) {
        nvlog("updateTextureMapping: region/level/slice outside what a 2D sparse texture has - ignored"); return; }
    const char *why = nvmtl_sparse_region_refusal(si->w, si->h, 1, (uint32_t)mip, si->first_tail, si->gran, org, size);
    if (why) { nvlog("updateTextureMapping: %s - ignored", why); return; }
    const uint64_t count = (uint64_t)((size[0] + si->gran[0] - 1) / si->gran[0]) * ((size[1] + si->gran[1] - 1) / si->gran[1]);
    if (count > 65536) { nvlog("updateTextureMapping: %llu tile blocks in one call is over the 65536 limit - ignored", (unsigned long long)count); return; }
    nvmtl_sparse_tile *tiles = calloc((size_t)count, sizeof *tiles);
    nvmtl_vk_sparse_blk *blk = calloc((size_t)count, sizeof *blk); uint64_t *keys = calloc((size_t)count, sizeof *keys); int *pages = calloc((size_t)count, sizeof *pages);
    if (!tiles || !blk || !keys || !pages) { free(tiles); free(blk); free(keys); free(pages); return; }
    const int n = nvmtl_sparse_tiles(si->w, si->h, 1, (uint32_t)mip, si->gran, org, size, tiles, (int)count);
    const BOOL map = mode == MTLSparseTextureMappingModeMap;
    @synchronized (heap) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const uint64_t key = ((uint64_t)(mip & 0xff) << 56) | ((uint64_t)(slice & 0xff) << 48) | ((uint64_t)tiles[i].ty << 24) | tiles[i].tx;
            NSNumber *have = t->_sparseTiles[@(key)];
            if (map == (have != nil)) continue;   // already mapped, or already unmapped
            int page = map ? nvmtl_page_alloc(&heap->_pool) : have.intValue;
            if (page < 0) { nvlog("updateTextureMapping: the sparse heap is full (%u pages) - the rest of the region stays unmapped", heap->_pool.npages); break; }
            blk[m] = (nvmtl_vk_sparse_blk){ (uint32_t)mip, (uint32_t)slice, tiles[i].x, tiles[i].y, 0, tiles[i].w, tiles[i].h, 1, (uint64_t)page * NVMTL_SPARSE_BLOCK_BYTES };
            keys[m] = key; pages[m] = page; m++;
        }
        for (int off = 0; off < m; off += 4096) {
            const int chunk = m - off < 4096 ? m - off : 4096;
            const int rc = nvmtl_vk_image_sparse_bind(&t->_i, map ? heap->_hm.mem : NULL, blk + off, (uint32_t)chunk, 0, 0);
            for (int k = off; k < off + chunk; k++) {
                if (rc == 0) { if (map) t->_sparseTiles[@(keys[k])] = @(pages[k]); else { [t->_sparseTiles removeObjectForKey:@(keys[k])]; nvmtl_page_free(&heap->_pool, (uint32_t)pages[k]); } }
                else if (map) nvmtl_page_free(&heap->_pool, (uint32_t)pages[k]);   // the bind failed: the page goes back
            }
        }
        heap->_used = (NSUInteger)heap->_pool.used * NVMTL_SPARSE_BLOCK_BYTES;
    }
    free(tiles); free(blk); free(keys); free(pages);
}
static id<MTLTexture> nvmtl_make_y422_texture(MTLTextureDescriptor *d, NVMTLTexture *t) {
    const char *on = getenv("NVMTL_YUV422");
    // On unless NVMTL_YUV422=0. Apple's drivers create both 4:2:2 formats for every process and CoreVideo hands camera
    // frames (2vuy, yuvs) to Metal as these textures; refusing them left a camera preview black.
    if (on && on[0] == '0') { static int said; if (!said++) nvlog("newTextureWithDescriptor: 4:2:2 pixel format %lu is switched off (NVMTL_YUV422=0) -> nil", (unsigned long)d.pixelFormat); return nil; }
    if (d.textureType != MTLTextureType2D || d.mipmapLevelCount != 1 || d.arrayLength > 1 || d.depth != 1 || d.sampleCount > 1 ||
        !d.width || !d.height || (d.width & 1u) || d.width > 16384 || d.height > 16384 ||
        (d.usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))) {
        nvlog("newTextureWithDescriptor: 4:2:2 texture refused (needs a 2D one-level texture of even width, sampled only): %lux%lu type %lu usage 0x%lx",
              (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.textureType, (unsigned long)d.usage);
        return nil; }
    if (nvmtl_vk_image_create_typed((uint32_t)d.width, (uint32_t)d.height, 37u, 4u, 0, 1, 0, 2u, 1u, &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); return nil; }
    nvmtl_alloc_ok();
    t->_q = nvmtl_device_queue(); t->_usage = d.usage; t->_y422 = (uint32_t)d.pixelFormat;
    t->_y422Raw = [NSMutableData dataWithLength:nvmtl_y422_row_bytes((uint32_t)d.width) * (size_t)d.height];
    nvmtl_texture_desc_swizzle(t, d);
    [t nvmtlY422Upload:0 rows:(uint32_t)d.height];
    nvlog("newTextureWithDescriptor: %lux%lu 4:2:2 format %lu as full-width RGBA8 -> %p", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.pixelFormat, (__bridge void *)t);
    return t;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d {
    if (nvmtl_vk_init()) return nil;
    if (d.textureType == MTLTextureTypeTextureBuffer) {
        extern int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8);
        uint32_t vkf = 0, bpp = 0; int a8 = 0;
        if (!nvmtl_vk_texel_on() || !d.width || nvmtl_pixfmt_public(d.pixelFormat, &vkf, &bpp, &a8) || !bpp) {
            nvlog("newTextureWithDescriptor: texture buffer %lu x fmt %lu not carried -> nil", (unsigned long)d.width, (unsigned long)d.pixelFormat); return nil; }
        id<MTLBuffer> b = [self newBufferWithLength:(NSUInteger)d.width * bpp options:d.resourceOptions];
        return b ? [b newTextureWithDescriptor:d offset:0 bytesPerRow:(NSUInteger)d.width * bpp] : nil;
    }
    if (nvmtl_alloc_blocked()) return nil;
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)NVMTL_SINCE(10.15, NSUInteger, d.hazardTrackingMode, 0) << MTLResourceHazardTrackingModeShift)
             | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fbo = nvmtl_desc_fbo(d);
    t->_fmt = d.pixelFormat;
    uint32_t dvk = 0, dasp = 0;
    if (nvmtl_depthfmt(d.pixelFormat, &dvk, &dasp) == 0) {
        t->_q = nvmtl_device_queue();
        const uint32_t dtt = (uint32_t)d.textureType, dms = (d.textureType == MTLTextureType2DMultisample || dtt == 8) ? (uint32_t)d.sampleCount : 1u;
        if (nvmtl_vk_depth_create_full((uint32_t)d.width, (uint32_t)d.height, dvk, dasp, dms, dtt,
                                       nvmtl_vk_layers_for_desc(dtt, (uint32_t)d.arrayLength, 1u), (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1), &t->_i)) { nvlog("depth texture FAILED (format %lu)", (unsigned long)d.pixelFormat); return nil; }
        t->_usage = d.usage;
        nvlog("newTextureWithDescriptor: %lux%lu DEPTH32F type %lu layers %u mips %u -> %p", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.textureType, t->_i.layers, t->_i.mips, (__bridge void *)t);
        return t;
    }
    if (nvmtl_y422_is_format((uint32_t)d.pixelFormat)) return nvmtl_make_y422_texture(d, t);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    const BOOL rbSwap = nvmtl_bgr10_storage_remap(d, &vkf);
    int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    if (d.textureType == MTLTextureType2DMultisample || d.textureType == MTLTextureType2DMultisampleArray) {
        if (d.mipmapLevelCount != 1 || d.depth != 1) { nvlog("newTextureWithDescriptor: invalid multisample color descriptor"); return nil; }
        if (wantStex) { static _Atomic unsigned long msw; const unsigned long k = atomic_fetch_add(&msw, 1) + 1;
            if (!(k & (k - 1))) nvlog("newTextureWithDescriptor: %lu multisample texture(s) asked for ShaderWrite - created like Apple (M1/D300 create them); no storage view", k); }
        if (nvmtl_vk_image_create_ms_full((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, (uint32_t)d.sampleCount, (uint32_t)d.textureType, (uint32_t)d.arrayLength, &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED (multisample)"); return nil; }
    } else
    if (nvmtl_vk_image_create_typed((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, a8, (uint32_t)d.mipmapLevelCount, wantStex, (uint32_t)d.textureType, nvmtl_vk_layers_for_desc((uint32_t)d.textureType, (uint32_t)d.arrayLength, (uint32_t)d.depth), &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED"); return nil; }
    nvmtl_alloc_ok();
    t->_q = nvmtl_device_queue();
    t->_stex = t->_i.storage == 1;
    t->_rbSwap = rbSwap;
    t->_usage = d.usage;
    if (wantStex && !t->_stex) { static unsigned long lost; lost++;
        if (!(lost & (lost - 1))) nvlog("newTextureWithDescriptor: pixel format %lu asked for ShaderWrite and NVK cannot make it a storage image — shader writes to it will be LOST (%lu texture(s) so far in this process)", (unsigned long)d.pixelFormat, lost); }
    nvmtl_texture_desc_swizzle(t, d);
    nvlog("newTextureWithDescriptor: %lux%lu%s -> %p", (unsigned long)d.width, (unsigned long)d.height, t->_stex ? " +storage" : "", (__bridge void *)t); return t; }

#include "nvmtl_surf_meta.h"

typedef struct { uint32_t magic, seed, gen; } nvmtl_vram_tag;
#define NVMTL_VRAM_MAGIC 0x564d5634u
static _Atomic unsigned long long g_surf_vram, g_surf_private;
static unsigned long long g_surfin_skip, g_surfin_copy;
static inline uint64_t nvmtl_surf_cookie(IOSurfaceRef surf)
{
    const uint64_t sz  = (uint64_t)IOSurfaceGetAllocSize(surf);
    const uint64_t bpr = (uint64_t)IOSurfaceGetBytesPerRow(surf);
    const uint64_t w   = (uint64_t)IOSurfaceGetWidth(surf);
    const uint64_t h   = (uint64_t)IOSurfaceGetHeight(surf);
    const uint64_t fmt = (uint64_t)IOSurfaceGetPixelFormat(surf);
    return sz ^ (bpr << 20) ^ (w << 36) ^ (h << 48) ^ (fmt << 12);
}
static nvrm_surf_meta_page *nvmtl_surf_meta_page(void)
{
    static nvrm_surf_meta_page *pg;
    static io_connect_t conn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *off = getenv("NVMTL_NO_SURF_SHM");
        if (off && *off && *off != '0') return;
        io_service_t svc = IOServiceGetMatchingService(NVMTL_IO_MAIN_PORT, IOServiceMatching("NVAccel"));
        uint32_t open_type = 0x4E560000u;
        if (!svc) {
            svc = IOServiceGetMatchingService(NVMTL_IO_MAIN_PORT, IOServiceMatching("NVRM"));
            open_type = 0;
        }
        if (!svc) return;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), open_type, &conn);
        if (kr != KERN_SUCCESS && open_type != 0) {
            IOObjectRelease(svc);
            svc = IOServiceGetMatchingService(NVMTL_IO_MAIN_PORT, IOServiceMatching("NVRM"));
            if (svc) kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
        }
        if (svc) IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || !conn) { conn = 0; return; }
        mach_vm_address_t addr = 0;
        mach_vm_size_t len = 0;
        kr = IOConnectMapMemory64(conn, NVRM_SURF_META_MEM_TYPE, mach_task_self(), &addr, &len, kIOMapAnywhere);
        if (kr != KERN_SUCCESS || !addr || len < NVRM_SURF_META_BYTES) {
            IOServiceClose(conn); conn = 0; return;
        }
        nvrm_surf_meta_page *cand = (nvrm_surf_meta_page *)(uintptr_t)addr;
        if (cand->hdr.magic != NVRM_SURF_META_MAGIC || cand->hdr.version != NVRM_SURF_META_VERSION ||
            cand->hdr.buckets != NVRM_SURF_META_BUCKETS || cand->hdr.ways != NVRM_SURF_META_WAYS) {
            IOConnectUnmapMemory64(conn, NVRM_SURF_META_MEM_TYPE, mach_task_self(), addr);
            IOServiceClose(conn); conn = 0; return;
        }
        pg = cand;
        nvlog("surface-meta SHM: mapped %llu KiB lock-free page from NVRM (0-trap VramAt/BusyAt)",
              (unsigned long long)(len >> 10));
    });
    return pg;
}
static inline nvrm_surf_meta_page *nvmtl_surf_meta_for(IOSurfaceRef surf, NSUInteger plane)
{
    if (!surf || plane != 0 || IOSurfaceGetPlaneCount(surf) > 1) return NULL;
    return nvmtl_surf_meta_page();
}
static inline uint32_t nvmtl_surf_meta_pageoff_gen(void)
{
    return nvmtl_sm_pageoff_gen(nvmtl_surf_meta_page());
}
static pid_t nvmtl_my_pid(void) {
    static pid_t p; static dispatch_once_t o;
    dispatch_once(&o, ^{ p = getpid(); });
    return p;
}
static const CFStringRef kNvmtlVramTagKeys[4] = {
    CFSTR("NVMTLVramAt:p0"), CFSTR("NVMTLVramAt:p1"), CFSTR("NVMTLVramAt:p2"), CFSTR("NVMTLVramAt:p3")
};
static CFStringRef nvmtl_vram_tag_key(NSUInteger plane) {
    return plane < 4 ? (CFStringRef)CFRetain(kNvmtlVramTagKeys[plane]) : CFStringCreateWithFormat(NULL, NULL, CFSTR("NVMTLVramAt:p%lu"), (unsigned long)plane);
}
static int nvmtl_vram_tag_current(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        nvrm_surf_meta_slot s;
        return nvmtl_sm_read(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf), &s)
            && (s.flags & NVRM_SM_FLAG_VRAM_VALID) && s.vram_seed == seed;
    }
    CFStringRef k = plane < 4 ? kNvmtlVramTagKeys[plane] : nvmtl_vram_tag_key(plane);
    CFTypeRef v = IOSurfaceCopyValue(surf, k);
    if (plane >= 4) CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    int ok = v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t;
    if (ok) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return ok && t.magic == NVMTL_VRAM_MAGIC && t.seed == seed;
}
static uint32_t nvmtl_vram_gen(IOSurfaceRef surf, NSUInteger plane)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        nvrm_surf_meta_slot s;
        if (nvmtl_sm_read(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf), &s) &&
            (s.flags & NVRM_SM_FLAG_VRAM_VALID)) return s.vram_gen;
        return 0;
    }
    CFStringRef k = plane < 4 ? kNvmtlVramTagKeys[plane] : nvmtl_vram_tag_key(plane);
    CFTypeRef v = IOSurfaceCopyValue(surf, k);
    if (plane >= 4) CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return t.magic == NVMTL_VRAM_MAGIC ? t.gen : 0;
}
static void nvmtl_vram_tag_write(IOSurfaceRef surf, NSUInteger plane, uint32_t seed, uint32_t gen)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        (void)nvmtl_sm_vram_update(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf),
                                   seed, gen, 2, (uint32_t)nvmtl_my_pid());
        return;
    }
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, gen };
    CFDataRef dd = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, dd); CFRelease(k); CFRelease(dd);
}
static uint32_t nvmtl_vram_tag_bump(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        return nvmtl_sm_vram_update(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf),
                                    seed, 0u, 1, (uint32_t)nvmtl_my_pid());
    }
    const uint32_t g = nvmtl_vram_gen(surf, plane) + 1; nvmtl_vram_tag_write(surf, plane, seed, g); return g;
}
static void nvmtl_vram_tag_set(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        (void)nvmtl_sm_vram_update(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf),
                                   seed, 0u, 0, (uint32_t)nvmtl_my_pid());
        return;
    }
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, nvmtl_vram_gen(surf, plane) };
    CFDataRef d = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, d); CFRelease(k); CFRelease(d);
}
typedef struct { uint32_t magic, done; uint64_t stamp_ns, seq; int32_t pid; uint32_t pad; } nvmtl_busy_tag;
#define NVMTL_BUSY_MAGIC 0x4255535au
#define NVMTL_BUSY_WAIT_NS  (12ull * 1000 * 1000)
#define NVMTL_BUSY_STALE_NS (100ull * 1000 * 1000)
#define NVMTL_BUSY_POLL_US 100
static uint64_t nvmtl_busy_wait_limit_ns(void)
{
    static uint64_t lim; static dispatch_once_t once;
    dispatch_once(&once, ^{
        uint64_t ms = 12;
        const char *e = getenv("NVMTL_BUSY_WAIT_MS");
        if (e && *e) {
            unsigned long long v = strtoull(e, NULL, 10);
            if (v >= 1 && v <= 100) ms = (uint64_t)v;
        }
        lim = ms * 1000000ull;
    });
    return lim;
}
static const CFStringRef kNvmtlBusyKeys[4] = {
    CFSTR("NVMTLBusyAt:p0"), CFSTR("NVMTLBusyAt:p1"), CFSTR("NVMTLBusyAt:p2"), CFSTR("NVMTLBusyAt:p3")
};
static CFStringRef nvmtl_busy_key(NSUInteger plane) {
    return plane < 4 ? (CFStringRef)CFRetain(kNvmtlBusyKeys[plane]) : CFStringCreateWithFormat(NULL, NULL, CFSTR("NVMTLBusyAt:p%lu"), (unsigned long)plane);
}
static int nvmtl_busy_read(IOSurfaceRef surf, NSUInteger plane, nvmtl_busy_tag *out)
{
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        nvrm_surf_meta_slot s;
        if (!nvmtl_sm_read(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf), &s) ||
            !(s.flags & NVRM_SM_FLAG_BUSY_VALID)) return 0;
        if (out) {
            out->magic = NVMTL_BUSY_MAGIC;
            out->done = (s.flags & NVRM_SM_FLAG_BUSY_DONE) ? 1u : 0u;
            out->stamp_ns = s.busy_stamp_ns;
            out->seq = s.busy_seq;
            out->pid = s.busy_pid;
            out->pad = 0;
        }
        return 1;
    }
    CFStringRef k = plane < 4 ? kNvmtlBusyKeys[plane] : nvmtl_busy_key(plane);
    CFTypeRef v = IOSurfaceCopyValue(surf, k);
    if (plane >= 4) CFRelease(k);
    nvmtl_busy_tag t = { 0, 0, 0, 0, 0, 0 };
    int ok = v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t;
    if (ok) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    ok = ok && t.magic == NVMTL_BUSY_MAGIC;
    if (ok && out) *out = t;
    return ok;
}
static void nvmtl_busy_write(IOSurfaceRef surf, NSUInteger plane, uint64_t seq, int done)
{
    const uint64_t stamp = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    const int32_t me = (int32_t)nvmtl_my_pid();
    nvrm_surf_meta_page *pg = nvmtl_surf_meta_for(surf, plane);
    if (pg) {
        nvmtl_sm_busy_update(pg, (uint32_t)IOSurfaceGetID(surf), 0u, nvmtl_surf_cookie(surf), me, seq, stamp, done);
        return;
    }
    nvmtl_busy_tag t = { NVMTL_BUSY_MAGIC, (uint32_t)done, stamp, seq, me, 0 };
    CFDataRef d = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_busy_key(plane);
    IOSurfaceSetValue(surf, k, d); CFRelease(k); CFRelease(d);
}
static int nvmtl_busy_probe(IOSurfaceRef surf, NSUInteger plane, int *done_out)
{
    nvmtl_busy_tag t;
    if (!nvmtl_busy_read(surf, plane, &t) || t.pid == (int32_t)nvmtl_my_pid()) {
        if (done_out) *done_out = 0;
        return 0;
    }
    if (done_out) *done_out = (t.done != 0);
    return 1;
}
static int nvmtl_busy_foreign(IOSurfaceRef surf, NSUInteger plane)
{
    return nvmtl_busy_probe(surf, plane, NULL);
}
static void nvmtl_busy_wait(IOSurfaceRef surf, NSUInteger plane)
{
    nvmtl_busy_tag t;
    const int32_t me = (int32_t)nvmtl_my_pid();
    if (!nvmtl_busy_read(surf, plane, &t) || t.done || t.pid == me) return;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (t.stamp_ns <= t0 && t0 - t.stamp_ns > NVMTL_BUSY_STALE_NS) return;
    const uint64_t wait_limit = nvmtl_busy_wait_limit_ns();
    unsigned polls = 0;
    for (;;) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        const uint64_t elapsed = now - t0;
        if (elapsed < 100000ull) {
            for (int spin = 0; spin < 32; spin++) __asm__ __volatile__("pause" ::: "memory");
        } else {
            usleep(elapsed < 1000000ull ? 25u : NVMTL_BUSY_POLL_US);
            polls++;
        }
        if (!nvmtl_busy_read(surf, plane, &t) || t.done || t.pid == me) return;
        if (polls && (polls & 7u) == 0 && t.pid > 0 && kill(t.pid, 0) != 0 && errno == ESRCH) return;
        const uint64_t now2 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (now2 - t0 > wait_limit || (t.stamp_ns <= now2 && now2 - t.stamp_ns > NVMTL_BUSY_STALE_NS)) return;
    }
}
// Shared family-VRAM imports (nvmtl_import_cache.h). OFF unless NVMTL_SURF_IMPORT_CACHE=1: it is proven by
// tools/test_import_cache.c, but its effect on screen capture has to be measured on a card before it is the default.
// nitro-perf v6: Each live cache slot retains IOSurfaceRef via CFRetain(surf) until evicted/expired, preventing XNU
// IOSurfaceRoot from recycling the IOSurfaceID while cached and eliminating per-hit IOSurfaceCopyValue/SetValue IOKit traps.
// It also caches the last known-current plane-0 VRAM seed to skip redundant nvmtl_vram_tag_current traps on unchanged frames.
#include "nvmtl_import_cache.h"
#include <os/lock.h>
typedef struct {
    nvk_buffer buf;
    IOSurfaceRef surf;
    void *surf_sync;
    uint32_t vram_seed;
    uint8_t vram_seed_ok;
} nvmtl_ic_val;
_Static_assert(sizeof(nvmtl_ic_val) <= NVMTL_IC_PAYLOAD, "an import cache slot must hold nvmtl_ic_val");
static id nvmtl_surface_sync_for(IOSurfaceRef surf, NSUInteger plane);
static nvmtl_ic g_ic;
static os_unfair_lock g_ic_lock = OS_UNFAIR_LOCK_INIT;
static uint64_t nvmtl_ic_env_u64(const char *name, uint64_t def)
{
    const char *e = getenv(name); if (!e || !*e) return def;
    char *end; const unsigned long long v = strtoull(e, &end, 10); return end == e ? def : v;
}
static int nvmtl_ic_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SURF_IMPORT_CACHE"); on = e && e[0] == '1';
                  nvlog("family VRAM import cache %s (NVMTL_SURF_IMPORT_CACHE=%s)", on ? "on" : "off", e ?: "unset"); }
    return on;
}
static uint64_t nvmtl_ic_idle_ns(void)
{
    static uint64_t v; static dispatch_once_t o;
    dispatch_once(&o, ^{
        const char *pn = getprogname();
        const uint64_t def_ms = (pn && strcmp(pn, "WindowServer") == 0) ? 10000ull : 2000ull;
        v = nvmtl_ic_env_u64("NVMTL_SURF_IMPORT_CACHE_IDLE_MS", def_ms) * 1000000ull;
    });
    return v;
}
static uint64_t nvmtl_ic_max_bytes(void)
{
    static uint64_t v; static dispatch_once_t o;
    dispatch_once(&o, ^{ v = nvmtl_ic_env_u64("NVMTL_SURF_IMPORT_CACHE_MAX_MB", nvmtl_vk_vram_bytes() >= (8ull << 30) ? 96 : 64) << 20; });
    return v;
}
static size_t nvmtl_ic_budget_bytes(void)
{
    static size_t v; static dispatch_once_t o;
    dispatch_once(&o, ^{
        const char *pn = getprogname();
        const int is_ws = pn && strcmp(pn, "WindowServer") == 0;
        const int small_vram = nvmtl_vk_vram_bytes() < (6ull << 30);
        // nitro-perf v12: caching family-VRAM imports allocates 0 bytes of new VRAM (only GPU VA table entries).
        // WindowServer reaches ~400+ MiB, and Chromium/Electron/Firefox GPU helpers routinely hold 100-250 MiB of
        // active PDF/web IOSurface tiles — capping them at 64 MiB forced continuous ic-reap + re-import thrash.
        const uint64_t def_mb = small_vram ? (is_ws ? 640 : 256) : (is_ws ? 768 : 384);
        v = (size_t)(nvmtl_ic_env_u64("NVMTL_SURF_IMPORT_CACHE_BUDGET_MB", def_mb) << 20);
    });
    return v;
}
static dispatch_queue_t nvmtl_ic_reap_queue(void)
{
    static dispatch_queue_t q; static dispatch_once_t o;
    dispatch_once(&o, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        q = dispatch_queue_create("com.nullmoth.nvmtl.ic-reap", attr);
    });
    return q;
}
// nitro-perf v5: Shared-VRAM surface alias VkImage/VkImageView park.
// WindowServer wraps the same shared-VRAM IOSurfaces every 144 Hz frame. Parking the linear alias
// VkImage/VkImageView on dealloc (exclusive ownership, keyed by vb.buf + vb.mem + geometry/format)
// eliminates steady-state per-frame vkCreateImage/vkBindImageMemory/vkCreateImageView/vkDestroyImage churn.
// Every parked alias is purged BEFORE its backing nvk_buffer is destroyed (nvmtl_ic_destroy_*).
#define NVMTL_IC_IMG_PARK_SLOTS 512
typedef struct {
    void *vbuf, *vmem;
    uint32_t key[7];   /* w, h, vkf, bpp, a8, wantStex, row */
    nvk_image img;
} nvmtl_ic_img_entry;
static nvmtl_ic_img_entry g_ic_img_park[NVMTL_IC_IMG_PARK_SLOTS];
static uint32_t g_ic_img_park_n;
static os_unfair_lock g_ic_img_lock = OS_UNFAIR_LOCK_INIT;
static int nvmtl_ic_img_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_SURF_IMG_CACHE"); on = !(e && *e && *e != '0'); }
    return on;
}
static int nvmtl_ic_img_take(void *vbuf, void *vmem, const uint32_t key[7], nvk_image *out)
{
    if (!nvmtl_ic_img_on() || !vbuf || !vmem) return -1;
    int got = -1;
    os_unfair_lock_lock(&g_ic_img_lock);
    for (uint32_t i = g_ic_img_park_n; i-- > 0; ) {
        nvmtl_ic_img_entry *p = &g_ic_img_park[i];
        if (p->vbuf != vbuf || p->vmem != vmem || memcmp(p->key, key, sizeof p->key) != 0) continue;
        *out = p->img;
        out->hz_ut = 0;
        if (i + 1 < g_ic_img_park_n) memmove(p, p + 1, (size_t)(g_ic_img_park_n - i - 1) * sizeof *p);
        g_ic_img_park_n--;
        got = 0;
        break;
    }
    os_unfair_lock_unlock(&g_ic_img_lock);
    if (got == 0) nvmtl_vk_image_recycled(out);
    return got;
}
static void nvmtl_ic_img_purge(void *vbuf)
{
    nvk_image gone[NVMTL_IC_IMG_PARK_SLOTS];
    uint32_t ng = 0;
    os_unfair_lock_lock(&g_ic_img_lock);
    uint32_t w = 0;
    for (uint32_t i = 0; i < g_ic_img_park_n; i++) {
        if (!vbuf || g_ic_img_park[i].vbuf == vbuf) gone[ng++] = g_ic_img_park[i].img;
        else g_ic_img_park[w++] = g_ic_img_park[i];
    }
    g_ic_img_park_n = w;
    os_unfair_lock_unlock(&g_ic_img_lock);
    for (uint32_t i = 0; i < ng; i++) nvmtl_vk_image_destroy(&gone[i]);
}
static void nvmtl_ic_img_try_park(const nvk_buffer *vb, nvk_image *img, const uint32_t key[7])
{
    if (!nvmtl_ic_img_on() || !vb || !vb->buf || !vb->mem || !img || !img->img) return;
    // Only park if g_ic actively owns vb->buf (refs >= 1, not stale) so nvmtl_ic_destroy_* is guaranteed to purge it.
    int owned = 0;
    os_unfair_lock_lock(&g_ic_lock);
    for (int i = 0; i < NVMTL_IC_SLOTS; i++) {
        if (g_ic.s[i].id == (uintptr_t)vb->buf) { owned = !g_ic.s[i].stale && g_ic.s[i].refs > 0; break; }
    }
    os_unfair_lock_unlock(&g_ic_lock);
    if (!owned) return;

    nvmtl_vk_image_parked(img);
    nvk_image ev; int evict = 0;
    os_unfair_lock_lock(&g_ic_img_lock);
    if (g_ic_img_park_n >= NVMTL_IC_IMG_PARK_SLOTS) {
        ev = g_ic_img_park[0].img; evict = 1;
        memmove(&g_ic_img_park[0], &g_ic_img_park[1], (NVMTL_IC_IMG_PARK_SLOTS - 1) * sizeof g_ic_img_park[0]);
        g_ic_img_park_n--;
    }
    nvmtl_ic_img_entry *p = &g_ic_img_park[g_ic_img_park_n++];
    p->vbuf = vb->buf; p->vmem = vb->mem;
    memcpy(p->key, key, sizeof p->key);
    p->img = *img;
    os_unfair_lock_unlock(&g_ic_img_lock);
    memset(img, 0, sizeof *img);
    if (evict) nvmtl_vk_image_destroy(&ev);
}
static void nvmtl_ic_destroy_all(unsigned char (*gone)[NVMTL_IC_PAYLOAD], int n)
{
    for (int i = 0; i < n; i++) {
        nvmtl_ic_val v;
        memcpy(&v, gone[i], sizeof v);
        nvmtl_ic_img_purge(v.buf.buf);
        nvmtl_vk_buffer_destroy(&v.buf);
        if (v.surf_sync) CFRelease(v.surf_sync);
        if (v.surf) CFRelease(v.surf);
    }
}
// Offload RM free ioctls and IOSurface releases for expired/evicted surface imports off WindowServer's compositor thread.
static void nvmtl_ic_destroy_async(unsigned char (*gone)[NVMTL_IC_PAYLOAD], int n)
{
    if (n <= 0) return;
    nvmtl_ic_val *vals = (nvmtl_ic_val *)malloc((size_t)n * sizeof *vals);
    if (!vals) { nvmtl_ic_destroy_all(gone, n); return; }
    for (int i = 0; i < n; i++) memcpy(&vals[i], gone[i], sizeof vals[i]);
    dispatch_async(nvmtl_ic_reap_queue(), ^{
        for (int i = 0; i < n; i++) {
            nvmtl_ic_img_purge(vals[i].buf.buf);
            nvmtl_vk_buffer_destroy(&vals[i].buf);
            if (vals[i].surf_sync) CFRelease(vals[i].surf_sync);
            if (vals[i].surf) CFRelease(vals[i].surf);
        }
        free(vals);
    });
}
static _Atomic uint64_t g_ic_next_expire;
static void nvmtl_ic_expire_now(void)
{
    unsigned char gone[32][NVMTL_IC_PAYLOAD];
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t idle = nvmtl_ic_idle_ns();
    int n;
    do {
        os_unfair_lock_lock(&g_ic_lock);
        n = nvmtl_ic_expire(&g_ic, now, idle, 0, gone, 32);
        os_unfair_lock_unlock(&g_ic_lock);
        if (n > 0) nvmtl_ic_destroy_async(gone, n);
    } while (n == 32);
}
static void nvmtl_ic_flush_pressure(int critical)
{
    if (!nvmtl_ic_on()) return;
    nvmtl_ic_img_purge(NULL);
    unsigned char gone[32][NVMTL_IC_PAYLOAD];
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t idle = critical ? 0 : (nvmtl_ic_idle_ns() / 2);
    int n;
    do {
        os_unfair_lock_lock(&g_ic_lock);
        n = nvmtl_ic_expire(&g_ic, now, idle, critical, gone, 32);
        os_unfair_lock_unlock(&g_ic_lock);
        if (n > 0) {
            if (critical) nvmtl_ic_destroy_all(gone, n);
            else nvmtl_ic_destroy_async(gone, n);
        }
    } while (n == 32);
}
static void nvmtl_ic_note_vram_seed(void *vbuf, uint32_t seed)
{
    if (!vbuf || !nvmtl_ic_on()) return;
    os_unfair_lock_lock(&g_ic_lock);
    for (int i = 0; i < NVMTL_IC_SLOTS; i++) {
        nvmtl_ic_slot *e = &g_ic.s[i];
        if (e->id == (uintptr_t)vbuf && !e->stale) {
            nvmtl_ic_val v;
            memcpy(&v, e->payload, sizeof v);
            v.vram_seed = seed;
            v.vram_seed_ok = 1;
            memcpy(e->payload, &v, sizeof v);
            break;
        }
    }
    os_unfair_lock_unlock(&g_ic_lock);
}
// The plane-0 family VRAM of `surf` as a buffer: the shared import when the cache is on and has one, else a new import.
// Release with nvmtl_ic_put. 0 = ok.
static int nvmtl_ic_get(IOSurfaceRef surf, size_t need, nvk_buffer *out, uint32_t *cached_seed, int *has_cached_seed, id __strong *cached_sync)
{
    if (has_cached_seed) *has_cached_seed = 0;
    if (cached_sync) *cached_sync = nil;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (!nvmtl_ic_on() || need > nvmtl_ic_max_bytes()) return nvmtl_vk_surface_vram(sid, 0, need, out);
    // Holding CFRetain(surf) inside the live cache slot prevents XNU IOSurfaceRoot from recycling sid
    // until after the slot is removed from g_ic, so a zero-trap user-space geometry cookie suffices.
    const uint64_t cookie = (uint64_t)IOSurfaceGetAllocSize(surf) ^ ((uint64_t)IOSurfaceGetBytesPerRow(surf) << 32);
    nvmtl_ic_val val;
    os_unfair_lock_lock(&g_ic_lock);
    const int hit = nvmtl_ic_acquire(&g_ic, sid, need, cookie, &val, sizeof val);
    os_unfair_lock_unlock(&g_ic_lock);
    if (hit) {
        *out = val.buf;
        if (has_cached_seed && val.vram_seed_ok) {
            *has_cached_seed = 1;
            if (cached_seed) *cached_seed = val.vram_seed;
        }
        if (cached_sync && val.surf_sync) *cached_sync = (__bridge id)val.surf_sync;
        return 0;
    }
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t next_exp = atomic_load_explicit(&g_ic_next_expire, memory_order_relaxed);
    if (now >= next_exp && atomic_compare_exchange_strong(&g_ic_next_expire, &next_exp, now + 500000000ull))
        nvmtl_ic_expire_now();
    if (nvmtl_vk_surface_vram(sid, 0, need, out)) return -1;
    memset(&val, 0, sizeof val);
    val.buf = *out;
    val.surf = (IOSurfaceRef)CFRetain(surf);
    id syncMon = nvmtl_surface_sync_for(surf, 0);
    val.surf_sync = syncMon ? (void *)CFBridgingRetain(syncMon) : NULL;
    unsigned char evicted[NVMTL_IC_PAYLOAD], budget_gone[16][NVMTL_IC_PAYLOAD]; uintptr_t evicted_id = 0; int nb = 0;
    os_unfair_lock_lock(&g_ic_lock);
    const int kept = nvmtl_ic_insert(&g_ic, sid, need, cookie, (uintptr_t)out->buf, &val, sizeof val, evicted, &evicted_id);
    nb = nvmtl_ic_evict_budget(&g_ic, nvmtl_ic_budget_bytes(), budget_gone, 16);
    os_unfair_lock_unlock(&g_ic_lock);
    if (!kept) {
        if (val.surf_sync) CFRelease(val.surf_sync);
        CFRelease(val.surf);
    }
    if (cached_sync) *cached_sync = syncMon;
    if (evicted_id) nvmtl_ic_destroy_async(&evicted, 1);
    if (nb) nvmtl_ic_destroy_async(budget_gone, nb);
    return 0;
}
// A wrapper lets go of its buffer: 1 = the cache owns it now, 0 = it was never cached (destroy it).
static int nvmtl_ic_put(nvk_buffer *b)
{
    unsigned char gone[NVMTL_IC_PAYLOAD];
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    os_unfair_lock_lock(&g_ic_lock);
    const int r = nvmtl_ic_release(&g_ic, (uintptr_t)b->buf, now, gone);
    os_unfair_lock_unlock(&g_ic_lock);
    if (r == 2) nvmtl_ic_destroy_async(&gone, 1);
    if (r) memset(b, 0, sizeof *b);
    uint64_t next_exp = atomic_load_explicit(&g_ic_next_expire, memory_order_relaxed);
    if (now >= next_exp && atomic_compare_exchange_strong(&g_ic_next_expire, &next_exp, now + 1000000000ull))
        nvmtl_ic_expire_now();
    return r != 0;
}
static int nvmtl_surface_image_create(NVMTLTexture *t, IOSurfaceRef surf, NSUInteger plane, uint32_t w, uint32_t h,
                                      uint32_t vkf, uint32_t bpp, int a8, int stex)
{
    if (surf && plane == 0 && IOSurfaceGetPlaneCount(surf) <= 1 && nvmtl_vk_surface_share_on()) {
        size_t row = IOSurfaceGetBytesPerRow(surf), sh = IOSurfaceGetHeight(surf);
        if ((size_t)w * (bpp ? bpp : 4) <= row && h <= sh && row % 32 == 0) {
            nvk_buffer vb;
            uint32_t cseed = 0; int has_cseed = 0;
            id cached_sync = nil;
            if (!nvmtl_ic_get(surf, row * h, &vb, &cseed, &has_cseed, &cached_sync)) {
                const uint32_t ikey[7] = { w, h, vkf, bpp, (uint32_t)(a8 != 0), (uint32_t)(stex != 0), (uint32_t)row };
                if (!nvmtl_ic_img_take(vb.buf, vb.mem, ikey, &t->_i) ||
                    !nvmtl_vk_image_create_buffer_alias(w, h, vkf, bpp, a8, stex, 1, &vb, 0, row, &t->_i)) {
                    memcpy(t->_pkey, ikey, sizeof ikey);
                    t->_vramBuf = vb; t->_vramOn = YES;
                    if (cached_sync) t->_surfSync = cached_sync;
                    const unsigned long long nv = atomic_fetch_add_explicit(&g_surf_vram, 1, memory_order_relaxed) + 1;
                    uint32_t seed = IOSurfaceGetSeed(surf);
                    int current = (has_cseed && cseed == seed) ? 1 : nvmtl_vram_tag_current(surf, 0, seed);
                    if (current) {
                        t->_surfSeed = seed; t->_surfSynced = YES;
                        if (!has_cseed || cseed != seed) nvmtl_ic_note_vram_seed(vb.buf, seed);
                    }
                    static _Atomic unsigned n; const unsigned k = atomic_fetch_add_explicit(&n, 1, memory_order_relaxed);
                    if (k < 8 || k % 2000 == 0)
                        nvlog("item 7: surface %u %ux%u pitch %zu -> the family's VRAM%s (vram %llu, private %llu)", (unsigned)IOSurfaceGetID(surf),
                              w, h, row, current ? ", already current (no upload)" : "", nv, atomic_load_explicit(&g_surf_private, memory_order_relaxed));
                    return 0;
                }
                if (!nvmtl_ic_put(&vb)) nvmtl_vk_buffer_destroy(&vb);
            }
        }
    }
    atomic_fetch_add_explicit(&g_surf_private, 1, memory_order_relaxed);
    // A private image stands for the whole surface: wrappers that read it and wrappers that write it must share ONE image
    // (nvmtlNewSurfaceTexture caches it), or what one writes the other never sees. So it is made writable whenever the
    // format can be, whatever the first wrapper asked for.
    if (!stex && nvmtl_vk_format_is_storage(vkf)) stex = 1;
    if (surf) {
        const size_t prow = IOSurfaceGetBytesPerRow(surf), pplanes = IOSurfaceGetPlaneCount(surf);
        nvlog("item 7: surface %u %ux%u plane %lu -> a private image, copied in and out (%s; row %zu bytes, %zu plane(s))",
              (unsigned)IOSurfaceGetID(surf), w, h, (unsigned long)plane,
              (plane != 0 || pplanes > 1) ? "more than one plane" : ((size_t)w * (bpp ? bpp : 4) > prow || h > IOSurfaceGetHeight(surf)) ? "image larger than the surface"
              : (prow % 32) ? "the row is not a multiple of 32 bytes" : "the family VRAM could not be used", prow, pplanes);
    }
    return nvmtl_vk_image_create_typed(w, h, vkf, bpp, a8, 1, stex, 2u, 1u, &t->_i);
}

// A CAMetalLayer drawable with framebufferOnly=NO is, on real Metal, usable as a render target AND a compute/Core Image
// destination. QuartzCore hands this driver a descriptor whose usage is only ShaderRead for it, so Core Image refuses the
// texture ("texture usage must include MTLTextureUsageShaderWrite") and Photo Booth's preview stays black. The surface's
// image is already writable whenever its format allows (see nvmtl_surface_image_create), so say so.
// WindowServer keeps the usage it asked for: it wraps hundreds of surfaces a second, none of them Core Image targets.
static NSUInteger nvmtl_surface_usage(NSUInteger usage, BOOL fbo, BOOL storage) {
    // Unknown permits shader writes too. Adding only ShaderRead/RenderTarget to a
    // non-storage surface would forbid its optimal-tiled storage twin below
    // (ImageIO's RGBA16Unorm outputs), silently sending those writes to a dummy.
    if (usage == MTLTextureUsageUnknown) return usage;
    static int ws = -1;
    if (ws < 0) { const char *me = getprogname(); ws = me && !strcmp(me, "WindowServer"); }
    if (!fbo && !ws) {
        usage |= MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if (storage) usage |= MTLTextureUsageShaderWrite;
    }
    return usage;
}

static os_unfair_lock g_surf_sync_lock = OS_UNFAIR_LOCK_INIT;
static NSMapTable *g_surf_sync_monitors;
static id nvmtl_surface_sync_for(IOSurfaceRef surf, NSUInteger plane) {
    NSNumber *key = @(((unsigned long long)IOSurfaceGetID(surf) << 8) | ((unsigned long long)plane & 0xff));
    os_unfair_lock_lock(&g_surf_sync_lock);
    if (!g_surf_sync_monitors) g_surf_sync_monitors = [NSMapTable strongToWeakObjectsMapTable];
    id monitor = [g_surf_sync_monitors objectForKey:key];
    if (!monitor) {
        monitor = [NSObject new];
        [g_surf_sync_monitors setObject:monitor forKey:key];
    }
    os_unfair_lock_unlock(&g_surf_sync_lock);
    return monitor;
}

static char nvmtl_surface_cache_key;
static os_unfair_lock g_surf_priv_lock = OS_UNFAIR_LOCK_INIT;
static _Atomic uint64_t g_surf_priv_bloom;
static inline uint64_t nvmtl_sid_bloom_bit(uint32_t sid) {
    return 1ull << ((sid ^ (sid >> 6)) & 63u);
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surf plane:(NSUInteger)plane {
    return [self nvmtlNewSurfaceTexture:d surface:surf plane:plane cache:nil];
}
- (id<MTLTexture>)nvmtlNewSurfaceTexture:(MTLTextureDescriptor *)d surface:(IOSurfaceRef)surf plane:(NSUInteger)plane cache:(NSMapTable *)cache {
    if (nvmtl_vk_init()) return nil;
    size_t w = d.width, h = d.height;
    if (!w || !h || w > UINT32_MAX || h > UINT32_MAX) return nil;
    if (surf && plane >= MAX((size_t)1, IOSurfaceGetPlaneCount(surf))) return nil;
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)NVMTL_SINCE(10.15, NSUInteger, d.hazardTrackingMode, 0) << MTLResourceHazardTrackingModeShift)
             | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fbo = nvmtl_desc_fbo(d);
    t->_fmt = d.pixelFormat;
    if (nvmtl_y422_is_format((uint32_t)d.pixelFormat)) {   // a video frame: decoded on use, never cached or written back
        if (!surf || w != IOSurfaceGetWidthOfPlane(surf, (uint32_t)plane) || h != IOSurfaceGetHeightOfPlane(surf, (uint32_t)plane)) { nvlog("4:2:2 texture over an IOSurface plane: size mismatch or no surface - nil"); return nil; }
        id<MTLTexture> made = nvmtl_make_y422_texture(d, t);
        if (made) { t->_y422Surf = (IOSurfaceRef)CFRetain(surf); t->_y422Plane = plane; }
        return made;
    }
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    int wantStex = (d.usage & MTLTextureUsageShaderWrite) != 0;
    NSArray *key = nil;
    NVMTLTexture *backing = nil;
    const uint32_t sid = surf ? (uint32_t)IOSurfaceGetID(surf) : 0u;
    if (surf && (atomic_load_explicit(&g_surf_priv_bloom, memory_order_acquire) & nvmtl_sid_bloom_bit(sid))) {
        os_unfair_lock_lock(&g_surf_priv_lock);
        if (!cache) cache = objc_getAssociatedObject(self, &nvmtl_surface_cache_key);
        if (cache && cache.count > 0) {
            key = @[@(sid), @(plane), @(w), @(h), @(d.pixelFormat), @(t->_ropt), @(t->_fbo)];
            backing = [cache objectForKey:key];
        }
        os_unfair_lock_unlock(&g_surf_priv_lock);
    }
    // Failed BAR imports use a private image. Repeated wrappers of the same
    // surface must share that image, just as successful family imports do,
    // whether a wrapper reads it or writes it (the image is made writable).
    // Weak entries do not pin the image after the application's last wrapper.
    if (backing && !backing->_vramOn) {
        NVMTLTexture *alias = (NVMTLTexture *)[backing newTextureViewWithPixelFormat:d.pixelFormat];
        if (alias) {
            alias->_viewParent = nil; alias->_usage = nvmtl_surface_usage(d.usage, t->_fbo, alias->_stex); alias->_ropt = t->_ropt; alias->_fbo = t->_fbo;
            nvmtl_texture_desc_swizzle(alias, d);
            return alias;
        }
    }
    if (nvmtl_surface_image_create(t, surf, plane, (uint32_t)w, (uint32_t)h, vkf, bpp, a8, wantStex)) {
        nvlog("newTextureWithDescriptor:iosurface:plane: image create FAILED (%zux%zu)", w, h); return nil; }
    t->_q = nvmtl_device_queue();
    t->_surf = surf;
    if (surf) {
        CFRetain(surf);
        t->_surfOwned = YES;
        int busyDone = 0;
        if (nvmtl_busy_probe(surf, plane, &busyDone)) {
            t->_clientWritten = YES;
            t->_busyDoneAtWrap = (busyDone != 0);
        } else {
            t->_busyDoneAtWrap = YES;
        }
        if (!t->_surfSync) t->_surfSync = nvmtl_surface_sync_for(surf, plane);
    }
    t->_plane = plane;
    t->_fmt = d.pixelFormat;
    t->_stex = t->_i.storage == 1;
    t->_usage = nvmtl_surface_usage(d.usage, t->_fbo, t->_stex);
    nvmtl_texture_desc_swizzle(t, d);
    if (surf && !t->_vramOn) {
        if (!key) key = @[@(sid), @(plane), @(w), @(h), @(d.pixelFormat), @(t->_ropt), @(t->_fbo)];
        NVMTLTexture *won = nil;
        os_unfair_lock_lock(&g_surf_priv_lock);
        if (!cache) {
            cache = objc_getAssociatedObject(self, &nvmtl_surface_cache_key);
            if (!cache) {
                cache = [NSMapTable strongToWeakObjectsMapTable];
                objc_setAssociatedObject(self, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            }
        }
        NVMTLTexture *existing = [cache objectForKey:key];
        if (existing && !existing->_vramOn) won = existing;
        else [cache setObject:t forKey:key];
        atomic_fetch_or_explicit(&g_surf_priv_bloom, nvmtl_sid_bloom_bit(sid), memory_order_release);
        os_unfair_lock_unlock(&g_surf_priv_lock);
        if (won) {
            NVMTLTexture *alias = (NVMTLTexture *)[won newTextureViewWithPixelFormat:d.pixelFormat];
            if (alias) {
                alias->_viewParent = nil; alias->_usage = nvmtl_surface_usage(d.usage, t->_fbo, alias->_stex); alias->_ropt = t->_ropt; alias->_fbo = t->_fbo;
                nvmtl_texture_desc_swizzle(alias, d);
                return alias;
            }
        }
    }
    nvlog("newTextureWithDescriptor:iosurface:%p plane:%lu -> %p (%zux%zu fmt %lu)",
          (void *)surf, (unsigned long)plane, (__bridge void *)t, w, h, (unsigned long)d.pixelFormat);
    return t; }

- (id<MTLLibrary>)nvmtlNewLibraryWithSPIRV:(NSDictionary<NSString *, NSData *> *)fns {
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns;
    nvlog("library from SPIR-V: %lu functions", (unsigned long)fns.count); return lib; }

static id nvmtl_fail(NSError **err, NSString *why) {
    nvlog("%s", why ? why.UTF8String : "(no reason given)");
    if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                    userInfo:@{ NSLocalizedDescriptionKey: why ?: @"failed" }];
    return nil;
}

- (id<MTLLibrary>)nvmtlAppleTwinOf:(NVMTLLibrary *)lib {
    if (![lib isKindOfClass:[NVMTLLibrary class]]) return nil;
    @synchronized (lib) { return [self nvmtlAppleTwinOfLocked:lib]; }
}
- (id<MTLLibrary>)nvmtlAppleTwinOfLocked:(NVMTLLibrary *)lib {
    if (lib->_twinTried) return lib->_appleTwin;
    lib->_twinTried = YES;
    static NSMapTable *twinByKey, *twinByFile; static dispatch_once_t twinOnce;
    dispatch_once(&twinOnce, ^{ twinByKey = [NSMapTable strongToWeakObjectsMapTable]; twinByFile = [NSMapTable strongToWeakObjectsMapTable]; });
    NSData *libKey = objc_getAssociatedObject(lib, &gNVMTLLibKeyAssoc), *ckey = getenv("NVMTL_NO_TWINMEMO") ? nil : libKey;
    if (ckey) {
        id t; @synchronized (twinByKey) { t = [twinByKey objectForKey:ckey]; }
        if (t) { lib->_appleTwin = t; nvlog("apple twin: shared by content key -> %s", object_getClassName(t)); return t; }
    }
    NSArray *file = getenv("NVMTL_NO_TWINURL") ? nil : objc_getAssociatedObject(lib, &gNVMTLLibFileAssoc);
    if (file.count == 2 && libKey && [file[1] length] == sizeof(struct stat)) {
        NSString *fp = file[0]; NSData *then = file[1]; struct stat now; char rp[PATH_MAX];
        Class ub = class_getSuperclass(object_getClass(self));
        NSString *byPath = [@"p:" stringByAppendingString:realpath(fp.fileSystemRepresentation, rp) ? @(rp) : fp];
        NSString *byIno = [NSString stringWithFormat:@"i:%llu:%llu", (unsigned long long)((const struct stat *)then.bytes)->st_dev,
                           (unsigned long long)((const struct stat *)then.bytes)->st_ino];
        id live = nil; NSData *liveKey = nil;
        if (!getenv("NVMTL_TWINURL_NOGUARD_TEST")) @synchronized (twinByKey) {
            for (NSString *k in @[byPath, byIno]) { id t = [twinByFile objectForKey:k]; NSData *tk = t ? objc_getAssociatedObject(t, &gNVMTLLibKeyAssoc) : nil;
                if (t && ![tk isEqual:libKey]) { live = t; liveKey = tk; break; } } }
        if (stat(fp.fileSystemRepresentation, &now) != 0 || !nvmtl_stat_same(then.bytes, &now))
            nvlog("apple twin: %s changed since it was indexed - building from the bytes instead", fp.UTF8String);
        else if (live)
            nvlog("apple twin: a live Apple library of %s holds other content (Apple's file cache would serve it) - building from the bytes instead", fp.UTF8String);
        else if (ub && class_respondsToSelector(ub, @selector(newLibraryWithURL:error:))) {
            struct objc_super usup = { self, ub }; NSError *ue = nil;
            id apple = ((id (*)(struct objc_super *, SEL, NSURL *, NSError **))objc_msgSendSuper)(
                           &usup, @selector(newLibraryWithURL:error:), [NSURL fileURLWithPath:fp], &ue);
            if (apple) {
                lib->_appleTwin = apple;
                objc_setAssociatedObject(apple, &gNVMTLLibKeyAssoc, libKey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                @synchronized (twinByKey) { if (ckey) [twinByKey setObject:apple forKey:ckey];
                                            [twinByFile setObject:apple forKey:byPath]; [twinByFile setObject:apple forKey:byIno]; }
                nvlog("apple twin: %s via its file (no container copy or hash) -> %s", fp.lastPathComponent.UTF8String, object_getClassName(apple));
                return apple; }
            nvlog("apple twin: super refused the file %s: %s - building from the bytes instead", fp.UTF8String,
                  [ue localizedDescription].UTF8String ?: "(no reason given)");
        }
    }
    NSData *raw = lib->_raw;
    if (!raw.length && lib->_rawPath.length)
        raw = [NSData dataWithContentsOfFile:lib->_rawPath options:NSDataReadingMappedIfSafe error:NULL];
    if (!raw.length) { nvlog("apple twin: this library kept no container bytes%s - cannot build one",
                             lib->_rawPath.length ? " and its file could not be re-read" : ""); return nil; }
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithData:error:))) {
        nvlog("apple twin: base class %s has no newLibraryWithData:error: - nothing to build from",
              base ? class_getName(base) : "(none)");
        return nil; }
    dispatch_block_t keep = ^{ (void)raw; };
    dispatch_data_t dd = dispatch_data_create(raw.bytes, raw.length,
                                              dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                              getenv("NVMTL_NO_NOCOPY") ? DISPATCH_DATA_DESTRUCTOR_DEFAULT : keep);
    struct objc_super sup = { self, base };
    NSError *e = nil;
    id apple = ((id (*)(struct objc_super *, SEL, dispatch_data_t, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithData:error:), dd, &e);
    if (!apple) {
        nvlog("apple twin: super refused the %lu B container: %s", (unsigned long)raw.length,
              [e localizedDescription].UTF8String ?: "(no reason given)");
        return nil; }
    lib->_appleTwin = apple;
    if (ckey) @synchronized (twinByKey) { [twinByKey setObject:apple forKey:ckey]; }
    nvlog("apple twin: %lu B container -> %s", (unsigned long)raw.length, object_getClassName(apple));
    return apple; }

static NSString *nvmtl_link_dump_dir(void);
static void nvmtl_stitch_dump(const char *what, NSString *dag, NSArray *fns, id apple, id<MTLLibrary> mine) {
    NSString *dir = nvmtl_link_dump_dir();
    if (!dir) return;
    static _Atomic int seq; int n = ++seq;
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    NSArray *names = mine ? [mine.functionNames sortedArrayUsingSelector:@selector(compare:)] : nil;
    NSMutableString *t = [NSMutableString stringWithFormat:@"what %s\nresult %@\n", what, names ? [names componentsJoinedByString:@","] : @"(nil)"];
    for (id f in fns) {
        if ([f isKindOfClass:[NVMTLFunction class]]) {
            NVMTLFunction *o = (NVMTLFunction *)f;
            [t appendFormat:@"fn %@ spec %@ fcv %s\n", o->_fname, o->_specName.length ? o->_specName : @"-", o->_fcv ? "yes" : "no"];
        } else [t appendFormat:@"fn foreign %s %@\n", object_getClassName(f), [f conformsToProtocol:@protocol(MTLFunction)] ? ((id<MTLFunction>)f).name : @"?"];
    }
    [t appendFormat:@"dag %lu B\n%@\n", (unsigned long)dag.length, dag ?: @"(none)"];
    NSString *base = [dir stringByAppendingFormat:@"/stitch-%03d", n];
    BOOL ok = [t writeToFile:[base stringByAppendingString:@".txt"] atomically:YES encoding:NSUTF8StringEncoding error:nil];
    SEL s = sel_registerName("libraryDataContents");
    NSData *c = [apple respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(apple, s) : nil;
    BOOL okc = [c isKindOfClass:[NSData class]] && [c writeToFile:[base stringByAppendingString:@".mtlb"] atomically:YES];
    nvlog("stitch dump %d (%s): %s, container %s", n, what, ok ? base.UTF8String : "text FAILED to write", okc ? "written" : "NOT written");
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(id)desc error:(NSError **)err {
    if (err) *err = nil;
    NSArray *graphs = [desc respondsToSelector:@selector(functionGraphs)]
                    ? [desc performSelector:@selector(functionGraphs)] : nil;
    NSArray *fns = [desc respondsToSelector:@selector(functions)]
                 ? [desc performSelector:@selector(functions)] : nil;
    nvlog("newLibraryWithStitchedDescriptor: %lu graph(s), %lu function(s) supplied",
          (unsigned long)graphs.count, (unsigned long)fns.count);
    for (id g in graphs) {
        NSString *gn = [g respondsToSelector:@selector(functionName)]
                     ? [g performSelector:@selector(functionName)] : nil;
        NSArray *nodes = [g respondsToSelector:@selector(nodes)] ? [g performSelector:@selector(nodes)] : nil;
        id outn = [g respondsToSelector:@selector(outputNode)] ? [g performSelector:@selector(outputNode)] : nil;
        NSString *on = [outn respondsToSelector:@selector(name)] ? [outn performSelector:@selector(name)] : nil;
        nvlog("  graph \"%s\": %lu node(s), output \"%s\"", gn.UTF8String ?: "?",
              (unsigned long)nodes.count, on.UTF8String ?: "-");
        for (id n in nodes) {
            NSString *nn = [n respondsToSelector:@selector(name)] ? [n performSelector:@selector(name)] : nil;
            NSArray *args = [n respondsToSelector:@selector(arguments)]
                          ? [n performSelector:@selector(arguments)] : nil;
            NSMutableString *wiring = [NSMutableString new];
            for (id a in args) {
                id idx = [a respondsToSelector:@selector(argumentIndex)] ? [a valueForKey:@"argumentIndex"] : nil;
                NSString *an = [a respondsToSelector:@selector(name)] ? [a performSelector:@selector(name)] : nil;
                if (idx) [wiring appendFormat:@"arg%@ ", idx];
                else if (an.length) [wiring appendFormat:@"%@() ", an];
                else [wiring appendString:@"? "];
            }
            nvlog("    node \"%s\"(%s)", nn.UTF8String ?: "?", wiring.UTF8String);
        }
    }
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithStitchedDescriptor:error:))) {
        nvlog("newLibraryWithStitchedDescriptor: base class %s does not implement it - nothing to bridge",
              base ? class_getName(base) : "(none)");
        return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: the base class does not implement it either");
    }
    id sendDesc = desc;
    if (fns.count) {
        NSUInteger swapped = 0;
        NSArray *subbed = [self nvmtlAppleFunctionsFor:fns what:"newLibraryWithStitchedDescriptor" swapped:&swapped error:err];
        if (!subbed) return nil;
        if (swapped) {
            id copy = [desc conformsToProtocol:@protocol(NSCopying)] ? [desc copy] : nil;
            if (!copy || ![copy respondsToSelector:@selector(setFunctions:)])
                return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: the descriptor cannot be rebuilt with Apple's functions");
            ((void (*)(id, SEL, NSArray *))objc_msgSend)(copy, @selector(setFunctions:), subbed);
            sendDesc = copy;
            nvlog("newLibraryWithStitchedDescriptor: %lu of %lu function(s) swapped for Apple's own",
                  (unsigned long)swapped, (unsigned long)fns.count);
        }
    }
    struct objc_super sup = { self, base };
    id apple = ((id (*)(struct objc_super *, SEL, id, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithStitchedDescriptor:error:), sendDesc, err);
    if (!apple) {
        if (err && *err) { nvlog("newLibraryWithStitchedDescriptor: Apple's stitcher failed: %s",
                                 [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, @"newLibraryWithStitchedDescriptor: Apple's stitcher returned nothing and said nothing");
    }
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithStitchedDescriptor" error:err];
    nvmtl_stitch_dump("newLibraryWithStitchedDescriptor", nil, ((MTLStitchedLibraryDescriptor *)desc).functions, apple, mine);
    return mine;
}

- (NSArray *)nvmtlAppleFunctionsFor:(NSArray *)fns what:(const char *)what swapped:(NSUInteger *)swappedOut error:(NSError **)err {
    if (err) *err = nil;
    if (swappedOut) *swappedOut = 0;
    NSMutableArray *subbed = [NSMutableArray arrayWithCapacity:fns.count];
    NSUInteger swapped = 0;
    for (id f in fns) {
        if (![f isKindOfClass:[NVMTLFunction class]]) { [subbed addObject:f]; continue; }
        NVMTLFunction *ours = (NVMTLFunction *)f;
        NSString *fname = ours->_fname ?: @"";
        id<MTLLibrary> twin = [self nvmtlAppleTwinOf:(NVMTLLibrary *)ours->_lib];
        id<MTLFunction> af = nil;
        if (twin && ours->_specName.length) {
          if (@available(macOS 11.0, *)) {   // function descriptors and specialised names arrive with macOS 11
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
            fd.name = fname; fd.specializedName = ours->_specName;
            if (ours->_fcv) fd.constantValues = ours->_fcv;
            NSError *fe = nil;
            af = [twin newFunctionWithDescriptor:fd error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" as \"%s\": %s", what, fname.UTF8String,
                           ours->_specName.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
          }
        }
        if (twin && !af && ours->_fcv) {
          if (@available(macOS 10.12, *)) {   // function constants arrive with macOS 10.12
            NSError *fe = nil;
            af = [twin newFunctionWithName:fname constantValues:ours->_fcv error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" with its constant values: %s", what,
                           fname.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
          }
        }
        if (twin && !af) af = [twin newFunctionWithName:fname];
        if (!af) {
            nvlog("%s: no Apple twin function for \"%s\" - refusing rather than handing Apple's compiler a function "
                  "it cannot read", what, fname.UTF8String);
            return nvmtl_fail(err, [NSString stringWithFormat:@"%s: cannot supply function \"%@\" to Apple's compiler", what, fname]);
        }
        [subbed addObject:af]; swapped++;
    }
    if (swappedOut) *swappedOut = swapped;
    return subbed;
}

- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag functions:(NSArray *)fns error:(NSError **)err {
    if (err) *err = nil;
    Class base = class_getSuperclass(object_getClass(self));
    if (!base || !class_respondsToSelector(base, @selector(newLibraryWithDAG:functions:error:))) {
        nvlog("newLibraryWithDAG: base class %s does not implement it - nothing to bridge", base ? class_getName(base) : "(none)");
        return nvmtl_fail(err, @"newLibraryWithDAG: the base class does not implement it either");
    }
    NSUInteger swapped = 0;
    NSArray *afns = [self nvmtlAppleFunctionsFor:fns what:"newLibraryWithDAG" swapped:&swapped error:err];
    if (!afns) return nil;
    nvlog("newLibraryWithDAG: %lu B DAG, %lu of %lu function(s) swapped for Apple's own",
          (unsigned long)dag.length, (unsigned long)swapped, (unsigned long)fns.count);
    struct objc_super sup = { self, base };
    id apple = ((id (*)(struct objc_super *, SEL, id, id, NSError **))objc_msgSendSuper)(
                   &sup, @selector(newLibraryWithDAG:functions:error:), dag, afns, err);
    if (!apple) {
        if (err && *err) { nvlog("newLibraryWithDAG: Apple's stitcher failed: %s",
                                 [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, @"newLibraryWithDAG: Apple's stitcher returned nothing and said nothing");
    }
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithDAG" error:err];
    nvmtl_stitch_dump("newLibraryWithDAG", dag, fns, apple, mine);
    return mine;
}

- (void)newLibraryWithStitchedDescriptor:(id)desc completionHandler:(void (^)(id<MTLLibrary>, NSError *))handler {
    NSError *e = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:desc error:&e];
    if (handler) handler(lib, lib ? nil : e);
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)desc error:(NSError **)err {
    nvlog("newLibraryWithStitchedDescriptorSPI: routed through the public stitcher bridge");
    return [self newLibraryWithStitchedDescriptor:desc error:err];
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(id)desc destinationBinaryArchive:(id)archive error:(NSError **)err {
    nvlog("newLibraryWithStitchedDescriptor:destinationBinaryArchive: archive %p NOT written (no binary archive support)", archive);
    return [self newLibraryWithStitchedDescriptor:desc error:err];
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)err {
    if (err) *err = nil;
    NSData *bytes = [NSData dataWithData:(NSData *)data];
    NSDictionary *stages = nil, *airs = nil;
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib(bytes, &stages, &airs);
    if (!fns) return nvmtl_fail(err, @"newLibraryWithData: translation produced nothing");
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_raw = bytes;
    nvmtl_vendor_compile_airs((NSDictionary<NSString *, NSString *> *)airs,
                              (NSDictionary<NSString *, NSString *> *)stages);
    nvmtl_pretranslate_library(lib);
    return lib; }
- (id<MTLLibrary>)nvmtlBridgeAppleLibrary:(id)apple what:(const char *)what error:(NSError **)err {
    if (!apple) return nil;
    SEL s = sel_registerName("libraryDataContents");
    if (![apple respondsToSelector:s]) return nvmtl_fail(err, [NSString stringWithFormat:@"%s: Apple's library has no libraryDataContents", what]);
    NSData *mtlb = ((id (*)(id, SEL))objc_msgSend)(apple, s);
    if (![mtlb isKindOfClass:[NSData class]] || mtlb.length < 4) return nvmtl_fail(err, [NSString stringWithFormat:@"%s: libraryDataContents is not a container", what]);
    dispatch_data_t dd = dispatch_data_create(mtlb.bytes, mtlb.length, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> mine = [self newLibraryWithData:dd error:err];
    nvlog("%s: Apple's %s (%lu B container) -> %s", what, object_getClassName(apple), (unsigned long)mtlb.length, mine ? "ours" : "FAILED to translate");
    return mine;
}
- (id)nvmtlLinkCI:(SEL)s functions:(id)fns info:(const void *)info error:(NSError **)err {
    struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
    id apple = ((id (*)(struct objc_super *, SEL, id, const void *, NSError **))objc_msgSendSuper)(&sup, s, fns, info, err);
    if (!apple) {
        if (err && *err) { nvlog("%s: Apple's linker failed: %s", sel_getName(s), [*err localizedDescription].UTF8String ?: "(no reason)"); return nil; }
        return nvmtl_fail(err, [NSString stringWithFormat:@"%s: Apple's linker returned nothing and said nothing", sel_getName(s)]);
    }
    if ([apple isKindOfClass:[NVMTLLibrary class]]) return apple;
    return [self nvmtlBridgeAppleLibrary:apple what:sel_getName(s) error:err];
}
- (id)newLibraryWithImageFilterFunctionsSPI:(id)fns imageFilterFunctionInfo:(const void *)info error:(NSError **)err {
    return [self nvmtlLinkCI:_cmd functions:fns info:info error:err];
}
- (id)newLibraryWithCIFilters:(id)fns imageFilterFunctionInfo:(const void *)info error:(NSError **)err {
    return [self nvmtlLinkCI:_cmd functions:fns info:info error:err];
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)src options:(MTLCompileOptions *)opt error:(NSError **)err {
    struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };
    id apple = ((id (*)(struct objc_super *, SEL, id, id, NSError **))objc_msgSendSuper)(&sup, @selector(newLibraryWithSource:options:error:), src, opt, err);
    id<MTLLibrary> mine = [self nvmtlBridgeAppleLibrary:apple what:"newLibraryWithSource" error:err];
    nvmtl_note_compile_dylibs(mine, NVMTL_SINCE(11.0, NSArray *, opt.libraries, nil));
    return mine;
}
- (void)newLibraryWithSource:(NSString *)src options:(MTLCompileOptions *)opt completionHandler:(MTLNewLibraryCompletionHandler)h {
    NSError *e = nil; id<MTLLibrary> lib = [self newLibraryWithSource:src options:opt error:&e];
    if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(lib, e); });
}
- (id)targetDeviceArchitecture {
    static id arch; static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class c = NSClassFromString(@"MTLTargetDeviceArchitecture");
        if (!c) { nvlog("targetDeviceArchitecture: Metal has no MTLTargetDeviceArchitecture class — returning nil"); return; }
        arch = [c new];
        ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setCpuType:"), 0x01000016u);
        ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setSubType:"), 0u);
    });
    return arch;
}
- (id<MTLLibrary>)newDefaultLibrary {
    NSURL *u = [[NSBundle mainBundle] URLForResource:@"default" withExtension:@"metallib"];
    if (!u) { nvlog("newDefaultLibrary: the main bundle has no default.metallib"); return nil; }
    return [self newLibraryWithURL:u error:NULL];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)b error:(NSError **)err {
    NSURL *u = [b URLForResource:@"default" withExtension:@"metallib"];
    if (!u) return nvmtl_fail(err, [NSString stringWithFormat:@"newDefaultLibraryWithBundle: %@ has no default.metallib", b.bundlePath]);
    return [self newLibraryWithURL:u error:err];
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)err {
    if (err) *err = nil;
    NSString *fp = url.isFileURL ? url.absoluteURL.path : nil; struct stat s0; int st0 = fp ? stat(fp.fileSystemRepresentation, &s0) : -1;
    NSString *mkey = st0 == 0 ? nvmtl_obj_memo_file_key(fp, &s0) : nil;   // the same file again: the library made from it (nvmtl_obj_memo.h)
    { id hit = nvmtl_obj_memo_get(NVMTL_MEMO_LIB, mkey); if (hit) return hit; }
    NSData *d = [NSData dataWithContentsOfURL:url];
    if (!d && url.path.length) {
        fp = url.path; st0 = stat(fp.fileSystemRepresentation, &s0);
        d = [NSData dataWithContentsOfFile:url.path];
        if (d) nvlog("newLibraryWithURL: %s has no scheme - read %lu bytes by path instead",
                     url.path.UTF8String, (unsigned long)d.length);
    }
    if (!d) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithURL: cannot read %@", url.path ?: url.absoluteString]);
    NSDictionary *stages = nil, *airs = nil;
    NSData *ckey = (st0 == 0 ? nvmtl_libkey_for_file(fp, d, &s0) : nil) ?: nvmtl_lib_sha256(d);
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib_k(d, ckey, &stages, &airs);
    if (!fns) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithURL: translation produced nothing for %@", url.path]);
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_raw = d;
    objc_setAssociatedObject(lib, &gNVMTLLibKeyAssoc, ckey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (st0 == 0) objc_setAssociatedObject(lib, &gNVMTLLibFileAssoc, @[[fp copy], [NSData dataWithBytes:&s0 length:sizeof s0]], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    nvmtl_pretranslate_library(lib);
    { struct stat s1;   // only a file that did not change while it was read, and the one the key names
      if (mkey && [fp isEqualToString:url.absoluteURL.path ?: @""] && stat(fp.fileSystemRepresentation, &s1) == 0 && nvmtl_stat_same(&s0, &s1)) nvmtl_obj_memo_put(NVMTL_MEMO_LIB, mkey, lib); }
    return lib; }

- (id<MTLLibrary>)nvmtlLibraryFromPath:(NSString *)path error:(NSError **)err {
    if (err) *err = nil;
    if (!path) return nvmtl_fail(err, @"newLibraryWithFile: nil path");
    struct stat s0; const int st0 = stat(path.fileSystemRepresentation, &s0);
    NSString *mkey = st0 == 0 ? nvmtl_obj_memo_file_key(path, &s0) : nil;
    { id hit = nvmtl_obj_memo_get(NVMTL_MEMO_LIB, mkey); if (hit) return hit; }
    NSData *d = [NSData dataWithContentsOfFile:path];
    if (!d) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithFile: cannot read %@", path]);
    NSDictionary *stages = nil, *airs = nil;
    NSData *ckey = (st0 == 0 ? nvmtl_libkey_for_file(path, d, &s0) : nil) ?: nvmtl_lib_sha256(d);
    NSDictionary<NSString *, NSData *> *fns = nvmtl_translate_metallib_k(d, ckey, &stages, &airs);
    if (!fns.count) return nvmtl_fail(err, [NSString stringWithFormat:@"newLibraryWithFile: translation produced nothing for %@", path]);
    nvlog("newLibraryWithFile: %s -> %lu functions", path.UTF8String, (unsigned long)fns.count);
    NVMTLLibrary *lib = [NVMTLLibrary new]; lib->_fns = fns; lib->_stages = stages; lib->_airs = airs; lib->_externs = nvmtl_externs_of_airs(airs);
    lib->_rawPath = [path copy];
    objc_setAssociatedObject(lib, &gNVMTLLibKeyAssoc, ckey, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (st0 == 0) objc_setAssociatedObject(lib, &gNVMTLLibFileAssoc, @[lib->_rawPath, [NSData dataWithBytes:&s0 length:sizeof s0]], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    nvmtl_pretranslate_library(lib);
    { struct stat s1; if (mkey && stat(path.fileSystemRepresentation, &s1) == 0 && nvmtl_stat_same(&s0, &s1)) nvmtl_obj_memo_put(NVMTL_MEMO_LIB, mkey, lib); }
    return lib; }

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)err {
    return [self nvmtlLibraryFromPath:path error:err]; }

enum { NVMTL_MTLBlendFactorUnspecialized = 19, NVMTL_MTLBlendOperationUnspecialized = 5 };
static int nvmtl_blend_factor(MTLBlendFactor f, uint32_t *v) {
    if ((NSUInteger)f == NVMTL_MTLBlendFactorUnspecialized) {
        nvlog("blend: factor %lu is MTLBlendFactorUnspecialized — the app expects this slot's factor at PSO specialization; not implemented",
            (unsigned long)f); return -1; }
    switch (f) {
        case MTLBlendFactorZero: *v = VK_BLEND_FACTOR_ZERO; return 0;
        case MTLBlendFactorOne: *v = VK_BLEND_FACTOR_ONE; return 0;
        case MTLBlendFactorSourceColor: *v = VK_BLEND_FACTOR_SRC_COLOR; return 0;
        case MTLBlendFactorOneMinusSourceColor: *v = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return 0;
        case MTLBlendFactorSourceAlpha: *v = VK_BLEND_FACTOR_SRC_ALPHA; return 0;
        case MTLBlendFactorOneMinusSourceAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return 0;
        case MTLBlendFactorDestinationColor: *v = VK_BLEND_FACTOR_DST_COLOR; return 0;
        case MTLBlendFactorOneMinusDestinationColor: *v = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return 0;
        case MTLBlendFactorDestinationAlpha: *v = VK_BLEND_FACTOR_DST_ALPHA; return 0;
        case MTLBlendFactorOneMinusDestinationAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return 0;
        case MTLBlendFactorSourceAlphaSaturated: *v = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return 0;
        case MTLBlendFactorBlendColor: *v = VK_BLEND_FACTOR_CONSTANT_COLOR; return 0;
        case MTLBlendFactorOneMinusBlendColor: *v = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return 0;
        case MTLBlendFactorBlendAlpha: *v = VK_BLEND_FACTOR_CONSTANT_ALPHA; return 0;
        case MTLBlendFactorOneMinusBlendAlpha: *v = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return 0;
        case MTLBlendFactorSource1Color: case MTLBlendFactorOneMinusSource1Color:
        case MTLBlendFactorSource1Alpha: case MTLBlendFactorOneMinusSource1Alpha:
            if (nvmtl_vk_dual_src()) {
                *v = f == MTLBlendFactorSource1Color ? VK_BLEND_FACTOR_SRC1_COLOR : f == MTLBlendFactorOneMinusSource1Color ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR
                   : f == MTLBlendFactorSource1Alpha ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
                return 0; }
            nvlog("blend: factor %lu is DUAL-SOURCE (Source1*) and this device did not enable dualSrcBlend", (unsigned long)f); return -1;
        default:
            nvlog("blend: factor %lu is not a value this driver knows (newer than its Metal enum table)", (unsigned long)f); return -1;
    }
}
static int nvmtl_blend_op(MTLBlendOperation op, uint32_t *v) {
    if ((NSUInteger)op == NVMTL_MTLBlendOperationUnspecialized) {
        nvlog("blend: operation %lu is MTLBlendOperationUnspecialized — supplied at PSO specialization; not implemented",
            (unsigned long)op); return -1; }
    switch (op) {
        case MTLBlendOperationAdd: *v = VK_BLEND_OP_ADD; return 0;
        case MTLBlendOperationSubtract: *v = VK_BLEND_OP_SUBTRACT; return 0;
        case MTLBlendOperationReverseSubtract: *v = VK_BLEND_OP_REVERSE_SUBTRACT; return 0;
        case MTLBlendOperationMin: *v = VK_BLEND_OP_MIN; return 0;
        case MTLBlendOperationMax: *v = VK_BLEND_OP_MAX; return 0;
        default:
            nvlog("blend: operation %lu is not a value this driver knows", (unsigned long)op); return -1;
    }
}
// An A8Unorm attachment is an R8 image on Vulkan whose red lane holds Metal's alpha (the shader variant broadcasts alpha
// to every lane). A factor that reads the destination's alpha must read its colour instead: R8 has no alpha to read.
static uint32_t nvmtl_a8_factor(uint32_t f) {
    switch (f) {
    case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case VK_BLEND_FACTOR_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_COLOR;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    default: return f;
    }
}
static int nvmtl_blend_from(MTLRenderPipelineColorAttachmentDescriptor *ca, int noWrite, int a8, nvk_blend_state *b) {
    *b = (nvk_blend_state){ .enabled = ca.blendingEnabled,
        .src_rgb = VK_BLEND_FACTOR_ONE, .dst_rgb = VK_BLEND_FACTOR_ZERO, .op_rgb = VK_BLEND_OP_ADD,
        .src_alpha = VK_BLEND_FACTOR_ONE, .dst_alpha = VK_BLEND_FACTOR_ZERO, .op_alpha = VK_BLEND_OP_ADD };
    if (!noWrite && a8) {
        if (ca.writeMask & MTLColorWriteMaskAlpha) b->write_mask |= VK_COLOR_COMPONENT_R_BIT;
    } else if (!noWrite) {
        if (ca.writeMask & MTLColorWriteMaskRed) b->write_mask |= VK_COLOR_COMPONENT_R_BIT;
        if (ca.writeMask & MTLColorWriteMaskGreen) b->write_mask |= VK_COLOR_COMPONENT_G_BIT;
        if (ca.writeMask & MTLColorWriteMaskBlue) b->write_mask |= VK_COLOR_COMPONENT_B_BIT;
        if (ca.writeMask & MTLColorWriteMaskAlpha) b->write_mask |= VK_COLOR_COMPONENT_A_BIT;
    }
    if (b->enabled && (nvmtl_blend_factor(ca.sourceRGBBlendFactor, &b->src_rgb) ||
        nvmtl_blend_factor(ca.destinationRGBBlendFactor, &b->dst_rgb) || nvmtl_blend_op(ca.rgbBlendOperation, &b->op_rgb) ||
        nvmtl_blend_factor(ca.sourceAlphaBlendFactor, &b->src_alpha) || nvmtl_blend_factor(ca.destinationAlphaBlendFactor, &b->dst_alpha) ||
        nvmtl_blend_op(ca.alphaBlendOperation, &b->op_alpha)))
        return -1;
    return 0;
}
static NVMTLFunction *nvmtl_empty_fragment(void) {
    static NVMTLFunction *fn; static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const uint32_t w[] = { 0x07230203, 0x00010000, 0, 5, 0,
            0x00020011, 1, 0x0003000E, 0, 1,
            0x0005000F, 4, 1, 0x6E69616D, 0, 0x00030010, 1, 7,
            0x00020013, 2, 0x00030021, 3, 2,
            0x00050036, 2, 1, 0, 3, 0x000200F8, 4, 0x000100FD, 0x00010038 };
        NVMTLFunction *f = [NVMTLFunction new];
        f->_spirv = [NSData dataWithBytes:w length:sizeof w]; f->_fname = @"(no fragment function)"; f->_stage = @"fragment";
        fn = f;
    });
    return fn;
}
MTLRenderPipelineDescriptor *nvmtl_gl_rewrite_descriptor(MTLRenderPipelineDescriptor *d, NSError **err);
NSData *nvmtl_translate_samplers(NVMTLFunction *fn, NSDictionary *states, uint32_t a8, NSString **err);
NSData *nvmtl_translate_samplers_amp(NVMTLFunction *fn, NSDictionary *states, uint32_t a8, uint32_t amp, NSString **err);
// A copy of a translated stage that carries different SPIR-V (a variant of the same entry point).
static NVMTLFunction *nvmtl_function_with_spirv(NVMTLFunction *src, NSData *spv) {
    NVMTLFunction *f = [NVMTLFunction new]; f->_spirv = spv; f->_fname = src->_fname; f->_stage = src->_stage; f->_fc = src->_fc;
    f->_refl = src->_refl; f->_airNames = src->_airNames; f->_arguments = src->_arguments; f->_embedded = src->_embedded; return f;
}

void nvmtl_gl_tag_reflection(id refl, MTLRenderPipelineDescriptor *d);
// One line per function the first time it goes into a pipeline: the kernel/stage name, the FNV-1a of its SPIR-V (what a
// per-kernel GPU profile keys a row on) and the sha256 of its AIR (what the translator caches key a module on), so a
// profile row maps to a translator module without guessing.
uint32_t nvmtl_function_spv_fnv(id f);
uint64_t nvmtl_function_air_key(id f);
static void nvmtl_pipeline_key_log(id f, const char *stage, const void *pipe)
{
    if (![f isKindOfClass:[NVMTLFunction class]]) return;
    NVMTLFunction *fn = f; static char kKey;
    if (objc_getAssociatedObject(fn, &kKey)) return;
    objc_setAssociatedObject(fn, &kKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    const uint32_t x = nvmtl_function_spv_fnv(fn);
    char air[17] = "-";
    if (fn->_air.length) snprintf(air, sizeof air, "%016llx", (unsigned long long)nvmtl_function_air_key(fn));
    nvlog_every("pipeline key: %s %s spv-fnv %08x air %s%s%s pipe %p", stage, fn->_fname.UTF8String ?: "-", x, air,
          fn->_specName.length ? " fc " : "", fn->_specName.length ? fn->_specName.UTF8String : "", pipe);
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = nil;
    // Work on a copy: some descriptor getters (vertexLinkedFunctions, ...) create their object on first read, and the
    // caller's descriptor then no longer equals a fresh one. Apple's GL keys its built-in (blit) pipelines by the
    // descriptor it passed here, so every blit missed and built a new pipeline.
    d = [d copy];
    d = nvmtl_gl_rewrite_descriptor(d, err); if (!d) return nil;
    if (nvmtl_vk_init()) return nvmtl_fail(err, @"pipeline: Vulkan is not up in this process");
    id<MTLFunction> vfn = d.vertexFunction, ffn = d.fragmentFunction;
    if (!vfn) return nvmtl_fail(err, @"pipeline: descriptor is missing a vertex function");
    int noFrag = ffn == nil;
    if (noFrag) ffn = nvmtl_empty_fragment();
    if (![(id)vfn isKindOfClass:[NVMTLFunction class]] || ![(id)ffn isKindOfClass:[NVMTLFunction class]])
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"pipeline: REFUSED - these functions are not ours: vertex %s, fragment %s "
             "(from a library entry point this driver does not implement)",
            object_getClassName(vfn), object_getClassName(ffn)]);
    NVMTLFunction *vf = (NVMTLFunction *)vfn, *ff = (NVMTLFunction *)ffn;
    { NSError *le = nil;
      id<MTLFunction> lv = nvmtl_link_stage(vfn, NVMTL_SINCE(12.0, MTLLinkedFunctions *, d.vertexLinkedFunctions, nil), NVMTL_SINCE(12.0, NSArray *, d.vertexPreloadedLibraries, nil), &le);
      id<MTLFunction> lfr = lv ? (noFrag ? ffn : nvmtl_link_stage(ffn, NVMTL_SINCE(12.0, MTLLinkedFunctions *, d.fragmentLinkedFunctions, nil), NVMTL_SINCE(12.0, NSArray *, d.fragmentPreloadedLibraries, nil), &le)) : nil;
      if (!lv || !lfr) { if (err) *err = le; return nil; }
      vf = (NVMTLFunction *)lv; ff = (NVMTLFunction *)lfr; }
    id samplePayload = nvmtl_function_reflection(ff)[@"fragment_sample_positions"];
    if (samplePayload && samplePayload != [NSNull null] && !nvmtl_sample_payload_abi(samplePayload))
        return nvmtl_fail(err, @"pipeline: fragment sample-position payload ABI mismatch");
    if ([samplePayload isKindOfClass:[NSDictionary class]] && !nvmtl_vk_sample_positions_backend())
        return nvmtl_fail(err, @"pipeline: fragment sample positions require the checked NVIDIA runtime payload contract");
    NVMTLRenderPipelineState *ps = [NVMTLRenderPipelineState new];
    nvmtl_pipeline_key_log(d.vertexFunction, "vertex", &ps->_p); nvmtl_pipeline_key_log(d.fragmentFunction, "fragment", &ps->_p);
    nvk_rt rt; memset(&rt, 0, sizeof rt); uint32_t a8mask = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (ca.pixelFormat == MTLPixelFormatInvalid) continue;
        uint32_t svk = 0, sbpp = 0; int sa8 = 0;
        if (nvmtl_pixfmt(ca.pixelFormat, &svk, &sbpp, &sa8))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u pixel format %lu not carried by this driver", i, (unsigned long)ca.pixelFormat]);
        // ARGB8 (84) is sampled through a reordering view swizzle, which a colour attachment does not get, and the A8
        // remapping below would treat it as a one-channel target. Refused, as it was before the format was carried.
        if (sa8 == 2)
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u pixel format %lu (ARGB8) is not carried as a render target", i, (unsigned long)ca.pixelFormat]);
        if (nvmtl_blend_from(ca, noFrag, sa8, &rt.blend[i]))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u has a blend factor or operation this driver cannot translate (the reason is the preceding \"blend:\" log line)", i]);
        if (sa8) {
            a8mask |= 1u << i;
            if (rt.blend[i].enabled) {   // the red lane is Metal's alpha: blend it with the alpha factors and operation
                rt.blend[i].src_rgb = nvmtl_a8_factor(rt.blend[i].src_alpha); rt.blend[i].dst_rgb = nvmtl_a8_factor(rt.blend[i].dst_alpha);
                rt.blend[i].op_rgb = rt.blend[i].op_alpha; }
        }
        rt.cfmt[i] = svk; rt.ncol = i + 1;
    }
    for (uint32_t i = 0; i < rt.ncol; i++) {
        const nvk_blend_state *b = &rt.blend[i];
        int dual = b->enabled && ((b->src_rgb >= 15 && b->src_rgb <= 18) || (b->dst_rgb >= 15 && b->dst_rgb <= 18) ||
                                  (b->src_alpha >= 15 && b->src_alpha <= 18) || (b->dst_alpha >= 15 && b->dst_alpha <= 18));
        if (!dual) continue;
        if (i != 0) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: colour attachment %u uses a dual-source factor; only attachment 0 may (Metal and Vulkan alike)", i]);
        if (!nvmtl_spirv_has_index1(ff->_spirv.bytes, ff->_spirv.length))
            return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: %@ uses a dual-source blend factor and its fragment SPIR-V has no Index 1 output (the translator predates dual-source)", ff->_fname]);
        static int said; if (said++ < 4) nvlog("pipeline: par2 dual-source blending on %s", ff->_fname.UTF8String);
    }
    uint32_t dvk = 0, dasp = 0;
    MTLPixelFormat dpf = d.depthAttachmentPixelFormat != MTLPixelFormatInvalid ? d.depthAttachmentPixelFormat : d.stencilAttachmentPixelFormat;
    if (dpf != MTLPixelFormatInvalid && nvmtl_depthfmt(dpf, &dvk, &dasp)) return nvmtl_fail(err, @"pipeline: depth/stencil attachment pixel format not carried by this driver");
    rt.dfmt = dvk; rt.discard = d.rasterizationEnabled ? 0u : 1u;
    rt.a2c = d.alphaToCoverageEnabled ? 1u : 0u; rt.a2one = d.alphaToOneEnabled ? 1u : 0u;
    nvk_blend_state blend = rt.blend[0]; uint32_t cvk = rt.cfmt[0];
    ps->_vname = vf->_fname; ps->_fname = ff->_fname;
    ps->_blend = [NSString stringWithFormat:@"%u rgb(%u,%u,op %u) a(%u,%u,op %u) mask %x fmt %u", blend.enabled, blend.src_rgb, blend.dst_rgb,
        blend.op_rgb, blend.src_alpha, blend.dst_alpha, blend.op_alpha, blend.write_mask, (unsigned)cvk];
    if (blend.enabled || blend.write_mask != 0xf) nvlog("pipeline: blend %u rgb(%u,%u,op %u) alpha(%u,%u,op %u) vkmask %x", blend.enabled,
        blend.src_rgb, blend.dst_rgb, blend.op_rgb, blend.src_alpha, blend.dst_alpha, blend.op_alpha, blend.write_mask);
    for (uint32_t i = 0; i < rt.ncol; i++)
        if (rt.cfmt[i]) nvlog("pipeline: rt slot %u/%u cfmt %u blend %u rgb(%u,%u,op %u) alpha(%u,%u,op %u) vkmask %x%s",
            i, rt.ncol, rt.cfmt[i], rt.blend[i].enabled, rt.blend[i].src_rgb, rt.blend[i].dst_rgb, rt.blend[i].op_rgb,
            rt.blend[i].src_alpha, rt.blend[i].dst_alpha, rt.blend[i].op_alpha, rt.blend[i].write_mask,
            rt.blend[i].write_mask ? "" : "  <- writes NO colour");
    if (rt.a2c || rt.a2one) nvlog("pipeline: alphaToCoverage %u alphaToOne %u", rt.a2c, rt.a2one);
    nvk_vertex_input vin; memset(&vin, 0, sizeof vin); NSMutableString *vdesc = [NSMutableString string];
    MTLVertexDescriptor *vd = d.vertexDescriptor;
    for (NSUInteger a = 0; vd && a < NVMTL_NVIN; a++) {
        MTLVertexAttributeDescriptor *ad = vd.attributes[a]; if (!ad || ad.format == MTLVertexFormatInvalid) continue;
        NSUInteger bi = ad.bufferIndex; if (bi >= NVMTL_NVIN) return nvmtl_fail(err, @"pipeline: vertex attribute names a buffer index outside [0,31)");
        MTLVertexBufferLayoutDescriptor *ld = vd.layouts[bi];
        vin.attr[vin.nattr].location = (uint32_t)a; vin.attr[vin.nattr].buffer = (uint32_t)bi;
        vin.attr[vin.nattr].mtlfmt = (uint32_t)ad.format; vin.attr[vin.nattr].offset = (uint32_t)ad.offset; vin.nattr++;
        vin.layout[bi].stride = ld.stride == MTLBufferLayoutStrideDynamic ? NVMTL_STRIDE_DYNAMIC : (uint32_t)ld.stride; vin.layout[bi].step = (uint32_t)ld.stepFunction; vin.layout[bi].rate = (uint32_t)ld.stepRate;
        [vdesc appendFormat:@" a%lu=fmt%lu@buf%lu+%lu(stride %lu step %lu/%lu)", (unsigned long)a, (unsigned long)ad.format, (unsigned long)bi,
            (unsigned long)ad.offset, (unsigned long)ld.stride, (unsigned long)ld.stepFunction, (unsigned long)ld.stepRate];
    }
    ps->_vdesc = vdesc; ps->_descriptor = [d copy];
    /* _descriptor keeps the caller's (unlinked) functions; a pixel-sampler variant re-translates from these, the
     * stages the pipeline was actually built from (RenderBox's custom_fn fragments only translate once linked). */
    ps->_linkedVert = vf; ps->_linkedFrag = noFrag ? nil : ff;
    if (!vf->_spirv.length || !ff->_spirv.length)
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"pipeline: REFUSED — %@ is a visible function, not an entry point (vertex %lu B, fragment %lu B)",
            !vf->_spirv.length ? vf->_fname : ff->_fname,
            (unsigned long)vf->_spirv.length, (unsigned long)ff->_spirv.length]);
    NVMTLFunction *ffx = ff;   // the fragment stage as built: an A8-target variant when a colour attachment is A8Unorm
    ps->_a8mask = a8mask;
    if (a8mask && !noFrag) {
        NSString *why = nil; NSData *fa = nvmtl_translate_samplers(ff, nil, a8mask, &why);
        if (!fa) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: A8 target variant of %@ REFUSED: %@", ff->_fname, why ?: @"?"]);
        if (fa != ff->_spirv) {
            ffx = [NVMTLFunction new]; ffx->_spirv = fa; ffx->_fname = ff->_fname; ffx->_stage = ff->_stage; ffx->_fc = ff->_fc;
            ffx->_refl = ff->_refl; ffx->_airNames = ff->_airNames; ffx->_arguments = ff->_arguments; ffx->_embedded = ff->_embedded;
            static _Atomic unsigned na8; if (atomic_fetch_add(&na8, 1) < 8)
                nvlog("pipeline: %s writes alpha into A8 target(s) mask %#x (%lu B variant)", ff->_fname.UTF8String, a8mask, (unsigned long)fa.length);
        }
    }
    // Vertex amplification (NVMTL_VERTEX_AMPLIFICATION=1): the descriptor's maxVertexAmplificationCount is the number of
    // views the pipeline's render pass runs. Both stages are re-translated for that count so the view index reads the
    // Vulkan view index; a stage with no AIR left is already a variant and is used as it is.
    if (nvmtl_vk_multiview_views() && [d respondsToSelector:@selector(maxVertexAmplificationCount)] && d.maxVertexAmplificationCount > 1) {
        const uint32_t want = (uint32_t)d.maxVertexAmplificationCount, mask = nvmtl_mv_mask_for_count(want, nvmtl_vk_multiview_views());
        if (!mask) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: REFUSED - vertex amplification count %u is more views than this device can run in one pass (%u)", want, nvmtl_vk_multiview_views()]);
        if (nvmtl_spirv_tess_info(vf->_spirv.bytes, vf->_spirv.length, &(uint32_t){0}, &(uint32_t){0}))
            return nvmtl_fail(err, @"pipeline: REFUSED - vertex amplification with tessellation is not carried");
        const char *mvwhy = nvmtl_mv_vertex_refusal(vf->_spirv.bytes, vf->_spirv.length / 4);
        if (mvwhy) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: REFUSED - %s (%@)", mvwhy, vf->_fname]);
        NSString *mw = nil;
        if (vf->_air) {
            NSData *va = nvmtl_translate_samplers_amp(vf, nil, 0, want, &mw);
            if (!va) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: amplified variant of %@ REFUSED: %@", vf->_fname, mw ?: @"?"]);
            vf = nvmtl_function_with_spirv(vf, va);
        }
        if (!noFrag && ff->_air) {
            NSData *fa = nvmtl_translate_samplers_amp(ff, nil, a8mask, want, &mw);
            if (!fa) return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: amplified variant of %@ REFUSED: %@", ff->_fname, mw ?: @"?"]);
            ffx = nvmtl_function_with_spirv(ff, fa);
        }
        rt.view_mask = mask;
        static _Atomic unsigned nmv; if (atomic_fetch_add(&nmv, 1) < 8) nvlog("pipeline: vertex amplification %u views (mask 0x%x) for %s / %s", want, mask, vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?");
    }
    // a descriptor without rasterSampleCount answers the older sampleCount message, sent by name since that property is deprecated
    uint32_t rsc = (uint32_t)([d respondsToSelector:@selector(rasterSampleCount)] ? d.rasterSampleCount : ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(sampleCount))); if (!rsc) rsc = 1;
    NSData *flk = nvmtl_varying_link(vf, ffx); const void *fsb = flk ? flk.bytes : ffx->_spirv.bytes; size_t fsl = flk ? flk.length : ffx->_spirv.length;
    uint32_t tpt = 0, tcps = 0; int prc;
    if (nvmtl_spirv_tess_info(vf->_spirv.bytes, vf->_spirv.length, &tpt, &tcps)) {
        if (NVMTL_SINCE(10.12, NSUInteger, d.tessellationFactorFormat, MTLTessellationFactorFormatHalf) != MTLTessellationFactorFormatHalf)
            return nvmtl_fail(err, @"tess pipeline: REFUSED - tessellationFactorFormat is not Half");
        NSDictionary *tr = nvmtl_function_reflection(vf)[@"tessellation"]; if (![tr isKindOfClass:[NSDictionary class]]) tr = nil;
        NSNumber *rn = [tr[@"control_point_count"] isKindOfClass:[NSNumber class]] ? tr[@"control_point_count"] : nil;
        NSNumber *ra = [tr[@"amplification_count"] isKindOfClass:[NSNumber class]] ? tr[@"amplification_count"] : nil;
        NSDictionary *ri = [tr[@"instance_id"] isKindOfClass:[NSDictionary class]] ? tr[@"instance_id"] : nil;
        NSNumber *rl = [ri[@"location"] isKindOfClass:[NSNumber class]] ? ri[@"location"] : nil;
        if (ra.unsignedIntValue > 1) return nvmtl_fail(err, @"tess pipeline: REFUSED - vertex amplification with tessellation is not carried");
        uint32_t n = rn.unsignedIntValue ? rn.unsignedIntValue : tcps;
        if (rn.unsignedIntValue && tcps && rn.unsignedIntValue != tcps)
            return nvmtl_fail(err, [NSString stringWithFormat:@"tess pipeline: REFUSED - %@ reflects %u control points and its module reads %u", vf->_fname, rn.unsignedIntValue, tcps]);
        if (!n || n > 32)
            return nvmtl_fail(err, [NSString stringWithFormat:@"tess pipeline: REFUSED - %@ has no fixed control-point count in 1..32 (%u)", vf->_fname, n]);
        if (!tr) nvlog("tess pipeline: %s has no reflection - its instance_id Location is inferred from the interface", vf->_fname.UTF8String ?: "?");
        float mf = (float)NVMTL_SINCE(10.12, NSUInteger, d.maxTessellationFactor, 16); if (mf > 64.0f) mf = 64.0f; if (mf < 1.0f) mf = 1.0f;
        nvk_tess_desc td = { tpt, n, (uint32_t)NVMTL_SINCE(10.12, NSUInteger, d.tessellationPartitionMode, 0), (uint32_t)NVMTL_SINCE(10.12, NSUInteger, d.tessellationOutputWindingOrder, 0),
            (uint32_t)NVMTL_SINCE(10.12, NSUInteger, d.tessellationFactorStepFunction, 0), NVMTL_SINCE(10.12, BOOL, d.isTessellationFactorScaleEnabled, NO) ? 1u : 0u, (uint32_t)NVMTL_SINCE(10.12, NSUInteger, d.tessellationControlPointIndexType, 0),
            mf, rl ? rl.intValue : -1 };
        prc = nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes, vf->_spirv.length, fsb, fsl, &rt, vin.nattr ? &vin : NULL, rsc, &td, &ps->_p);
    } else {
        prc = nvmtl_vk_pipeline_create_rt(vf->_spirv.bytes, vf->_spirv.length, fsb, fsl, &rt, vin.nattr ? &vin : NULL, rsc, NULL, &ps->_p);
        if (!prc)
            nvmtl_vk_pipeline_try_gl_uniform(vf->_spirv.bytes, vf->_spirv.length, fsb, fsl,
                nvmtl_gl_uniform_index(vf), nvmtl_gl_uniform_index(ff),
                &rt, vin.nattr ? &vin : NULL, rsc, &ps->_p);
    }
    if (prc) {
        nvlog("pipeline FAILED: %s / %s — see the vk: line above for the VkResult", vf->_fname.UTF8String ?: "?", ff->_fname.UTF8String ?: "?");
        return nvmtl_fail(err, [NSString stringWithFormat:@"pipeline: vkCreateGraphicsPipelines FAILED (%@ / %@)", vf->_fname, ff->_fname]); }
    nvlog("newRenderPipelineStateWithDescriptor: -> %p (VkPipeline from %lu+%lu B of SPIR-V)",
          (__bridge void *)ps, (unsigned long)vf->_spirv.length, (unsigned long)ff->_spirv.length); nvmtl_render_keep_linked(ps, vf, ff);
          if (NVMTL_SINCE(10.14, BOOL, d.supportIndirectCommandBuffers, NO)) nvmtl_icb_register_pipeline(ps, NO);
          return ps; }

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    d = nvmtl_gl_rewrite_descriptor(d, err); if (!d) { if (r) *r = nil; return nil; }
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(NVMTL_SINCE(11.0, NSArray *, d.binaryArchives, nil), nvmtl_archive_key_render(d));
        if (why) { if (r) *r = nil; return nvmtl_fail(err, why); }
    }
    id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:d error:err];
    if (r) *r = ps ? (MTLRenderPipelineReflection *)nvmtl_render_reflection(d) : nil;
    if (r && *r) nvmtl_gl_tag_reflection(*r, d);
    return ps;
}
// Asynchronous pipeline builds share a bounded pool. A serial queue made an app that creates its pipelines up front
// (games, a browser's GPU process) wait for them one after another on one core.
// Width: one less than the physical cores (the performance cores on a CPU with two kinds), 1 to 8, and at most half
// the memory in GB: translating a large kernel alone peaks near 300 MB. NVMTL_PIPELINE_THREADS sets it; 1 is the old
// serial behaviour.
static int nvmtl_sysctl_int(const char *name) {
    int value = 0; size_t size = sizeof value;
    return sysctlbyname(name, &value, &size, NULL, 0) == 0 && size == sizeof value ? value : 0;
}
static NSInteger nvmtl_pipeline_compile_width(void) {
    const char *e = getenv("NVMTL_PIPELINE_THREADS");
    if (e && *e) { const long v = strtol(e, NULL, 10); if (v >= 1 && v <= 64) return v; }
    int cores = nvmtl_sysctl_int("hw.nperflevels") > 1 ? nvmtl_sysctl_int("hw.perflevel0.physicalcpu") : 0;
    if (cores <= 0) cores = nvmtl_sysctl_int("hw.physicalcpu");
    if (cores <= 0) cores = (int)NSProcessInfo.processInfo.activeProcessorCount;
    NSInteger width = cores > 1 ? cores - 1 : 1;
    if (width > 8) width = 8;
    const NSInteger byMemory = (NSInteger)(NSProcessInfo.processInfo.physicalMemory >> 31);
    if (byMemory >= 1 && width > byMemory) width = byMemory;
    return width;
}
static NSOperationQueue *nvmtl_pipeline_compile_queue(void) {
    static NSOperationQueue *queue; static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = [NSOperationQueue new];
        queue.name = @"nvmtl.pipeline.compile";
        queue.qualityOfService = NSQualityOfServiceUserInitiated;   // what the completion handlers run at
        queue.maxConcurrentOperationCount = nvmtl_pipeline_compile_width();
        nvlog("pipeline compile: %ld asynchronous builds at a time", (long)queue.maxConcurrentOperationCount);
    });
    return queue;
}
// Tile shading (a tile function run over the pixels of a tile, with the colour attachments as the imageblock) needs the
// translator to lower imageblock access to the attachments and the render pass to be split around a compute dispatch;
// neither exists here. The pipeline is refused with a reason an application can show, instead of an unrecognised
// selector taking the process down. What does work: a fragment function that reads [[color(n)]] (framebuffer fetch) and
// a compute kernel that uses imageblock memory (MPS).
int nvmtl_tile_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_TILE_SHADING"); on = e && e[0] == '1'; } return on; }
NSString *nvmtl_tile_rewrite(NSString *ll, uint32_t tw, uint32_t th, uint32_t samples, NSString **err);
NSData *nvmtl_translate_with_fc(NSString *ll, NSString *stage, const uint32_t *idx, const uint32_t *sizes, const uint8_t *const *payloads, size_t n, NSString **err);
// The tile function rewritten for one tile size and built as a compute pipeline (cached on the tile pipeline per size).
id nvmtl_tile_compute_pipeline(NVMTLRenderPipelineState *tp, uint32_t tw, uint32_t th, NSString **why) {
    NSNumber *key = @((uint64_t)tp->_tileSamples << 56 | (uint64_t)tw << 28 | th);
    @synchronized (tp) {
        id hit = tp->_tileCps[key]; if (hit) return hit == [NSNull null] ? nil : hit;
        NSString *w = nil;
        NSString *text = nvmtl_tile_rewrite(tp->_tileFn->_air, tw, th, tp->_tileSamples ? tp->_tileSamples : 1u, &w);
        // the function's constant values apply to the rewritten kernel exactly as they would to the original
        NSDictionary *fcs = tp->_tileFn->_fc; const size_t nfc = fcs.count;
        uint32_t *fidx = calloc(nfc ? nfc : 1, sizeof *fidx), *fsz = calloc(nfc ? nfc : 1, sizeof *fsz); uint8_t **fpay = calloc(nfc ? nfc : 1, sizeof *fpay);
        size_t nf = 0;
        for (NSString *key in fcs) {
            NSArray *bytes = fcs[key]; if (![bytes isKindOfClass:[NSArray class]] || !bytes.count || bytes.count > 64) continue;
            uint8_t *b = malloc(bytes.count); for (NSUInteger j = 0; j < bytes.count; j++) b[j] = (uint8_t)[bytes[j] unsignedIntValue];
            fidx[nf] = (uint32_t)key.integerValue; fsz[nf] = (uint32_t)bytes.count; fpay[nf] = b; nf++;
        }
        NSData *spv = text ? nvmtl_translate_with_fc(text, @"kernel", fidx, fsz, (const uint8_t *const *)fpay, nf, &w) : nil;
        for (size_t j = 0; j < nf; j++) free(fpay[j]);
        free(fidx); free(fsz); free(fpay);
        id<MTLComputePipelineState> cps = nil;
        if (spv) {
            NVMTLFunction *v = [NVMTLFunction new]; v->_air = text; v->_spirv = spv; v->_fc = tp->_tileFn->_fc; v->_fname = tp->_tileFn->_fname; v->_stage = @"kernel";
            NSError *e = nil; cps = [(NVMTLDevice *)gNVMTLMainDevice nvmtlComputePSOUncached:v error:&e];
            if (!cps) w = e.localizedDescription ?: @"the compute pipeline for the tile function was refused";
        }
        if (!tp->_tileCps) tp->_tileCps = [NSMutableDictionary new];
        tp->_tileCps[key] = cps ?: (id)[NSNull null];
        if (!cps && why) *why = w ?: @"tile function translation failed";
        if (cps) nvlog("tile function %s: compute pipeline for %ux%u tiles built", tp->_tileFn->_fname.UTF8String ?: "?", tw, th);
        return cps;
    }
}
static NSString *nvmtl_tile_refusal(MTLTileRenderPipelineDescriptor *d) {
    return [NSString stringWithFormat:@"tile render pipeline (%@): REFUSED - tile shading is not carried by this driver (a tile function needs imageblock "
            "access to the colour attachments and a render pass split around a per-tile dispatch)", d.tileFunction.name ?: @"no tile function"];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    if (r) *r = nil;
    if (nvmtl_tile_on() && [(id)d.tileFunction isKindOfClass:[NVMTLFunction class]] && ((NVMTLFunction *)d.tileFunction)->_air.length) {
        NVMTLFunction *tf = (NVMTLFunction *)d.tileFunction;
        NVMTLRenderPipelineState *tp = [NVMTLRenderPipelineState new]; tp->_tileFn = tf;
        tp->_tileSamples = d.rasterSampleCount > 1 ? (uint32_t)d.rasterSampleCount : 1u;
        if (tp->_tileSamples > 1 && !nvmtl_vk_ms_storage_ok()) return nvmtl_fail(err, @"tile render pipeline: REFUSED - a multisampled tile pipeline needs shaderStorageImageMultisample, which this device does not offer");
        NSString *w = nil;   // translate once now (32x32 tiles) so a function that cannot be carried is refused here, with the reason
        if (!nvmtl_tile_compute_pipeline(tp, 32, 32, &w)) { NSString *why = [NSString stringWithFormat:@"tile render pipeline (%@): REFUSED - %@", tf->_fname, w]; nvlog("%s", why.UTF8String); return nvmtl_fail(err, why); }
        return tp;
    }
    NSString *why = nvmtl_tile_refusal(d); nvlog("%s", why.UTF8String);
    return nvmtl_fail(err, why);
}
- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    NSError *e = nil; (void)[self newRenderPipelineStateWithTileDescriptor:d options:o reflection:NULL error:&e];
    if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(nil, nil, e); });
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:(MTLNewRenderPipelineStateCompletionHandler)h {
    MTLRenderPipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:snapshot error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    MTLRenderPipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithDescriptor:snapshot options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)err {
    id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn error:err];
    if (r) *r = ps ? (MTLComputePipelineReflection *)nvmtl_compute_reflection(fn) : nil;
    return ps;
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn options:(MTLPipelineOption)o
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:fn options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}

static NSString *nvmtl_tg_mismatch(id fn, NSUInteger ask, const char *who) {
    if (!ask || ![(id)fn isKindOfClass:[NVMTLFunction class]]) return nil;
    NSUInteger attr = nvmtl_air_max_tg((NVMTLFunction *)fn);
    if (!attr || attr == ask) return nil;
    return [NSString stringWithFormat:@"Kernel specified max total threads per threadgroup (%lu) must match %s specified max total threads "
            "per threadgroup (%lu) - \"%@\" REFUSED, as both real drivers refuse it", (unsigned long)attr, who, (unsigned long)ask, ((NVMTLFunction *)fn)->_fname];
}
static void nvmtl_log_compute_descriptor(MTLComputePipelineDescriptor *d) {
    if (!d) return;
    MTLLinkedFunctions *lf = NVMTL_SINCE(11.0, MTLLinkedFunctions *, d.linkedFunctions, nil);
    unsigned long f = 0, p = 0, b = 0, g = 0;
    if (lf) {
        f = (unsigned long)lf.functions.count;
        b = (unsigned long)NVMTL_SINCE(11.0, NSUInteger, lf.binaryFunctions.count, 0);
        g = (unsigned long)lf.groups.count;
        if ([lf respondsToSelector:@selector(privateFunctions)])
            p = (unsigned long)[(NSArray *)[lf valueForKey:@"privateFunctions"] count];
    }
    nvlog("computePipelineDescriptor: \"%s\" linked=%s functions=%lu private=%lu binary=%lu groups=%lu maxTG=%lu multWidth=%d",
          d.computeFunction.name.UTF8String ?: "(nil)", lf ? "YES" : "no", f, p, b, g,
          (unsigned long)NVMTL_SINCE(10.14, NSUInteger, d.maxTotalThreadsPerThreadgroup, 0),
          (int)d.threadGroupSizeIsMultipleOfThreadExecutionWidth);
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)err {
    nvmtl_log_compute_descriptor(d);
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(NVMTL_SINCE(11.0, NSArray *, d.binaryArchives, nil), nvmtl_archive_key_compute(d.computeFunction));
        if (why) { if (r) *r = nil; return nvmtl_fail(err, why); }
    }
    NSError *le = nil; id<MTLFunction> kfn = nvmtl_link_kernel(d, &le);
    if (!kfn) { if (err) *err = le; if (r) *r = nil; return nil; }
    MTLStageInputOutputDescriptor *stageIn = NVMTL_SINCE(10.12, MTLStageInputOutputDescriptor *, d.stageInputDescriptor, nil);
    if (stageIn && [(id)kfn isKindOfClass:[NVMTLFunction class]]) {
        NSError *se = nil; NVMTLFunction *sf = nvmtl_kernel_with_stage_in((NVMTLFunction *)kfn, stageIn, &se);
        if (!sf) { if (err) *err = se; if (r) *r = nil; return nil; }
        kfn = sf;
    }
    NSString *tgWhy = nvmtl_tg_mismatch(kfn, NVMTL_SINCE(10.14, NSUInteger, d.maxTotalThreadsPerThreadgroup, 0), "compute pipeline");
    if (tgWhy) { if (r) *r = nil; return nvmtl_fail(err, tgWhy); }
    id<MTLComputePipelineState> ps = [self nvmtlComputePSOUncached:kfn error:err];   // never the memo: the descriptor state below is set on it
    if ([(id)ps isKindOfClass:[NVMTLComputePipelineState class]]) { ((NVMTLComputePipelineState *)ps)->_icb = NVMTL_SINCE(11.0, BOOL, d.supportIndirectCommandBuffers, NO);
        if (NVMTL_SINCE(11.0, BOOL, d.supportIndirectCommandBuffers, NO)) nvmtl_icb_register_pipeline(ps, YES);
        ((NVMTLComputePipelineState *)ps)->_askT = NVMTL_SINCE(10.14, NSUInteger, d.maxTotalThreadsPerThreadgroup, 0);
        ((NVMTLComputePipelineState *)ps)->_reqTG = nvmtl_desc_size(d, @selector(requiredThreadsPerThreadgroup));
        ((NVMTLComputePipelineState *)ps)->_label = [d.label copy]; }
    if (r) *r = ps ? (MTLComputePipelineReflection *)nvmtl_compute_reflection(kfn) : nil;
    return ps;
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)h {
    MTLComputePipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> ps = [self newComputePipelineStateWithDescriptor:snapshot options:o reflection:&reflection error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, reflection, e); });
    }}];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)err {
    nvlog("cpdesc: withDescriptor:error: -> options route");
    return [self newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:err];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)h {
    MTLComputePipelineDescriptor *snapshot = [d copy];
    [nvmtl_pipeline_compile_queue() addOperationWithBlock:^{ @autoreleasepool {
        NSError *e = nil; id<MTLComputePipelineState> ps = [self newComputePipelineStateWithDescriptor:snapshot options:MTLPipelineOptionNone reflection:nil error:&e];
        if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, e); });
    }}];
}
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)lib error:(NSError **)err { return nvmtl_new_dylib(lib, err); }
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)err { return nvmtl_new_dylib_url(url, err); }
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)err { return nvmtl_new_binary_archive(d, err); }
- (BOOL)supportsShaderBarycentricCoordinates {
    struct nvmtl_caps c = { nvmtl_vk_barycentrics_available(), nvmtl_vk_rt_available() };
    return nvmtl_claim_barycentrics(&c) ? YES : NO;
}
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type { return (NSUInteger)nvmtl_heap_entry_size((int)type); }   // macOS 26; the build targets 15
#pragma clang diagnostic pop
- (uint64_t)queryTimestampFrequency { return nvmtl_vk_timestamp_frequency(); }
// Capability answers that were left to the base class. Each is a property of the Vulkan device, not a guess:
// vertex amplification runs as multiview (NVMTL_VERTEX_AMPLIFICATION=1) up to the device's multiview view count
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return nvmtl_cap_vertex_amplification((uint32_t)MIN(count, (NSUInteger)UINT32_MAX), nvmtl_vk_multiview_views()); }
// Each answer is the device's own: the format features, sample counts and shader features queried when the Vulkan device was made
// (nvmtl_caps_query.h). A device without the bit answers NO.
- (BOOL)supports32BitFloatFiltering { return nvmtl_vk_init() == 0 && nvmtl_vk_cap_float32_filtering(); }
- (BOOL)supports32BitMSAA { return nvmtl_vk_init() == 0 && nvmtl_vk_cap_float32_msaa(); }
- (BOOL)supportsPullModelInterpolation { return nvmtl_vk_init() == 0 && nvmtl_vk_cap_pull_model(); }
- (BOOL)supportsQueryTextureLOD { return nvmtl_cap_query_texture_lod(nvmtl_vk_init() == 0, 1); }   // the translator lowers OpImageQueryLod
// the pipeline builds this driver runs at once (nvmtl_pipeline_compile_width)
- (NSUInteger)maximumConcurrentCompilationTaskCount { return (NSUInteger)nvmtl_pipeline_compile_width(); }
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)d {
    const char *why = NULL; uint32_t vkf = 0, bpp = 0; int a8 = 0; MTLPixelFormat f = d ? d.pixelFormat : MTLPixelFormatInvalid;
    if (!d) why = "no descriptor";
    else if (d.textureType != MTLTextureType2D) why = "not a 2D texture";
    else if (d.mipmapLevelCount != 1) why = "mipmapped";
    else if (d.sampleCount > 1 || d.arrayLength != 1 || d.depth != 1) why = "multisampled, arrayed or deep";
    else if (!d.width || !d.height || d.width > 16384 || d.height > 16384) why = "size out of range";
    else if (f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float || f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth24Unorm_Stencil8
             || f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatX32_Stencil8 || f == MTLPixelFormatX24_Stencil8) why = "a depth/stencil format";
    else if (f >= 130 && f < 250) why = "a block-compressed or subsampled format";
    else if (nvmtl_pixfmt(f, &vkf, &bpp, &a8) || !bpp) why = "a pixel format this driver cannot make";
    if (why) {
        nvlog("copyIOSurfaceSharedTextureProperties: fmt %lu %lux%lu type %lu mips %lu -> nil (%s; apps3)", (unsigned long)f,
              (unsigned long)(d ? d.width : 0), (unsigned long)(d ? d.height : 0), (unsigned long)(d ? d.textureType : 0), (unsigned long)(d ? d.mipmapLevelCount : 0), why);
        return nil; }
    size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)d.width * bpp);
    size_t alloc = IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * (size_t)d.height);
    NSMutableDictionary *p = [@{ (__bridge NSString *)kIOSurfaceWidth: @(d.width), (__bridge NSString *)kIOSurfaceHeight: @(d.height),
                                 (__bridge NSString *)kIOSurfaceBytesPerElement: @(bpp), (__bridge NSString *)kIOSurfaceBytesPerRow: @(row),
                                 (__bridge NSString *)kIOSurfaceAllocSize: @(alloc) } mutableCopy];
    nvlog("copyIOSurfaceSharedTextureProperties: fmt %lu %lux%lu -> %zu B/row, %zu B (apps1)", (unsigned long)f, (unsigned long)d.width, (unsigned long)d.height, row, alloc);
    return p;
}
- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)h {
    id<MTLTexture> t = [super newSharedTextureWithHandle:h];
    BOOL ours = [(id)t isKindOfClass:[NVMTLTexture class]];
    if (ours) ((NVMTLTexture *)t)->_shareable = YES;
    nvlog("newSharedTextureWithHandle: %p -> %p%s", (__bridge void *)h, (__bridge void *)t, !t ? " (nil)" : ours ? " shareable" : " NOT ours - left as it is");
    return t;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)h {
    nvlog("newSharedEventWithHandle: %p -> nil (cross-process shared events are not built; apps3)", (__bridge void *)h);
    return nil;
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)dd {
    NVMTLDepthStencilState *s = [NVMTLDepthStencilState new];
    s->_label = [dd.label copy];
    s->_write = dd.isDepthWriteEnabled ? 1 : 0;
    s->_compare = (int)dd.depthCompareFunction;
    MTLStencilDescriptor *sd[2] = { dd.frontFaceStencil, dd.backFaceStencil }; uint32_t *o[2] = { s->_sf, s->_sb };
    for (int f = 0; f < 2; f++) {
        MTLStencilDescriptor *x = sd[f];
        o[f][0] = x ? (uint32_t)x.stencilCompareFunction : 7u;   o[f][1] = x ? (uint32_t)x.stencilFailureOperation : 0u;
        o[f][2] = x ? (uint32_t)x.depthFailureOperation : 0u;    o[f][3] = x ? (uint32_t)x.depthStencilPassOperation : 0u;
        o[f][4] = x ? (uint32_t)(x.readMask & 0xffu) : 0xffu;   o[f][5] = x ? (uint32_t)(x.writeMask & 0xffu) : 0xffu;
        if (o[f][0] != 7u || o[f][1] || o[f][2] || o[f][3]) s->_stencil = 1;
    }
    nvlog("newDepthStencilStateWithDescriptor: -> %p (write %d, compare %d, stencil %d f{%u %u %u %u %x %x} b{%u %u %u %u %x %x})",
          (__bridge void *)s, s->_write, s->_compare, s->_stencil, s->_sf[0], s->_sf[1], s->_sf[2], s->_sf[3], s->_sf[4], s->_sf[5],
          s->_sb[0], s->_sb[1], s->_sb[2], s->_sb[3], s->_sb[4], s->_sb[5]);
    return s; }

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)sd {
    if (nvmtl_vk_init()) return nil;
    NVMTLSamplerState *s = [NVMTLSamplerState new];
    s->_label = [sd.label copy];
    if (!sd.normalizedCoordinates) {
        static NSString *const addresses[6] = {@"ClampToEdge",@"MirrorClampToEdge",@"Repeat",@"MirroredRepeat",@"ClampToZero",@"ClampToBorder"};
        static NSString *const compare[8] = {@"None",@"Less",@"Equal",@"LessEqual",@"Greater",@"NotEqual",@"GreaterEqual",@"Always"};
        static NSString *const mips[3] = {@"None",@"Nearest",@"Linear"};
        static NSString *const borders[3] = {@"TransparentBlack",@"OpaqueBlack",@"OpaqueWhite"};
        if (sd.sAddressMode >= 6 || sd.tAddressMode >= 6 || sd.rAddressMode >= 6 || sd.compareFunction >= 8) return nil;
        typedef struct {
            uint32_t minf, magf, mipf, as, at, ar, cmp, border, lminb, lmaxb;
            NSUInteger aniso;
        } nvmtl_px_key;
        static nvmtl_px_key px_keys[32];
        static CFTypeRef px_dicts[32];
        static uint32_t px_count;
        static os_unfair_lock px_lock = OS_UNFAIR_LOCK_INIT;
        float lmin = sd.lodMinClamp, lmax = sd.lodMaxClamp;
        uint32_t lminb = 0, lmaxb = 0;
        memcpy(&lminb, &lmin, sizeof lminb);
        memcpy(&lmaxb, &lmax, sizeof lmaxb);
        nvmtl_px_key pk = {
            .minf = sd.minFilter == MTLSamplerMinMagFilterLinear ? 1u : 0u,
            .magf = sd.magFilter == MTLSamplerMinMagFilterLinear ? 1u : 0u,
            .mipf = (uint32_t)MIN((NSUInteger)sd.mipFilter, 2u),
            .as = (uint32_t)sd.sAddressMode, .at = (uint32_t)sd.tAddressMode, .ar = (uint32_t)sd.rAddressMode,
            .cmp = (uint32_t)sd.compareFunction,
            .border = (uint32_t)MIN(NVMTL_SINCE(10.12, NSUInteger, sd.borderColor, 0), 2u),
            .lminb = lminb, .lmaxb = lmaxb, .aniso = sd.maxAnisotropy
        };
        s->_pxSig = (nvmtl_px_sampler_sig){
            .minf = pk.minf, .magf = pk.magf, .mipf = pk.mipf,
            .as = pk.as, .at = pk.at, .ar = pk.ar,
            .cmp = pk.cmp, .border = pk.border,
            .lminb = nvmtl_pxkey_float_bits(lmin), .lmaxb = nvmtl_pxkey_float_bits(lmax),
            .aniso = (uint32_t)pk.aniso, .pad = 0u
        };
        s->_hasPxSig = YES;
        NSDictionary *cached = nil;
        if (!getenv("NVMTL_PIXEL_SAMPLER_CACHE_OFF")) {
            os_unfair_lock_lock(&px_lock);
            for (uint32_t i = 0; i < px_count; i++) {
                if (memcmp(&px_keys[i], &pk, sizeof pk) == 0) { cached = (__bridge NSDictionary *)px_dicts[i]; break; }
            }
            os_unfair_lock_unlock(&px_lock);
        }
        if (cached) {
            s->_pixelState = cached;
        } else {
            NSDictionary *ps = @{@"min_filter": pk.minf ? @"Linear" : @"Nearest",
                @"mag_filter": pk.magf ? @"Linear" : @"Nearest",
                @"mip_filter": mips[pk.mipf],
                @"address_mode_s": addresses[pk.as], @"address_mode_t": addresses[pk.at], @"address_mode_r": addresses[pk.ar],
                @"coordinates": @"Pixel", @"compare_function": compare[pk.cmp], @"max_anisotropy": @(pk.aniso),
                @"lod_min_clamp": @(lmin), @"lod_max_clamp": @(lmax),
                @"border_color": borders[pk.border],
                @"reduction": @"WeightedAverage", @"lod_bias": @0};
            s->_pixelState = ps;
            if (!getenv("NVMTL_PIXEL_SAMPLER_CACHE_OFF")) {
                os_unfair_lock_lock(&px_lock);
                uint32_t found = px_count;
                for (uint32_t i = 0; i < px_count; i++) {
                    if (memcmp(&px_keys[i], &pk, sizeof pk) == 0) { found = i; break; }
                }
                if (found == px_count && px_count < 32) {
                    px_keys[px_count] = pk;
                    px_dicts[px_count] = CFBridgingRetain(ps);
                    px_count++;
                }
                os_unfair_lock_unlock(&px_lock);
            }
            static _Atomic uint32_t px_logged;
            if (atomic_fetch_add(&px_logged, 1) < 4)
                nvlog("pixel sampler: %s", ps.description.UTF8String);
        }
    }
    int linear = (sd.minFilter == MTLSamplerMinMagFilterLinear || sd.magFilter == MTLSamplerMinMagFilterLinear);
    int repeat = (sd.sAddressMode == MTLSamplerAddressModeRepeat);
    int failed;
    if (sd.normalizedCoordinates && !getenv("NVMTL_NO_SAMPLER_CONTRACT")) {
        if ((NSUInteger)sd.minFilter > 1 || (NSUInteger)sd.magFilter > 1 || (NSUInteger)sd.mipFilter > 2 ||
            (NSUInteger)sd.sAddressMode > 5 || (NSUInteger)sd.tAddressMode > 5 || (NSUInteger)sd.rAddressMode > 5 ||
            (NSUInteger)sd.compareFunction > 7 || NVMTL_SINCE(10.12, NSUInteger, sd.borderColor, 0) > 2 || sd.maxAnisotropy < 1 || sd.maxAnisotropy > 16) return nil;
        nvmtl_sampler_desc request = { .min_filter = (uint32_t)sd.minFilter, .mag_filter = (uint32_t)sd.magFilter,
            .mip_filter = (uint32_t)sd.mipFilter, .address_s = (uint32_t)sd.sAddressMode, .address_t = (uint32_t)sd.tAddressMode,
            .address_r = (uint32_t)sd.rAddressMode, .compare_function = (uint32_t)sd.compareFunction,
            .max_anisotropy = (uint32_t)sd.maxAnisotropy, .border_color = (uint32_t)NVMTL_SINCE(10.12, NSUInteger, sd.borderColor, 0),
            .lod_min = sd.lodMinClamp, .lod_max = sd.lodMaxClamp };
        failed = nvmtl_vk_sampler_create_desc(&request, &s->_s);
    } else
        failed = nvmtl_vk_sampler_create(linear, repeat, &s->_s);
    if (failed) { nvlog("newSamplerStateWithDescriptor: FAILED"); return nil; }
    nvlog("newSamplerStateWithDescriptor: -> %p (%s, %s)", (__bridge void *)s,
          linear ? "linear" : "nearest", repeat ? "repeat" : "clamp");
    return s; }

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
    // a pipeline asked again for the same function object is the one made the first time (nvmtl_obj_memo.h)
    if (err) *err = nil;
    const BOOL memo = [(id)fn isKindOfClass:[NVMTLFunction class]] && !((NVMTLFunction *)fn)->_needsLink;
    NSValue *mk = memo ? [NSValue valueWithNonretainedObject:fn] : nil;
    id<MTLComputePipelineState> hit = nvmtl_obj_memo_get(NVMTL_MEMO_CPS, mk);
    if (hit) return hit;
    id<MTLComputePipelineState> ps = [self nvmtlComputePSOUncached:fn error:err];
    if (ps && [(id)ps isKindOfClass:[NVMTLComputePipelineState class]] && ((NVMTLComputePipelineState *)ps)->_function == (id)fn) nvmtl_obj_memo_put(NVMTL_MEMO_CPS, mk, ps);
    return ps;
}
- (id<MTLComputePipelineState>)nvmtlComputePSOUncached:(id<MTLFunction>)fn error:(NSError **)err {
    if (err) *err = nil;
    if (nvmtl_vk_init()) return nvmtl_fail(err, @"newComputePipelineState: Vulkan is not up in this process");
    if (fn && ![(id)fn isKindOfClass:[NVMTLFunction class]])
        return nvmtl_fail(err, [NSString stringWithFormat:
            @"newComputePipelineState: REFUSED - this function is not ours: %s", object_getClassName(fn)]);
    NVMTLFunction *f = (NVMTLFunction *)fn;
    // EVERY compute pipeline, named, bypassing nvlog's per-site dedupe (which hid the RT
    //    pipelines behind cs_main_ and made a run read as "never linked"). This is the only way to tell a
    //    pipeline created from a DESCRIPTOR (which carries linkedFunctions) from one created with a bare
    //    function - the latter reaches the relink below with nil linked functions, so its handles can
    //    never resolve. rgs_reference_wavefront_trace asks for 8 handles and gets nil on exactly that path.
    {
        FILE *lg = fopen(nvmtl_log_path(), "a");
        if (lg) {
            fprintf(lg, "pid %d NVMTL: computePipelineFromFunction: \"%s\" needsLink=%s\n", getpid(),
                    f ? f->_fname.UTF8String : "(nil)", (f && f->_needsLink) ? "YES" : "no");
            fclose(lg);
        }
    }
    if (f && f->_needsLink) { NSError *le = nil; id<MTLFunction> lk = nvmtl_link_stage(fn, nil, nil, &le); if (!lk) { if (err) *err = le; return nil; } f = (NVMTLFunction *)lk; fn = lk; }
    // Machine code compiled ahead of time (NVMTLSass.m), from the linker or looked up for this function, runs
    // instead of a Vulkan pipeline, which is then never built for it.
    id sass = f ? (f->_sassKernel ?: nvmtl_sass_kernel_for_function(f)) : nil;
    if (sass && f.functionType == MTLFunctionTypeKernel) {
        NVMTLComputePipelineState *ps = [NVMTLComputePipelineState new];
        ps->_function = f; ps->_attrT = nvmtl_air_max_tg(f); ps->_sassKernel = sass; ps->_sassOnly = YES;
        nvlog("newComputePipelineStateWithFunction: %s -> %p from compiled machine code",
              f->_fname.UTF8String, (__bridge void *)ps);
        return ps;
    }
    if (!f || !f->_spirv) return nvmtl_fail(err, @"newComputePipelineState: function has no SPIR-V");
    // A replacement module for one translated kernel, from a whole file (a developer override). The application profile's
    // kernel edit is applied later, where every compute pipeline is created (nvmtl_vk_compute_pipeline_create_g).
    const char *compatPath = getenv("NVMTL_BDA_PROBE_FILE");
    static char compatShaderKey;
    if (compatPath && !objc_getAssociatedObject(f, &compatShaderKey)) {
        uint32_t hash = 2166136261u;
        for (NSUInteger i = 0; i < f->_spirv.length; i++) { hash ^= ((const uint8_t *)f->_spirv.bytes)[i]; hash *= 16777619u; }
        const char *targetText = getenv("NVMTL_BDA_PROBE_HASH");
        uint32_t target = targetText ? (uint32_t)strtoul(targetText, NULL, 16) : 0xd57e32ceu;
        if (hash == target) {
            NSData *replacement = [NSData dataWithContentsOfFile:@(compatPath)];
            if (replacement.length < 20 || (replacement.length & 3u) || ((const uint32_t *)replacement.bytes)[0] != 0x07230203u)
                return nvmtl_fail(err, @"Configured shader compatibility module is unavailable");
            f->_spirv = replacement;
            objc_setAssociatedObject(f, &compatShaderKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            nvlog("replacement module for %08x: %lu bytes from NVMTL_BDA_PROBE_FILE", hash, (unsigned long)replacement.length);
        }
    }

    if (f.functionType != MTLFunctionTypeKernel) {
        nvlog("newComputePipelineState: \"%s\" is a %s, not a kernel — REFUSED",
              f->_fname.UTF8String, f->_stage.length ? f->_stage.UTF8String : "non-kernel");
        if (err) *err = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                        userInfo:@{ NSLocalizedDescriptionKey: @"function is not a kernel" }];
        return nil;
    }
    NVMTLComputePipelineState *ps = [NVMTLComputePipelineState new];
    ps->_function = f;
    nvmtl_pipeline_key_log(f, "kernel", &ps->_p);
    ps->_attrT = nvmtl_air_max_tg(f);
    if (nvmtl_vk_compute_pipeline_create(f->_spirv.bytes, f->_spirv.length, &ps->_p)) {
        return nvmtl_fail(err, @"newComputePipelineState: vkCreateComputePipelines FAILED"); }
    if (g_app_edit_last) {
        objc_setAssociatedObject(ps, &g_app_edit_ps_key, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        nvlog("profile: %s: edited kernel %s (module %08x -> %08x)", g_app_profile->exe, f->_fname.UTF8String,
              g_app_profile->shader_from, g_app_profile->shader_to);
    }
    nvlog("newComputePipelineStateWithFunction: %s -> %p (%lu B of SPIR-V)",
          f->_fname.UTF8String, (__bridge void *)ps, (unsigned long)f->_spirv.length);
    nvmtl_vendor_attach_sass(self, ps, f);
    { id apple = nvmtl_vendor_apple_pipeline(self, f); if (apple) return apple; }
    return ps; }

- (BOOL)supportsRaytracing { const BOOL y = nvmtl_vk_rt_available() != 0; static int said; if (!said++) nvlog("QUERY supportsRaytracing -> %s", y ? "YES" : "NO"); return y; }
- (BOOL)supportsRaytracingFromRender { const BOOL y = nvmtl_vk_rt_available() != 0; static int said; if (!said++) nvlog("QUERY supportsRaytracingFromRender -> %s", y ? "YES" : "NO"); return y; }
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = { 0, 0, 0 };
    // One per thread: these are filled from the descriptor and read by the build, and the game
    // encodes from nine threads at once. Shared, two builds in flight overwrite each other's
    // geometry and a structure gets built from another mesh.
    static _Thread_local nvmtl_geom geoms[NVMTL_MAX_GEOMS]; int instance = 0; uint32_t icount = 0;
    uint32_t n = nvmtl_geoms_from_descriptor(desc, geoms, NVMTL_MAX_GEOMS, &instance, &icount, nil);
    size_t as = 0, sc = 0;
    if (nvmtl_vk_accel_sizes(geoms, n, instance, icount, &as, &sc)) {
        nvlog("accelerationStructureSizesWithDescriptor: FAILED (%s)", nvmtl_vk_rt_available() ? "sizes" : "no ray tracing on this NVK"); return s; }
    s.accelerationStructureSize = as; s.buildScratchBufferSize = sc + 256; s.refitScratchBufferSize = sc + 256;
    nvlog("accelerationStructureSizesWithDescriptor: %s -> %zu bytes, scratch %zu", instance ? "instances" : "primitives", as, sc);
    return s;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    if (nvmtl_vk_init() || !nvmtl_vk_rt_available()) { nvlog("newAccelerationStructureWithSize: no ray tracing on this NVK"); return nil; }
    NVMTLAccelerationStructure *a = [NVMTLAccelerationStructure new];
    a->_storage = MTLStorageModePrivate;
    const size_t as_len = size < 256 ? 256 : size;
    if (nvmtl_vk_buffer_create(as_len, 0, &a->_b)) {
        // Every other resource falls back to system memory when VRAM refuses it; this one used to
        // return nil instead. A nil acceleration structure is far worse than a slow one: the game
        // keeps the nil, hands it back at build time (the "nil structure" refusal), and the
        // structure its instance descriptors still name is never built - so the traversal reads
        // uninitialised memory and the channel faults at an address that moves from run to run.
        nvlog("newAccelerationStructureWithSize:%lu: VRAM refused - placing it in system memory", (unsigned long)size);
        if (nvmtl_vk_buffer_create(as_len, 1, &a->_b)) {
            nvmtl_alloc_failed("newAccelerationStructureWithSize");
            nvmtl_rt_count_bump(NVMTL_RT_AS_FAILED);
            nvlog("newAccelerationStructureWithSize: FAILED in system memory too");
            return nil;
        }
        nvmtl_rt_count_bump(NVMTL_RT_AS_SYSMEM);
    } else nvmtl_rt_count_bump(NVMTL_RT_AS_VRAM);
    nvmtl_alloc_ok();
    nvlog("newAccelerationStructureWithSize:%lu -> %p", (unsigned long)size, (__bridge void *)a); return a;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = [self accelerationStructureSizesWithDescriptor:desc];
    return s.accelerationStructureSize ? [self newAccelerationStructureWithSize:s.accelerationStructureSize] : nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    size_t want = size < 256 ? 256 : size, sz = want, al = 256;
    if (nvmtl_vk_buffer_size_align(want, &sz, &al)) { sz = want; al = 256; }
    if (sz < want) sz = want;
    if (al < 256) al = 256;
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    MTLAccelerationStructureSizes s = [self accelerationStructureSizesWithDescriptor:desc];
    if (!s.accelerationStructureSize) { MTLSizeAndAlign r = { 0, 256 }; return r; }
    return [self heapAccelerationStructureSizeAndAlignWithSize:s.accelerationStructureSize];
}
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)count { return NO; }
- (id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)descriptor { return nil; }
- (BOOL)supportsInt64 { return YES; }
- (BOOL)isQuadDataSharingSupported { return YES; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)p {
    return p == MTLCounterSamplingPointAtDrawBoundary || p == MTLCounterSamplingPointAtDispatchBoundary || p == MTLCounterSamplingPointAtBlitBoundary;
}
- (NSArray *)counterSets { return @[nvmtl_timestamp_counter_set()]; }
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)desc error:(NSError **)err {
  // Counter sample buffers arrive with macOS 10.15. An app built with a newer SDK can still find this method on an older
  // system and call it with the nil descriptor that system gives it; it gets nil there.
  if (@available(macOS 10.15, *)) {
    const NSUInteger n = desc.sampleCount;
    NSInteger code = MTLCounterSampleBufferErrorInvalid;
    const char *why = !desc ? "no descriptor"
                    : ![desc.counterSet.name isEqualToString:MTLCommonCounterSetTimestamp] ? "a counter set this device does not offer"
                    : (!n || n > 32768) ? "a sample count outside 1..32768" : NULL;
    void *pool = why ? NULL : nvmtl_vk_ts_pool_create((uint32_t)n);
    if (!why && !pool) { why = "the query pool could not be made"; code = MTLCounterSampleBufferErrorInternal; }
    if (why) {
        nvlog("newCounterSampleBuffer: refused - %s (set %s, %lu samples)", why, desc.counterSet.name.UTF8String ?: "nil", (unsigned long)n);
        if (err) *err = [NSError errorWithDomain:MTLCounterErrorDomain code:code
                                        userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"counter sample buffer refused: %s", why]}];
        return nil;
    }
    NVMTLCounterSampleBuffer *b = [NVMTLCounterSampleBuffer new];
    b->_pool = pool; b->_count = n; b->_storage = desc.storageMode; b->_label = [desc.label copy]; b->_dev = self;
    if (err) *err = nil;
    return b;
  }
  if (err) *err = nil;
  return nil;
}
- (void)sampleTimestamps:(MTLTimestamp *)cpu gpuTimestamp:(MTLTimestamp *)gpu {
    uint64_t c = 0, g = 0;
    if (nvmtl_vk_gpu_timestamp(&c, &g)) {
        static int said; if (!said++) nvlog("sampleTimestamps: the GPU clock could not be read - gpu answers 0 (said once)");
    }
    if (cpu) *cpu = c;
    if (gpu) *gpu = g;
}
- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)d error:(NSError **)err {
    if (err) *err = nil;
    NVMTLResidencySet *r = [NVMTLResidencySet new]; r->_dev = self; r->_label = d.label; r->_allocs = [NSMutableArray new];
    nvlog("newResidencySetWithDescriptor: -> %p (residency is implicit here)", (__bridge void *)r); return r;
}
- (id<MTLEvent>)newEvent { NVMTLEvent *e = [NVMTLEvent new]; e->_dev = self; return e; }
- (id<MTLSharedEvent>)newSharedEvent { NVMTLSharedEvent *e = [NVMTLSharedEvent new]; e->_dev = self; return e; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
// Whether this process is a game, by what macOS's own Game Mode daemon reads from the app's Info.plist: the games category, or
// LSSupportsGameMode. Used only by the opt-in Game Mode GPU priority (nvmtl_game_priority.h).
int nvmtl_process_is_game(void)
{
    NSDictionary *info = [[NSBundle mainBundle] infoDictionary];
    if (![info isKindOfClass:[NSDictionary class]]) return 0;
    if ([[info objectForKey:@"LSApplicationCategoryType"] isEqual:@"public.app-category.games"]) return 1;
    id opt = [info objectForKey:@"LSSupportsGameMode"];
    return [opt respondsToSelector:@selector(boolValue)] && [opt boolValue];
}
// Whether a game is active, from the state the policy helper publishes: the notify(3) key com.nullmoth.gamemode.active holds
// 1 while a game is in the foreground, and the root-owned file /Library/NullMoth/gamemode-active exists then. Either says yes.
int nvmtl_game_active(void)
{
    int token = 0;
    if (notify_register_check("com.nullmoth.gamemode.active", &token) == NOTIFY_STATUS_OK) {
        uint64_t state = 0;
        int ok = notify_get_state(token, &state) == NOTIFY_STATUS_OK;
        notify_cancel(token);
        if (ok && state == 1) return 1;
    }
    return access("/Library/NullMoth/gamemode-active", R_OK) == 0;
}

const char *nvmtl_process_exe_path(void)
{
    static char path[1024];
    uint32_t n = sizeof path;
    return _NSGetExecutablePath(path, &n) == 0 ? path : "";
}

// NVMTL_APPLE_FAMILY=<n>: also answer YES for MTLGPUFamilyApple1..Apple<n> (default 0: none).
// Measured on Cyberpunk 2077: its whole GPU capability decision is five queries - supportsFamily
// Apple6 (asked exactly once), name (twice), supportsRaytracing and supportsRaytracingFromRender -
// and a NO to Apple6 puts it on the minimal tier with ray tracing refused before any acceleration
// structure is touched. Six is also the most that is safe to claim: Apple7 and above promise
// simdgroup matrices, and claiming them makes MPS select its A14 convolution kernels, which this
// translator refuses. Any Apple family also implies tile shaders, imageblocks and memoryless
// textures, which this driver does not implement, so the claim stays off unless asked for and is
// a per-process measurement knob, not a default identity.
static NSInteger nvmtl_apple_family_max(void)
{
    static NSInteger n = -1;
    if (n < 0) { const char *e = getenv("NVMTL_APPLE_FAMILY"); n = (e && *e) ? atoi(e) : 0; if (n < 0) n = 0; if (n > 9) n = 9; }
    return n;
}
// The answer to each family query, logged once per family: whether an application's ray-tracing option is offered is decided
// by these answers, and the only way to tell a refused family from a refused ray-tracing capability is to see both.
static BOOL nvmtl_family_answer(NSInteger f, BOOL yes, const char *why)
{
    static _Atomic uint32_t seen; const uint32_t bit = 1u << ((f % 1000) & 15);
    if (!(atomic_fetch_or(&seen, bit) & bit))
        nvlog("QUERY supportsFamily %ld -> %s (%s; claim up to Apple%ld)", (long)f, yes ? "YES" : "NO", why, (long)nvmtl_apple_family_max());
    return yes;
}
- (BOOL)supportsFamily:(MTLGPUFamily)f {
    if (nvmtl_mfx_profile_depth && (NSInteger)f >= 1001 && (NSInteger)f <= 1009) return NO;
    switch ((NSInteger)f) {
        case MTLGPUFamilyMac2: case MTLGPUFamilyCommon1: case MTLGPUFamilyCommon2: case MTLGPUFamilyCommon3: return YES;
        case 2001 : return YES;
        case 5001 : { struct nvmtl_caps c = { 0, 0 }; return nvmtl_claim_metal3(&c) ? YES : NO; }   // MTLGPUFamilyMetal3
        case 5002 : { struct nvmtl_caps c = { 0, 0 }; return nvmtl_claim_metal3(&c) && nvmtl_m4_enabled() ? YES : NO; }   // MTLGPUFamilyMetal4: the Metal 4 command model in NVMTLMetal4.m, on top of Metal 3
        default: break;
    }
    if ((NSInteger)f >= 1001 && (NSInteger)f <= 1009) return nvmtl_family_answer(f, (NSInteger)f <= 1000 + nvmtl_apple_family_max(), "Apple family");
    if ((NSInteger)f >= 1001 && (NSInteger)f <= 1000 + nvmtl_apple_family_max()) return YES;
    return NO;
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)fs API_DEPRECATED("Use supportsFamily instead", macos(10.11, 13.0), ios(8.0, 16.0), tvos(9.0, 16.0)) { return fs >= 10000 && fs <= 10005; }
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)hd {
    if (!hd || !hd.size) { nvlog("newHeapWithDescriptor: no size"); return nil; }
    const MTLHeapType hdType = NVMTL_SINCE(10.15, MTLHeapType, hd.type, MTLHeapTypeAutomatic);   // heaps before macOS 10.15 are all automatic
    const MTLHazardTrackingMode hdHazard = NVMTL_SINCE(10.15, MTLHazardTrackingMode, hd.hazardTrackingMode, MTLHazardTrackingModeDefault);
    if (hdType == MTLHeapTypeSparse) {   // NVMTL_SPARSE_TEXTURES=1: one device memory carved into 64 KiB pages
        if (!nvmtl_vk_sparse_textures_ok()) { nvlog("newHeapWithDescriptor: a sparse heap needs NVMTL_SPARSE_TEXTURES=1 and sparse residency on this device -> nil"); return nil; }
        const NSUInteger size = (hd.size + NVMTL_SPARSE_BLOCK_BYTES - 1) / NVMTL_SPARSE_BLOCK_BYTES * NVMTL_SPARSE_BLOCK_BYTES;
        NVMTLHeap *sh = [NVMTLHeap new];
        sh->_dev = self; sh->_size = size; sh->_used = 0; sh->_storage = MTLStorageModePrivate; sh->_cache = hd.cpuCacheMode; sh->_type = MTLHeapTypeSparse; sh->_hazard = hdHazard;
        if (nvmtl_vk_heap_create(size, 0, &sh->_hm)) { nvlog("newHeapWithDescriptor: SPARSE %lu bytes FAILED", (unsigned long)size); return nil; }
        const uint32_t npages = (uint32_t)(size / NVMTL_SPARSE_BLOCK_BYTES);
        sh->_poolBits = calloc(nvmtl_page_pool_words(npages), sizeof(uint64_t)); if (!sh->_poolBits) return nil;
        nvmtl_page_pool_init(&sh->_pool, sh->_poolBits, npages); sh->_sparse = YES;
        nvlog("newHeapWithDescriptor: SPARSE %lu bytes, %u pages -> %p", (unsigned long)size, npages, (__bridge void *)sh);
        return sh;
    }
    NVMTLHeap *h = [NVMTLHeap new];
    h->_dev = self; h->_size = hd.size; h->_used = 0; h->_storage = hd.storageMode; h->_cache = hd.cpuCacheMode; h->_type = hdType;
    h->_hazard = hdHazard;
    if (hdType == MTLHeapTypePlacement) {
        if (nvmtl_vk_heap_create(hd.size, hd.storageMode == MTLStorageModeShared, &h->_hm)) { nvlog("newHeapWithDescriptor: PLACEMENT %lu bytes FAILED", (unsigned long)hd.size); return nil; }
        nvlog("newHeapWithDescriptor: PLACEMENT %lu bytes (%s) -> %p", (unsigned long)hd.size, hd.storageMode == MTLStorageModeShared ? "shared" : "private", (__bridge void *)h);
        return h;
    }
    if (!getenv("NVMTL_NO_HEAP_ALIAS") && (hd.storageMode == MTLStorageModePrivate || hd.storageMode == MTLStorageModeShared))
        nvmtl_heap_back(h, hd.size, hd.storageMode == MTLStorageModeShared);
    nvlog("newHeapWithDescriptor: %lu bytes -> %p", (unsigned long)hd.size, (__bridge void *)h);
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    size_t sz = len, al = 256;
    if (nvmtl_vk_buffer_size_align(len, &sz, &al)) { sz = len; al = 256; }
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    uint32_t dvk = 0, dasp = 0, vkf = 0, bpp = 0; int a8 = 0; size_t sz = 0, al = 256;
    int depth = d && nvmtl_depthfmt(d.pixelFormat, &dvk, &dasp) == 0;
    if (!d || (!depth && nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8))) { MTLSizeAndAlign r = { 0, 256 }; return r; }
    uint32_t mtl_type = (uint32_t)d.textureType;
    uint32_t layers = nvmtl_vk_layers_for_desc(mtl_type, (uint32_t)d.arrayLength, (uint32_t)d.depth);
    if (nvmtl_vk_image_size_align((uint32_t)d.width, (uint32_t)d.height, depth ? dvk : vkf, (uint32_t)d.mipmapLevelCount, mtl_type, layers, depth,
                                  (d.usage & MTLTextureUsageShaderWrite) != 0 && !a8, &sz, &al)) { sz = d.width * d.height * (bpp ? bpp : 4); al = 256; }
    MTLSizeAndAlign r = { sz, al }; return r;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d
                                                       maxCommandCount:(NSUInteger)n options:(MTLResourceOptions)o {
    if (!n) { nvlog("newIndirectCommandBufferWithDescriptor: maxCommandCount 0"); return nil; }
    NVMTLIndirectCommandBuffer *icb = [NVMTLIndirectCommandBuffer new];
    icb->_dev = self; icb->_cmds = [NSMutableArray arrayWithCapacity:n];
    icb->_opts = o;
    if (nvmtl_gpu_icb_on() && nvmtl_icb_slots(n)) {   // the record array a kernel writes with the encode intrinsics; its address is the buffer's resource id
        icb->_recBuf = (NVMTLBuffer *)[self newBufferWithLength:n * NVMTL_ICB_REC_BYTES options:MTLResourceStorageModeShared];
        if (icb->_recBuf) memset(((id<MTLBuffer>)icb->_recBuf).contents, 0, n * NVMTL_ICB_REC_BYTES); else nvlog("newIndirectCommandBuffer: the GPU record array of %lu slots FAILED - CPU-encoded commands only", (unsigned long)n);
    }
    for (NSUInteger i = 0; i < n; i++) [icb->_cmds addObject:[NVMTLIndirectCommand new]];
    nvlog("newIndirectCommandBufferWithDescriptor: %lu slots -> %p", (unsigned long)n, (__bridge void *)icb);
    return icb;
}
- (id<MTLFence>)newFence {
    NVMTLFence *f = [NVMTLFence new]; f->_dev = self; return f;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)args {
    if (!args.count) { nvlog("newArgumentEncoderWithArguments: 0 argument(s) -> nil"); return nil; }
    NSMutableArray *fields = [NSMutableArray new]; NSUInteger off = 0;
    for (MTLArgumentDescriptor *a in args) {
        NSUInteger sz = 8;
        switch (a.dataType) {
            case MTLDataTypeFloat: case MTLDataTypeInt: case MTLDataTypeUInt: sz = 4; break;
            case MTLDataTypeFloat2: case MTLDataTypeInt2: case MTLDataTypeUInt2: sz = 8; break;
            case MTLDataTypeFloat3: case MTLDataTypeFloat4: case MTLDataTypeInt4: case MTLDataTypeUInt4: case MTLDataTypeInt3: case MTLDataTypeUInt3: sz = 16; break;
            case MTLDataTypeFloat4x4: sz = 64; break; case MTLDataTypeFloat3x3: sz = 48; break;
            case MTLDataTypeHalf: case MTLDataTypeShort: case MTLDataTypeUShort: sz = 2; break;
            case MTLDataTypeChar: case MTLDataTypeUChar: case MTLDataTypeBool: sz = 1; break;
            default: sz = 8; break;
        }
        NSUInteger align = sz >= 16 ? 16 : sz, n = a.arrayLength ? a.arrayLength : 1;
        off = (off + align - 1) / align * align;
        for (NSUInteger k = 0; k < n; k++)
            [fields addObject:@{ @"argument_index": @(a.index + k), @"field_offset": @(off + k * sz), @"buffer_index": @(NSUIntegerMax), @"descriptor_built": @YES }];
        off += n * sz;
    }
    NVMTLArgumentEncoder *e = [NVMTLArgumentEncoder new];
    e->_fields = fields; e->_fieldByIndex = nvmtl_index_argument_fields(fields);
    nvlog("newArgumentEncoderWithArguments: %lu descriptor(s) -> %lu field(s), %lu bytes", (unsigned long)args.count, (unsigned long)fields.count, (unsigned long)off);
    return e;
}
- (NSUInteger)currentAllocatedSize { return (NSUInteger)nvmtl_vk_allocated_bytes(); }
- (uint64_t)recommendedMaxWorkingSetSize {
    uint64_t ws = nvmtl_vk_recommended_working_set();
    ws = nvmtl_rt_gate_working_set(ws);
    // The same hole as maxBufferLength, and it matters more here: a streaming engine sizes its pools
    // from this number, and the working set reads 0 when the budget is unknown. The old code could
    // never answer under 1 GB. An unknown budget falls back to the card rather than telling the app
    // that nothing fits.
    if (!ws) { ws = nvmtl_vk_vram_bytes();
        static int said; if (!said++) nvlog("recommendedMaxWorkingSetSize: working set UNKNOWN - answering the card's %llu MB", (unsigned long long)(ws >> 20)); }
    nvlog("recommendedMaxWorkingSetSize -> %llu MB", (unsigned long long)(ws >> 20));
    return ws;
}
- (BOOL)hasUnifiedMemory { return NO; }
- (uint64_t)dedicatedMemorySize { return nvmtl_vk_vram_bytes(); }

- (BOOL)nvmtlSampleCountOK:(NSUInteger)n {
    if (n == 0 || (n & (n - 1)) != 0 || n > 64) return NO;
    uint32_t col = 0, dep = 0; nvmtl_vk_pubcaps(&col, &dep, NULL, NULL);
    if (!col) { static int said; if (!said++) nvlog("supportsTextureSampleCount:%lu: NVK reported no sample-count mask (Vulkan down) - answering NO (UNKNOWN)", (unsigned long)n); return NO; }
    return ((col & dep) & (uint32_t)n) != 0;
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)n { return [self nvmtlSampleCountOK:n]; }
- (BOOL)supportsSampleCount:(NSUInteger)n { return [self nvmtlSampleCountOK:n]; }

- (NSUInteger)maxBufferLength {
    uint64_t range = 0; nvmtl_vk_pubcaps(NULL, NULL, &range, NULL);
    if (!range) { static int said; if (!said++) nvlog("maxBufferLength: NVK limits unavailable - answering 0 (UNKNOWN)"); return 0; }
    // A zero working set means the budget is UNKNOWN, not that no buffer can be made. maxBufferLength
    // is a capability an app may treat as hard, and three quarters of zero is zero, so an unknown
    // budget leaves NVK's own range as the answer rather than reporting that nothing fits.
    const uint64_t ws = nvmtl_vk_working_set();
    uint64_t three_q = ws / 4 * 3;
    if (!ws) { static int saidws; if (!saidws++) nvlog("maxBufferLength: working set UNKNOWN - answering NVK's maxStorageBufferRange alone"); three_q = range; }
    uint64_t v = range < three_q ? range : three_q;
    static int said;
    if (!said++) nvlog("maxBufferLength -> %llu MB (NVK maxStorageBufferRange %llu MB, 3/4 of working set %llu MB)",
                       (unsigned long long)(v >> 20), (unsigned long long)(range >> 20), (unsigned long long)(three_q >> 20));
    return (NSUInteger)v;
}

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    (void)fmt;
    uint64_t a = 0; nvmtl_vk_pubcaps(NULL, NULL, NULL, &a);
    uint64_t v = a > 256 ? a : 256;
    static int said;
    if (!said++) nvlog("minimumLinearTextureAlignmentForPixelFormat: -> %llu (NVK asked %llu, Apple's D300 ruler 256)",
                       (unsigned long long)v, (unsigned long long)a);
    return (NSUInteger)v;
}

- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }

- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)areProgrammableSamplePositionsSupported { return nvmtl_vk_sample_positions_backend() != 0; }
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    nvmtl_sample_pattern p;
    if (!positions || count > UINT32_MAX || nvmtl_vk_sample_positions_default((uint32_t)count, &p)) return;
    for (NSUInteger i = 0; i < count; ++i) positions[i] = (MTLSamplePosition){ p.position[i].x, p.position[i].y };
}

- (BOOL)shouldMaximizeConcurrentCompilation { return [objc_getAssociatedObject(self, _cmd) boolValue]; }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)v {
    objc_setAssociatedObject(self, @selector(shouldMaximizeConcurrentCompilation), @(v ? YES : NO), OBJC_ASSOCIATION_RETAIN);
    nvlog("setShouldMaximizeConcurrentCompilation:%d - recorded; the translator path is still serialised", v ? 1 : 0);
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)d {
    NSUInteger n = d ? d.maxCommandBufferCount : 0;
    if (d && [d respondsToSelector:@selector(logState)] && [d logState]) {
        static int said;
        if (!said++) nvlog("newCommandQueueWithDescriptor: an MTLLogState was set - shader logging is not implemented; the queue is created without it");
    }
    return [self newCommandQueueWithMaxCommandBufferCount:n ? n : 64];
}

- (MTLArchitecture *)architecture {
    id cached = objc_getAssociatedObject(self, _cmd);
    if (cached) return cached;
    Class ac = objc_getClass("MTLArchitecture");
    Ivar nv = ac ? class_getInstanceVariable(ac, "_name") : NULL;
    if (!ac || !nv) {
        static int said;
        if (!said++) nvlog("architecture: MTLArchitecture%s unavailable on this macOS - answering nil (UNKNOWN)", ac ? "'s _name ivar" : "");
        return nil;
    }
    NSMutableString *s = [NSMutableString stringWithString:@"nvk_"];
    int gap = 1;
    for (const char *p = nvmtl_vk_device_name(); *p; p++) {
        char c = *p;
        int alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (alnum) { if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a'); [s appendFormat:@"%c", c]; gap = 0; }
        else if (!gap) { [s appendString:@"_"]; gap = 1; }
    }
    id a = [[ac alloc] init];
    if (!a) { static int said; if (!said++) nvlog("architecture: [MTLArchitecture alloc] init failed - answering nil (UNKNOWN)"); return nil; }
    object_setIvar(a, nv, (__bridge id)CFBridgingRetain([s copy]));
    objc_setAssociatedObject(self, _cmd, a, OBJC_ASSOCIATION_RETAIN);
    nvlog("architecture -> %s", [s UTF8String]);
    return a;
}

- (NSUInteger)maxTextureLayers { uint32_t l = 0; nvmtl_vk_limits(&l, NULL, NULL, NULL, NULL); return l; }
- (NSUInteger)maxComputeThreadgroupMemory { uint32_t b = 0; nvmtl_vk_limits(NULL, &b, NULL, NULL, NULL); return b; }
- (NSUInteger)maxThreadgroupMemoryLength { return [self maxComputeThreadgroupMemory]; }
- (MTLSize)maxThreadsPerThreadgroup { uint32_t wg[3] = { 0, 0, 0 }; nvmtl_vk_limits(NULL, NULL, wg, NULL, NULL); return MTLSizeMake(wg[0], wg[1], wg[2]); }
- (NSUInteger)gpuCoreCount { uint32_t sm = 0; nvmtl_vk_limits(NULL, NULL, NULL, NULL, &sm);
    if (!sm) { static int said; if (!said++) nvlog("gpuCoreCount: NVK reported no SM count; answering 1 so MPS divides by something real"); return 1; }
    return sm; }

// mesh shaders (formerly the B42Mesh category in NVMTLLibraryLoad.m)
- (NVMTLRenderPipelineState *)nvmtlMeshVariant:(NVMTLFunction *)mf object:(NVMTLFunction *)of fragment:(id)ffn desc:(MTLMeshRenderPipelineDescriptor *)md
    mode:(uint32_t)mode cap:(uint32_t)cap layout:(uint32_t *)lay kernel:(NVMTLComputePipelineState **)kout object:(NVMTLComputePipelineState **)oout why:(NSString **)why {
    uint8_t *oo = NULL, *ko = NULL, *vo = NULL; size_t on = 0, kn = 0, vn = 0; char e[1024] = {0};
    if (xlate_lower_mesh2(of ? of->_air.UTF8String : NULL, of ? of->_fname.UTF8String : NULL, mf->_air.UTF8String, mf->_fname.UTF8String,
                          mode, cap, &oo, &on, &ko, &kn, &vo, &vn, lay, e, sizeof e) != 0 || !ko || !vo || (mode == 1 && !oo)) {
        if (oo) xlate_free(oo, on); if (ko) xlate_free(ko, kn); if (vo) xlate_free(vo, vn);
        *why = [NSString stringWithFormat:@"\"%@\"%@ did not lower (mode %u): %s", mf->_fname, of ? [NSString stringWithFormat:@" behind \"%@\"", of->_fname] : @"", mode, e[0] ? e : "no reason given"];
        return nil;
    }
    NSString *oll = nvmtl_mesh_text(oo, on), *kll = nvmtl_mesh_text(ko, kn), *vll = nvmtl_mesh_text(vo, vn);
    if (!kll || !vll || (mode == 1 && !oll)) { *why = @"lowered AIR is not UTF-8"; return nil; }
    if (getenv("NVMTL_MESH_DUMP")) {
        NSString *dir = @(getenv("NVMTL_MESH_DUMP"));
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
        [kll writeToFile:[dir stringByAppendingFormat:@"/%@.m%u.kernel.ll", mf->_fname, mode] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        [vll writeToFile:[dir stringByAppendingFormat:@"/%@.m%u.vertex.ll", mf->_fname, mode] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        if (oll) [oll writeToFile:[dir stringByAppendingFormat:@"/%@.object.ll", of->_fname] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    }
    NSString *w = nil; NSError *pe = nil;
    if (mode == 1) {
        NSData *ospv = nvmtl_mesh_translate_fc(oll, @"kernel", of->_fc, &w);
        if (!ospv) { *why = [NSString stringWithFormat:@"object \"%@\" lowered kernel did not translate: %@", of->_fname, w]; return nil; }
        NVMTLFunction *okf = [NVMTLFunction new];
        okf->_spirv = ospv; okf->_fname = of->_fname; okf->_stage = @"kernel"; okf->_air = oll; okf->_lib = of->_lib;
        NVMTLComputePipelineState *op = (NVMTLComputePipelineState *)[self nvmtlComputePSOUncached:okf error:&pe];
        if (!op) { *why = [NSString stringWithFormat:@"object \"%@\": no compute pipeline (%@)", of->_fname, pe.localizedDescription ?: @"?"]; return nil; }
        *oout = op;
    }
    NSData *kspv = nvmtl_mesh_translate_fc(kll, @"kernel", mf->_fc, &w);
    if (!kspv) { *why = [NSString stringWithFormat:@"\"%@\" lowered kernel (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    NSData *vspv = nvmtl_mesh_translate(vll, @"vertex", &w);
    if (!vspv) { *why = [NSString stringWithFormat:@"\"%@\" generated vertex (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    NVMTLFunction *kf = [NVMTLFunction new];
    kf->_spirv = kspv; kf->_fname = mf->_fname; kf->_stage = @"kernel"; kf->_air = kll; kf->_lib = mf->_lib;
    NVMTLComputePipelineState *kp = (NVMTLComputePipelineState *)[self nvmtlComputePSOUncached:kf error:&pe];
    if (!kp) { *why = [NSString stringWithFormat:@"\"%@\" lowered kernel: no compute pipeline (%@)", mf->_fname, pe.localizedDescription ?: @"?"]; return nil; }
    NVMTLFunction *vf = [NVMTLFunction new];
    vf->_spirv = vspv; vf->_fname = @"m2v_mesh_vs"; vf->_stage = @"vertex"; vf->_air = vll; vf->_lib = mf->_lib;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    if (md.label) d.label = md.label;
    d.vertexFunction = vf; d.fragmentFunction = ffn;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *a = md.colorAttachments[i], *b = d.colorAttachments[i];
        b.pixelFormat = a.pixelFormat; b.blendingEnabled = a.blendingEnabled; b.writeMask = a.writeMask;
        b.sourceRGBBlendFactor = a.sourceRGBBlendFactor; b.destinationRGBBlendFactor = a.destinationRGBBlendFactor; b.rgbBlendOperation = a.rgbBlendOperation;
        b.sourceAlphaBlendFactor = a.sourceAlphaBlendFactor; b.destinationAlphaBlendFactor = a.destinationAlphaBlendFactor; b.alphaBlendOperation = a.alphaBlendOperation;
    }
    d.depthAttachmentPixelFormat = md.depthAttachmentPixelFormat; d.stencilAttachmentPixelFormat = md.stencilAttachmentPixelFormat;
    d.rasterSampleCount = md.rasterSampleCount ?: 1; d.alphaToCoverageEnabled = md.alphaToCoverageEnabled;
    if (@available(macOS 14.0, *)) {   // both properties reach mesh pipeline descriptors with macOS 14
        d.fragmentLinkedFunctions = md.fragmentLinkedFunctions;
        d.supportIndirectCommandBuffers = md.supportIndirectCommandBuffers;
    }
    NVMTLRenderPipelineState *ps = (NVMTLRenderPipelineState *)[self newRenderPipelineStateWithDescriptor:d error:&pe];
    if (!ps) { *why = [NSString stringWithFormat:@"\"%@\" + \"%@\": no render pipeline (%@)", mf->_fname, [ffn name], pe.localizedDescription ?: @"?"]; return nil; }
    *kout = kp;
    nvlog("mesh pipeline: \"%s\" mode %u -> %s%lu B kernel + %lu B vertex SPIR-V, block %u B (NV %u NP %u k %u) tr %u rs %u cap %u",
          mf->_fname.UTF8String, mode, of ? "object + " : "", (unsigned long)kspv.length, (unsigned long)vspv.length,
          lay[6], lay[0], lay[1], lay[2], lay[7], lay[8], cap);
    return ps;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)md options:(MTLPipelineOption)o
    reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    if (err) *err = nil;
    if (r) *r = nil;
    id ofn = md.objectFunction, mfn = md.meshFunction, ffn = md.fragmentFunction;
    if (![mfn isKindOfClass:[NVMTLFunction class]] || ![ffn isKindOfClass:[NVMTLFunction class]] || (ofn && ![ofn isKindOfClass:[NVMTLFunction class]]))
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - these functions are not ours: object %s, mesh %s, fragment %s",
                                     ofn ? object_getClassName(ofn) : "-", object_getClassName(mfn), object_getClassName(ffn)]);
    NVMTLFunction *mf = (NVMTLFunction *)mfn, *of = (NVMTLFunction *)ofn;
    if (![mf->_stage isEqualToString:@"mesh"] || !mf->_air.length)
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - \"%@\" is a %@ function with %lu B of AIR, not a [[mesh]] function",
                                     mf->_fname, mf->_stage, (unsigned long)mf->_air.length]);
    if (of && (![of->_stage isEqualToString:@"object"] || !of->_air.length))
        return nvmtl_mesh_fail(err, [NSString stringWithFormat:@"REFUSED - \"%@\" is a %@ function with %lu B of AIR, not an [[object]] function",
                                     of->_fname, of->_stage, (unsigned long)of->_air.length]);
    { NSString *tw = nvmtl_tg_mismatch(mf, md.maxTotalThreadsPerMeshThreadgroup, "mesh pipeline");
      if (!tw && of) tw = nvmtl_tg_mismatch(of, md.maxTotalThreadsPerObjectThreadgroup, "object pipeline");
      if (tw) return nvmtl_fail(err, tw); }
    if (!nvmtl_xlate_ready() || !xlate_lower_mesh2)
        return nvmtl_mesh_fail(err, @"REFUSED - this translator has no nvmtl_lower_mesh2 (rebuild nvmtl_translate-merge with patch_xl_mesh2.py)");
    uint32_t cap = of ? (uint32_t)(md.maxTotalThreadgroupsPerMeshGrid ?: 1024) : 0;
    NVMTLMeshInfo *mi = [NVMTLMeshInfo new]; mi->_name = mf->_fname; mi->_cap = cap;
    NSString *why = nil; NVMTLComputePipelineState *kp = nil, *op = nil;
    NVMTLRenderPipelineState *ps = [self nvmtlMeshVariant:mf object:of fragment:ffn desc:md mode:(of ? 1 : 0) cap:cap layout:mi->_lay kernel:&kp object:&op why:&why];
    if (!ps) return nvmtl_mesh_fail(err, why);
    mi->_k = kp; mi->_o = op;
    mi->_tgMesh = nvmtl_air_max_tg(mf) ?: md.maxTotalThreadsPerMeshThreadgroup;
    mi->_tgObj = of ? (nvmtl_air_max_tg(of) ?: md.maxTotalThreadsPerObjectThreadgroup) : 0;
    mi->_gridAsk = md.maxTotalThreadgroupsPerMeshGrid;
    ps->_reqMesh = nvmtl_desc_size(md, @selector(requiredThreadsPerMeshThreadgroup));
    ps->_reqObj = of ? nvmtl_desc_size(md, @selector(requiredThreadsPerObjectThreadgroup)) : MTLSizeMake(0, 0, 0);
    if (!of) {
        mi->_capi = 16384;
        NVMTLComputePipelineState *ki = nil, *unused = nil; NSString *w2 = nil;
        NVMTLRenderPipelineState *psi = [self nvmtlMeshVariant:mf object:nil fragment:ffn desc:md mode:2 cap:mi->_capi layout:mi->_layi kernel:&ki object:&unused why:&w2];
        if (psi) { mi->_psi = psi; mi->_ki = ki; }
        else { mi->_indWhy = w2; nvlog("mesh pipeline: \"%s\" has NO indirect variant (%s) - drawMeshThreadgroupsWithIndirectBuffer: will be refused; direct draws are unaffected",
                                       mf->_fname.UTF8String, w2.UTF8String); }
    }
    objc_setAssociatedObject(ps, &kNVMTLMeshInfo, mi, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    nvlog("mesh pipeline: \"%s\"%s%s / fragment %s -> %p (indirect variant %s, %lu+%lu constant(s))", mf->_fname.UTF8String, of ? " behind " : "",
          of ? of->_fname.UTF8String : "", [[ffn name] UTF8String], (__bridge void *)ps, of ? "n/a" : (mi->_psi ? "yes" : "NO"),
          (unsigned long)(of ? of->_fc.count : 0), (unsigned long)mf->_fc.count);
    if (r && ps) {
        NVMTLRenderPipelineReflection *rr = [NVMTLRenderPipelineReflection new];
        rr->_o = of ? nvmtl_lowered_stage_arguments(mi->_o, of) : @[];
        rr->_m = nvmtl_lowered_stage_arguments(mi->_k, mf);
        rr->_f = nvmtl_arguments_for_function((NVMTLFunction *)ffn);
        *r = (MTLRenderPipelineReflection *)rr;
    }
    return ps;
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)md options:(MTLPipelineOption)o
    completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)h {
    NSError *e = nil; MTLRenderPipelineReflection *rf = nil;
    id<MTLRenderPipelineState> ps = [self newRenderPipelineStateWithMeshDescriptor:md options:o reflection:&rf error:&e];
    if (h) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ h(ps, rf, e); });
}
@end

#import "NVMTLDevice_contract.m"

#import "NVMTLObjects.m"
#import "NVMTLMetalFXDLSS.m"
#import "NVMTLForward.m"
#import "NVMTLLibraryLoad.m"
#import "NVMTLGL.m"
#import "NVMTLGLVBlank.m"
#import "NVMTLEmbedded.m"
#import "NVMTLMetal4.m"
#import "NVMTLVendorCompiler.m"
#include "nvmtl_vk.c"
#import "NVMTLSass.m"
