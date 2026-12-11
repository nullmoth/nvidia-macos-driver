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
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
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
#ifndef NVMTL_RELEASE
#define NVMTL_RELEASE 0
#endif
// A string the package build and install.sh look for, so a plugin built without NVMTL_RELEASE (it reads request files in
// /tmp and writes frame dumps there) is refused before it can ship or be installed.
#if NVMTL_RELEASE
__attribute__((used)) const char nvmtl_build_flavor[] = "NVMTL_FLAVOR=release";
#else
__attribute__((used)) const char nvmtl_build_flavor[] = "NVMTL_FLAVOR=dev";
#endif
#if NVMTL_RELEASE
#include <fcntl.h>
static inline int nvmtl_rel_devpath(const char *p) {
    return p && (!strncmp(p, "/tmp/nvmtl-", 11) || !strncmp(p, "/private/tmp/nvmtl-", 19));
}
static inline int nvmtl_rel_access(const char *p, int m) { return nvmtl_rel_devpath(p) ? -1 : access(p, m); }
// Files a release plugin writes (a log a process opted into, a report) are created without following a link: the default
// log is a fixed name in a folder every user can write, where a link planted by someone else would send this process's
// writes into any file its user can write. O_NOFOLLOW does not see a hard link, and a file another account made there
// first is appended to as it is (that account then reads this process's log), so what was opened must be a plain file
// with one name that this process's user owns; anything else is closed before a byte is written. Reads are unchanged.
static inline FILE *nvmtl_rel_fopen(const char *p, const char *m) {
    if (nvmtl_rel_devpath(p)) return NULL;
    if (m[0] != 'a' && m[0] != 'w') return fopen(p, m);
    // no O_TRUNC here: a file that fails the check below must keep its bytes; it is truncated only once it passed
    const int fd = open(p, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (m[0] == 'a' ? O_APPEND : 0), 0644);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid()
        || (m[0] == 'w' && ftruncate(fd, 0) != 0)) { close(fd); return NULL; }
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

#define NVLOG_SITES    256
#define NVLOG_VERBATIM 8
#define NVLOG_EVERY    4096
static struct { const char *fmt; uint64_t n; } g_nvlog_sites[NVLOG_SITES];
static pthread_mutex_t g_nvlog_lock = PTHREAD_MUTEX_INITIALIZER;
static int nvlog_dropped(const char *fmt, uint64_t *rep) {
    *rep = 0;
    pthread_mutex_lock(&g_nvlog_lock);
    int i = 0;
    for (; i < NVLOG_SITES; i++) {
        if (g_nvlog_sites[i].fmt == fmt) break;
        if (!g_nvlog_sites[i].fmt) { g_nvlog_sites[i].fmt = fmt; break; }
    }
    if (i == NVLOG_SITES) { pthread_mutex_unlock(&g_nvlog_lock); return 0; }
    uint64_t n = ++g_nvlog_sites[i].n;
    pthread_mutex_unlock(&g_nvlog_lock);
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
// NVMTL_LOGF_BEGIN: the one writer of the plugin log. A multi-line writer holds the lock between begin and end so its lines
// stay together; a failed open leaves the lock free and returns NULL (callers stay silent, as they always did).
static pthread_mutex_t g_logf_lock = PTHREAD_MUTEX_INITIALIZER;   // not recursive: nothing may log through nvlog between begin and end
FILE *nvmtl_log_begin(void) {
    pthread_mutex_lock(&g_logf_lock);
    FILE *f = fopen(nvmtl_log_path(), "a");
    if (!f) pthread_mutex_unlock(&g_logf_lock);
    return f;
}
void nvmtl_log_end(FILE *f) {
    if (!f) return;
    fclose(f);
    pthread_mutex_unlock(&g_logf_lock);
}
// The format check rides on the first declaration: nvmtl_vk.h is imported after this definition, and clang ignores an
// attribute added after a definition (-Wignored-attributes, a warning the plugin build refuses).
void nvmtl_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void nvmtl_logf(const char *fmt, ...) {
    FILE *f = nvmtl_log_begin();
    if (!f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
    nvmtl_log_end(f);
}
// NVMTL_LOGF_END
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
    nvmtl_logf("pid %d NVMTL: %s\n", getpid(), t);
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
- (id<MTLSharedEvent>)newSharedEvent;
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle;
@end
@protocol MTLDeviceSPI <NSObject> @end
@interface NVMTLDevice : MTLIOAccelDevice <MTLDevice, MTLDeviceSPI>
@end
#import "NVMTLObjects.h"
#import "NVMTLSystemInformation.m"
static void nvmtl_photobooth_install(void);
static void nvmtl_webkit_install(void);
#import "NVMTLLibraryLoad.h"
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
#include <crt_externs.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include "nvmtl_fd_token.h"
#include "nvmtl_rebind_import.h"
#include <sys/resource.h>
// The kernel finds an RM connection by (pid, bound fd number), first match winning. The video libraries close such a
// handle before their connection is gone, so a decoder opening while another one tears down could be given the same
// number and send its RM calls to the dying connection: Firefox tears its HEVC probe session down on another thread
// while it creates the VP9 one, and the VP9 channel's DMA map failed ("vp9dec: channel failed", -12911) in every
// run. Handles take numbers from a rotating window in the upper half of the descriptor table instead, so a number
// returns only after the rest of the window was used. Unchanged when the window cannot be used.
static int nvmtl_codec_token_fd(int fd, int flags)
{
    const int saved = errno;
    struct rlimit rl;
    if (fd < 0 || getrlimit(RLIMIT_NOFILE, &rl) || rl.rlim_cur < 128) { errno = saved; return fd; }
    const int top = rl.rlim_cur > 4096 ? 4096 : (int)rl.rlim_cur, base = top / 2;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static int next;
    pthread_mutex_lock(&lock);
    if (next < base || next >= top) next = base;
    for (int tries = 0; tries < 2; tries++) {
        const int moved = fcntl(fd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, next);
        if (moved >= base && moved < top) {
            // F_DUPFD may skip occupied descriptors. Advance beyond the actual
            // result, otherwise the next open can immediately reuse that result.
            next = moved + 1;
            close(fd);
            fd = moved;
            break;
        }
        if (moved >= 0) close(moved);
        if (next == base) break;
        next = base;
    }
    pthread_mutex_unlock(&lock);
    errno = saved;
    return fd;
}
// The NVDEC/NVENC libraries carry an older copy of NVK's RM bridge, which opens /dev/null read-write only to own a handle
// number (bound to the bridge connection, then closed; never read or written). Gecko's RDD sandbox allows no
// /dev/null access at all, so StartSession failed ("nvd264: open /dev/nvidiactl failed") and VideoToolbox fell
// back to software. Give those opens the same read-only null or pipe-end handle NVK's ICD gets. Every other path,
// mode or error keeps open()'s own result; /dev/null handles get a token number (above).
static int nvmtl_codec_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = (mode_t)va_arg(args, int); va_end(args); }
    int fd = open(path, flags, mode);
    const int access = flags & O_ACCMODE;
    const bool token = path && !strcmp(path, "/dev/null") && !(flags & ~(O_ACCMODE | O_CLOEXEC))
        && (access == O_RDONLY || access == O_RDWR);
    if (fd >= 0) return token ? nvmtl_codec_token_fd(fd, flags) : fd;
    if (!token || (errno != EACCES && errno != EPERM)) return fd;
    return nvmtl_codec_token_fd(nvmtl_icd_open(path, O_RDONLY | (flags & O_CLOEXEC)), flags);
}
static void nvmtl_codec_sandbox_handles(const void *inside, const char *path)
{
    int rb = nvmtl_rebind_import(inside, "_open", (void *)nvmtl_codec_open);
    if (rb <= 0) nvlog("video: sandbox handle fallback missing: _open not rebound in %s (%d)", path, rb);
}
// The video libraries tile and untile frames in the Blackwell (GB20x) layout. Earlier GPUs' NVDEC/NVENC use the classic
// one: on an RTX 3070 Laptop (issue #65, measured against Apple's software codecs) H.264 decode showed shifted macroblock
// rows and a green stripe, and both encoders produced torn pictures. The decoder's only difference is its untiling mode
// (1 = Blackwell, 0 = classic), so earlier GPUs load libnvdec_h264_t2d.dylib, the same library with mode 0 (51 dB on
// GA104). The matched per-generation encoder libraries are selected separately below.
// Set from the I/O registry where no Metal device (and so no Vulkan device name) exists: -1 = unknown, use the name.
static int g_video_blackwell = -1;
static _Atomic uint32_t g_video_profile_device;
// MX450 has neither video engine despite belonging to the TU117 PCI family.
// Keep other devices on their existing generation/class checks.
static bool nvmtl_video_pci_has_codecs(uint32_t device)
{
    return device != 0x1f97 && device != 0x1f98 && device != 0x1f9c;
}
// One string from the per-generation profile NVRM publishes on the GPU's PCI device ("nvrm-gpu-profile": chip,
// generation, engine classes, scan-out model, video layout). False when the driver is older than the profile or the key
// is missing; callers then keep their previous rule.
static bool nvmtl_gpu_profile_string(CFStringRef key, char *out, size_t n)
{
    bool ok = false;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &it) != KERN_SUCCESS) return false;
    for (io_object_t o; !ok && (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        CFTypeRef d = IORegistryEntryCreateCFProperty(o, CFSTR("nvrm-gpu-profile"), kCFAllocatorDefault, 0);
        if (!d) continue;
        if (CFGetTypeID(d) == CFDictionaryGetTypeID()) {
            CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)d, key);
            if (v && CFGetTypeID(v) == CFStringGetTypeID()) ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)n, kCFStringEncodingUTF8);
            if (ok) {
                CFTypeRef device = IORegistryEntryCreateCFProperty(o, CFSTR("device-id"), kCFAllocatorDefault, 0);
                if (device && CFGetTypeID(device) == CFDataGetTypeID() && CFDataGetLength(device) >= 4) {
                    uint32_t value = 0;
                    CFDataGetBytes(device, CFRangeMake(0, 4), (UInt8 *)&value);
                    atomic_store_explicit(&g_video_profile_device, value, memory_order_relaxed);
                }
                if (device) CFRelease(device);
            }
        }
        CFRelease(d);
    }
    IOObjectRelease(it);
    return ok;
}
static bool nvmtl_video_has_codecs(void)
{
    static bool available = true;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char layout[32];
        if (nvmtl_gpu_profile_string(CFSTR("video-layout"), layout, sizeof layout))
            available = nvmtl_video_pci_has_codecs(atomic_load_explicit(&g_video_profile_device, memory_order_relaxed) & 0xffffu);
    });
    return available;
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
static bool nvmtl_is_encode_service(const char *me)
{
    return me && strncmp(me, "VTEncoderXPCService", 19) == 0;
}
static bool nvmtl_is_webkit_gpu_process(const char *me)
{
    return me && !strcmp(me, "com.apple.WebKit.GPU");
}
static bool nvmtl_is_chromium_gpu_process(void)
{
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    if (!argv || argc < 2 || argc > 4096) return false;
    bool gpu = false;
    for (int i = 1; argv && i < argc; i++) {
        if (!argv[i]) continue;
        if (!strcmp(argv[i], "--")) break;
        if (!strncmp(argv[i], "--type=", 7)) gpu = !strcmp(argv[i] + 7, "gpu-process");
    }
    return gpu;
}
// Gecko (Firefox, Zen, LibreWolf...) decodes media in child processes started as
// `plugin-container ... -parentPid <pid> ... <type>`, with the process type as the last argument.
// RDD is the media decoder; the GPU process decodes there when Gecko is configured to.
// Gecko's CheckArg (toolkit/xre/CmdLineAndEnvUtils.h) removes every flag it consumes from argv by shifting the
// pointer array, so by the time VideoToolbox maps this bundle *_NSGetArgv() no longer holds -parentPid or the
// process type (measured in Zen's RDD: no decoder registered, sandbox on or off). The strings stay where exec put
// them, one after another from argv[0], and argc is main's unchanged count. Walk those strings, bounded by the
// memory region that holds them (the leaf mapping: a shared-cache submap reports as one readable entry even where
// parts are PROT_NONE) so a rewritten argv[0] cannot send the walk into unmapped memory.
// Returns 1 for RDD, 2 for the GPU process, 0 otherwise.
static int nvmtl_gecko_decoder_process_type(void)
{
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    if (!argv || argc < 3 || argc > 4096 || !argv[0]) return 0;
    const mach_vm_address_t at = (mach_vm_address_t)(uintptr_t)argv[0];
    mach_vm_address_t region = at;
    mach_vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info;
    for (;;) {
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        region = at;
        if (mach_vm_region_recurse(mach_task_self_, &region, &size, &depth, (vm_region_recurse_info_t)&info,
                                   &count) != KERN_SUCCESS || region > at) return 0;
        if (!info.is_submap) break;
        if (++depth > 8) return 0;
    }
    if (!(info.protection & VM_PROT_READ) || !size || size > UINTPTR_MAX - region || at >= region + size) return 0;
    const char *p = argv[0], *end = (const char *)(uintptr_t)(region + size), *type = NULL;
    bool child = false, parent = false;
    for (int i = 0; i < argc; i++) {
        if (p >= end) return 0;
        size_t n = strnlen(p, (size_t)(end - p));
        if (p + n >= end) return 0;                         // unterminated within the region: not exec's strings
        if (parent) {
            unsigned long value = 0;
            if (!n || n > 10) return 0;
            for (size_t k = 0; k < n; ++k) {
                if (p[k] < '0' || p[k] > '9' || value > (2147483647ul - (unsigned)(p[k] - '0')) / 10) return 0;
                value = value * 10 + (unsigned)(p[k] - '0');
            }
            if (!value) return 0;
            child = true; parent = false;
        } else if (i > 0 && i < argc - 2 && !strcmp(p, "-parentPid")) parent = true;
        type = p;
        p += n + 1;
    }
    if (!child || !type) return 0;
    return !strcmp(type, "rdd") ? 1 : !strcmp(type, "gpu") ? 2 : 0;
}
static bool nvmtl_is_gecko_decoder_process(void) { return nvmtl_gecko_decoder_process_type() != 0; }
// The addon may supply encoders and decoders independently. A codec service
// receives only its own role; native sandboxed clients retain decoder delegation.
static unsigned nvmtl_nvencvt_scope(const char *me, bool decoderAllowed)
{
    if (!me || !strcmp(me, "WindowServer")) return 0;
    unsigned scope = nvmtl_is_decode_service(me) ? 1u :
        nvmtl_is_encode_service(me) ? 2u : 2u | (decoderAllowed ? 1u : 0u);
    if (!nvmtl_is_decode_service(me) && !nvmtl_is_encode_service(me)
        && (nvmtl_is_webkit_gpu_process(me) || nvmtl_gecko_decoder_process_type() == 1)) scope &= 1u;
    if (getenv("NVMTL_NO_NVDEC")) scope &= ~1u;
    if (getenv("NVMTL_NO_NVENC")) scope &= ~2u;
    return scope;
}
static bool nvmtl_sandbox_decoder_bridge_available(const char *me)
{
    // The codec libraries need both accelerator connections. Opening and closing the clients checks access
    // under the process's sandbox before registering a decoder that VideoToolbox might select.
    static bool allowed;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
        io_connect_t control = IO_OBJECT_NULL, gpu = IO_OBJECT_NULL;
        IOReturn cr = kIOReturnNotFound, gr = kIOReturnNotFound;
        if (service) {
            cr = IOServiceOpen(service, mach_task_self(), 0x4E560000u, &control);
            if (cr == kIOReturnSuccess)
                gr = IOServiceOpen(service, mach_task_self(), 0x4E560001u, &gpu);
            if (gpu) IOServiceClose(gpu);
            if (control) IOServiceClose(control);
            IOObjectRelease(service);
        }
        allowed = cr == kIOReturnSuccess && gr == kIOReturnSuccess && control && gpu;
        nvlog("nvdec: sandboxed %s: accelerator RM bridge %s (control 0x%x, GPU 0x%x)",
              me, allowed ? "available" : "unavailable", cr, gr);
    });
    return allowed;
}
// NVMTL_SANDBOX_NVDEC in nvrm610.conf: a comma-separated list of process names (exact, case-sensitive, spaces inside a
// name allowed). A native sandboxed player named there registers the decoders in its own process. Players that ask
// VTIsHardwareDecodeSupported, or require a hardware session, get "no" from the delegated path. There is no wildcard:
// local decoding froze QuickTime's picture, so every app is opted in one at a time.
static bool nvmtl_sandboxed_app_opted_in(const char *me)
{
    const char *p = getenv("NVMTL_SANDBOX_NVDEC");
    if (!me || !*me || !p) return false;
    const size_t want = strlen(me);
    while (*p) {
        const char *end = strchr(p, ',');
        const char *next = end ? end + 1 : p + strlen(p);
        if (!end) end = next;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        while (end > p && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - p) == want && !memcmp(p, me, want)) return true;
        p = next;
    }
    return false;
}
static bool nvmtl_can_register_decoder(const char *me)
{
    if (nvmtl_is_webkit_gpu_process(me)) {
        // The optional helper permits the matched decoder images in WebKit's GPU process.
        const char *enabled = getenv("NVMTL_WEBKIT_NVDEC");
        return enabled && !strcmp(enabled, "1") && !getenv("NVMTL_NO_NVDEC")
            && nvmtl_sandbox_decoder_bridge_available(me);
    }
    if (nvmtl_is_decode_service(me) || !nvmtl_is_sandboxed()) return true;
    // Native sandboxed players delegate to VTDecoderXPCService. Chromium's GPU process and Gecko's
    // RDD/GPU processes query local capability and can use the accelerator connections in their sandbox.
    return (nvmtl_is_chromium_gpu_process() || nvmtl_is_gecko_decoder_process() || nvmtl_sandboxed_app_opted_in(me))
        && nvmtl_sandbox_decoder_bridge_available(me);
}
static bool nvmtl_read_pci_value(io_service_t device, CFStringRef key, uint32_t *value)
{
    CFTypeRef data = IORegistryEntryCreateCFProperty(device, key, kCFAllocatorDefault, 0);
    bool ok = data && CFGetTypeID(data) == CFDataGetTypeID() && CFDataGetLength(data) >= sizeof(*value);
    if (ok) CFDataGetBytes(data, CFRangeMake(0, sizeof(*value)), (UInt8 *)value);
    if (data) CFRelease(data);
    return ok;
}
static bool nvmtl_only_ampere_display_gpu(void)
{
    // Check PCI display controllers, including an iGPU without a Metal driver.
    // A second display GPU or an incomplete inventory retains the system route.
    io_iterator_t devices = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &devices) != KERN_SUCCESS)
        return false;
    bool found = false, valid = true;
    for (io_service_t device; valid && (device = IOIteratorNext(devices)); IOObjectRelease(device)) {
        uint32_t deviceClass;
        valid = nvmtl_read_pci_value(device, CFSTR("class-code"), &deviceClass);
        if (!valid || (deviceClass >> 16) != 0x03) continue;
        uint32_t vendor, model;
        valid = !found && nvmtl_read_pci_value(device, CFSTR("vendor-id"), &vendor) &&
                nvmtl_read_pci_value(device, CFSTR("device-id"), &model) &&
                vendor == 0x10de && model >= 0x2200 && model <= 0x25ff;
        found = valid;
    }
    valid = valid && IOIteratorIsValid(devices);
    IOObjectRelease(devices);
    return valid && found;
}
static bool nvmtl_nvencvt_can_register_decoder(const char *me)
{
    if (nvmtl_can_register_decoder(me)) return true;
    if (!me || strcmp(me, "QuickTime Player")) return false;
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFStringRef identifier = bundle ? CFBundleGetIdentifier(bundle) : NULL;
    if (!identifier || !CFEqual(identifier, CFSTR("com.apple.QuickTimePlayerX"))) return false;
    // NVEncVT on GA10x checks the C7B0 decoder itself and uses the client's
    // pixel-buffer requirements. Keep the exception away from the built-in factories.
    return nvmtl_only_ampere_display_gpu() && nvmtl_sandbox_decoder_bridge_available(me);
}
static void nvmtl_nvdec_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC")) { nvlog("nvdec: NVMTL_NO_NVDEC set - not registering in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (!nvmtl_video_has_codecs()) { nvlog("video: this GPU has no media engines - not registering codecs"); return; }
        if (!nvmtl_can_register_decoder(me)) {
            nvlog("nvdec: %s cannot access the accelerator RM bridge - leaving H.264 to VTDecoderXPCService", me);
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
        nvmtl_codec_sandbox_handles(fac, path);
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.avc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: H.264 decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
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
        if (!nvmtl_video_has_codecs()) { nvlog("video: this GPU has no media engines - not registering codecs"); return; }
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
        nvmtl_codec_sandbox_handles(fac, path);
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videoencoder.avc.nvenc",
                                @"CMClassImplementationName": @"NVIDIA NVENC H.264",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('avc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: H.264 encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// An encoder built outside this driver can register itself beside ours and let VTRating decide which
// one an app gets, so both can be installed and compared. The one this was written for reports H.264
// at about 5 ms where the library we ship takes about 12, and it runs on Turing, Ampere and Ada,
// which nvmtl_nvenc_register above turns away for not being Blackwell.
// Off unless NVMTL_NVENCVT names this process (or is 1), from nvrm610.conf or the environment.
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
static void nvmtl_nvencvt_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (!me || !strcmp(me, "WindowServer")) return;
        const char *sel = getenv("NVMTL_NVENCVT");
        if (!sel || !*sel || !strcmp(sel, "0")) return;
        if (strcmp(sel, "1")) {                      // a process list, so one app can be moved over at a time
            char list[512]; strlcpy(list, sel, sizeof list);
            bool named = false;
            for (char *t = strtok(list, ", :"); t && !named; t = strtok(NULL, ", :")) named = !strcmp(t, me);
            if (!named) return;
        }
        if (!nvmtl_video_has_codecs()) return;
        unsigned scope = nvmtl_nvencvt_scope(me, nvmtl_nvencvt_can_register_decoder(me));
        if (!scope) return;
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
        RegFn r = (RegFn)dlsym(h, "NVEncVT_Register");
        typedef int32_t (*ScopedRegFn)(int, unsigned);
        ScopedRegFn scoped = (ScopedRegFn)dlsym(h, "NVEncVT_RegisterCodecs");
        if (!scoped && (!r || scope != 3u)) {
            nvlog("nvencvt: %s needs the matching scoped codec addon (scope %u) - not registering", me, scope);
            return;
        }
        nvmtl_codec_sandbox_handles(scoped ? (const void *)scoped : (const void *)r, path);
        int rating = 1100;                           // above our own 1000, so the opt-in one wins where it is asked for
        const char *rv = getenv("NVMTL_NVENCVT_RATING");
        if (rv) { int v = atoi(rv); if (v > 0) rating = v; }
        int32_t st = scoped ? scoped(rating, scope) : r(rating);
        nvlog("nvencvt: external codecs %s in %s (registration -> %d, rating %d, scope %u, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, rating, scope, path);
    });
}
static void nvmtl_nvdec_hevc_register(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *me = getprogname();
        if (getenv("NVMTL_NO_NVDEC_HEVC")) { nvlog("nvdec: NVMTL_NO_NVDEC_HEVC set - not registering HEVC in %s", me); return; }
        if (!strcmp(me, "WindowServer")) return;
        if (!nvmtl_video_has_codecs()) { nvlog("video: this GPU has no media engines - not registering codecs"); return; }
        if (!nvmtl_can_register_decoder(me)) {
            nvlog("nvdec: %s cannot access the accelerator RM bridge - leaving HEVC to VTDecoderXPCService", me);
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
        nvmtl_codec_sandbox_handles(fac, path);
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videodecoder.hevc.nvdec",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvdec: HEVC decoder %s in %s (VTRegisterVideoDecoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// VideoToolbox services work on behalf of sandboxed apps without creating a Metal
// render device. Register each service's codecs at load, using the GPU's published
// profile (or PCI ID fallback) instead of a Vulkan device name. The codec libraries
// open the RM bridge themselves and need no Vulkan context.
static void nvmtl_nvdec_hevc_register(void);
static void nvmtl_nvenc_hevc_register(void);
// Called by the configuration constructor after nvrm610.conf is fully applied.
// Starting an asynchronous task in an earlier constructor could race that read.
static void nvmtl_nvdec_in_decode_service(void)
{
    const char *me = getprogname();
    const bool decode_service = nvmtl_is_decode_service(me), encoder = nvmtl_is_encode_service(me);
    const int gecko_type = (decode_service || encoder) ? 0 : nvmtl_gecko_decoder_process_type();
    const bool decoder = decode_service || gecko_type != 0;
    if (!decoder && !encoder) return;
    void (^work)(void) = ^{
        if (getenv(decoder ? "NVMTL_NO_NVDEC" : "NVMTL_NO_NVENC")) return;
        if (gecko_type && !dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo"))
            dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_GLOBAL);
        uint32_t dev = 0;
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOPCIDevice"), &it) == KERN_SUCCESS) {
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
        nvlog("video: %s, GPU 10de:%04x (%s): registering codecs at load",
              gecko_type ? "Gecko decoder process" : decoder ? "decoder service" : "encoder service", dev,
              g_video_blackwell ? "Blackwell" : "before Blackwell");
        if (decoder) {
            nvmtl_nvdec_register();
            nvmtl_nvdec_hevc_register();
        } else {
            nvmtl_nvenc_register();
            nvmtl_nvenc_hevc_register();
        }
        nvmtl_nvencvt_register(); // The addon keeps the same service-role and sandbox policy.
    };
    // RDD's first VideoToolbox call snapshots H.264 capabilities before loading
    // this plugin; synchronous registration makes its subsequent HEVC/VP9 session
    // probes see the decoders. Other services keep work off the loader thread.
    // This runs only after nvmtl_conf_settle(), including the synchronous path.
    if (gecko_type == 1) work();
    else dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), work);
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
        if (!nvmtl_video_has_codecs()) { nvlog("video: this GPU has no media engines - not registering codecs"); return; }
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
        nvmtl_codec_sandbox_handles(fac, path);
        NSDictionary *info = @{ @"CMClassImplementationID": @"com.nvmtl.videoencoder.hevc.nvenc",
                                @"CMClassImplementationName": @"NVIDIA NVENC HEVC",
                                @"VTRating": @1000, @"VTIsHardwareAccelerated": @YES };
        int32_t st = reg('hvc1', (__bridge CFDictionaryRef)info, fac);
        nvlog("nvenc: HEVC encoder %s in %s (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s)",
              st ? "NOT registered" : "REGISTERED", me, (int)st, path);
    });
}
// ANGLE refuses Metal on NVIDIA (disableMetalOnNvidia), and Chromium on macOS has no other GL backend, so without this
// the GPU process exits at start-up and Chrome, Edge and Electron apps draw everything on the CPU.
// This fork keeps the working GPU path enabled by default. NVMTL_ANGLE_METAL=0 disables it
// for applications that need the fallback. Existing overrides and sandbox settings are preserved.
__attribute__((constructor)) static void nvmtl_angle_allow_nvidia(void)
{
    const char *opt = getenv("NVMTL_ANGLE_METAL");
    if (opt && !strcmp(opt, "0")) return;
    const char *me = getprogname();
    const char *key = "ANGLE_FEATURE_OVERRIDES_DISABLED", *rule = "disableMetalOnNvidia";
    const char *cur = getenv(key);
    if (cur && strstr(cur, rule)) return;
    // One line per process, outside nvlog's release failure filter: a field report must show whether the rule was
    // active in this process.
    syslog(LOG_NOTICE, "NullMoth: angle: Metal allowed in %s (%s; NVMTL_ANGLE_METAL=0 disables)", me ? me : "?",
           (opt && !strcmp(opt, "1")) ? "NVMTL_ANGLE_METAL=1" : "fork default");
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
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) != KERN_SUCCESS) return false;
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
    nvmtl_install_cuda_report_layout();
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
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(cls ? "NMXAccel" : "NVAccel"), &it) != KERN_SUCCESS) continue;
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
            if (vid && IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NMXAccel"), &it) == KERN_SUCCESS) {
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
        if (major < 15 || major > 26) { nvlog("  macOS %s is not supported by this driver: no device", v[0] ? v : "unknown"); return nvmtl_refuse_before_init(self); }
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
    nvmtl_photobooth_install();
    if (nvmtl_vk_vendor() == 0x10de) {   /* NVDEC/NVENC are NVIDIA engines reached through NVRM */
        nvmtl_webkit_install();
        nvmtl_nvdec_register();
        nvmtl_nvenc_register();
        nvmtl_nvdec_hevc_register();
        nvmtl_nvenc_hevc_register();
        nvmtl_nvencvt_register();   // last, so the external codecs register above ours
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
        on = nvmtl_shared_vram_enabled(e, getenv("NVMTL_WS_SHARED_VRAM"), getprogname());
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
// Unknown permits every valid texture use, including shader writes through
// mip/slice views. Allocate writable backing before making those views: the
// compute storage-twin fallback only covers a single-level root texture.
static BOOL nvmtl_texture_usage_writable(NSUInteger usage) {
    return usage == MTLTextureUsageUnknown || (usage & MTLTextureUsageShaderWrite) != 0;
}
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
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift) | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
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
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift)
             | ((MTLResourceOptions)d.storageMode << MTLResourceStorageModeShift);
    t->_fbo = nvmtl_desc_fbo(d);
    t->_fmt = d.pixelFormat;
    uint32_t dvk = 0, dasp = 0;
    if (nvmtl_depthfmt(d.pixelFormat, &dvk, &dasp) == 0) {
        t->_q = nvmtl_device_queue();
        const uint32_t dtt = (uint32_t)d.textureType, dms = (d.textureType == MTLTextureType2DMultisample || dtt == 8) ? (uint32_t)d.sampleCount : 1u;
        const int depthTarget = d.storageMode == MTLStorageModePrivate && (d.usage & MTLTextureUsageRenderTarget) != 0;
        if (nvmtl_vk_depth_create_target((uint32_t)d.width, (uint32_t)d.height, dvk, dasp, dms, dtt,
                                         nvmtl_vk_layers_for_desc(dtt, (uint32_t)d.arrayLength, 1u), (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1), depthTarget, &t->_i)) { nvlog("depth texture FAILED (format %lu)", (unsigned long)d.pixelFormat); return nil; }
        t->_usage = d.usage;
        nvlog("newTextureWithDescriptor: %lux%lu DEPTH32F type %lu layers %u mips %u -> %p", (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.textureType, t->_i.layers, t->_i.mips, (__bridge void *)t);
        return t;
    }
    if (nvmtl_y422_is_format((uint32_t)d.pixelFormat)) return nvmtl_make_y422_texture(d, t);
    uint32_t vkf = 0, bpp = 0; int a8 = 0;
    if (nvmtl_pixfmt(d.pixelFormat, &vkf, &bpp, &a8)) return nil;
    const BOOL rbSwap = nvmtl_bgr10_storage_remap(d, &vkf);
    int wantStex = nvmtl_texture_usage_writable(d.usage);
    if (d.textureType == MTLTextureType2DMultisample || d.textureType == MTLTextureType2DMultisampleArray) {
        if (d.mipmapLevelCount != 1 || d.depth != 1) { nvlog("newTextureWithDescriptor: invalid multisample color descriptor"); return nil; }
        if (wantStex) { static _Atomic unsigned long msw; const unsigned long k = atomic_fetch_add(&msw, 1) + 1;
            if (!(k & (k - 1))) nvlog("newTextureWithDescriptor: %lu multisample texture(s) asked for ShaderWrite - created like Apple (M1/D300 create them); no storage view", k); }
        const int msTarget = d.storageMode == MTLStorageModePrivate && !wantStex && (d.usage & MTLTextureUsageRenderTarget) != 0;
        if (nvmtl_vk_image_create_ms_target((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, (uint32_t)d.sampleCount, (uint32_t)d.textureType, (uint32_t)d.arrayLength, msTarget, &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED (multisample)"); return nil; }
    } else {
        const int colorTarget = d.storageMode == MTLStorageModePrivate && !wantStex && !a8 &&
            (d.usage & MTLTextureUsageRenderTarget) != 0 &&
            (d.textureType == MTLTextureType2D || d.textureType == MTLTextureType2DArray ||
             d.textureType == MTLTextureTypeCube || d.textureType == MTLTextureTypeCubeArray);
        if (nvmtl_vk_image_create_typed_target((uint32_t)d.width, (uint32_t)d.height, vkf, bpp, a8, (uint32_t)d.mipmapLevelCount, wantStex, (uint32_t)d.textureType, nvmtl_vk_layers_for_desc((uint32_t)d.textureType, (uint32_t)d.arrayLength, (uint32_t)d.depth), colorTarget, &t->_i)) { nvmtl_alloc_failed("newTextureWithDescriptor"); nvlog("newTextureWithDescriptor: FAILED"); return nil; }
    }
    nvmtl_alloc_ok();
    t->_q = nvmtl_device_queue();
    t->_stex = t->_i.storage == 1;
    t->_rbSwap = rbSwap;
    t->_usage = d.usage;
    if (wantStex && !t->_stex) { static unsigned long lost; lost++;
        if (!(lost & (lost - 1))) nvlog("newTextureWithDescriptor: pixel format %lu asked for ShaderWrite and NVK cannot make it a storage image — shader writes to it will be LOST (%lu texture(s) so far in this process)", (unsigned long)d.pixelFormat, lost); }
    nvmtl_texture_desc_swizzle(t, d);
    nvlog("newTextureWithDescriptor: %lux%lu%s -> %p", (unsigned long)d.width, (unsigned long)d.height, t->_stex ? " +storage" : "", (__bridge void *)t); return t; }

typedef struct { uint32_t magic, seed, gen; } nvmtl_vram_tag;
#define NVMTL_VRAM_MAGIC 0x564d5634u
static unsigned long long g_surf_vram, g_surf_private, g_surfin_skip, g_surfin_copy;
static CFStringRef nvmtl_vram_tag_key(NSUInteger plane)
{
    /* WindowServer overwhelmingly publishes the first four IOSurface planes.  CFSTR objects are immortal, so retaining
       one avoids a formatted CFString allocation while preserving the Create-rule ownership expected by every caller. */
    static const CFStringRef common[] = {
        CFSTR("NVMTLVramAt:p0"), CFSTR("NVMTLVramAt:p1"),
        CFSTR("NVMTLVramAt:p2"), CFSTR("NVMTLVramAt:p3")
    };
    if (plane < sizeof common / sizeof common[0]) return (CFStringRef)CFRetain(common[plane]);
    return CFStringCreateWithFormat(NULL, NULL, CFSTR("NVMTLVramAt:p%lu"), (unsigned long)plane);
}
static int nvmtl_vram_tag_current(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    CFStringRef k = nvmtl_vram_tag_key(plane); CFTypeRef v = IOSurfaceCopyValue(surf, k); CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    int ok = v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t;
    if (ok) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return ok && t.magic == NVMTL_VRAM_MAGIC && t.seed == seed;
}
static uint32_t nvmtl_vram_gen(IOSurfaceRef surf, NSUInteger plane)
{
    CFStringRef k = nvmtl_vram_tag_key(plane); CFTypeRef v = IOSurfaceCopyValue(surf, k); CFRelease(k);
    nvmtl_vram_tag t = { 0, 0, 0 };
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof t) memcpy(&t, CFDataGetBytePtr((CFDataRef)v), sizeof t);
    if (v) CFRelease(v);
    return t.magic == NVMTL_VRAM_MAGIC ? t.gen : 0;
}
static void nvmtl_vram_tag_write(IOSurfaceRef surf, NSUInteger plane, uint32_t seed, uint32_t gen)
{
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, gen };
    CFDataRef dd = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, dd); CFRelease(k); CFRelease(dd);
}
static uint32_t nvmtl_vram_tag_bump(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    const uint32_t g = nvmtl_vram_gen(surf, plane) + 1; nvmtl_vram_tag_write(surf, plane, seed, g); return g;
}
static void nvmtl_vram_tag_set(IOSurfaceRef surf, NSUInteger plane, uint32_t seed)
{
    nvmtl_vram_tag t = { NVMTL_VRAM_MAGIC, seed, nvmtl_vram_gen(surf, plane) };
    CFDataRef d = CFDataCreate(NULL, (const UInt8 *)&t, sizeof t); CFStringRef k = nvmtl_vram_tag_key(plane);
    IOSurfaceSetValue(surf, k, d); CFRelease(k); CFRelease(d);
}
// A family VRAM import costs four RM calls to make (share, dup, GPU VA, map) and two to free: ~1 ms of CPU per wrapper
// on a TU106. WindowServer wraps the same window and capture surfaces in a fresh texture every composite (~400 a second
// with one browser window, more while a screen capture runs), so the imports alone kept a core busy. The import of a
// wrapper that goes away is kept here, holding its surface so the ID cannot be reused, and the next wrapper of the same
// surface takes it instead of importing again. A kept import is dropped after NVMTL_VRAM_KEEP_IDLE_NS without a taker and
// is never handed out past NVMTL_VRAM_KEEP_AGE_NS from its import, so a backing the family replaced is picked up again
// as before. A private image's imported surface pages (nvmtl_vk_image_write_host / _read_host) are kept the same way:
// pinning and mapping them costs more than copying a 1080p frame. NVMTL_VRAM_KEEP=0 turns both off.
// A family VRAM validity tag covers all visible surface pixels. A partial
// wrapper must use private backing so its upload cannot publish stale pixels
// outside its own region as current. Row padding need not be covered.
static int nvmtl_surf_wrap_whole(IOSurfaceRef surf, uint32_t w, uint32_t h, uint32_t bpp)
{
    const size_t width = IOSurfaceGetWidth(surf);
    const size_t ew = IOSurfaceGetElementWidth(surf) ?: 1;
    const size_t bytes = IOSurfaceGetBytesPerElement(surf);
    const size_t elements = width / ew + (width % ew != 0);
    const size_t pixel = bpp ?: 4;
    if (!width || !bytes || elements > SIZE_MAX / bytes || w > SIZE_MAX / pixel) return 0;
    return h == IOSurfaceGetHeight(surf) && (size_t)w * pixel >= elements * bytes;
}

#define NVMTL_VRAM_KEEP_N       64
#define NVMTL_VRAM_KEEP_IDLE_NS (250ull * 1000 * 1000)
#define NVMTL_VRAM_KEEP_AGE_NS  (2000ull * 1000 * 1000)
typedef struct { IOSurfaceRef surf; NSUInteger plane; size_t need; nvk_buffer vb; uint64_t born, parked; int host; } nvmtl_vram_kept;
static nvmtl_vram_kept g_vram_kept[NVMTL_VRAM_KEEP_N];
static unsigned g_vram_kept_n, g_vram_kept_sweep;
static uint64_t g_vram_kept_bytes;
static unsigned long long g_vram_kept_hit, g_vram_kept_miss;
static pthread_mutex_t g_vram_kept_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t nvmtl_vram_keep_cap(void) {
    static uint64_t cap;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *e = getenv("NVMTL_VRAM_KEEP"), *mb = getenv("NVMTL_VRAM_KEEP_MB");
        cap = 128ull << 20;
        if (mb && *mb) {
            char *end = NULL;
            const unsigned long long n = strtoull(mb, &end, 10);
            if (*mb != '-' && end != mb && !*end && n <= 4096) cap = n << 20;
        }
        if (e && e[0] == '0') cap = 0;
        nvlog("IOSurface import reuse: idle budget %llu MiB (NVMTL_VRAM_KEEP=%s)", cap >> 20, e ?: "unset");
    });
    return cap;
}
static uint64_t nvmtl_vram_keep_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
// The cache owns at most one idle import for this key; a live texture
// exclusively owns its import until it returns it.
static int nvmtl_vram_keep_find(int host, IOSurfaceRef surf, NSUInteger plane, size_t need) {
    for (unsigned k = 0; k < g_vram_kept_n; k++) {
        const nvmtl_vram_kept *entry = &g_vram_kept[k];
        if (entry->host == host && entry->surf == surf && entry->plane == plane && entry->need == need)
            return (int)k;
    }
    return -1;
}
static bool nvmtl_vram_keep_expired(const nvmtl_vram_kept *entry, uint64_t now) {
    return now - entry->parked >= NVMTL_VRAM_KEEP_IDLE_NS || now - entry->born >= NVMTL_VRAM_KEEP_AGE_NS;
}
// Removes entry k under the lock and hands it back to be released outside it.
static nvmtl_vram_kept nvmtl_vram_keep_take_at(unsigned k) {
    nvmtl_vram_kept e = g_vram_kept[k];
    g_vram_kept_bytes -= e.vb.size;
    g_vram_kept[k] = g_vram_kept[--g_vram_kept_n];
    return e;
}
static void nvmtl_vram_keep_drop(int host, nvk_buffer *vb) { if (host) nvmtl_vk_host_pages_drop(vb); else nvmtl_vk_buffer_destroy(vb); }
static void nvmtl_vram_keep_release(nvmtl_vram_kept *e) { nvmtl_vram_keep_drop(e->host, &e->vb); if (e->surf) CFRelease(e->surf); }
static void nvmtl_vram_keep_note_duplicate(int host) {
    static _Atomic unsigned counts[2];
    const unsigned n = atomic_fetch_add_explicit(&counts[!!host], 1, memory_order_relaxed);
    if (!n || (n & 2047) == 0)
        nvlog("IOSurface import reuse: %s duplicate idle returns released (%u total)", host ? "host-page" : "family-VRAM", n + 1);
}
static void nvmtl_vram_keep_schedule(void);
static void nvmtl_vram_keep_sweep(void) {
    nvmtl_vram_kept gone[NVMTL_VRAM_KEEP_N]; unsigned ng = 0;
    pthread_mutex_lock(&g_vram_kept_lock);
    const uint64_t now = nvmtl_vram_keep_now();
    for (unsigned k = 0; k < g_vram_kept_n; ) {
        if (nvmtl_vram_keep_expired(&g_vram_kept[k], now)) gone[ng++] = nvmtl_vram_keep_take_at(k);
        else k++;
    }
    const int more = g_vram_kept_n != 0;
    g_vram_kept_sweep = 0;
    pthread_mutex_unlock(&g_vram_kept_lock);
    for (unsigned k = 0; k < ng; k++) nvmtl_vram_keep_release(&gone[k]);
    if (more) nvmtl_vram_keep_schedule();
}
static void nvmtl_vram_keep_schedule(void) {
    pthread_mutex_lock(&g_vram_kept_lock);
    const int go = !g_vram_kept_sweep && g_vram_kept_n; if (go) g_vram_kept_sweep = 1;
    pthread_mutex_unlock(&g_vram_kept_lock);
    if (go) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NVMTL_VRAM_KEEP_IDLE_NS),
                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ nvmtl_vram_keep_sweep(); });
}
// A kept import of this surface and size, or an import made now. born is the import's time, for nvmtl_vram_keep_put.
// host: kept surface pages of any size (nvmtl_host_pages checks them), never imported here.
static int nvmtl_vram_keep_get(int host, IOSurfaceRef surf, NSUInteger plane, size_t need, nvk_buffer *out, uint64_t *born) {
    if (nvmtl_vram_keep_cap()) {
        nvmtl_vram_kept e = { 0 };
        pthread_mutex_lock(&g_vram_kept_lock);
        const int slot = nvmtl_vram_keep_find(host, surf, plane, need);
        if (slot >= 0) e = nvmtl_vram_keep_take_at((unsigned)slot);
        const bool found = e.surf && !nvmtl_vram_keep_expired(&e, nvmtl_vram_keep_now());
        if (!host) { if (found) g_vram_kept_hit++; else g_vram_kept_miss++; }
        const unsigned long long hit = g_vram_kept_hit, miss = g_vram_kept_miss;
        pthread_mutex_unlock(&g_vram_kept_lock);
        if (!host) { static _Atomic unsigned n; const unsigned count = atomic_fetch_add(&n, 1);
            if (count < 4 || count % 20000 == 0) nvlog("IOSurface VRAM import %s (%llu reused, %llu imported)", found ? "reused" : "missed", hit, miss); }
        if (found) { *out = e.vb; *born = e.born; CFRelease(e.surf); return 0; }
        if (e.surf) nvmtl_vram_keep_release(&e);
    }
    memset(out, 0, sizeof *out);
    *born = nvmtl_vram_keep_now();
    if (host) return -1;
    return nvmtl_vk_surface_vram(IOSurfaceGetID(surf), (uint32_t)plane, need, out);
}
// The texture's import, kept for the surface's next wrapper or released. Clears *vb either way.
static void nvmtl_vram_keep_put(int host, IOSurfaceRef surf, NSUInteger plane, nvk_buffer *vb, uint64_t born) {
    if (!vb->buf) { memset(vb, 0, sizeof *vb); return; }
    const uint64_t cap = nvmtl_vram_keep_cap();
    if (!surf || !vb->size || vb->size > cap) {
        nvmtl_vram_keep_drop(host, vb); memset(vb, 0, sizeof *vb); return;
    }
    nvmtl_vram_kept e = { surf, plane, host ? 0 : vb->size, *vb, born, 0, host };
    nvmtl_vram_kept gone[NVMTL_VRAM_KEEP_N];
    unsigned ng = 0;
    CFRetain(surf);
    memset(vb, 0, sizeof *vb);
    pthread_mutex_lock(&g_vram_kept_lock);
    e.parked = nvmtl_vram_keep_now();
    const int slot = nvmtl_vram_keep_find(host, surf, plane, e.need);
    const bool keep_existing = slot >= 0 && g_vram_kept[slot].born > e.born &&
                               !nvmtl_vram_keep_expired(&g_vram_kept[slot], e.parked);
    if (nvmtl_vram_keep_expired(&e, e.parked) || keep_existing) {
        pthread_mutex_unlock(&g_vram_kept_lock);
        nvmtl_vram_keep_release(&e);
        if (keep_existing) nvmtl_vram_keep_note_duplicate(host);
        return;
    }
    // Several live wrappers can return the same key in either order. Keep
    // the younger import before applying pressure to unrelated entries.
    if (slot >= 0) gone[ng++] = nvmtl_vram_keep_take_at((unsigned)slot);
    // Both host-page and family imports hold the surface alive. Bound their combined
    // bytes as well as their count, particularly on small-BAR1 and multi-display systems.
    while (g_vram_kept_n && (g_vram_kept_n == NVMTL_VRAM_KEEP_N || g_vram_kept_bytes > cap - e.vb.size)) {
        unsigned o = 0; for (unsigned k = 1; k < g_vram_kept_n; k++) if (g_vram_kept[k].parked < g_vram_kept[o].parked) o = k;
        gone[ng++] = nvmtl_vram_keep_take_at(o);
    }
    g_vram_kept[g_vram_kept_n++] = e;
    g_vram_kept_bytes += e.vb.size;
    pthread_mutex_unlock(&g_vram_kept_lock);
    for (unsigned k = 0; k < ng; k++) nvmtl_vram_keep_release(&gone[k]);
    if (slot >= 0) nvmtl_vram_keep_note_duplicate(host);
    nvmtl_vram_keep_schedule();
}
static int nvmtl_surface_image_create(NVMTLTexture *t, IOSurfaceRef surf, NSUInteger plane, uint32_t w, uint32_t h,
                                      uint32_t vkf, uint32_t bpp, int a8, int stex)
{
    if (surf && plane == 0 && IOSurfaceGetPlaneCount(surf) <= 1 && nvmtl_vk_surface_share_on()) {
        size_t row = IOSurfaceGetBytesPerRow(surf), sh = IOSurfaceGetHeight(surf);
        if ((size_t)w * (bpp ? bpp : 4) <= row && h <= sh && row % 32 == 0 && nvmtl_surf_wrap_whole(surf, w, h, bpp)) {
            nvk_buffer vb; uint64_t born = 0;
            if (!nvmtl_vram_keep_get(0, surf, 0, row * h, &vb, &born)) {
                if (!nvmtl_vk_image_create_buffer_alias(w, h, vkf, bpp, a8, stex, 1, &vb, 0, row, &t->_i)) {
                    // IOSurface backings must be renderable: a later wrapper
                    // can draw into the same surface even if this one only
                    // samples it. A format/tiling can support storage but
                    // still lose COLOR_ATTACHMENT usage in the alias helper.
                    // Keep the renderability check; missing linear storage can
                    // use the tiled GPU publication path below instead.
                    if (!(t->_i.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
                        nvlog("item 7: surface %u linear VkFormat %u lacks required render-target support - private image",
                              (unsigned)IOSurfaceGetID(surf), vkf);
                        nvmtl_vk_image_destroy(&t->_i);
                        nvmtl_vram_keep_put(0, surf, 0, &vb, born);
                        goto private_image;
                    }
                    // A shader-writable Managed surface needs one tiled GPU image across
                    // render, sampling and framebuffer-fetch views. NVK's
                    // implicit linear render shadows are invisible to sampled
                    // descriptors when a pass mixes linear/tiled attachments.
                    // Publish through the family's linear image with a GPU copy.
                    // sRGB capture textures may request Unknown usage, including
                    // writable UNORM views. Their linear alias is sampleable and
                    // renderable but cannot itself carry storage writes. Retain
                    // it for GPU publication and use an optimal image with real
                    // storage (native or compatible-view), rather than discarding
                    // the import and round-tripping pixels through system memory.
                    if (stex && (!t->_i.storage || ((t->_ropt >> MTLResourceStorageModeShift) & 0xF) == MTLStorageModeManaged)) {
                        nvk_image optimal = { 0 };
                        if (nvmtl_vk_image_create_typed(w, h, vkf, bpp, a8, 1, stex, 2u, 1u, &optimal)) {
                            nvmtl_vk_image_destroy(&t->_i); nvmtl_vram_keep_put(0, surf, 0, &vb, born); goto private_image;
                        }
                        if (!optimal.storage) {
                            nvmtl_vk_image_destroy(&optimal);
                            nvmtl_vk_image_destroy(&t->_i); nvmtl_vram_keep_put(0, surf, 0, &vb, born); goto private_image;
                        }
                        t->_surfaceLinear = t->_i; t->_i = optimal;
                    }
                    t->_vramBorn = born;
                    t->_vramBuf = vb; t->_vramOn = YES; g_surf_vram++;
                    uint32_t seed = IOSurfaceGetSeed(surf);
                    int current = nvmtl_vram_tag_current(surf, 0, seed);
                    if (current && !t->_surfaceLinear.img) { t->_surfSeed = seed; t->_surfSynced = YES; }
                    static unsigned n; if (n++ < 8 || n % 2000 == 0)
                        nvlog("item 7: surface %u %ux%u pitch %zu -> the family's VRAM%s (vram %llu, private %llu)", (unsigned)IOSurfaceGetID(surf),
                              w, h, row, t->_surfaceLinear.img ? ", tiled GPU backing" : current ? ", already current (no upload)" : "", g_surf_vram, g_surf_private);
                    return 0;
                }
                nvmtl_vram_keep_put(0, surf, 0, &vb, born);
            }
        }
    }
private_image:
    g_surf_private++;
    // A private image stands for the whole surface: wrappers that read it and wrappers that write it must share ONE image
    // (nvmtlNewSurfaceTexture caches it), or what one writes the other never sees. So it is made writable whenever the
    // format can be, whatever the first wrapper asked for.
    if (!stex && nvmtl_vk_format_is_storage(vkf)) stex = 1;
    if (surf) {
        const size_t prow = IOSurfaceGetBytesPerRow(surf), pplanes = IOSurfaceGetPlaneCount(surf);
        nvlog("item 7: surface %u %ux%u plane %lu -> a private image, copied in and out (%s; row %zu bytes, %zu plane(s))",
              (unsigned)IOSurfaceGetID(surf), w, h, (unsigned long)plane,
              (plane != 0 || pplanes > 1) ? "more than one plane" : ((size_t)w * (bpp ? bpp : 4) > prow || h > IOSurfaceGetHeight(surf)) ? "image larger than the surface"
              : (prow % 32) ? "the row is not a multiple of 32 bytes" : !nvmtl_surf_wrap_whole(surf, w, h, bpp) ? "a part of the surface" : "the family VRAM could not be used", prow, pplanes);
    }
    const int rc = nvmtl_vk_image_create_typed(w, h, vkf, bpp, a8, 1, stex, 2u, 1u, &t->_i);
    if (!rc && surf) (void)nvmtl_vram_keep_get(1, surf, plane, 0, &t->_hostPages, &t->_vramBorn);
    return rc;
}

// A CAMetalLayer drawable with framebufferOnly=NO is, on real Metal, usable as a render target AND a compute/Core Image
// destination. QuartzCore hands this driver a descriptor whose usage is only ShaderRead for it, so Core Image refuses the
// texture ("texture usage must include MTLTextureUsageShaderWrite") and Photo Booth's preview stays black. The surface's
// backing must actually have a storage view, including the shared-VRAM import,
// before reporting ShaderWrite.
// WindowServer keeps the usage it asked for: it wraps hundreds of surfaces a second, none of them Core Image targets.
static BOOL nvmtl_surface_widen_usage(BOOL fbo) {
    static int ws = -1;
    if (ws < 0) { const char *me = getprogname(); ws = me && !strcmp(me, "WindowServer"); }
    return !fbo && !ws;
}
static NSUInteger nvmtl_surface_usage(NSUInteger usage, BOOL fbo, BOOL storage) {
    // Preserve Unknown when writes need an optimal-tiled storage twin. With
    // real writable backing, eligible app drawables still need explicit bits:
    // Core Image rejects Photo Booth's Unknown descriptor without ShaderWrite.
    if (usage == MTLTextureUsageUnknown && !storage) return usage;
    if (nvmtl_surface_widen_usage(fbo)) {
        usage |= MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if (storage) usage |= MTLTextureUsageShaderWrite;
    }
    return usage;
}

static char nvmtl_surface_cache_key;
static void nvmtl_pair_p010_textures(NVMTLTexture *t, NSMapTable *cache) {
    if (!t || !t->_surf || t->_plane > 1 || !nvmtl_p010_windowserver_texture(t)) return;
    const NSUInteger plane = t->_plane == 0 ? 1 : 0;
    const MTLPixelFormat siblingFormat = plane == 0 ? MTLPixelFormatR16Unorm : MTLPixelFormatRG16Unorm;
    const uint64_t key[] = {
        IOSurfaceGetID(t->_surf), plane, IOSurfaceGetWidthOfPlane(t->_surf, (uint32_t)plane),
        IOSurfaceGetHeightOfPlane(t->_surf, (uint32_t)plane), siblingFormat, t->_ropt, 0
    };
    NVMTLTexture *sibling = [cache objectForKey:[NSData dataWithBytes:key length:sizeof key]];
    if (!nvmtl_p010_windowserver_texture(sibling) || sibling->_plane != plane || sibling->_surf != t->_surf ||
        sibling->_ropt != t->_ropt) return;
    t->_biplanarCompanion = sibling;
    sibling->_biplanarCompanion = t;
}
static void nvmtl_pair_biplanar_textures(NVMTLTexture *t, NSMapTable *cache) {
    if (!t->_surf || t->_fbo || t->_usage != MTLTextureUsageShaderRead ||
        IOSurfaceGetPlaneCount(t->_surf) != 2 || t->_plane > 1) return;
    const uint32_t format = IOSurfaceGetPixelFormat(t->_surf);
    MTLPixelFormat lumaFormat, chromaFormat;
    switch (format) {
    case 0x34323076u: // '420v'
    case 0x34323066u: // '420f'
        lumaFormat = MTLPixelFormatR8Unorm;
        chromaFormat = MTLPixelFormatRG8Unorm;
        break;
    case 0x78343230u: // 'x420'
    case 0x78663230u: // 'xf20'
        lumaFormat = MTLPixelFormatR16Unorm;
        chromaFormat = MTLPixelFormatRG16Unorm;
        break;
    default:
        return;
    }
    const bool luma = t->_plane == 0;
    if (t->_fmt != (luma ? lumaFormat : chromaFormat) ||
        t->_i.w != IOSurfaceGetWidthOfPlane(t->_surf, t->_plane) ||
        t->_i.h != IOSurfaceGetHeightOfPlane(t->_surf, t->_plane)) return;
    const NSUInteger plane = luma ? 1 : 0;
    const uint64_t key[] = {
        IOSurfaceGetID(t->_surf), plane, IOSurfaceGetWidthOfPlane(t->_surf, plane),
        IOSurfaceGetHeightOfPlane(t->_surf, plane),
        luma ? chromaFormat : lumaFormat, t->_ropt, 0
    };
    NVMTLTexture *sibling = [cache objectForKey:[NSData dataWithBytes:key length:sizeof key]];
    if (!sibling || sibling->_usage != MTLTextureUsageShaderRead || sibling->_surf != t->_surf) return;
    t->_biplanarCompanion = sibling;
    sibling->_biplanarCompanion = t;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surf plane:(NSUInteger)plane {
    @synchronized(self) {
        NSMapTable *cache = objc_getAssociatedObject(self, &nvmtl_surface_cache_key);
        if (!cache) { cache = [NSMapTable strongToWeakObjectsMapTable];
            objc_setAssociatedObject(self, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        return [self nvmtlNewSurfaceTexture:d surface:surf plane:plane cache:cache];
    }
}
- (id<MTLTexture>)nvmtlNewSurfaceTexture:(MTLTextureDescriptor *)d surface:(IOSurfaceRef)surf plane:(NSUInteger)plane cache:(NSMapTable *)cache {
    if (nvmtl_vk_init()) return nil;
    size_t w = d.width, h = d.height;
    if (!w || !h || w > UINT32_MAX || h > UINT32_MAX) return nil;
    if (surf && plane >= MAX((size_t)1, IOSurfaceGetPlaneCount(surf))) return nil;
    NVMTLTexture *t = [NVMTLTexture new];
    t->_ropt = (MTLResourceOptions)d.cpuCacheMode | ((MTLResourceOptions)d.hazardTrackingMode << MTLResourceHazardTrackingModeShift)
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
    int wantStex = nvmtl_texture_usage_writable(d.usage);
    // Core Image can receive a ShaderRead-only descriptor for a non-FBO
    // drawable. Request the real storage view before importing family VRAM;
    // the private fallback already makes eligible formats writable.
    if (!wantStex && nvmtl_surface_widen_usage(t->_fbo) && !a8 && nvmtl_vk_format_is_storage(vkf)) wantStex = 1;
    // NSArray keys with the same element count collide. Preserve every identity
    // field in a byte key so surface wrappers can use content hashing.
    NSData *key = nil;
    if (surf) { const uint64_t k7[7] = { IOSurfaceGetID(surf), plane, w, h, d.pixelFormat, t->_ropt, (uint64_t)t->_fbo };
                key = [NSData dataWithBytes:k7 length:sizeof k7]; }
    NVMTLTexture *backing = key ? [cache objectForKey:key] : nil;
    // Private and Managed tiled backings are local to this device. Repeated
    // wrappers of the same surface must share that image,
    // whether a wrapper reads it or writes it (the image is made writable).
    // Weak entries do not pin the image after the application's last wrapper.
    if (backing && (!backing->_vramOn || backing->_surfaceLinear.img)) {
        NVMTLTexture *alias = (NVMTLTexture *)[backing newTextureViewWithPixelFormat:d.pixelFormat];
        if (alias) {
            alias->_viewParent = nil; alias->_usage = nvmtl_surface_usage(d.usage, t->_fbo, alias->_stex); alias->_ropt = t->_ropt; alias->_fbo = t->_fbo;
            nvmtl_texture_desc_swizzle(alias, d);
            // Cache hits must pair the retained P010 roots too; the wrapper alias itself is short-lived.
            if (nvmtl_p010_windowserver_texture(backing)) nvmtl_pair_p010_textures(backing, cache);
            return alias;
        }
    }
    if (nvmtl_surface_image_create(t, surf, plane, (uint32_t)w, (uint32_t)h, vkf, bpp, a8, wantStex)) {
        nvlog("newTextureWithDescriptor:iosurface:plane: image create FAILED (%zux%zu)", w, h); return nil; }
    t->_q = nvmtl_device_queue();
    t->_surf = surf; if (surf) { CFRetain(surf); t->_surfOwned = YES; t->_i.is_surface = 1; }
    t->_plane = plane;
    t->_fmt = d.pixelFormat;
    t->_stex = t->_i.storage == 1;
    t->_usage = nvmtl_surface_usage(d.usage, t->_fbo, t->_stex);
    nvmtl_texture_desc_swizzle(t, d);
    if (key && (!t->_vramOn || t->_surfaceLinear.img)) {
        [cache setObject:t forKey:key];
        // Preserve the broader NV12 pairing while using the strict P010 predicate for Main10.
        if (nvmtl_p010_windowserver_texture(t)) nvmtl_pair_p010_textures(t, cache);
        else if (!nvmtl_surface_widen_usage(NO)) nvmtl_pair_biplanar_textures(t, cache);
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
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
            fd.name = fname; fd.specializedName = ours->_specName;
            if (ours->_fcv) fd.constantValues = ours->_fcv;
            NSError *fe = nil;
            af = [twin newFunctionWithDescriptor:fd error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" as \"%s\": %s", what, fname.UTF8String,
                           ours->_specName.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
        }
        if (twin && !af && ours->_fcv) {
            NSError *fe = nil;
            af = [twin newFunctionWithName:fname constantValues:ours->_fcv error:&fe];
            if (!af) nvlog("  %s: apple twin refused \"%s\" with its constant values: %s", what,
                           fname.UTF8String, [fe localizedDescription].UTF8String ?: "(no reason)");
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
    nvmtl_note_compile_dylibs(mine, opt.libraries);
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
    return lib; }

- (id<MTLLibrary>)nvmtlLibraryFromPath:(NSString *)path error:(NSError **)err {
    if (err) *err = nil;
    if (!path) return nvmtl_fail(err, @"newLibraryWithFile: nil path");
    struct stat s0; const int st0 = stat(path.fileSystemRepresentation, &s0);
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
      id<MTLFunction> lv = nvmtl_link_stage(vfn, d.vertexLinkedFunctions, d.vertexPreloadedLibraries, &le);
      id<MTLFunction> lfr = lv ? (noFrag ? ffn : nvmtl_link_stage(ffn, d.fragmentLinkedFunctions, d.fragmentPreloadedLibraries, &le)) : nil;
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
            a8mask |= 1u << i; rt.a8_mask |= 1u << i;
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
    ps->_descVert = (NVMTLFunction *)ps->_descriptor.vertexFunction; ps->_descFrag = (NVMTLFunction *)ps->_descriptor.fragmentFunction;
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
        if (d.tessellationFactorFormat != MTLTessellationFactorFormatHalf)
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
        float mf = (float)d.maxTessellationFactor; if (mf > 64.0f) mf = 64.0f; if (mf < 1.0f) mf = 1.0f;
        nvk_tess_desc td = { tpt, n, (uint32_t)d.tessellationPartitionMode, (uint32_t)d.tessellationOutputWindingOrder,
            (uint32_t)d.tessellationFactorStepFunction, d.isTessellationFactorScaleEnabled ? 1u : 0u, (uint32_t)d.tessellationControlPointIndexType,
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
          if (d.supportIndirectCommandBuffers) nvmtl_icb_register_pipeline(ps, NO);
          return ps; }

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedRenderPipelineReflection *)r error:(NSError **)err {
    d = nvmtl_gl_rewrite_descriptor(d, err); if (!d) { if (r) *r = nil; return nil; }
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(d.binaryArchives, nvmtl_archive_key_render(d));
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
            NSError *e = nil; cps = [(id<MTLDevice>)gNVMTLMainDevice newComputePipelineStateWithFunction:v error:&e];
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
    MTLLinkedFunctions *lf = d.linkedFunctions;
    unsigned long f = 0, p = 0, b = 0, g = 0;
    if (lf) {
        f = (unsigned long)lf.functions.count;
        b = (unsigned long)lf.binaryFunctions.count;
        g = (unsigned long)lf.groups.count;
        if ([lf respondsToSelector:@selector(privateFunctions)])
            p = (unsigned long)[(NSArray *)[lf valueForKey:@"privateFunctions"] count];
    }
    nvlog("computePipelineDescriptor: \"%s\" linked=%s functions=%lu private=%lu binary=%lu groups=%lu maxTG=%lu multWidth=%d",
          d.computeFunction.name.UTF8String ?: "(nil)", lf ? "YES" : "no", f, p, b, g,
          (unsigned long)d.maxTotalThreadsPerThreadgroup,
          (int)d.threadGroupSizeIsMultipleOfThreadExecutionWidth);
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)r error:(NSError **)err {
    nvmtl_log_compute_descriptor(d);
    if (o & MTLPipelineOptionFailOnBinaryArchiveMiss) {
        NSString *why = nvmtl_archive_refusal(d.binaryArchives, nvmtl_archive_key_compute(d.computeFunction));
        if (why) { if (r) *r = nil; return nvmtl_fail(err, why); }
    }
    NSError *le = nil; id<MTLFunction> kfn = nvmtl_link_kernel(d, &le);
    if (!kfn) { if (err) *err = le; if (r) *r = nil; return nil; }
    if (d.stageInputDescriptor && [(id)kfn isKindOfClass:[NVMTLFunction class]]) {
        NSError *se = nil; NVMTLFunction *sf = nvmtl_kernel_with_stage_in((NVMTLFunction *)kfn, d.stageInputDescriptor, &se);
        if (!sf) { if (err) *err = se; if (r) *r = nil; return nil; }
        kfn = sf;
    }
    NSString *tgWhy = nvmtl_tg_mismatch(kfn, d.maxTotalThreadsPerThreadgroup, "compute pipeline");
    if (tgWhy) { if (r) *r = nil; return nvmtl_fail(err, tgWhy); }
    id<MTLComputePipelineState> ps = [self newComputePipelineStateWithFunction:kfn error:err];
    if ([(id)ps isKindOfClass:[NVMTLComputePipelineState class]]) { ((NVMTLComputePipelineState *)ps)->_icb = d.supportIndirectCommandBuffers;
        if (d.supportIndirectCommandBuffers) nvmtl_icb_register_pipeline(ps, YES);
        ((NVMTLComputePipelineState *)ps)->_askT = d.maxTotalThreadsPerThreadgroup;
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
    return h ? [super newSharedEventWithHandle:h] : nil;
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
    // The backend interns immutable VkSampler handles. Keep each Metal wrapper independent: its label,
    // pixel-coordinate metadata and lazily assigned resource ID belong to this caller. Caching wrappers
    // also keeps them alive after callers release them and can create a cycle if they retain the device.
    NVMTLSamplerState *s = [NVMTLSamplerState new];
    s->_label = [sd.label copy];
    if (!sd.normalizedCoordinates) {
        NSArray *addresses=@[@"ClampToEdge",@"MirrorClampToEdge",@"Repeat",@"MirroredRepeat",@"ClampToZero",@"ClampToBorder"];
        NSArray *compare=@[@"None",@"Less",@"Equal",@"LessEqual",@"Greater",@"NotEqual",@"GreaterEqual",@"Always"];
        if(sd.sAddressMode>=addresses.count || sd.tAddressMode>=addresses.count || sd.rAddressMode>=addresses.count || sd.compareFunction>=compare.count) return nil;
        s->_pixelState=@{@"min_filter":sd.minFilter==MTLSamplerMinMagFilterLinear?@"Linear":@"Nearest",
            @"mag_filter":sd.magFilter==MTLSamplerMinMagFilterLinear?@"Linear":@"Nearest",
            @"mip_filter":(@[@"None",@"Nearest",@"Linear"])[MIN((NSUInteger)sd.mipFilter,2u)],
            @"address_mode_s":addresses[sd.sAddressMode],@"address_mode_t":addresses[sd.tAddressMode],@"address_mode_r":addresses[sd.rAddressMode],
            @"coordinates":@"Pixel",@"compare_function":compare[sd.compareFunction],@"max_anisotropy":@(sd.maxAnisotropy),
            @"lod_min_clamp":@(sd.lodMinClamp),@"lod_max_clamp":@(sd.lodMaxClamp),
            @"border_color":(@[@"TransparentBlack",@"OpaqueBlack",@"OpaqueWhite"])[MIN((NSUInteger)sd.borderColor,2u)],
            @"reduction":@"WeightedAverage",@"lod_bias":@0};
        // Release logging drops this informational line unless the process opts
        // in. Avoid constructing a dictionary description when it cannot emit.
        if (!NVMTL_RELEASE || nvmtl_process_env_on()) nvlog("pixel sampler: %s",s->_pixelState.description.UTF8String);
    }
    int linear = (sd.minFilter == MTLSamplerMinMagFilterLinear || sd.magFilter == MTLSamplerMinMagFilterLinear);
    int repeat = (sd.sAddressMode == MTLSamplerAddressModeRepeat);
    int failed;
    if (sd.normalizedCoordinates && !getenv("NVMTL_NO_SAMPLER_CONTRACT")) {
        if ((NSUInteger)sd.minFilter > 1 || (NSUInteger)sd.magFilter > 1 || (NSUInteger)sd.mipFilter > 2 ||
            (NSUInteger)sd.sAddressMode > 5 || (NSUInteger)sd.tAddressMode > 5 || (NSUInteger)sd.rAddressMode > 5 ||
            (NSUInteger)sd.compareFunction > 7 || (NSUInteger)sd.borderColor > 2 || sd.maxAnisotropy < 1 || sd.maxAnisotropy > 16) return nil;
        nvmtl_sampler_desc request = { .min_filter = (uint32_t)sd.minFilter, .mag_filter = (uint32_t)sd.magFilter,
            .mip_filter = (uint32_t)sd.mipFilter, .address_s = (uint32_t)sd.sAddressMode, .address_t = (uint32_t)sd.tAddressMode,
            .address_r = (uint32_t)sd.rAddressMode, .compare_function = (uint32_t)sd.compareFunction,
            .max_anisotropy = (uint32_t)sd.maxAnisotropy, .border_color = (uint32_t)sd.borderColor,
            .lod_min = sd.lodMinClamp, .lod_max = sd.lodMaxClamp };
        failed = nvmtl_vk_sampler_create_desc(&request, &s->_s);
    } else
        failed = nvmtl_vk_sampler_create(linear, repeat, &s->_s);
    if (failed) { nvlog("newSamplerStateWithDescriptor: FAILED"); return nil; }
    nvlog("newSamplerStateWithDescriptor: -> %p (%s, %s)", (__bridge void *)s,
          linear ? "linear" : "nearest", repeat ? "repeat" : "clamp");
    return s; }

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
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
        FILE *lg = nvmtl_log_begin();
        if (lg) {
            fprintf(lg, "pid %d NVMTL: computePipelineFromFunction: \"%s\" needsLink=%s\n", getpid(),
                    f ? f->_fname.UTF8String : "(nil)", (f && f->_needsLink) ? "YES" : "no");
            nvmtl_log_end(lg);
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
- (id<MTLSharedEvent>)newSharedEvent {
    // Native Metal command buffers require a kernel-backed event for cross-GPU waits and signals.
    id<MTLSharedEvent> nativeEvent = [super newSharedEvent];
    if (nativeEvent) return nativeEvent;
    // A software event cannot be passed to a command buffer on a native device.
    if (nvmtl_other_metal_gpu()) return nil;
    NVMTLSharedEvent *event = [NVMTLSharedEvent new];
    event->_dev = self;
    return event;
}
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
    if (hd.type == MTLHeapTypeSparse) {   // NVMTL_SPARSE_TEXTURES=1: one device memory carved into 64 KiB pages
        if (!nvmtl_vk_sparse_textures_ok()) { nvlog("newHeapWithDescriptor: a sparse heap needs NVMTL_SPARSE_TEXTURES=1 and sparse residency on this device -> nil"); return nil; }
        const NSUInteger size = (hd.size + NVMTL_SPARSE_BLOCK_BYTES - 1) / NVMTL_SPARSE_BLOCK_BYTES * NVMTL_SPARSE_BLOCK_BYTES;
        NVMTLHeap *sh = [NVMTLHeap new];
        sh->_dev = self; sh->_size = size; sh->_used = 0; sh->_storage = MTLStorageModePrivate; sh->_cache = hd.cpuCacheMode; sh->_type = MTLHeapTypeSparse; sh->_hazard = hd.hazardTrackingMode;
        if (nvmtl_vk_heap_create(size, 0, &sh->_hm)) { nvlog("newHeapWithDescriptor: SPARSE %lu bytes FAILED", (unsigned long)size); return nil; }
        const uint32_t npages = (uint32_t)(size / NVMTL_SPARSE_BLOCK_BYTES);
        sh->_poolBits = calloc(nvmtl_page_pool_words(npages), sizeof(uint64_t)); if (!sh->_poolBits) return nil;
        nvmtl_page_pool_init(&sh->_pool, sh->_poolBits, npages); sh->_sparse = YES;
        nvlog("newHeapWithDescriptor: SPARSE %lu bytes, %u pages -> %p", (unsigned long)size, npages, (__bridge void *)sh);
        return sh;
    }
    NVMTLHeap *h = [NVMTLHeap new];
    h->_dev = self; h->_size = hd.size; h->_used = 0; h->_storage = hd.storageMode; h->_cache = hd.cpuCacheMode; h->_type = hd.type;
    h->_hazard = hd.hazardTrackingMode;
    if (hd.type == MTLHeapTypePlacement) {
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
                                  nvmtl_texture_usage_writable(d.usage) && !a8, &sz, &al)) { sz = d.width * d.height * (bpp ? bpp : 4); al = 256; }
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
        NVMTLComputePipelineState *op = (NVMTLComputePipelineState *)[self newComputePipelineStateWithFunction:okf error:&pe];
        if (!op) { *why = [NSString stringWithFormat:@"object \"%@\": no compute pipeline (%@)", of->_fname, pe.localizedDescription ?: @"?"]; return nil; }
        *oout = op;
    }
    NSData *kspv = nvmtl_mesh_translate_fc(kll, @"kernel", mf->_fc, &w);
    if (!kspv) { *why = [NSString stringWithFormat:@"\"%@\" lowered kernel (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    NSData *vspv = nvmtl_mesh_translate(vll, @"vertex", &w);
    if (!vspv) { *why = [NSString stringWithFormat:@"\"%@\" generated vertex (mode %u) did not translate: %@", mf->_fname, mode, w]; return nil; }
    NVMTLFunction *kf = [NVMTLFunction new];
    kf->_spirv = kspv; kf->_fname = mf->_fname; kf->_stage = @"kernel"; kf->_air = kll; kf->_lib = mf->_lib;
    NVMTLComputePipelineState *kp = (NVMTLComputePipelineState *)[self newComputePipelineStateWithFunction:kf error:&pe];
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
    d.fragmentLinkedFunctions = md.fragmentLinkedFunctions;
    d.supportIndirectCommandBuffers = md.supportIndirectCommandBuffers;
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
#import "NVMTLPhotoBooth.m"
#import "NVMTLWebKit.m"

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
