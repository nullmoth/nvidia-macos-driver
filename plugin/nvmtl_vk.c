/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "nvmtl_game_priority.h"
#include "nvmtl_devtmp.h"
#include <dlfcn.h>
#include <notify.h>
#include <os/log.h>
#include <dispatch/dispatch.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/sysctl.h>
#include <time.h>
#include <math.h>
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include <mach-o/loader.h>
#include "nvmtl_vk.h"
#include "nvmtl_dlss.h"
#include "nvmtl_tex_upload.h"
#include "nvmtl_fetch_copy.h"
#include "nvmtl_cmd_refusal.h"
#include "nvmtl_loss.h"
#include "nvmtl_multiview.h"
#include "nvmtl_caps_query.h"
#include "nvmtl_sparse_query.h"
#include "nvmtl_sparse_map.h"
#include "nvmtl_counter_heap.h"
#include "nvmtl_icb_range.h"
#include "nvmtl_y422_convert.h"
#include "nvmtl_icb_record.h"
#include "nvmtl_copy_compat.h"
#include "nvmtl_sampler_state.h"
#include "nvmtl_p010_copy.h"
#include "../kexts/NVRM/nvrm_surfshare_abi.h"
#include "nvmtl_shared_wc.h"

static int g_sampler_anisotropy, g_sampler_mirror_clamp;
static int g_scalar_layout;
static uint32_t g_cbuf_limit, g_cbuf_dynamic_limit, g_cbuf_stage_limit;
static VkDeviceSize g_cbuf_alignment;
static int g_cbuf_stats;
enum { CBUF_NONE, CBUF_USED, CBUF_NO_VARIANT, CBUF_NO_TABLE, CBUF_MISSING_BUFFER,
       CBUF_OFFSET, CBUF_ALIGNMENT, CBUF_SHORT_RANGE, CBUF_RESULT_COUNT };
static _Atomic uint64_t g_cbuf_draws[CBUF_RESULT_COUNT];
static _Atomic uint64_t g_cbuf_pipeline_attempts, g_cbuf_pipeline_promoted;

void nvlog(const char *fmt, ...);

static __thread uint32_t g_copy_aspect_override, g_copy_bpp_override;
void nvmtl_vk_copy_aspect_override(uint32_t aspect, uint32_t bpp) { g_copy_aspect_override = aspect; g_copy_bpp_override = bpp; }
static VkImageAspectFlags nvmtl_copy_aspect(const nvk_image *img)
{
    if (g_copy_aspect_override) return (VkImageAspectFlags)g_copy_aspect_override;
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
static VkImageAspectFlags nvmtl_barrier_aspect(const nvk_image *img)
{
    switch (img ? img->fmt : 0) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <pthread.h>
static pthread_mutex_t g_gpu_clock_lock = PTHREAD_MUTEX_INITIALIZER;
static inline const char *nvmtl_pick_vk(const char *staged, const char *dev) {
    return access(staged, R_OK) == 0 ? staged : dev;
}
#define NVMTL_LOADER nvmtl_pick_vk("/Library/GPUBundles/nvmtl/libvulkan.dylib", \
                                   "/Library/GPUBundles/nvmtl/libvulkan.dylib")
/*
 * The Vulkan driver under this process's Metal device follows the GPU it runs on: NVK for NVIDIA (the NVAccel
 * accelerator), RADV for AMD and ANV for Intel (NMXAccel, the accelerator for the GPUs NMXGPU drives).
 */
#include <IOKit/IOKitLib.h>
static uint16_t g_vendor;
static uint16_t nvmtl_pci_vendor_of(io_service_t accel)
{
    io_registry_entry_t pci = 0; uint16_t v = 0;
    if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) != KERN_SUCCESS) return 0;
    CFTypeRef d = IORegistryEntryCreateCFProperty(pci, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
    if (d && CFGetTypeID(d) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)d) >= 2) {
        const UInt8 *b = CFDataGetBytePtr((CFDataRef)d); v = (uint16_t)(b[0] | (b[1] << 8));
    }
    if (d) CFRelease(d);
    IOObjectRelease(pci);
    return v;
}
/* the vendor of the accelerator a Metal device was made on (0 if the port is neither of ours); the first one wins */
/* registry entry id of the accelerator this process is bound to; 0 = not bound (the first accelerator is used) */
uint64_t nvmtl_card_registry_id;
#include "nvmtl_gpu_accounting.c"
uint16_t nvmtl_vk_set_accelerator(mach_port_t accel)
{
    uint16_t v = 0;
    if (accel && IOObjectConformsTo(accel, "NMXAccel")) { v = nvmtl_pci_vendor_of(accel); if (v != 0x1002 && v != 0x8086) v = 0; }
    else if (accel && IOObjectConformsTo(accel, "NVAccel")) v = 0x10de;
    if (v && !g_vendor) g_vendor = v;
    if (v == 0x10de && g_vendor == v) nvmtl_gpu_accounting_open(accel);
    return v;
}
/* a process that starts Vulkan before Metal makes a device: NVIDIA when its accelerator runs, else the AMD/Intel one */
uint16_t nvmtl_vk_vendor(void)
{
    if (g_vendor) return g_vendor;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    if (s) { IOObjectRelease(s); g_vendor = 0x10de; return g_vendor; }
    s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NMXAccel"));
    uint16_t v = s ? nvmtl_pci_vendor_of(s) : 0;
    if (s) IOObjectRelease(s);
    g_vendor = (v == 0x1002 || v == 0x8086) ? v : 0x10de;
    return g_vendor;
}
static const char *nvmtl_vk_icd_json(void) {
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/radeon_icd.json";
    case 0x8086: return "/Library/GPUBundles/nvmtl/intel_icd.json";
    default:     return "/Library/GPUBundles/nvmtl/nvk_icd.json";
    }
}
#define NVMTL_ICD    nvmtl_vk_icd_json()
static inline const char *nvmtl_icd_lib_path(void) {
    const char *e = getenv("NVMTL_ICD_LIB"); if (e && access(e, R_OK) == 0 && nvmtl_code_path_allowed(e)) return e;
    switch (nvmtl_vk_vendor()) {
    case 0x1002: return "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib";
    case 0x8086: return "/Library/GPUBundles/nvmtl/libvulkan_intel.dylib";
    default:     return "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib";
    }
}
#define NVMTL_ICD_LIB nvmtl_icd_lib_path()

static void *g_lib;
static int g_sample_loader_unwrapped;
static VkInstance g_inst; static VkPhysicalDevice g_pdev; static VkDevice g_dev; static VkQueue g_queue;
static bool g_color_compression;
static bool g_depth_compression;
static bool g_msaa_compression;
static int g_dlss_exts;   // the device was created with the extensions DLSS needs (nvmtl_dlss_device_exts)
static int g_hz_dynr;   // the device enabled dynamicRendering (hazard-model passes begin with vkCmdBeginRendering)
static int g_host_query_reset, g_occlusion_precise;
static uint64_t g_lead_skipped;   /* blit leading barriers skipped after an identical trailing one (diagnostics) */
uint64_t nvmtl_vk_lead_skipped(void) { return __atomic_load_n(&g_lead_skipped, __ATOMIC_RELAXED); }
static int g_atomic64_buffer, g_atomic64_shared;
static int g_coop_matrix, g_float16, g_vulkan_memory_model, g_vulkan_memory_device_scope, g_storage16, g_uniform_storage16;
static int g_bindless;
static VkPhysicalDeviceMemoryProperties g_memp;
static uint32_t g_qfam = UINT32_MAX;
static uint32_t g_timestamp_bits;
static PFN_vkGetCalibratedTimestampsEXT pvkGetCalibratedTimestampsEXT;
static nvmtl_gpu_clock g_gpu_clock;
static char g_name[256];
static VkPhysicalDeviceLimits g_lim;
static uint32_t g_sm_count;
static _Atomic int g_state;
/* device-loss bookkeeping (nvmtl_vk_note_loss) */
static _Atomic int g_lost_after_up;
static _Atomic uint64_t g_up_ns;
static const char *g_last_submit_who;
static _Atomic long g_slow_submit_ms;
static _Atomic uint64_t g_submit_wait_ns, g_submit_waits;
void nvmtl_vk_submit_wait_stats(uint64_t *total_ns, uint64_t *waits)
{
    if (total_ns) *total_ns = atomic_load(&g_submit_wait_ns);
    if (waits) *waits = atomic_load(&g_submit_waits);
}
static long nvmtl_gpu_wait_budget_ms(void)
{
    static long cached;
    if (cached) return cached;
    const char *e = getenv("NVRM_FLUSH_TIMEOUT_MS");
    long v = e ? atol(e) : 0;
    if (v > 0) { cached = v; return cached; }
    const char *me = getprogname();
    cached = (me && strcmp(me, "WindowServer") == 0) ? 5000 : 60000;
    return cached;
}
static size_t g_alloc_bytes;
static uint64_t g_buf_made, g_buf_gone, g_img_made, g_img_gone;
static uint64_t g_pool_blocks, g_pool_live, g_pool_bytes;
static uint64_t g_img_align, g_sys_align;
void (*nvmtl_purge_report_hook)(const char *why);
static uint64_t g_budget_delta;
static int g_budget_stale;
static void nvmtl_vk_budget_charge(uint64_t bytes)
{
    g_budget_delta += (bytes + 65535ull) & ~65535ull;
}
// The matching DISCHARGE, which this had none of: seven charge sites and nothing that gave bytes
// back, so the driver believed VRAM was fuller than it was by the whole allocate-and-free churn of a
// refresh window - subtracted from a free figure already capped at bud/9.  And setting g_budget_stale
// instead is not a discharge: the refresh ends with `g_budget_delta = 0`, which throws away every OTHER
// allocation still in flight, and that error runs the LOOSE way. Decrement what was freed, nothing more.
static void nvmtl_vk_budget_discharge(uint64_t bytes)
{
    const uint64_t n = (bytes + 65535ull) & ~65535ull;
    g_budget_delta = g_budget_delta > n ? g_budget_delta - n : 0;
}
static uint64_t g_vram_bytes, g_sys_bytes, g_spilled;
// Deliberate, counted leaks: buffers whose sparse backing could not be determined (see res3 below).
static uint64_t g_bind_lost, g_bind_lost_bytes;
static int g_budget_ext;
static int g_rt;
static int g_bary;  /* VK_KHR_fragment_shader_barycentric with fragmentShaderBarycentric: backs the barycentric claim */
#define NVMTL_RT_BUFFER_USAGE (g_rt ? (VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR) : 0)
static PFN_vkCreateAccelerationStructureKHR pvkCreateAccelerationStructureKHR;
static PFN_vkDestroyAccelerationStructureKHR pvkDestroyAccelerationStructureKHR;
static PFN_vkGetAccelerationStructureBuildSizesKHR pvkGetAccelerationStructureBuildSizesKHR;
static PFN_vkCmdBuildAccelerationStructuresKHR pvkCmdBuildAccelerationStructuresKHR;
static PFN_vkGetAccelerationStructureDeviceAddressKHR pvkGetAccelerationStructureDeviceAddressKHR;
static PFN_vkCmdCopyAccelerationStructureKHR pvkCmdCopyAccelerationStructureKHR;
#define NVMTL_VRAM_NONIMAGE (2655ull << 20)
#define NVMTL_VRAM_HEADROOM_DEFAULT (1024ull << 20)
static uint64_t nvmtl_vk_headroom(void)
{
    static long long ovr = -2;
    if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_HEADROOM_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    return ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_HEADROOM_DEFAULT;
}
#define NVMTL_VRAM_HEADROOM nvmtl_vk_headroom()
// The headroom the gate will ACTUALLY hold back, in ONE place so every caller, label and eviction
// target agrees with it. On the measured path the gate's free figure can never exceed bud/9, so a
// headroom above half that slack closes the gate for every request, a zero-byte one included.
// Compute it here, never read NVMTL_VRAM_HEADROOM directly beside a gate decision: clamping it in
// the gate alone left the res1 fast-admit path and the res2 eviction target chasing ~620 MB more than
// the gate needed, so neither could ever be satisfied.  One consequence: on the measured path
// NVMTL_VRAM_HEADROOM_MB can only lower the headroom now, never raise it past the slack.
static uint64_t nvmtl_vk_headroom_eff(uint64_t bud, int measured)
{
    uint64_t head = NVMTL_VRAM_HEADROOM;
    const uint64_t inv = bud / 9 * 10;
    if (measured && bud && inv > bud) { const uint64_t cap = (inv - bud) / 2; if (head > cap) head = cap; }
    return head;
}
// Held back from the working set we recommend to the app. BAR1 staging,
// acceleration structures, ray-tracing pipelines and descriptor memory are
// charged to the same device-local heap but are not part of the app's own
// budget accounting, so a streaming engine that sizes its pools to fill the
// advertised working set leaves the driver's internal allocations nowhere to
// go and they fail in nvRmApiAlloc with OUT_OF_DEVICE_MEMORY. Measured on an
// 8151 MB card: the app budgeted 6324 MB, the heap reached 7110 MB, so 786 MB
// of the heap was ours. Default 0 keeps the advertised value unchanged until a
// reserve is proven for the whole desktop; NVMTL_WS_RESERVE_MB sets it.
// Default: 29% of the card. The formula above moves with the memory budget at the moment of the query, which is the
// desktop's footprint at that boot: measured on the same card and stack, 5748-5830 MB advertised on two boots and
// 6444-6525 MB on five others. Above ~6.4 GB the game sized its heaps at 4.8 GB instead of 0.75 GB, VRAM read 6.2 GB
// used before the first scene, and the first scene frame faulted; at 5.7-5.8 GB it ran clean, and ray-tracing pipelines
// were still created at that figure. 29% of 8151 MB caps the recommendation at 5787 MB, inside the clean band,
// whatever the budget reads. NVMTL_WS_RESERVE_MB overrides it; 0 disables the cap.
static uint64_t nvmtl_vk_ws_reserve(void)
{
    static long long mb = -2;
    if (mb == -2) { const char *e = getenv("NVMTL_WS_RESERVE_MB"); mb = (e && *e) ? atoll(e) : -1; }
    if (mb >= 0) return (uint64_t)mb << 20;
    return nvmtl_vk_vram_bytes() / 100 * 29;
}
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);

static uint64_t g_buf_vram_refused;
static uint64_t g_heap_vram_refused;
static _Atomic uint64_t g_cmd_begun, g_cmd_submitted, g_cmd_abandoned;
static _Atomic uint64_t g_bars[NVMTL_BARS_N]; static __thread int t_bar_site;
void nvmtl_vk_barrier_site(int site) { t_bar_site = site; }
void nvmtl_vk_bar_counts(uint64_t out[16]) { for (int i = 0; i < 16; i++) out[i] = i < NVMTL_BARS_N ? atomic_load(&g_bars[i]) : 0; }
// NVMTL_IMAGE_LAYOUT_GENERAL=1: an image transition the hazard model proves unneeded (nothing earlier in this command buffer
// touched the image) records no barrier at all; the image is treated as resting in GENERAL, which NVK does not act on. A
// transition the model cannot clear is recorded as before. Only with the model acting (NVMTL_HAZARD=1); off by default,
// so nothing changes for a process that does not set both.
static int nvmtl_layout_general_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_IMAGE_LAYOUT_GENERAL"); on = e && e[0] == '1';
        if (on) nvlog("vk: image transitions the hazard model clears are not recorded (NVMTL_IMAGE_LAYOUT_GENERAL=1%s)", nvmtl_hz_mode() == 1 ? "" : " - inert: NVMTL_HAZARD=1 is not set"); }
    return on;
}
// Fault context (nvmtl_fault_context.h): a few stores per dispatch, submit and death; read once, at device loss.
static nvmtl_fx_state g_fx; static pthread_mutex_t g_fx_lock = PTHREAD_MUTEX_INITIALIZER;
// Which command buffer this thread is encoding and the ordinal of its last dispatch, so a barrier is recorded as
// "after dispatch k" of that command buffer (encoders run on the thread that encodes their command buffer).
static __thread const void *t_fx_cb; static __thread uint32_t t_fx_ord;
static int nvmtl_fx_records_on(void);
static void nvmtl_fx_note_barrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, uint32_t nm, const VkMemoryBarrier *m,
                                  uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im)
{
    if (!nvmtl_fx_records_on()) return;
    uint32_t sa = 0, da = 0;
    for (uint32_t i = 0; i < nm; i++) { sa |= m[i].srcAccessMask; da |= m[i].dstAccessMask; }
    for (uint32_t i = 0; i < nb; i++) { sa |= b[i].srcAccessMask; da |= b[i].dstAccessMask; }
    for (uint32_t i = 0; i < ni; i++) { sa |= im[i].srcAccessMask; da |= im[i].dstAccessMask; }
    const uint32_t after = (const void *)cb == t_fx_cb ? t_fx_ord : 0xFFFFFFFFu;   // another thread's command buffer: ordinal unknown
    pthread_mutex_lock(&g_fx_lock); nvmtl_fx_barrier(&g_fx, cb, after, (uint32_t)ss, (uint32_t)ds, sa, da, nm, nb, ni); pthread_mutex_unlock(&g_fx_lock);
}
// Address-page lifetime (nvmtl_page_life.h): a page is released by the highest submit that referenced it, not by its owner.
static nvmtl_pl_state g_pl; static pthread_mutex_t g_pl_lock = PTHREAD_MUTEX_INITIALIZER;
// Live GPU ranges (nvmtl_live.h): every buffer with a device address, from creation to destruction, for the fault file.
static nvmtl_lv_state g_lv; static pthread_mutex_t g_lv_lock = PTHREAD_MUTEX_INITIALIZER;
// Heap slots and images (nvmtl_slots.h): what each bindless slot's descriptors name, and every image's lifetime, for the fault report.
static nvmtl_sl_state g_sl; static nvmtl_im_state g_im; static nvmtl_vw_state g_vw; static pthread_mutex_t g_sl_lock = PTHREAD_MUTEX_INITIALIZER;
int nvmtl_resid_describe_slot(uint32_t slot, char *out, size_t cap);   /* NVMTLEmbedded.m: the live texture object holding a slot */
void nvmtl_heaps_dump(FILE *f, void (*emit)(void *, const char *));   /* NVMTLObjects.m: every live app heap at device loss */
// Buffer grace: a destroyed buffer keeps its VkBuffer (and so its GPU address) until the queue has completed every
// submit that was in flight when the app freed it. vkDestroyBuffer releases the address at once, and NVK does not
// wait for the GPU, so a per-frame buffer freed while a submit still stored through it was a page-table fault
// attributed to whatever ran next. Same shape as the image grace and the page lifetime. NVMTL_BUFFER_GRACE=0 turns it off.
typedef struct nvmtl_bgrace { nvk_buffer b; nvmtl_pl_node life; } nvmtl_bgrace;
static nvmtl_pl_state g_bg; static pthread_mutex_t g_bg_lock = PTHREAD_MUTEX_INITIALIZER;
static int nvmtl_buffer_grace_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_BUFFER_GRACE"); on = !(e && e[0] == '0');
        nvlog("vk: freed buffers keep their GPU address until the submits in flight at their death complete (NVMTL_BUFFER_GRACE=%d)", on); }
    return on;
}
static void nvmtl_live_add(nvk_buffer *b, uint32_t kind);
static void nvmtl_live_remove(nvk_buffer *b);
static void nvmtl_live_relabel(nvk_buffer *b, uint32_t kind);
static void nvmtl_vw_tic_note(const void *view);   /* the view's descriptor indices and header addresses, through the NVK layout reader */
static void nvmtl_tabshadow_tick(void);              /* the GPU-side shadow of NVK's image table, every few submits and at every table growth */
static void nvmtl_vw_note_died(const void *view);
static void nvmtl_buffer_grace_reap(void);
static void nvmtl_fx_note_buffer_gone(nvk_buffer *b, uint32_t where);
static __thread const char *t_fx_dying;   // the label the next image death on this thread is recorded under
void nvmtl_vk_image_dying_label(const char *label) { t_fx_dying = label; }
// NVMTL_IMAGE_GRACE=1 (default off): a dead image's view, image and memory are released only once every submit that was
// in flight when it died has completed, instead of at once. A command buffer still executing can hold a descriptor it
// read before the slot was rewritten, or an address it computed earlier, to an image the app has already released; with
// the memory gone that read is a page fault that takes the channel, with it still mapped it is a stale read of a dead
// texture and nothing more. The held images are reaped as submits finish (one in-order queue), so the cost is the few
// frames of memory a release burst occupies. The census counts what is held. Off, every path is exactly as before.
static int nvmtl_image_grace_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_IMAGE_GRACE"); on = e && e[0] == '1';
        if (on) nvlog("vk: dead images are released only after the submits in flight at their death complete (NVMTL_IMAGE_GRACE=1)"); }
    return on;
}
typedef struct nvmtl_grace_img { nvk_image img; void *bufview, *alias; uint64_t seq; struct nvmtl_grace_img *next; } nvmtl_grace_img;
static pthread_mutex_t g_grace_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_grace_img *g_grace_head, *g_grace_tail; static uint64_t g_grace_n, g_grace_reaped, g_cmd_finished_seq;
static void nvmtl_vk_image_destroy_now(nvk_image *i);
static int nvmtl_asyncplanes_pending_image(VkImage img);
static void nvmtl_asyncplanes_wake_waiters(void);
static void nvmtl_dlss_views_drop(VkImage img);   // DLSS Super Resolution section, near the end
/* The lifetime horizon and all changes to its counts share g_grace_lock.
   Diagnostic readers may read the atomic counts without that lock. Queue sequence
   allocation additionally remains inside the queue submission critical section. */
static uint64_t nvmtl_life_begin(void)
{
    pthread_mutex_lock(&g_grace_lock);
    uint64_t id = ++g_cmd_begun;
    pthread_mutex_unlock(&g_grace_lock);
    return id;
}
static void nvmtl_life_abandon(void)
{
    pthread_mutex_lock(&g_grace_lock); ++g_cmd_abandoned; pthread_mutex_unlock(&g_grace_lock);
}
static uint64_t nvmtl_life_submit(void)
{
    pthread_mutex_lock(&g_grace_lock);
    uint64_t id = ++g_cmd_submitted;
    pthread_mutex_unlock(&g_grace_lock);
    return id;
}

// The submit a dead resource must outlive: every submit in flight at its death AND every command buffer already begun
// but not yet submitted - a command buffer records the handle, is committed after the app released the resource, and
// only then reads the slot. Pending command buffers submit after the ones in flight, so the bound is the count begun
// less the abandoned ones; a bound too high only holds the release a little longer.
static uint64_t nvmtl_grace_seq_locked(void)
{
    const uint64_t pending = g_cmd_begun > g_cmd_submitted + g_cmd_abandoned ? g_cmd_begun - g_cmd_submitted - g_cmd_abandoned : 0;
    return g_cmd_submitted + pending;
}
static void nvmtl_vk_texel_view_destroy_now(void *alias, void *view);
static void nvmtl_image_grace_reap(void)
{
    nvmtl_grace_img *due = NULL, **tail = &due; uint64_t n = 0;
    pthread_mutex_lock(&g_grace_lock);
    while (g_grace_head && g_grace_head->seq <= g_cmd_finished_seq) {
        if (!g_grace_head->bufview && !g_grace_head->alias &&
            nvmtl_asyncplanes_pending_image((VkImage)g_grace_head->img.img)) break;
        nvmtl_grace_img *e = g_grace_head; g_grace_head = e->next; if (!g_grace_head) g_grace_tail = NULL;
        e->next = NULL; *tail = e; tail = &e->next; g_grace_n--; g_grace_reaped++; n++;
    }
    pthread_mutex_unlock(&g_grace_lock);
    while (due) { nvmtl_grace_img *e = due; due = e->next;
                  if (e->bufview || e->alias) nvmtl_vk_texel_view_destroy_now(e->alias, e->bufview);
                  else nvmtl_vk_image_destroy_now(&e->img);
                  free(e); }
    if (n && (g_grace_reaped & 0xFFF) < n) nvlog("vk: image grace: %llu dead images released so far, %llu still held", (unsigned long long)g_grace_reaped, (unsigned long long)g_grace_n);
}
void nvmtl_vk_cmd_counts(uint64_t *begun, uint64_t *submitted, uint64_t *abandoned)
{
    if (begun) *begun = g_cmd_begun; if (submitted) *submitted = g_cmd_submitted; if (abandoned) *abandoned = g_cmd_abandoned;
}
void nvmtl_vk_counts(uint64_t *bm, uint64_t *bg, uint64_t *im, uint64_t *ig, size_t *bytes)
{
    if (bm) *bm = g_buf_made;  if (bg) *bg = g_buf_gone;
    if (im) *im = g_img_made;  if (ig) *ig = g_img_gone;
    if (bytes) *bytes = g_alloc_bytes;
}

#define INSTANCE_FNS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceMemoryProperties2) X(vkGetPhysicalDeviceProperties2) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DEVICE_FNS(X) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) \
    X(vkGetImageMemoryRequirements2) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkCreateRenderPass) X(vkCreateFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkDestroyPipeline) X(vkDestroyRenderPass) X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCmdPushConstants) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) \
    X(vkCmdBeginRenderPass) X(vkCmdBindPipeline) X(vkCmdDraw) X(vkCmdEndRenderPass) X(vkEndCommandBuffer) \
    X(vkQueueSubmit) X(vkQueueBindSparse) X(vkGetImageSparseMemoryRequirements) X(vkCreateFence) X(vkWaitForFences) X(vkResetFences) X(vkGetFenceStatus) X(vkDestroyFence) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkDeviceWaitIdle) X(vkFreeCommandBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetPrimitiveTopology) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdBindVertexBuffers) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) X(vkCreateSampler) X(vkDestroySampler) X(vkFreeDescriptorSets) X(vkCmdSetBlendConstants) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdFillBuffer) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkGetBufferDeviceAddress) X(vkCmdWriteTimestamp) X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdCopyQueryPoolResults) X(vkGetQueryPoolResults) X(vkDestroyQueryPool) X(vkResetQueryPool) X(vkCmdDrawIndirect) X(vkCmdDrawIndexedIndirect) X(vkCmdDispatchIndirect) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkDestroyBuffer) X(vkFreeMemory) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyFramebuffer) X(vkDestroyCommandPool) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetDepthBiasEnable) \
    X(vkCmdSetDepthBoundsTestEnable) X(vkCmdSetDepthBounds)
static int g_dyn3;
static int g_provoking;   /* provoking vertex is per-draw dynamic state, and the last vertex can provoke */
static _Thread_local int t_ms_storage;   // set around the one creation in nvmtl_vk_image_create_ms_storage
static int g_sparse_img;   // sparse textures: NVMTL_SPARSE_TEXTURES=1, the queue binds sparse, and the device has sparseBinding + sparseResidencyImage2D
static int g_ms_storage;   // multisampled storage images (NVMTL_TILE_SHADING=1 and the device offers shaderStorageImageMultisample)
static uint32_t g_mv_views;   /* multiview view count the device offers while NVMTL_VERTEX_AMPLIFICATION=1; 0 = off */
static int g_divisor;     /* per-instance step rates (VK_KHR_vertex_attribute_divisor), up to g_max_divisor */
static uint32_t g_max_divisor;
static PFN_vkCmdSetProvokingVertexModeEXT pvkCmdSetProvokingVertexModeEXT;
static int g_tess;
static int g_indep;
static int g_a2one;
static int g_depth_bounds;   /* the depthBounds feature: Metal's setDepthTestMinBound:maxBound: */
static int g_dual;
static int g_cap_f32_filter, g_cap_f32_msaa, g_cap_pull;   // MTLDevice capability answers decided from the bits queried at device creation (nvmtl_caps_query.h)
static int g_wide;
static PFN_vkCmdSetLineWidth pvkCmdSetLineWidth;
static int g_pstat;
static int g_robust_buffer;
static int g_compute_unchecked;   /* compute pipelines skip buffer bounds checks (see device creation) */
/* Spare mapped bytes after every buffer allocation once compute runs unchecked: a Metal kernel reading a little past a
 * buffer's end (Apple GPUs tolerate it) then reads mapped memory instead of faulting the channel. Pool sub-allocations
 * already have mapped neighbours; this covers the end of each standalone allocation and each pool block.
 * NVMTL_BUF_GUARD=<bytes> overrides the 64 KB. */
static VkDeviceSize nvmtl_buf_guard(void)
{
    static long long g = -1;
    if (g < 0) { const char *e = getenv("NVMTL_BUF_GUARD"); g = e && *e ? atoll(e) : 65536; if (g < 0) g = 0; }
    return g_compute_unchecked ? (VkDeviceSize)g : 0;
}
static PFN_vkGetPipelineExecutablePropertiesKHR p_pstat_props;
static PFN_vkGetPipelineExecutableStatisticsKHR p_pstat_stats;
static int g_mutable;
static int g_mutable_layout;
static PFN_vkCreateBufferView pvkCreateBufferView; static PFN_vkDestroyBufferView pvkDestroyBufferView;
static void *g_dummyTexAlias, *g_dummyTexView;
static int nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4]);
static int g_host_import; static size_t g_host_align;
static int g_linmod;
static PFN_vkGetMemoryHostPointerPropertiesEXT pvkGetMemoryHostPointerPropertiesEXT;
static int g_sample_locations;
#include "nvmtl_sample_depth_contract.h"
static VkResult (*pnvk_sample_depth_contract)(VkDevice, uint32_t *, uint32_t *);
static VkResult (*pnvk_sample_depth_image)(VkDevice, VkImage, uint32_t *);
static uint32_t g_sample_depth_flags, g_sample_depth_counts;
static VkPhysicalDeviceSampleLocationsPropertiesEXT g_sample_props;
static PFN_vkCmdSetSampleLocationsEXT pvkCmdSetSampleLocationsEXT;
static int g_clip;
static int g_topo_any;
static PFN_vkCmdSetPolygonModeEXT pvkCmdSetPolygonModeEXT;
static PFN_vkCmdSetDepthClipEnableEXT pvkCmdSetDepthClipEnableEXT;
static PFN_vkCmdBindVertexBuffers2 pvkCmdBindVertexBuffers2;
static PFN_vkCreateRenderPass2 pvkCreateRenderPass2;
static uint32_t g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none;
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode);
#define DECL(f) static PFN_##f p##f;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr; static PFN_vkCreateInstance pvkCreateInstance;
// Chrome's GPU process (and other sandboxed renderers) may not read sysctl hw.memsize, so the driver's
// sysconf(_SC_PHYS_PAGES) returns -1 there; NVK then fails "Failed to query total system memory", the device never comes
// up and the app has no Metal device (observed with Chrome on an RTX 5060, which had no WebGL with its GPU sandbox on, and
// WebGL on the GPU with it off). The kernel's host_info answers the same number through a Mach call sandboxes allow.
#include "nvmtl_fd_token.h"
static long nvmtl_sysconf(int name)
{
    const int saved = errno;
    long v = sysconf(name);
    if (v != -1 || (name != _SC_PAGESIZE && name != _SC_PHYS_PAGES)) return v;
    const int failure = errno;
    // WebKit denies hw.pagesize_compat. The VM page size is already supplied
    // by Mach at process startup; querying libc's getpagesize() would fail too.
    if (!vm_page_size) { errno = failure; return v; }
    if (name == _SC_PAGESIZE) { errno = saved; return (long)vm_page_size; }
    uint64_t bytes = 0; size_t length = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &length, NULL, 0) || length != sizeof(bytes) || !bytes) {
        host_basic_info_data_t hi = {0}; mach_msg_type_number_t n = HOST_BASIC_INFO_COUNT;
        mach_port_t host = mach_host_self();
        kern_return_t result = host_info(host, HOST_BASIC_INFO, (host_info_t)&hi, &n);
        mach_port_deallocate(mach_task_self(), host);
        if (result != KERN_SUCCESS || !hi.max_mem) { errno = failure; return v; }
        bytes = hi.max_mem;
    }
    uint64_t pages = bytes / vm_page_size;
    if (!pages || pages > (uint64_t)LONG_MAX) { errno = failure; return v; }
    errno = saved;
    return (long)pages;
}
#include "nvmtl_rebind_import.h"

INSTANCE_FNS(DECL) DEVICE_FNS(DECL)
static int nvmtl_fb_cache_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_FB_CACHE"); on = !(e && e[0] == '0'); }
    return on;
}
static int nvmtl_att_view_cache_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ATT_VIEW_CACHE"); on = !(e && e[0] == '0'); }
    return on;
}
static int nvmtl_fence_pool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_FENCE_POOL"); on = !(e && e[0] == '0'); }
    return on;
}
#define NVMTL_FENCE_POOL_CAP 64
static pthread_mutex_t g_fence_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static VkFence g_fence_pool[NVMTL_FENCE_POOL_CAP];
static unsigned g_fence_pool_n;
static VkResult nvmtl_fence_take(VkFence *out)
{
    if (nvmtl_fence_pool_on()) {
        pthread_mutex_lock(&g_fence_pool_lock);
        if (g_fence_pool_n) {
            *out = g_fence_pool[--g_fence_pool_n];
            pthread_mutex_unlock(&g_fence_pool_lock);
            return VK_SUCCESS;
        }
        pthread_mutex_unlock(&g_fence_pool_lock);
    }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return pvkCreateFence(g_dev, &fci, NULL, out);
}
static void nvmtl_fence_put(VkFence fence)
{
    if (!fence) return;
    if (nvmtl_fence_pool_on() && g_state == 1 && pvkResetFences(g_dev, 1, &fence) == VK_SUCCESS) {
        pthread_mutex_lock(&g_fence_pool_lock);
        if (g_fence_pool_n < NVMTL_FENCE_POOL_CAP) {
            g_fence_pool[g_fence_pool_n++] = fence;
            pthread_mutex_unlock(&g_fence_pool_lock);
            return;
        }
        pthread_mutex_unlock(&g_fence_pool_lock);
    }
    pvkDestroyFence(g_dev, fence, NULL);
}
typedef struct nvmtl_retired_fb { VkFramebuffer fb; uint64_t seq; struct nvmtl_retired_fb *next; } nvmtl_retired_fb;
static nvmtl_retired_fb *g_fb_ret_head, *g_fb_ret_tail;
#define NVMTL_FB_SETS 128
#define NVMTL_FB_WAYS 4
typedef struct {
    VkRenderPass rp;
    uint32_t w, h, layers, nviews;
    VkImageView views[2 * NVMTL_NCOL + 2];
} nvmtl_fb_key;
typedef struct {
    nvmtl_fb_key key;
    VkFramebuffer fb;
    uint64_t lru;
    uint8_t used;
} nvmtl_fb_ent;
static pthread_mutex_t g_fb_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_fb_ent g_fb_cache[NVMTL_FB_SETS * NVMTL_FB_WAYS];
static uint64_t g_fb_lru;
static _Atomic unsigned g_fb_live;
static void nvmtl_fb_retire_or_destroy(VkFramebuffer fb)
{
    if (!fb || g_state != 1) return;
    pthread_mutex_lock(&g_grace_lock);
    const uint64_t seq = nvmtl_grace_seq_locked();
    const uint64_t done = __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE);
    if (seq <= done) {
        pthread_mutex_unlock(&g_grace_lock);
        pvkDestroyFramebuffer(g_dev, fb, NULL);
        return;
    }
    nvmtl_retired_fb *e = malloc(sizeof *e);
    if (e) {
        e->fb = fb; e->seq = seq; e->next = NULL;
        if (g_fb_ret_tail) g_fb_ret_tail->next = e; else g_fb_ret_head = e;
        g_fb_ret_tail = e;
        pthread_mutex_unlock(&g_grace_lock);
        return;
    }
    pthread_mutex_unlock(&g_grace_lock);
    pvkDestroyFramebuffer(g_dev, fb, NULL);
}
static void nvmtl_fb_retire_reap(void)
{
    if (g_state != 1) return;
    nvmtl_retired_fb *ready = NULL, *rtail = NULL;
    pthread_mutex_lock(&g_grace_lock);
    const uint64_t done = g_cmd_finished_seq;
    while (g_fb_ret_head && g_fb_ret_head->seq <= done) {
        nvmtl_retired_fb *e = g_fb_ret_head; g_fb_ret_head = e->next; if (!g_fb_ret_head) g_fb_ret_tail = NULL;
        e->next = NULL; if (rtail) rtail->next = e; else ready = e; rtail = e;
    }
    pthread_mutex_unlock(&g_grace_lock);
    while (ready) {
        nvmtl_retired_fb *e = ready; ready = e->next;
        pvkDestroyFramebuffer(g_dev, e->fb, NULL);
        free(e);
    }
}
static uint32_t nvmtl_fb_hash(const nvmtl_fb_key *k)
{
    uint64_t h = 14695981039346656037ull;
    const uint8_t *p = (const uint8_t *)k;
    const size_t n = offsetof(nvmtl_fb_key, views) + (size_t)k->nviews * sizeof(VkImageView);
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return (uint32_t)(h ^ (h >> 32));
}
static int nvmtl_fb_key_eq(const nvmtl_fb_key *a, const nvmtl_fb_key *b)
{
    if (a->rp != b->rp || a->w != b->w || a->h != b->h || a->layers != b->layers || a->nviews != b->nviews) return 0;
    return !memcmp(a->views, b->views, (size_t)a->nviews * sizeof(VkImageView));
}
static VkFramebuffer nvmtl_fb_cache_get(const nvmtl_fb_key *k)
{
    const uint32_t base = (nvmtl_fb_hash(k) & (NVMTL_FB_SETS - 1u)) * NVMTL_FB_WAYS;
    pthread_mutex_lock(&g_fb_cache_lock);
    for (uint32_t w = 0; w < NVMTL_FB_WAYS; w++) {
        nvmtl_fb_ent *e = &g_fb_cache[base + w];
        if (e->used && nvmtl_fb_key_eq(&e->key, k)) {
            e->lru = ++g_fb_lru;
            VkFramebuffer fb = e->fb;
            pthread_mutex_unlock(&g_fb_cache_lock);
            return fb;
        }
    }
    pthread_mutex_unlock(&g_fb_cache_lock);
    VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, k->rp,
        k->nviews, k->views, k->w, k->h, k->layers };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(g_dev, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkFramebuffer evicted = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_fb_cache_lock);
    int slot = -1; uint64_t best_lru = UINT64_MAX;
    for (uint32_t w = 0; w < NVMTL_FB_WAYS; w++) {
        nvmtl_fb_ent *e = &g_fb_cache[base + w];
        if (e->used && nvmtl_fb_key_eq(&e->key, k)) {
            e->lru = ++g_fb_lru;
            VkFramebuffer existing = e->fb;
            pthread_mutex_unlock(&g_fb_cache_lock);
            pvkDestroyFramebuffer(g_dev, fb, NULL);
            return existing;
        }
        if (!e->used) { slot = (int)w; break; }
        if (e->lru < best_lru) { best_lru = e->lru; slot = (int)w; }
    }
    nvmtl_fb_ent *e = &g_fb_cache[base + (uint32_t)slot];
    if (e->used) evicted = e->fb;
    else atomic_fetch_add_explicit(&g_fb_live, 1u, memory_order_release);
    e->key = *k; e->fb = fb; e->lru = ++g_fb_lru; e->used = 1;
    pthread_mutex_unlock(&g_fb_cache_lock);
    if (evicted) nvmtl_fb_retire_or_destroy(evicted);
    return fb;
}
static void nvmtl_fb_cache_drop_view(void *view)
{
    if (!view || !atomic_load_explicit(&g_fb_live, memory_order_acquire)) return;
    VkFramebuffer drop[32]; unsigned ndrop = 0;
    for (;;) {
        ndrop = 0;
        pthread_mutex_lock(&g_fb_cache_lock);
        for (unsigned i = 0; i < NVMTL_FB_SETS * NVMTL_FB_WAYS && ndrop < 32; i++) {
            nvmtl_fb_ent *e = &g_fb_cache[i];
            if (!e->used) continue;
            for (uint32_t v = 0; v < e->key.nviews; v++) {
                if (e->key.views[v] == (VkImageView)view) {
                    drop[ndrop++] = e->fb;
                    e->used = 0; e->fb = VK_NULL_HANDLE;
                    atomic_fetch_sub_explicit(&g_fb_live, 1u, memory_order_release);
                    break;
                }
            }
        }
        pthread_mutex_unlock(&g_fb_cache_lock);
        for (unsigned i = 0; i < ndrop; i++) nvmtl_fb_retire_or_destroy(drop[i]);
        if (ndrop < 32) break;
    }
}
static void nvmtl_fb_cache_drop_rp(VkRenderPass rp)
{
    if (!rp || !atomic_load_explicit(&g_fb_live, memory_order_acquire)) return;
    VkFramebuffer drop[32]; unsigned ndrop = 0;
    for (;;) {
        ndrop = 0;
        pthread_mutex_lock(&g_fb_cache_lock);
        for (unsigned i = 0; i < NVMTL_FB_SETS * NVMTL_FB_WAYS && ndrop < 32; i++) {
            nvmtl_fb_ent *e = &g_fb_cache[i];
            if (e->used && e->key.rp == rp) {
                drop[ndrop++] = e->fb;
                e->used = 0; e->fb = VK_NULL_HANDLE;
                atomic_fetch_sub_explicit(&g_fb_live, 1u, memory_order_release);
            }
        }
        pthread_mutex_unlock(&g_fb_cache_lock);
        for (unsigned i = 0; i < ndrop; i++) nvmtl_fb_retire_or_destroy(drop[i]);
        if (ndrop < 32) break;
    }
}
#define NVMTL_ATTV_SETS 128
#define NVMTL_ATTV_WAYS 4
typedef struct {
    VkImage img;
    uint32_t fmt;
    uint16_t level, slice, nlayers;
    uint8_t a8, depth, vt;
} nvmtl_attv_key;
typedef struct {
    nvmtl_attv_key key;
    VkImageView view;
    uint8_t used;
} nvmtl_attv_ent;
static pthread_mutex_t g_attv_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_attv_ent g_attv_cache[NVMTL_ATTV_SETS * NVMTL_ATTV_WAYS];
static _Atomic unsigned g_attv_live;
static uint32_t nvmtl_attv_hash(const nvmtl_attv_key *k)
{
    uint64_t h = (uint64_t)(uintptr_t)k->img ^ ((uint64_t)k->fmt << 32);
    h ^= ((uint64_t)k->level << 48) ^ ((uint64_t)k->slice << 32) ^ ((uint64_t)k->nlayers << 16) ^ ((uint64_t)k->a8 << 8) ^ ((uint64_t)k->depth << 4) ^ k->vt;
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (uint32_t)h;
}
static int nvmtl_attv_key_eq(const nvmtl_attv_key *a, const nvmtl_attv_key *b)
{
    return a->img == b->img && a->fmt == b->fmt && a->level == b->level && a->slice == b->slice
        && a->nlayers == b->nlayers && a->a8 == b->a8 && a->depth == b->depth && a->vt == b->vt;
}
static void nvmtl_att_views_drop(VkImage img)
{
    if (!img || !atomic_load_explicit(&g_attv_live, memory_order_acquire)) return;
    VkImageView drop[32]; unsigned ndrop = 0;
    for (;;) {
        ndrop = 0;
        pthread_mutex_lock(&g_attv_lock);
        for (unsigned i = 0; i < NVMTL_ATTV_SETS * NVMTL_ATTV_WAYS && ndrop < 32; i++) {
            nvmtl_attv_ent *e = &g_attv_cache[i];
            if (e->used && e->key.img == img) {
                drop[ndrop++] = e->view;
                e->used = 0; e->view = VK_NULL_HANDLE;
                atomic_fetch_sub_explicit(&g_attv_live, 1u, memory_order_release);
            }
        }
        pthread_mutex_unlock(&g_attv_lock);
        for (unsigned i = 0; i < ndrop; i++) nvmtl_vk_image_view_destroy(drop[i]);
        if (ndrop < 32) break;
    }
}

/* sRGB image storage is carried by a compatible UNORM view. The base sRGB
 * view drops storage usage; its UNORM view retains it. */
typedef struct nvmtl_storage_view_entry { VkImage image; VkImageUsageFlags usage; struct nvmtl_storage_view_entry *next; } nvmtl_storage_view_entry;
static nvmtl_storage_view_entry *g_storage_views[256];
static pthread_mutex_t g_storage_view_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned nvmtl_storage_view_bucket(VkImage image) { return (unsigned)(((uintptr_t)image >> 4) & 255u); }
static int nvmtl_storage_view_add(VkImage image, VkImageUsageFlags usage) {
    nvmtl_storage_view_entry *e = malloc(sizeof *e); if (!e) return -1;
    e->image = image; e->usage = usage; unsigned b = nvmtl_storage_view_bucket(image);
    pthread_mutex_lock(&g_storage_view_lock); e->next = g_storage_views[b]; g_storage_views[b] = e; pthread_mutex_unlock(&g_storage_view_lock); return 0;
}
static int nvmtl_storage_view_get(VkImage image, VkImageUsageFlags *usage) {
    int found = 0; unsigned b = nvmtl_storage_view_bucket(image); pthread_mutex_lock(&g_storage_view_lock);
    for (nvmtl_storage_view_entry *e = g_storage_views[b]; e; e = e->next) if (e->image == image) { *usage = e->usage; found = 1; break; }
    pthread_mutex_unlock(&g_storage_view_lock); return found;
}
static void nvmtl_storage_view_del(VkImage image) {
    unsigned b = nvmtl_storage_view_bucket(image); pthread_mutex_lock(&g_storage_view_lock);
    nvmtl_storage_view_entry **p = &g_storage_views[b]; while (*p && (*p)->image != image) p = &(*p)->next;
    nvmtl_storage_view_entry *e = *p; if (e) *p = e->next; pthread_mutex_unlock(&g_storage_view_lock); free(e);
}
int nvmtl_vk_format_is_storage(uint32_t vkfmt);
static PFN_vkCreateImageView g_storage_raw_create_view;
static PFN_vkDestroyImage g_storage_raw_destroy_image;
static VkResult VKAPI_PTR nvmtl_storage_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *alloc, VkImageView *view) {
    VkImageUsageFlags usage;
    if (info && nvmtl_storage_view_get(info->image, &usage) && !nvmtl_vk_format_is_storage((uint32_t)info->format)) {
        const VkBaseInStructure *head = info->pNext;
        const void *next = head && head->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO ? head->pNext : info->pNext;
        VkImageViewUsageCreateInfo vu = { VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, next, usage & ~VK_IMAGE_USAGE_STORAGE_BIT };
        VkImageViewCreateInfo copy = *info; copy.pNext = &vu;
        return g_storage_raw_create_view(dev, &copy, alloc, view);
    }
    return g_storage_raw_create_view(dev, info, alloc, view);
}
static void VKAPI_PTR nvmtl_storage_DestroyImage(VkDevice dev, VkImage image, const VkAllocationCallbacks *alloc) {
    nvmtl_storage_view_del(image); g_storage_raw_destroy_image(dev, image, alloc);
}
static uint32_t nvmtl_storage_view_twin(uint32_t f) {
    switch (f) { case 43: return 37; case 50: return 44; case 57: return 51; default: return 0; }
}
static int nvmtl_storage_view_needed(uint32_t format, int requested, int native_storage, int a8, int compressed) {
    uint32_t twin = nvmtl_storage_view_twin(format);
    return requested && !native_storage && !a8 && !compressed && twin && nvmtl_vk_format_is_storage(twin);
}

/* Every compute pipeline creation goes through here, so the no-bounds-check choice cannot miss a site. */
static VkResult nvmtl_create_compute_pipeline(VkDevice dev, VkPipelineCache cache, const VkComputePipelineCreateInfo *info,
                                              const VkAllocationCallbacks *allocator, VkPipeline *out, int require_bounds)
{
    VkComputePipelineCreateInfo ci = *info;
    VkPipelineRobustnessCreateInfoEXT rob = { VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT, ci.pNext,
        VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT, VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT,
        VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DEVICE_DEFAULT_EXT, VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DEVICE_DEFAULT_EXT };
    if (g_compute_unchecked && !require_bounds) ci.pNext = &rob;
    return pvkCreateComputePipelines(dev, cache, 1, &ci, allocator, out);
}
#undef DECL
#define LOAD_I(f) do { p##f = (PFN_##f)pvkGetInstanceProcAddr(g_inst, #f); if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);
#define LOAD_D(f) do { p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);   if (!p##f) { nvlog("vk: missing %s", #f); return -1; } } while (0);

_Static_assert(sizeof(VkBuffer) == sizeof(void *) && _Alignof(VkBuffer) == _Alignof(void *), "VkBuffer bridge ABI");
static VkResult nvmtl_opaque_CreateBuffer(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateBuffer(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
// Every VkDeviceMemory this process allocates is recorded with its base GPU address (nvmtl_mem.h): NVK maps a memory
// once, so a 16-byte buffer bound at offset 0 answers the base, and an image bound at offset O lives at base + O.
// Allocation, free and image bind go through these recorders only with NVMTL_LOSS_RECORDS enabled.
// Their ever-growing allocation/image/view history and the extra base-address probe are diagnostic data,
// not residency or GPU lifetime state; ordinary release processes must not retain them.
static nvmtl_mm_state g_mm; static nvmtl_mb_state g_mb; static pthread_mutex_t g_mm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t nvmtl_mem_base_va(VkDeviceMemory mem, VkDeviceSize size)
{
    if (size < 16 || !pvkCreateBuffer || !pvkBindBufferMemory || !pvkGetBufferDeviceAddress || !pvkDestroyBuffer) return 0;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE; uint64_t a = 0;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS) return 0;
    if (pvkBindBufferMemory(g_dev, b, mem, 0) == VK_SUCCESS) { VkBufferDeviceAddressInfo i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, b }; a = pvkGetBufferDeviceAddress(g_dev, &i); }
    pvkDestroyBuffer(g_dev, b, NULL);
    return a;
}
static VkResult nvmtl_mem_alloc_rec(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, VkDeviceMemory *out, const char *kind)
{
    const VkResult r = (pvkAllocateMemory)(dev, info, allocator, out);
    if (r == VK_SUCCESS && *out && nvmtl_fx_records_on()) {
        const VkBaseInStructure *first = info->pNext;
        const bool dedicated_image = first && first->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO &&
            ((const VkMemoryDedicatedAllocateInfo *)first)->image != VK_NULL_HANDLE;
        const uint64_t base = dedicated_image ? 0 : nvmtl_mem_base_va(*out, info->allocationSize);
        pthread_mutex_lock(&g_mm_lock); nvmtl_mm_add(&g_mm, (const void *)*out, base, info->allocationSize, info->memoryTypeIndex, kind, g_cmd_submitted); pthread_mutex_unlock(&g_mm_lock);
    }
    return r;
}
static void nvmtl_mem_free_rec(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *allocator)
{
    if (mem && nvmtl_fx_records_on()) { pthread_mutex_lock(&g_mm_lock); nvmtl_mm_died(&g_mm, (const void *)mem, g_cmd_submitted); pthread_mutex_unlock(&g_mm_lock); }
    (pvkFreeMemory)(dev, mem, allocator);
}
static VkResult nvmtl_mem_bind_image_rec(VkDevice dev, VkImage img, VkDeviceMemory mem, VkDeviceSize off)
{
    const VkResult r = (pvkBindImageMemory)(dev, img, mem, off);
    if (r == VK_SUCCESS && nvmtl_fx_records_on()) { pthread_mutex_lock(&g_mm_lock); nvmtl_mb_note(&g_mb, (const void *)img, (const void *)mem, off); pthread_mutex_unlock(&g_mm_lock); }
    return r;
}
#define pvkAllocateMemory(d, i, a, o) nvmtl_mem_alloc_rec((d), (i), (a), (o), __func__)
#define pvkFreeMemory(d, m, a) nvmtl_mem_free_rec((d), (m), (a))
#define pvkBindImageMemory(d, img, m, o) nvmtl_mem_bind_image_rec((d), (img), (m), (o))
_Static_assert(sizeof(VkDeviceMemory) == sizeof(void *) && _Alignof(VkDeviceMemory) == _Alignof(void *), "VkDeviceMemory bridge ABI");
static VkResult nvmtl_opaque_AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkDeviceMemory handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateMemory(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImage) == sizeof(void *) && _Alignof(VkImage) == _Alignof(void *), "VkImage bridge ABI");
static VkImageCreateFlags nvmtl_sample_depth_flags(const VkImageCreateInfo *info)
{
    if (!g_sample_locations || info->samples <= VK_SAMPLE_COUNT_1_BIT || info->tiling != VK_IMAGE_TILING_OPTIMAL ||
        !(info->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return info->flags;
    switch (info->format) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return info->flags | VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT;
    default: return info->flags;
    }
}
static int nvmtl_fbfetch_on(void);
static VkResult nvmtl_typed_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, VkImage *out)
{
    if (!info || !out) return VK_ERROR_UNKNOWN;
    VkImageCreateInfo adjusted = *info;
    adjusted.flags = nvmtl_sample_depth_flags(info);
    // a colour attachment is also an input attachment for [[color(n)]] framebuffer fetch (nvmtl_fbfetch_on)
    if ((adjusted.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on()) adjusted.usage |= VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImage(dev, &adjusted, allocator, &handle);
    if (result != VK_SUCCESS) return result;
    if (g_sample_locations &&
        (adjusted.flags & VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT)) {
        uint32_t flags = 0;
        result = pnvk_sample_depth_image ? pnvk_sample_depth_image(dev, handle, &flags) : VK_ERROR_FEATURE_NOT_PRESENT;
        if (result != VK_SUCCESS || (flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) {
            pvkDestroyImage(dev, handle, allocator);
            return result != VK_SUCCESS ? result : VK_ERROR_FEATURE_NOT_PRESENT;
        }
    }
    *out = handle;
    return VK_SUCCESS;
}
static VkResult nvmtl_opaque_CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImage handle = VK_NULL_HANDLE;
    VkResult result = nvmtl_typed_CreateImage(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkImageView) == sizeof(void *) && _Alignof(VkImageView) == _Alignof(void *), "VkImageView bridge ABI");
static VkResult nvmtl_opaque_CreateImageView(VkDevice dev, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkImageView handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateImageView(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkPipelineLayout) == sizeof(void *) && _Alignof(VkPipelineLayout) == _Alignof(void *), "VkPipelineLayout bridge ABI");
static VkResult nvmtl_opaque_CreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkPipelineLayout handle = VK_NULL_HANDLE;
    VkResult result = pvkCreatePipelineLayout(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
_Static_assert(sizeof(VkCommandPool) == sizeof(void *) && _Alignof(VkCommandPool) == _Alignof(void *), "VkCommandPool bridge ABI");
static VkResult nvmtl_opaque_CreateCommandPool(VkDevice dev, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    VkCommandPool handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateCommandPool(dev, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}
static VkResult nvmtl_opaque_CreateGraphicsPipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo pinfo;
    if (g_pstat) { pinfo = *info; pinfo.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; info = &pinfo; }
    VkResult result = pvkCreateGraphicsPipelines(dev, cache, count, info, allocator, &handle);
    if (result == VK_SUCCESS) *out = handle;
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
int nvmtl_vk_pipeline_stats(void *pipe, char *out, size_t n)
{
    if (!n) return -1; out[0] = 0;
    if (!g_pstat || !pipe || !p_pstat_props || !p_pstat_stats) return -1;
    VkPipelineInfoKHR pi = { VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, (VkPipeline)pipe };
    uint32_t ne = 0; if (p_pstat_props(g_dev, &pi, &ne, NULL) != VK_SUCCESS || !ne) return -1;
    VkPipelineExecutablePropertiesKHR ep[4]; if (ne > 4) ne = 4;
    for (uint32_t i = 0; i < ne; i++) ep[i] = (VkPipelineExecutablePropertiesKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
    if (p_pstat_props(g_dev, &pi, &ne, ep) < 0) return -1;
    static const char *lname[] = { "Instruction count", "Static cycle count", "Max warps/SM", "Number of GPRs", "Spills to memory",
                                   "Fills from memory", "Spills to reg", "Fills from reg", "Code size", "SLM size" };
    static const char *sname[] = { "instr", "cyc", "warps", "gpr", "spillM", "fillM", "spillR", "fillR", "code", "slm" };
    size_t w = 0;
    for (uint32_t e = 0; e < ne && w + 1 < n; e++) {
        int k = snprintf(out + w, n - w, "%s%s:", e ? " | " : "", ep[e].name); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        VkPipelineExecutableInfoKHR ei = { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, (VkPipeline)pipe, e };
        VkPipelineExecutableStatisticKHR st[16]; uint32_t ns = 16;
        for (uint32_t i = 0; i < ns; i++) st[i] = (VkPipelineExecutableStatisticKHR){ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
        if (p_pstat_stats(g_dev, &ei, &ns, st) < 0) continue;
        for (uint32_t i = 0; i < ns && w + 1 < n; i++) {
            const char *nm = st[i].name; for (unsigned j = 0; j < sizeof lname / sizeof *lname; j++) if (!strcmp(nm, lname[j])) { nm = sname[j]; break; }
            unsigned long long v = st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR ? (unsigned long long)st[i].value.i64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? (unsigned long long)st[i].value.f64
                                 : st[i].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR ? (unsigned long long)st[i].value.b32 : st[i].value.u64;
            k = snprintf(out + w, n - w, " %s %llu", nm, v); if (k > 0) w += (size_t)k < n - w ? (size_t)k : n - w - 1;
        }
    }
    return 0;
}
static VkResult nvmtl_opaque_CreateComputePipelines(VkDevice dev, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *info, const VkAllocationCallbacks *allocator, void **out, int require_bounds)
{
    if (count != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline handle = VK_NULL_HANDLE;
    VkResult result = nvmtl_create_compute_pipeline(dev, cache, info, allocator, &handle, require_bounds);
    if (result == VK_SUCCESS) *out = handle;
    else if (handle) pvkDestroyPipeline(dev, handle, allocator);
    return result;
}
_Static_assert(sizeof(VkPipeline) == sizeof(void *) && _Alignof(VkPipeline) == _Alignof(void *), "VkPipeline bridge ABI");
_Static_assert(sizeof(VkCommandBuffer) == sizeof(void *) && _Alignof(VkCommandBuffer) == _Alignof(void *), "VkCommandBuffer bridge ABI");
static VkResult nvmtl_opaque_AllocateCommandBuffers(VkDevice dev, const VkCommandBufferAllocateInfo *info, void **out)
{
    if (info->commandBufferCount != 1) return VK_ERROR_INITIALIZATION_FAILED;
    VkCommandBuffer handle = VK_NULL_HANDLE;
    VkResult result = pvkAllocateCommandBuffers(dev, info, &handle);
    if (result == VK_SUCCESS) *out = handle;
    return result;
}

#define VKCK(x, what) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { nvlog("vk: %s -> %d", what, r_); return -1; } } while (0)
#include <fcntl.h>
typedef struct { uint32_t version, surfaceID, plane, pad; uint64_t size_B; } nvmtl_vram_rec;
static void (*pnvk_stage_import)(const nvmtl_vram_rec *);
static uint32_t (*pnvk_surface_dirty)(VkDevice, uint32_t, uint32_t);
static int (*pnvk_sparse)(void);

// Game Mode, live: NVK's nvmtl_nvk_tsg_reprioritise_v1(level, timeslice_us) re-applies the interleave level and timeslice on
// this process's existing channel groups (level -1 restores what they had). The decision is nvmtl_live_decide; this keeps
// the caller's memory ("applied") and re-runs it each time com.nullmoth.gamemode.active changes. Off unless a switch is on.
static int (*pnvk_reprio)(int, unsigned long);
static struct {
    pthread_mutex_t mu; int applied; int started; int pinned; int is_game;
    const char *raise_sw, *lower_sw; int token;
} g_live = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0 };
static struct { const char *raise_sw, *lower_sw; int is_game, pinned; } g_live_pre;   // taken BEFORE the creation-time knobs are set
static void nvmtl_live_evaluate(int active)
{
    extern const char *nvmtl_process_exe_path(void);
    if (!pnvk_reprio) return;
    pthread_mutex_lock(&g_live.mu);
    struct nvmtl_live_action a = nvmtl_live_decide(g_live.raise_sw, g_live.lower_sw, g_live.is_game, active, nvmtl_process_exe_path(),
                                                   g_live.pinned, g_live.applied, getenv("NVMTL_GAME_TIMESLICE_US"),
                                                   getenv("NVMTL_GAME_BACKGROUND_TIMESLICE_US"));
    if (a.kind != NVMTL_LIVE_NONE) {
        int n = pnvk_reprio(a.level, a.timeslice_us);
        nvlog("vk: Game Mode live: %s -> %d channel group(s) %s", a.kind == NVMTL_LIVE_SET ? (a.level == 2 ? "raise to HIGH" : "lower to LOW") : "restore", n,
              n < 0 ? "REFUSED" : "changed");
        if (n >= 0) g_live.applied = a.kind == NVMTL_LIVE_SET;
    }
    pthread_mutex_unlock(&g_live.mu);
}
static void nvmtl_live_start(const char *raise_sw, const char *lower_sw, int is_game, int pinned)
{
    extern int nvmtl_game_active(void);
    if (g_live.started || !pnvk_reprio || (!raise_sw && !lower_sw) || pinned) return;
    g_live.started = 1; g_live.raise_sw = raise_sw; g_live.lower_sw = lower_sw; g_live.is_game = is_game; g_live.pinned = pinned;
    nvmtl_live_evaluate(nvmtl_game_active());       // a game already active when this client starts: the creation-time knobs cover
                                                    // new groups, this covers the case where the state is read after they were made
    notify_register_dispatch("com.nullmoth.gamemode.active", &g_live.token, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(int t) {
        uint64_t st = 0;
        if (notify_get_state(t, &st) == NOTIFY_STATUS_OK) nvmtl_live_evaluate(st == 1);
    });
}
static int g_qsparse, g_sparse;
static int g_extfd;

int nvmtl_vk_format_block(uint32_t f, uint32_t *bw, uint32_t *bh, uint32_t *block_bytes)
{
    if (f >= 131 && f <= 146) { *bw = *bh = 4; *block_bytes = (f <= 134 || f == 139 || f == 140) ? 8 : 16; return 1; }
    *bw = *bh = 1; *block_bytes = 0; return 0;
}
static inline uint32_t nvmtl_blocks(uint32_t v, uint32_t b) { return b > 1 ? (v + b - 1) / b : v; }

static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what);
static int nvmtl_spirv_ok(const void *p, size_t n, const char *what)
{
    if (!p || n < 20 || (n & 3u)) {
        nvlog("vk: %s is not SPIR-V (%zu bytes) — refusing to build a pipeline from it", what, n);
        return 0;
    }
    uint32_t magic = ((const uint32_t *)p)[0];
    if (magic != 0x07230203u) {
        nvlog("vk: %s is not SPIR-V (first word 0x%08x, %zu bytes) — refusing to build a pipeline from it",
              what, magic, n);
        return 0;
    }
    if (!(g_atomic64_buffer && g_atomic64_shared)) {
        const uint32_t *w = p;
        size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2 && w[i + 1] == 12) {
                nvlog("vk: %s requires integer atomic64 features unavailable on this device", what);
                return 0;
            }
            i += count;
        }
    }
    {
        const uint32_t *w = p; size_t words = n / sizeof *w;
        for (size_t i = 5; i < words; ) {
            uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
            if (!count || count > words - i) return 0;
            if (op == 17 && count == 2) {
                uint32_t cap = w[i + 1];
                int supported = cap == 9 ? g_float16 : cap == 4433 ? g_storage16 : cap == 4434 ? g_uniform_storage16 :
                                cap == 5345 ? g_vulkan_memory_model : cap == 5346 ? g_vulkan_memory_device_scope :
                                cap == 6022 ? g_coop_matrix : 1;
                if (!supported) { nvlog("vk: %s requires unavailable enabled capability %u", what, cap); return 0; }
            }
            i += count;
        }
    }
    return nvmtl_spirv_bands_ok(p, n, what);
}

#define NVMTL_VKMSG_SITES    128
#define NVMTL_VKMSG_VERBATIM 8
#define NVMTL_VKMSG_EVERY    4096
static struct { uint64_t key, n; } g_vkmsg_sites[NVMTL_VKMSG_SITES];
static uint64_t g_vkmsg_over;
static int g_vkmsg_want;
static VkDebugUtilsMessengerEXT g_vkmsg;
static pthread_mutex_t g_vkmsg_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t nvmtl_vkmsg_key(const char *id, const char *m)
{
    uint64_t h = 1469598103934665603ull; int dig = 0;
    for (const char *s = id; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    h ^= 0xff; h *= 1099511628211ull;
    for (const char *s = m; *s; s++) {
        int d = *s >= '0' && *s <= '9'; if (d && dig) continue; dig = d;
        h ^= d ? (unsigned char)'#' : (unsigned char)*s; h *= 1099511628211ull;
    }
    return h ? h : 1;
}
static int nvmtl_vkmsg_budget(uint64_t key, uint64_t *rep, int *full)
{
    *rep = 0; *full = 0; uint64_t n; int i = 0;
    pthread_mutex_lock(&g_vkmsg_lock);
    for (; i < NVMTL_VKMSG_SITES; i++) {
        if (g_vkmsg_sites[i].key == key) break;
        if (!g_vkmsg_sites[i].key) { g_vkmsg_sites[i].key = key; break; }
    }
    if (i < NVMTL_VKMSG_SITES) n = ++g_vkmsg_sites[i].n; else { n = ++g_vkmsg_over; *full = 1; }
    pthread_mutex_unlock(&g_vkmsg_lock);
    if (n <= NVMTL_VKMSG_VERBATIM) return 1;
    if (n % NVMTL_VKMSG_EVERY == 0) { *rep = n; return 1; }
    return 0;
}
static VkBool32 VKAPI_PTR nvmtl_vkmsg_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                         const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    (void)type; (void)user;
    const char *id = d && d->pMessageIdName ? d->pMessageIdName : "?", *m = d && d->pMessage ? d->pMessage : "(no message)";
    uint64_t rep; int full;
    if (!nvmtl_vkmsg_budget(nvmtl_vkmsg_key(id, m), &rep, &full)) return VK_FALSE;
    const char *b = strrchr(id, '/'); b = b ? b + 1 : id;
    char t[600]; snprintf(t, sizeof t, "nvk-reason: %s %s: %s", (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ? "E" : "W", b, m);
    for (char *c = t; *c; c++) if ((unsigned char)*c < 0x20) *c = ' ';
    if (rep) nvmtl_logf("pid %d NVMTL: %s   [logged %llu times now%s]\n", getpid(), t, (unsigned long long)rep, full ? ", table full" : "");
    else     nvmtl_logf("pid %d NVMTL: %s%s\n", getpid(), t, full ? "   [table full]" : "");
    return VK_FALSE;
}
static int nvmtl_vkmsg_off_by_env(void) { const char *e = getenv("NVMTL_NVK_MESSAGES"); return e && !strcmp(e, "0"); }
static int nvmtl_vkmsg_listed(void)
{
    if (nvmtl_vkmsg_off_by_env()) return 0;
    PFN_vkEnumerateInstanceExtensionProperties en =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0; if (!en || en(NULL, &n, NULL) != VK_SUCCESS || !n) return 0;
    VkExtensionProperties *p = calloc(n, sizeof *p); if (!p) return 0;
    int hit = 0; VkResult r = en(NULL, &n, p);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE)
        for (uint32_t i = 0; i < n; i++) if (!strcmp(p[i].extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) hit = 1;
    free(p); return hit;
}

static int nvmtl_sample_loader_diagnostic(void)
{
    if (pnvk_sample_depth_contract || pnvk_sample_depth_image) return 0;
    const char *layers = getenv("VK_INSTANCE_LAYERS");
    if (!layers || strcmp(layers, "VK_LAYER_KHRONOS_validation") ||
        getenv("VK_LOADER_LAYERS_ENABLE") || getenv("VK_LOADER_LAYERS_ALLOW") ||
        getenv("VK_LOADER_LAYERS_DISABLE")) return 0;
    PFN_vkEnumerateInstanceLayerProperties enlayer =
        (PFN_vkEnumerateInstanceLayerProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceLayerProperties");
    PFN_vkEnumerateInstanceExtensionProperties enext =
        (PFN_vkEnumerateInstanceExtensionProperties)pvkGetInstanceProcAddr(NULL, "vkEnumerateInstanceExtensionProperties");
    uint32_t n = 0;
    if (!enlayer || !enext || enlayer(&n, NULL) != VK_SUCCESS || n != 1) return 0;
    VkLayerProperties layer;
    if (enlayer(&n, &layer) != VK_SUCCESS || n != 1 ||
        strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation")) return 0;
    n = 0;
    if (enext(layer.layerName, &n, NULL) != VK_SUCCESS || !n || n > 128) return 0;
    VkExtensionProperties *ext = calloc(n, sizeof *ext);
    if (!ext) return 0;
    int settings = 0, validation = 0;
    VkResult r = enext(layer.layerName, &n, ext);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; ++i) {
        settings |= !strcmp(ext[i].extensionName, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
        validation |= !strcmp(ext[i].extensionName, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
    }
    free(ext); return settings && validation;
}
static VkResult nvmtl_vkmsg_create_instance(VkInstanceCreateInfo *ici)
{
    VkInstanceCreateInfo original = *ici;
    const char *ext[16]; uint32_t count = original.enabledExtensionCount;
    if (count > 13) return pvkCreateInstance(ici, NULL, &g_inst);
    for (uint32_t i = 0; i < count; ++i) ext[i] = original.ppEnabledExtensionNames[i];
    g_vkmsg_want = nvmtl_vkmsg_listed();
    const uint32_t diagnostic_count = count;
    if (g_vkmsg_want) ext[count++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    g_sample_loader_unwrapped = !original.enabledLayerCount && nvmtl_sample_loader_diagnostic();
    VkBool32 wrap = VK_FALSE;
    VkLayerSettingEXT setting = { "VK_LAYER_KHRONOS_validation", "unique_handles",
        VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &wrap };
    VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validation = { VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        original.pNext, 1, &sync, 0, NULL };
    VkLayerSettingsCreateInfoEXT settings = { VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT,
        &validation, 1, &setting };
    const char *layer = "VK_LAYER_KHRONOS_validation";
    if (g_sample_loader_unwrapped) {
        ext[count++] = VK_EXT_LAYER_SETTINGS_EXTENSION_NAME;
        ext[count++] = VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME;
        ici->pNext = &settings; ici->enabledLayerCount = 1; ici->ppEnabledLayerNames = &layer;
    }
    ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
    VkResult r = pvkCreateInstance(ici, NULL, &g_inst);
    if (r != VK_SUCCESS && g_vkmsg_want) {

        for (uint32_t i = diagnostic_count; i + 1 < count; ++i) ext[i] = ext[i + 1];
        --count; g_vkmsg_want = 0;
        ici->enabledExtensionCount = count; ici->ppEnabledExtensionNames = count ? ext : NULL;
        r = pvkCreateInstance(ici, NULL, &g_inst);
    }
    if (r != VK_SUCCESS) g_sample_loader_unwrapped = 0;
    *ici = original;
    return r;
}
static void nvmtl_vkmsg_arm(void)
{
    if (!g_vkmsg_want) {
        nvlog("vk: NVK messages OFF: %s", nvmtl_vkmsg_off_by_env() ? "NVMTL_NVK_MESSAGES=0" : "the instance has no VK_EXT_debug_utils");
        return;
    }
    PFN_vkCreateDebugUtilsMessengerEXT c = (PFN_vkCreateDebugUtilsMessengerEXT)pvkGetInstanceProcAddr(g_inst, "vkCreateDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerCreateInfoEXT mi = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, NULL, 0,
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        nvmtl_vkmsg_cb, NULL };
    VkResult r = c ? c(g_inst, &mi, NULL, &g_vkmsg) : VK_ERROR_EXTENSION_NOT_PRESENT;
    if (r != VK_SUCCESS) { g_vkmsg = VK_NULL_HANDLE; nvlog("vk: NVK messages OFF: vkCreateDebugUtilsMessengerEXT %s %d", c ? "returned" : "is missing,", r); return; }
    nvlog("vk: NVK messages ON: its own warnings and errors land here as \"nvk-reason:\"");
    const char *e = getenv("NVMTL_NVK_MESSAGES");
    if (e && !strcmp(e, "probe")) {
        PFN_vkSubmitDebugUtilsMessageEXT s = (PFN_vkSubmitDebugUtilsMessageEXT)pvkGetInstanceProcAddr(g_inst, "vkSubmitDebugUtilsMessageEXT");
        VkDebugUtilsMessengerCallbackDataEXT cd = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, NULL, 0,
            "apps-vkmsg/probe:1", 0, "probe delivered by the ICD", 0, NULL, 0, NULL, 0, NULL };
        if (s) s(g_inst, VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, &cd);
        else nvlog("vk: NVK messages probe: vkSubmitDebugUtilsMessageEXT is missing");
    }
}

// DLSS needs two NVX extensions on the device. They are requested only when the user installed the DLSS files (and
// NVMTL_DLSS is not 0), and only if the device offers both. Returns 1 when both were appended to exts.
// VK_KHR_push_descriptor rides along when offered: the DLSS runtime's own compute passes bind their resources with
// vkCmdPushDescriptorSetKHR, and without it they ran with nothing bound - Cyberpunk's first evaluation faulted the GPU
// channel, while the standalone check (which enabled it) passed.
static int nvmtl_dlss_device_exts(const char **exts, uint32_t *next)
{
    if (!nvmtl_dlss_wanted()) return 0;
    static const char *const want[2] = { NVMTL_DLSS_EXT_BINARY_IMPORT, NVMTL_DLSS_EXT_IMAGE_HANDLE };
    uint32_t na = 0; int got[2] = {0, 0};
    if (!pvkEnumerateDeviceExtensionProperties || pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, NULL) != VK_SUCCESS || !na) return 0;
    VkExtensionProperties *props = calloc(na, sizeof *props);
    if (props && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, props) == VK_SUCCESS)
        for (uint32_t i = 0; i < na; i++) for (int w = 0; w < 2; w++) if (!strcmp(props[i].extensionName, want[w])) got[w] = 1;
    free(props);
    if (!got[0] || !got[1]) { nvlog("dlss: the device lacks %s%s%s - DLSS stays off", got[0] ? "" : want[0], (!got[0] && !got[1]) ? " and " : "", got[1] ? "" : want[1]); return 0; }
    exts[(*next)++] = want[0]; exts[(*next)++] = want[1];
    int have_push = 0;
    for (uint32_t i = 0; i < *next; i++) if (!strcmp(exts[i], "VK_KHR_push_descriptor")) have_push = 1;
    if (!have_push) {
        props = calloc(na, sizeof *props);
        if (props && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, props) == VK_SUCCESS)
            for (uint32_t i = 0; i < na && !have_push; i++) if (!strcmp(props[i].extensionName, "VK_KHR_push_descriptor")) have_push = 2;
        free(props);
        if (have_push == 2) exts[(*next)++] = "VK_KHR_push_descriptor";
        else nvlog("dlss: the device lacks VK_KHR_push_descriptor - the runtime's own compute passes cannot bind");
    }
    return 1;
}
// The NGX core uses a range of core 1.1/1.2 features it does not name up front, so with DLSS on every feature the
// device supports in those two groups is enabled (they are plain booleans after the header). Nothing else in the
// plugin changes behaviour because a feature is on; NVMTL_DLSS=0 leaves the feature set exactly as before.
static void nvmtl_dlss_or_features(void *dst, const void *supported, size_t size)
{
    VkBool32 *d = (VkBool32 *)((char *)dst + 16); const VkBool32 *s = (const VkBool32 *)((const char *)supported + 16);
    for (size_t i = 0; i < (size - 16) / sizeof(VkBool32); i++) d[i] |= s[i];
}
static void nvmtl_dlss_device_features(VkPhysicalDeviceVulkan11Features *v11, VkPhysicalDeviceVulkan12Features *v12)
{
    PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
    if (!gpf) { nvlog("dlss: vkGetPhysicalDeviceFeatures2 missing - core features left as they are"); return; }
    VkPhysicalDeviceVulkan12Features q12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan11Features q11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &q12 };
    VkPhysicalDeviceFeatures2 q2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q11 };
    gpf(g_pdev, &q2);
    nvmtl_dlss_or_features(v11, &q11, sizeof q11); nvmtl_dlss_or_features(v12, &q12, sizeof q12);
    nvlog("dlss: core 1.1/1.2 device features widened to what the device supports");
}

static bool g_exported_cache_dir;
static int nvmtl_vk_initialize(void)
{
    if (g_state) return g_state == 1 ? 0 : -1;
    g_state = -1;
    if (!getenv("NVRM_FLUSH_TIMEOUT_MS")) {
        char budget[32]; snprintf(budget, sizeof budget, "%ld", nvmtl_gpu_wait_budget_ms());
        setenv("NVRM_FLUSH_TIMEOUT_MS", budget, 1);
        nvlog("vk: GPU wait budget %s ms for %s (WindowServer keeps 5000 - a frozen desktop is worse than a dropped frame)", budget, getprogname());
    }
    // A cache dir set by another process's plugin is inherited: loginwindow runs as root before login, has no writable
    // HOME and so gets root's user cache dir below, and every app it opens at login started with that path and could
    // not write it ("Failed to create ... for shader cache (Permission denied) --- disabling": NAK recompiled every
    // start). One this process cannot use is dropped, and the rules below choose again.
    { const char *mc = getenv("MESA_SHADER_CACHE_DIR");
      if (mc && *mc && access(mc, W_OK) != 0 && mkdir(mc, 0700) != 0) {
          nvlog("vk: %s inherited MESA_SHADER_CACHE_DIR=%s, which it cannot write - choosing its own", getprogname(), mc);
          unsetenv("MESA_SHADER_CACHE_DIR"); } }
    if (!getenv("MESA_SHADER_CACHE_DIR") && !getenv("XDG_CACHE_HOME") && !getenv("NVMTL_NO_MESA_CACHE_DIR")) {
        const char *home = getenv("HOME");
        if (!home || access(home, W_OK) != 0) {
            char ucd[PATH_MAX], dir[PATH_MAX];
            const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, ucd, sizeof ucd);
            if (n > 0 && n <= sizeof ucd && snprintf(dir, sizeof dir, "%snvmtl-mesa", ucd) < (int)sizeof dir) {
                mkdir(dir, 0700);
                if (access(dir, W_OK) == 0) { setenv("MESA_SHADER_CACHE_DIR", dir, 1); g_exported_cache_dir = true;
                    nvlog("vk: %s has no writable HOME (%s) - Mesa shader disk cache at %s", getprogname(), home ?: "unset", dir); }
                else nvlog("vk: %s: no writable Mesa cache dir (%s) - NAK recompiles every start", getprogname(), dir);
            }
        }
    }
    /* GCN 3/4 (Tonga, Fiji, Polaris) have a 16-bit ALU, but RADV reports shaderFloat16 there only with this option (one of
       its own driconf defaults). Without it every half-precision module is refused on those cards by nvmtl_spirv_ok,
       though RADV compiles them. GCN 1/2 have no 16-bit ALU and keep shaderFloat16 off: their half modules stay refused,
       which is what keeps ACO from compiling half arithmetic it cannot lower there. A value the user set wins. */
    if (nvmtl_vk_vendor() == 0x1002) setenv("radv_enable_float16_gfx8", "true", 0);
    g_lib = dlopen(NVMTL_ICD_LIB, RTLD_NOW | RTLD_LOCAL);
    if (g_lib) {
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr)
            pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vk_icdGetInstanceProcAddr");
        if (pvkGetInstanceProcAddr) {
            char vid[1200];
            nvlog("vk: driver opened directly: %s (image %s)", NVMTL_ICD_LIB, nvmtl_image_ident((const void *)pvkGetInstanceProcAddr, vid, sizeof vid));
            { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_sysconf", (void *)nvmtl_sysconf);
              if (rb <= 0) nvlog("vk: memory-size fallback missing: _sysconf not rebound in %s (%d) -- sandboxed apps may have no device", NVMTL_ICD_LIB, rb); }
            if (nvmtl_vk_vendor() == 0x10de) { int rb = nvmtl_rebind_import((const void *)pvkGetInstanceProcAddr, "_open", (void *)nvmtl_icd_open);
              if (rb <= 0) nvlog("vk: owned handle fallback missing: _open not rebound in %s (%d)", NVMTL_ICD_LIB, rb); }
            pnvk_stage_import = (void (*)(const nvmtl_vram_rec *))dlsym(g_lib, "nvmtl_nvk_stage_import");
            pnvk_surface_dirty = (uint32_t (*)(VkDevice, uint32_t, uint32_t))dlsym(g_lib, "nvmtl_nvk_surface_dirty");
            pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_contract_v1");
            pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))dlsym(g_lib, "nvmtl_nvk_sample_depth_image_v1");
            pnvk_sparse = (int (*)(void))dlsym(g_lib, "nvmtl_nvk_sparse_bind_v1");
            pnvk_reprio = (int (*)(int, unsigned long))dlsym(g_lib, "nvmtl_nvk_tsg_reprioritise_v1");
        }
        else { nvlog("vk: %s has no vkGetInstanceProcAddr", NVMTL_ICD_LIB); dlclose(g_lib); g_lib = NULL; }
    } else {
        nvlog("vk: dlopen(%s): %s", NVMTL_ICD_LIB, dlerror());
    }
    if (!pvkGetInstanceProcAddr) {
        if (!getenv("VK_ICD_FILENAMES")) setenv("VK_ICD_FILENAMES", NVMTL_ICD, 1);
        g_lib = dlopen(NVMTL_LOADER, RTLD_NOW | RTLD_LOCAL);
        if (!g_lib) { nvlog("vk: dlopen(%s): %s", NVMTL_LOADER, dlerror()); return -1; }
        pvkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(g_lib, "vkGetInstanceProcAddr");
        if (!pvkGetInstanceProcAddr) { nvlog("vk: no vkGetInstanceProcAddr"); return -1; }
        nvlog("vk: fell back to the loader at %s", NVMTL_LOADER);
    }
    pvkCreateInstance = (PFN_vkCreateInstance)pvkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!pvkCreateInstance) { nvlog("vk: no vkCreateInstance"); return -1; }

    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "NVMTLDriver", 1, "NVMTL", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &ai, 0, NULL, 0, NULL };
    VKCK(nvmtl_vkmsg_create_instance(&ici), "vkCreateInstance");
    nvmtl_vkmsg_arm();
    INSTANCE_FNS(LOAD_I)

    uint32_t n = 0; VkResult er = pvkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (er != VK_SUCCESS || !n) {
        nvlog("vk: zero physical devices through this ICD — vkEnumeratePhysicalDevices -> VkResult %d, count %u, in %s (uid %u euid %u): %s",
              (int)er, n, getprogname(), (unsigned)getuid(), (unsigned)geteuid(),
              er != VK_SUCCESS ? "the ENUMERATION failed, so NVK could not reach the device (not an absent GPU)"
                               : "the enumeration SUCCEEDED and found no device through this ICD");
        return -1; }
    nvlog("vk: pdev %u physical device(s) through this ICD (VkResult %d)", n, (int)er);
    VkPhysicalDevice pds[8]; if (n > 8) n = 8; pvkEnumeratePhysicalDevices(g_inst, &n, pds); g_pdev = pds[0];
    VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(g_pdev, &pp);
    const char *color_compression = getenv("NVMTL_COLOR_COMPRESSION");
    const char *me_proc = getprogname();
    const char *ws_compression = getenv("NVMTL_WS_COLOR_COMPRESSION");
    const bool allow_ws_compr = !(me_proc && !strcmp(me_proc, "WindowServer")) ||
                                (ws_compression && !strcmp(ws_compression, "1"));
    const bool compr_on = pp.vendorID == 0x10de && allow_ws_compr &&
                          color_compression && !strcmp(color_compression, "1");
    const char *depth_compression = getenv("NVMTL_DEPTH_COMPRESSION");
    const char *msaa_compression = getenv("NVMTL_MSAA_COMPRESSION");
    g_color_compression = compr_on;
    g_depth_compression = compr_on && !(depth_compression && !strcmp(depth_compression, "0"));
    g_msaa_compression = compr_on && !(msaa_compression && !strcmp(msaa_compression, "0"));
    if (pp.vendorID == 0x10de) {
        g_cbuf_limit = pp.limits.maxUniformBufferRange < 65536u ? pp.limits.maxUniformBufferRange : 65536u;
        g_cbuf_alignment = pp.limits.minUniformBufferOffsetAlignment;
        g_cbuf_dynamic_limit = pp.limits.maxDescriptorSetUniformBuffersDynamic;
        g_cbuf_stage_limit = pp.limits.maxPerStageDescriptorUniformBuffers;
    }
    snprintf(g_name, sizeof g_name, "%s", pp.deviceName);
    g_lim = pp.limits;
    { VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV };
      VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sm };
      pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_sm_count = sm.shaderSMCount;
      nvlog("vk: limits — image array layers %u, shared memory %u B, workgroup %ux%ux%u (%u invocations), SMs %u",
            g_lim.maxImageArrayLayers, g_lim.maxComputeSharedMemorySize, g_lim.maxComputeWorkGroupSize[0], g_lim.maxComputeWorkGroupSize[1],
            g_lim.maxComputeWorkGroupSize[2], g_lim.maxComputeWorkGroupInvocations, g_sm_count); }
    pvkGetPhysicalDeviceMemoryProperties(g_pdev, &g_memp);

    uint32_t qn = 0; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, NULL);
    VkQueueFamilyProperties qf[16]; if (qn > 16) qn = 16; pvkGetPhysicalDeviceQueueFamilyProperties(g_pdev, &qn, qf);
    for (uint32_t i = 0; i < qn; i++)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) { g_qfam = i; g_qsparse = (qf[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0; break; }
    if (g_qfam == UINT32_MAX) { nvlog("vk: no graphics+compute queue family"); return -1; }
    g_timestamp_bits = qf[g_qfam].timestampValidBits;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g_qfam, 1, &prio };

    static const char *kWant[17] = { "VK_EXT_extended_dynamic_state3", "VK_EXT_depth_clip_enable", "VK_EXT_memory_budget",
                                    "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations",
                                    "VK_EXT_external_memory_host",
                                    "VK_EXT_image_drm_format_modifier",
                                    "VK_KHR_external_memory_fd",
                                    "VK_EXT_mutable_descriptor_type", "VK_KHR_cooperative_matrix", "VK_EXT_calibrated_timestamps", "VK_EXT_sample_locations", "VK_KHR_pipeline_executable_properties",
                                    "VK_EXT_provoking_vertex", "VK_KHR_vertex_attribute_divisor", "VK_EXT_pipeline_robustness" };
    const char *exts[20]; uint32_t next = 0; int have[17] = {0};   // 17 wanted + DLSS's three
    uint32_t na = 0;
    if (pvkEnumerateDeviceExtensionProperties &&
        pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, NULL) == VK_SUCCESS && na) {
        VkExtensionProperties *props = calloc(na, sizeof *props);
        if (props && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &na, props) == VK_SUCCESS)
            for (uint32_t i = 0; i < na; i++)
                for (int w = 0; w < 17; w++)
                    if (!have[w] && !strcmp(props[i].extensionName, kWant[w])) { have[w] = 1; exts[next++] = kWant[w]; }
        free(props);
    }
    g_dlss_exts = nvmtl_dlss_device_exts(exts, &next);   // DLSS only: the two NVX extensions, when the files are installed and the device has them
    /* Single-sample rendering uses its fixed center; only MSAA needs this extension. */
    if (have[12]) {
        PFN_vkGetPhysicalDeviceProperties2 props2 = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        g_sample_props = (VkPhysicalDeviceSampleLocationsPropertiesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &g_sample_props };
        if (props2) props2(g_pdev, &pp);
        g_sample_locations = props2 && g_lim.maxPushConstantsSize >= NVMTL_SAMPLE_POSITION_OFFSET + NVMTL_SAMPLE_POSITION_BYTES && g_sample_props.variableSampleLocations &&
            g_sample_props.maxSampleLocationGridSize.width >= 1 && g_sample_props.maxSampleLocationGridSize.height >= 1 &&
            (g_sample_props.sampleLocationSampleCounts & (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT)) == (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT) && g_sample_props.sampleLocationSubPixelBits == 4 &&
            g_sample_props.sampleLocationCoordinateRange[0] <= 0 && g_sample_props.sampleLocationCoordinateRange[1] >= 0.9375f;
    }
    {
        /* only asked, not enabled: the translator emits BaryCoordKHR and the claim must match what the device has */
        int bext = 0; uint32_t nb = 0;
        if (pvkEnumerateDeviceExtensionProperties && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &nb, NULL) == VK_SUCCESS && nb) {
            VkExtensionProperties *bp = calloc(nb, sizeof *bp);
            if (bp && pvkEnumerateDeviceExtensionProperties(g_pdev, NULL, &nb, bp) == VK_SUCCESS)
                for (uint32_t i = 0; i < nb; i++)
                    if (!strcmp(bp[i].extensionName, "VK_KHR_fragment_shader_barycentric")) bext = 1;
            free(bp);
        }
        if (bext) {
            PFN_vkGetPhysicalDeviceFeatures2 gbf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
            VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR };
            VkPhysicalDeviceFeatures2 bf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &bf };
            if (gbf) gbf(g_pdev, &bf2);
            g_bary = bf.fragmentShaderBarycentric == VK_TRUE;
        }
        nvlog("vk: fragment shader barycentrics %s", g_bary ? "present - supportsShaderBarycentricCoordinates YES" : "ABSENT - not claimed");
    }
    g_dyn3 = have[0]; g_clip = have[0] && have[1]; g_budget_ext = have[2]; g_rt = have[3] && have[4] && have[5];
    g_host_import = have[6];
    g_linmod = have[7];
    g_extfd = have[8];
    { const char *e = getenv("NVMTL_PSTAT"); g_pstat = have[13] && e && *e == '1'; }
    /* Compute pipelines run without buffer bounds checks (VK_EXT_pipeline_robustness); graphics keep the device-wide
     * robustBufferAccess that stops WoW's login-screen vertex fetch from faulting the channel. With it on, NAK guarded
     * every store with a branch and split each uchar4 store into four guarded byte stores: GB7 raw_process 530 us vs
     * 211 us without (NVIDIA's own 211), particle 66.5 vs 47.8 us (NVIDIA 46-47), outputs bit-identical; GB7 96,263 vs
     * 105,364. Compute reads past a buffer's end land in the guard space every buffer now carries (NVMTL_BUF_GUARD).
     * NVMTL_COMPUTE_ROBUST=1 keeps compute bounds-checked. */
    { const char *e = getenv("NVMTL_COMPUTE_ROBUST"); g_compute_unchecked = have[16] && !(e && *e == '1'); }
    nvlog("vk: compute pipelines %s", g_compute_unchecked ? "WITHOUT buffer bounds checks (pipeline robustness; graphics keep robustBufferAccess)"
                                                          : have[16] ? "bounds-checked (NVMTL_COMPUTE_ROBUST=1)" : "bounds-checked (VK_EXT_pipeline_robustness ABSENT)");
    g_mutable = have[9] && !getenv("NVMTL_NO_TEXBUF");
    nvlog("vk: par3 VK_EXT_mutable_descriptor_type %s — texture buffers %s", have[9] ? "present" : "ABSENT",
          g_mutable ? "ON (mutable texture/storage bands)" : have[9] ? "OFF (NVMTL_NO_TEXBUF)" : "OFF");
    nvlog("vk: VK_EXT_image_drm_format_modifier %s - a buffer texture's row pitch is %s", have[7] ? "present" : "ABSENT",
          have[7] ? "the app's own bytesPerRow (explicit DRM linear layout)" : "what LINEAR tiling picks; any other bytesPerRow is refused");
    nvlog("vk: VK_EXT_memory_budget %s — VRAM budget is %s", have[2] ? "present" : "ABSENT", have[2] ? "MEASURED" : "estimated at 70 %% of the card");
    nvlog("vk: %s %s · %s %s", kWant[0], have[0] ? "present" : "ABSENT", kWant[1], have[1] ? "present" : "ABSENT");
    VkPhysicalDeviceRayQueryFeaturesKHR rqf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, NULL, VK_TRUE };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rqf,
                                                            VK_TRUE, VK_FALSE, VK_FALSE, VK_FALSE, VK_TRUE };
    VkPhysicalDeviceVulkan12Features v12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, g_rt ? (void *)&asf : NULL };
    VkPhysicalDeviceVulkan13Features v13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };   // chained in only for the hazard model's passes
    v12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceVulkan11Features v11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
    if (g_dlss_exts) nvmtl_dlss_device_features(&v11, &v12);
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cmf = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
    static VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mdf;
    if (g_mutable) { mdf = (VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT, v12.pNext, VK_TRUE }; v12.pNext = &mdf; }
    static VkPhysicalDevicePipelineRobustnessFeaturesEXT prf;
    if (g_compute_unchecked) { prf = (VkPhysicalDevicePipelineRobustnessFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT, v12.pNext, VK_TRUE }; v12.pNext = &prf; }
    static VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pef;
    if (g_pstat) { pef = (VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, v12.pNext, VK_TRUE }; v12.pNext = &pef; }
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clipf = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT, NULL, VK_TRUE };
    if (g_clip) clipf.pNext = &v11;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT dyn3 = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, g_clip ? (void *)&clipf : (void *)&v11 };
    dyn3.extendedDynamicState3PolygonMode = VK_TRUE;
    static VkPhysicalDeviceProvokingVertexFeaturesEXT pvf;
    if (g_dyn3 && have[14]) {
        PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceProvokingVertexFeaturesEXT qpv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT q3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, &qpv };
        VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q3 };
        if (gpf) gpf(g_pdev, &qf2);
        g_provoking = qpv.provokingVertexLast && q3.extendedDynamicState3ProvokingVertexMode;
        if (g_provoking) {
            dyn3.extendedDynamicState3ProvokingVertexMode = VK_TRUE;
            pvf = (VkPhysicalDeviceProvokingVertexFeaturesEXT){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT, dyn3.pNext, VK_TRUE, VK_FALSE };
            dyn3.pNext = &pvf;
        }
    }
    if (g_clip) dyn3.extendedDynamicState3DepthClipEnable = VK_TRUE;
    /* MTLVertexStepFunctionPerInstance with a stepRate other than 1 is a binding divisor; Metal's base instance is
       Vulkan's firstInstance, so non-zero first instances must work with it too. */
    static VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divf;
    if (have[15]) {
        PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        PFN_vkGetPhysicalDeviceProperties2 gpp = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
        VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR qd = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR };
        VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &qd };
        VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR dp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR };
        VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp };
        if (gpf && gpp) { gpf(g_pdev, &qf2); gpp(g_pdev, &pp); }
        g_divisor = qd.vertexAttributeInstanceRateDivisor && dp.supportsNonZeroFirstInstance;
        g_max_divisor = dp.maxVertexAttribDivisor;
        if (g_divisor) {
            divf = (VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR){ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR,
                                                                        v12.pNext, VK_TRUE, VK_FALSE };
            v12.pNext = &divf;
        }
    }
    nvlog("vk: vertex step rates %s", g_divisor ? "ON (binding divisors)" : "OFF - per-instance data steps once per instance");
    {   // Vertex amplification (setVertexAmplificationCount) runs as a multiview pass. Off unless asked for: with it off a
        // shader that reads the view index sees the constant 0 and the pass is an ordinary one, exactly as before.
        const char *mve = getenv("NVMTL_VERTEX_AMPLIFICATION");
        if (mve && mve[0] == '1') {
            PFN_vkGetPhysicalDeviceFeatures2 gpf = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
            PFN_vkGetPhysicalDeviceProperties2 gpp = (PFN_vkGetPhysicalDeviceProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties2");
            VkPhysicalDeviceMultiviewFeatures mvq = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
            VkPhysicalDeviceFeatures2 qf2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mvq };
            VkPhysicalDeviceMultiviewProperties mvp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES };
            VkPhysicalDeviceProperties2 pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &mvp };
            if (gpf && gpp) { gpf(g_pdev, &qf2); gpp(g_pdev, &pp); }
            if (mvq.multiview && mvp.maxMultiviewViewCount >= 2) {
                v11.multiview = VK_TRUE;
                g_mv_views = mvp.maxMultiviewViewCount > NVMTL_MV_HARD_MAX ? NVMTL_MV_HARD_MAX : mvp.maxMultiviewViewCount;
            }
            nvlog("vk: vertex amplification %s", g_mv_views ? "ON - multiview passes, up to the logged view count" : "requested but the device has no multiview - amplified pipelines keep a single view");
            if (g_mv_views) nvlog("vk: multiview max views %u", g_mv_views);
        }
    }
    {
        PFN_vkGetPhysicalDeviceFeatures2 gpf2 = (PFN_vkGetPhysicalDeviceFeatures2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFeatures2");
        VkPhysicalDeviceVulkan12Features q12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR qcm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR };
        VkPhysicalDeviceVulkan13Features q13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, have[10] ? (void *)&qcm : NULL };
        VkPhysicalDeviceVulkan11Features q11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &q13 };
        q12.pNext = &q11;
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q12 };
        if (gpf2) gpf2(g_pdev, &f2);
        v12.shaderFloat16 = q12.shaderFloat16;
        v12.shaderInt8 = q12.shaderInt8;
        // NVMTL_HAZARD passes begin with vkCmdBeginRendering: enabled only when the model acts; the census only needs to
        // know the device supports it
        g_hz_dynr = q13.dynamicRendering == VK_TRUE;
        if (nvmtl_hz_mode() == 1 && g_hz_dynr) { v13.dynamicRendering = VK_TRUE; v13.pNext = v12.pNext; v12.pNext = &v13; }
        v12.vulkanMemoryModel = q12.vulkanMemoryModel;
        v12.vulkanMemoryModelDeviceScope = q12.vulkanMemoryModelDeviceScope;
        v11.storageBuffer16BitAccess = q11.storageBuffer16BitAccess;
        v11.uniformAndStorageBuffer16BitAccess = q11.uniformAndStorageBuffer16BitAccess;
        v11.shaderDrawParameters = q11.shaderDrawParameters;  /* [[base_vertex]] / [[base_instance]] (Blender 4.2) */
        g_float16 = q12.shaderFloat16 == VK_TRUE;
        g_vulkan_memory_model = q12.vulkanMemoryModel == VK_TRUE;
        g_vulkan_memory_device_scope = q12.vulkanMemoryModelDeviceScope == VK_TRUE;
        g_storage16 = q11.storageBuffer16BitAccess == VK_TRUE;
        g_uniform_storage16 = q11.uniformAndStorageBuffer16BitAccess == VK_TRUE;
        unsigned tile_mask = 0;
        VkPhysicalDeviceCooperativeMatrixPropertiesKHR cp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR };
        if (have[10] && pvkGetPhysicalDeviceProperties2) {
            VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &cp };
            pvkGetPhysicalDeviceProperties2(g_pdev, &p2);
            PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR get_tiles =
                (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
            uint32_t count = 0;
            if (get_tiles && get_tiles(g_pdev, &count, NULL) == VK_SUCCESS && count) {
                VkCooperativeMatrixPropertiesKHR *tiles = calloc(count, sizeof *tiles);
                if (tiles) {
                    for (uint32_t i = 0; i < count; ++i) tiles[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
                    if (get_tiles(g_pdev, &count, tiles) == VK_SUCCESS)
                        for (uint32_t i = 0; i < count; ++i) {
                            const VkCooperativeMatrixPropertiesKHR *t = &tiles[i];
                            if (t->MSize != 16 || t->NSize != 8 || (t->KSize != 8 && t->KSize != 16) ||
                                t->AType != VK_COMPONENT_TYPE_FLOAT16_KHR || t->BType != VK_COMPONENT_TYPE_FLOAT16_KHR ||
                                t->CType != t->ResultType || (t->CType != VK_COMPONENT_TYPE_FLOAT16_KHR && t->CType != VK_COMPONENT_TYPE_FLOAT32_KHR) ||
                                t->scope != VK_SCOPE_SUBGROUP_KHR || t->saturatingAccumulation) continue;
                            unsigned bit = (t->KSize == 16 ? 2u : 0u) + (t->CType == VK_COMPONENT_TYPE_FLOAT32_KHR ? 1u : 0u);
                            tile_mask |= 1u << bit;
                        }
                    free(tiles);
                }
            }
        }
        g_coop_matrix = have[10] && qcm.cooperativeMatrix && g_float16 && g_vulkan_memory_model &&
                        (cp.cooperativeMatrixSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) && tile_mask == 15;
        if (g_coop_matrix) { cmf.cooperativeMatrix = VK_TRUE; cmf.pNext = v12.pNext; v12.pNext = &cmf; }
        nvlog("vk: cooperative matrix %d, half arithmetic %d, storage16 %d/%d, Vulkan memory model %d/%d, tiles 0x%x",
              g_coop_matrix, g_float16, g_storage16, g_uniform_storage16, g_vulkan_memory_model, g_vulkan_memory_device_scope, tile_mask);
        v12.shaderBufferInt64Atomics = q12.shaderBufferInt64Atomics;
        v12.shaderSharedInt64Atomics = q12.shaderSharedInt64Atomics;
        g_atomic64_buffer = q12.shaderBufferInt64Atomics == VK_TRUE;
        g_atomic64_shared = q12.shaderSharedInt64Atomics == VK_TRUE;
        nvlog("vk: integer atomic64 buffer %d, shared %d", g_atomic64_buffer, g_atomic64_shared);
        v12.hostQueryReset = q12.hostQueryReset;
        g_host_query_reset = q12.hostQueryReset == VK_TRUE;
        v12.samplerMirrorClampToEdge = q12.samplerMirrorClampToEdge;
        g_sampler_mirror_clamp = q12.samplerMirrorClampToEdge == VK_TRUE;
        v12.scalarBlockLayout = q12.scalarBlockLayout; g_scalar_layout = q12.scalarBlockLayout == VK_TRUE;
        v12.shaderOutputLayer = q12.shaderOutputLayer; v12.shaderOutputViewportIndex = q12.shaderOutputViewportIndex;
        nvlog("vk: par1 shaderOutputLayer %d, shaderOutputViewportIndex %d", q12.shaderOutputLayer, q12.shaderOutputViewportIndex);
        const char *off = getenv("NVMTL_NO_BINDLESS");
        g_bindless = gpf2 && !(off && *off == '1') && q12.descriptorIndexing && q12.runtimeDescriptorArray &&
                     q12.shaderSampledImageArrayNonUniformIndexing && q12.descriptorBindingPartiallyBound &&
                     q12.descriptorBindingSampledImageUpdateAfterBind && q12.descriptorBindingUpdateUnusedWhilePending &&
                     q12.shaderStorageImageArrayNonUniformIndexing &&
                     q12.shaderUniformTexelBufferArrayNonUniformIndexing && q12.shaderStorageTexelBufferArrayNonUniformIndexing &&
                     q12.descriptorBindingStorageImageUpdateAfterBind &&
                     q12.descriptorBindingUniformTexelBufferUpdateAfterBind && q12.descriptorBindingStorageTexelBufferUpdateAfterBind;
        if (g_bindless) {
            v12.descriptorIndexing = v12.runtimeDescriptorArray = v12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
            v12.descriptorBindingPartiallyBound = v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
            v12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
            // The heap has five bands: sampled images, samplers, storage images, uniform texel buffers and storage texel
            // buffers. Every band is update-after-bind, and translated storage-image indexes are nonuniform. A layout
            // whose storage bindings carry UPDATE_AFTER_BIND without these device features is invalid, so the five-binding
            // heap was refused and the two-binding heap took its place.
            v12.shaderStorageImageArrayNonUniformIndexing = VK_TRUE;
            v12.shaderUniformTexelBufferArrayNonUniformIndexing = VK_TRUE;
            v12.shaderStorageTexelBufferArrayNonUniformIndexing = VK_TRUE;
            v12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
            v12.descriptorBindingUniformTexelBufferUpdateAfterBind = VK_TRUE;
            v12.descriptorBindingStorageTexelBufferUpdateAfterBind = VK_TRUE;
            nvlog("vk: bindless storage images and texel buffers: nonuniform indexing and update-after-bind enabled");
        }
        nvlog("vk: descriptor indexing %s - bindless textures %s", g_bindless ? "present" : (off && *off == '1') ? "DISABLED by NVMTL_NO_BINDLESS" : "ABSENT",
              g_bindless ? "ON (set 2)" : "OFF");
    }
    VkPhysicalDeviceFeatures supported; pvkGetPhysicalDeviceFeatures(g_pdev, &supported);
    if (!supported.shaderInt64) { nvlog("vk: 64-bit shader addresses unavailable"); return -1; }
    VkPhysicalDeviceFeatures enabled = {0}; enabled.shaderInt64 = VK_TRUE;
    enabled.sampleRateShading = supported.sampleRateShading;
    enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
    g_occlusion_precise = supported.occlusionQueryPrecise == VK_TRUE;
    enabled.samplerAnisotropy = supported.samplerAnisotropy;
    enabled.imageCubeArray = supported.imageCubeArray;   // texturecube_array storage writes / sampled cube arrays (ImageCubeArray, SampledCubeArray)
    // Metal apps read past buffer ends and Apple GPUs tolerate it; on NVK an unchecked load off the end of a
    // mapping is an MMU FAULT_PTE that kills the channel (WoW at the login screen). Bounds-checked buffer and
    // vertex-fetch access turns those reads into zeros instead.
    enabled.robustBufferAccess = supported.robustBufferAccess;
#if !NVMTL_RELEASE
    // speed267 measurement arm only: NVMTL_NO_ROBUST=1 drops robustBufferAccess, to price what the bounds checks
    // cost (GB7 raw_process compiles every uchar4 store into 4 branch-guarded byte stores with it on).
    { const char *nr = getenv("NVMTL_NO_ROBUST"); if (nr && nr[0] == '1') enabled.robustBufferAccess = VK_FALSE; }
#endif
    g_robust_buffer = enabled.robustBufferAccess;
    nvlog("vk: robustBufferAccess %s", enabled.robustBufferAccess ? "ON (out-of-range buffer reads return zeros)" : supported.robustBufferAccess ? "OFF (NVMTL_NO_ROBUST=1, measurement only)" : "ABSENT - out-of-range buffer reads can fault the channel");
    g_sampler_anisotropy = supported.samplerAnisotropy == VK_TRUE;
    nvlog("vk: sampler anisotropy %d (max %g), mirror-clamp-to-edge %d", g_sampler_anisotropy,
          (double)g_lim.maxSamplerAnisotropy, g_sampler_mirror_clamp);
    enabled.tessellationShader = supported.tessellationShader; g_tess = supported.tessellationShader == VK_TRUE;
    enabled.vertexPipelineStoresAndAtomics = supported.vertexPipelineStoresAndAtomics;
    enabled.independentBlend = supported.independentBlend; g_indep = supported.independentBlend == VK_TRUE;
    enabled.alphaToOne = supported.alphaToOne; g_a2one = supported.alphaToOne == VK_TRUE;
    enabled.depthBounds = supported.depthBounds; g_depth_bounds = supported.depthBounds == VK_TRUE;
    {   const char *st = getenv("NVMTL_SPARSE_TEXTURES");
        if (st && st[0] == '1' && g_qsparse && supported.sparseBinding && supported.sparseResidencyImage2D) {
            enabled.sparseBinding = VK_TRUE; enabled.sparseResidencyImage2D = VK_TRUE; g_sparse_img = 1; }
        if (st && st[0] == '1') nvlog("vk: sparse textures %s (queue sparse %d, sparseBinding %d, sparseResidencyImage2D %d)", g_sparse_img ? "ON" : "OFF - the device cannot",
                                     g_qsparse, (int)supported.sparseBinding, (int)supported.sparseResidencyImage2D);
    }
    {   // a tile function's multisampled attachment is a multisampled storage image (translator/src/native/tile_imageblock.rs)
        const char *ts = getenv("NVMTL_TILE_SHADING");
        if (ts && ts[0] == '1') {
            enabled.shaderStorageImageMultisample = supported.shaderStorageImageMultisample; g_ms_storage = supported.shaderStorageImageMultisample == VK_TRUE;
            nvlog("vk: multisampled storage images %s (tile shading)", g_ms_storage ? "AVAILABLE" : "ABSENT - tile functions on multisampled attachments are refused");
        }
    }
    nvlog("vk: depthBounds %s", g_depth_bounds ? "AVAILABLE" : "ABSENT - setDepthTestMinBound:maxBound: is refused");
    enabled.dualSrcBlend = supported.dualSrcBlend; g_dual = supported.dualSrcBlend == VK_TRUE;
    enabled.sampleRateShading = supported.sampleRateShading;
    {   // what the MTLDevice capability queries answer: the format features, sample counts and feature bits of this device
        PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
        PFN_vkGetPhysicalDeviceImageFormatProperties gip = (PFN_vkGetPhysicalDeviceImageFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties");
        const VkFormat fm[3] = { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
        uint32_t feat[3] = { 0, 0, 0 }, cnt[3] = { 0, 0, 0 };
        for (int i = 0; gfp && i < 3; i++) {
            VkFormatProperties fp; memset(&fp, 0, sizeof fp); gfp(g_pdev, fm[i], &fp); feat[i] = fp.optimalTilingFeatures;
            VkImageFormatProperties ip; memset(&ip, 0, sizeof ip);
            if (gip && gip(g_pdev, fm[i], VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &ip) == VK_SUCCESS) cnt[i] = ip.sampleCounts;
        }
        const nvmtl_format_bits fb = { feat[0], feat[1], feat[2] }, sb = { cnt[0], cnt[1], cnt[2] };
        g_cap_f32_filter = nvmtl_cap_float32_filtering(&fb); g_cap_f32_msaa = nvmtl_cap_float32_msaa(&fb, &sb);
        g_cap_pull = nvmtl_cap_pull_model_interpolation(supported.sampleRateShading == VK_TRUE);
        nvlog("vk: capability bits: 32-bit float filtering %d, 32-bit MSAA %d, pull-model interpolation %d (sampleRateShading)", g_cap_f32_filter, g_cap_f32_msaa, g_cap_pull);
    }
    enabled.wideLines = supported.wideLines; g_wide = supported.wideLines == VK_TRUE;
    nvlog("vk: sel1 wideLines %s (range %g..%g)", g_wide ? "AVAILABLE" : "ABSENT", (double)g_lim.lineWidthRange[0], (double)g_lim.lineWidthRange[1]);
    nvlog("vk: par2 dualSrcBlend %s", g_dual ? "AVAILABLE" : "ABSENT");
    if (pnvk_sparse && pnvk_sparse() == 1 && supported.sparseBinding) { enabled.sparseBinding = VK_TRUE; g_sparse = 1; }
    nvlog("vk: alphaToCoverage always, alphaToOne %s", g_a2one ? "AVAILABLE" : "ABSENT");
    nvlog("vk: tessellation %s, vertex-stage stores %s", g_tess ? "AVAILABLE" : "ABSENT", supported.vertexPipelineStoresAndAtomics ? "on" : "off");
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, g_dyn3 ? (const void *)&dyn3 : (const void *)&v11, 0,
                               1, &qci, 0, NULL, next, next ? exts : NULL, &enabled };
    { extern int nvmtl_process_is_game(void);   // Game Mode on a PC: raise this game process's GPU channel group (NVMTL_GAME_GPU_PRIORITY=1)
      const int gm_service = access("/Library/NullMoth/gamemode/nullmoth-gamemode-policy.py", R_OK) == 0;
      const char *gm_raise = nvmtl_game_switch(getenv("NVMTL_GAME_GPU_PRIORITY"), gm_service);
      const char *gm_lower = nvmtl_game_switch(getenv("NVMTL_GAME_LOWER_BACKGROUND"), gm_service);
      g_live_pre.raise_sw = gm_raise; g_live_pre.lower_sw = gm_lower;
      g_live_pre.is_game = (gm_raise || gm_lower) ? nvmtl_process_is_game() : 0;
      g_live_pre.pinned = getenv("NVRM_TSG_Q0_HIGH") != NULL || getenv("NVRM_TSG_TIMESLICE_US") != NULL;   // the user's own value wins
      struct nvmtl_game_priority gp = nvmtl_game_priority_decide(gm_raise, gm_raise ? nvmtl_process_is_game() : 0, getenv("NVMTL_GAME_TIMESLICE_US"));
      nvmtl_game_priority_apply(&gp);
      { extern int nvmtl_game_active(void); extern const char *nvmtl_process_exe_path(void);
        struct nvmtl_bg_priority bg = nvmtl_bg_priority_decide(gm_lower, gm_raise && nvmtl_process_is_game(),
                                                               gm_lower ? nvmtl_game_active() : 0, nvmtl_process_exe_path(), getenv("NVMTL_GAME_BACKGROUND_TIMESLICE_US"));
        nvmtl_bg_priority_apply(&bg);
        if (bg.apply) nvlog("vk: a game is active: this client lowers its own channel group (interleave LOW, timeslice %lu us)", bg.timeslice_us); }
      if (gp.apply) nvlog("vk: Game Mode GPU priority: interleave HIGH, timeslice %lu us for this process", gp.timeslice_us); }
    VKCK(pvkCreateDevice(g_pdev, &dci, NULL, &g_dev), "vkCreateDevice");
    nvmtl_live_start(g_live_pre.raise_sw, g_live_pre.lower_sw, g_live_pre.is_game, g_live_pre.pinned);
    DEVICE_FNS(LOAD_D)
    g_storage_raw_create_view = pvkCreateImageView; pvkCreateImageView = nvmtl_storage_CreateImageView;
    g_storage_raw_destroy_image = pvkDestroyImage; pvkDestroyImage = nvmtl_storage_DestroyImage;
    if (g_pstat) { p_pstat_props = (PFN_vkGetPipelineExecutablePropertiesKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutablePropertiesKHR");
                   p_pstat_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)pvkGetDeviceProcAddr(g_dev, "vkGetPipelineExecutableStatisticsKHR");
                   if (!p_pstat_props || !p_pstat_stats) g_pstat = 0;
                   nvlog("pstat: per-pipeline compile statistics %s", g_pstat ? "ON (NVMTL_PSTAT=1)" : "unavailable"); }
    { extern void nvmtl_bl_hook_destroy(void); nvmtl_bl_hook_destroy(); }
    if (g_sample_locations) {
        pvkCmdSetSampleLocationsEXT = (PFN_vkCmdSetSampleLocationsEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetSampleLocationsEXT");
        if (!pvkCmdSetSampleLocationsEXT) g_sample_locations = 0;
    }
    if (g_sample_loader_unwrapped) {
        pnvk_sample_depth_contract = (VkResult (*)(VkDevice, uint32_t *, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLGetSampleDepthContractV1");
        pnvk_sample_depth_image = (VkResult (*)(VkDevice, VkImage, uint32_t *))
            pvkGetDeviceProcAddr(g_dev, "vkNVMTLVerifySampleDepthImageV1");
        nvlog("vk: sample-depth loader diagnostic unique_handles=false; synchronization/core validation retained");
    }

    if (g_sample_locations && (!pnvk_sample_depth_contract || !pnvk_sample_depth_image ||
        pnvk_sample_depth_contract(g_dev, &g_sample_depth_flags, &g_sample_depth_counts) != VK_SUCCESS ||
        (g_sample_depth_flags & NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED) != NVMTL_SAMPLE_DEPTH_CONTRACT_REQUIRED ||
        (g_sample_depth_counts & 0xf) != 0xf)) g_sample_locations = 0;
    nvlog("vk: sample locations backend %d; Metal capability pending native qualification", g_sample_locations);
    if (have[11] && g_timestamp_bits && g_timestamp_bits <= 64 &&
        isfinite(g_lim.timestampPeriod) && g_lim.timestampPeriod > 0) {
        PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT domains =
            (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
        uint32_t n = 0;
        if (domains && domains(g_pdev, &n, NULL) == VK_SUCCESS && n && n <= 16) {
            VkTimeDomainEXT list[16];
            if (domains(g_pdev, &n, list) == VK_SUCCESS) {
                for (uint32_t i = 0; i < n; ++i) if (list[i] == VK_TIME_DOMAIN_DEVICE_EXT)
                    pvkGetCalibratedTimestampsEXT = (PFN_vkGetCalibratedTimestampsEXT)
                        pvkGetDeviceProcAddr(g_dev, "vkGetCalibratedTimestampsEXT");
            }
        }
    }
    pvkCmdSetLineWidth = (PFN_vkCmdSetLineWidth)pvkGetDeviceProcAddr(g_dev, "vkCmdSetLineWidth");
    if (g_wide && !pvkCmdSetLineWidth) { nvlog("vk: sel1 vkCmdSetLineWidth missing - wide lines OFF"); g_wide = 0; }
    if (g_rt) {
#define LOAD_RT(f) p##f = (PFN_##f)pvkGetDeviceProcAddr(g_dev, #f);
        LOAD_RT(vkCreateAccelerationStructureKHR) LOAD_RT(vkDestroyAccelerationStructureKHR) LOAD_RT(vkGetAccelerationStructureBuildSizesKHR)
        LOAD_RT(vkCmdBuildAccelerationStructuresKHR) LOAD_RT(vkGetAccelerationStructureDeviceAddressKHR) LOAD_RT(vkCmdCopyAccelerationStructureKHR)
        if (!pvkCreateAccelerationStructureKHR || !pvkGetAccelerationStructureBuildSizesKHR || !pvkCmdBuildAccelerationStructuresKHR ||
            !pvkGetAccelerationStructureDeviceAddressKHR) { nvlog("vk: ray tracing entry points missing — ray tracing OFF"); g_rt = 0; }
    }
    nvlog("vk: ray tracing %s", g_rt ? "AVAILABLE (acceleration structures + ray queries on NVK's software BVH)" : "ABSENT on this NVK");
    if (g_host_import) {
        pvkGetMemoryHostPointerPropertiesEXT = (PFN_vkGetMemoryHostPointerPropertiesEXT)
            pvkGetDeviceProcAddr(g_dev, "vkGetMemoryHostPointerPropertiesEXT");
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT, NULL, 0 };
        VkPhysicalDeviceProperties2 hp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp };
        pvkGetPhysicalDeviceProperties2(g_pdev, &hp2);
        g_host_align = (size_t)hp.minImportedHostPointerAlignment;
        if (!pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || (g_host_align & (g_host_align - 1))) {
            nvlog("vk: host-pointer import OFF — entry point %s, alignment %zu (must be a power of two)",
                  pvkGetMemoryHostPointerPropertiesEXT ? "present" : "MISSING", g_host_align);
            g_host_import = 0; g_host_align = 0;
        }
    }
    nvlog("vk: newBufferWithBytesNoCopy: %s", g_host_import
          ? "imports the caller's pages (VK_EXT_external_memory_host)" : "must COPY — no host-pointer import on this device");
    if (g_dyn3) {
        VkPhysicalDeviceExtendedDynamicState3PropertiesEXT p3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p3 };
        pvkGetPhysicalDeviceProperties2(g_pdev, &p2); g_topo_any = p3.dynamicPrimitiveTopologyUnrestricted ? 1 : 0;
    }
    nvlog("vk: G14 primitive topology is dynamic; points/lines on a triangle-class pipeline: %s", g_topo_any ? "yes" : "NO");
    if (g_dyn3) {
        pvkCmdSetPolygonModeEXT = (PFN_vkCmdSetPolygonModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetPolygonModeEXT");
        if (!pvkCmdSetPolygonModeEXT) { nvlog("vk: the extension is enabled but vkCmdSetPolygonModeEXT is missing — fill mode stays static"); g_dyn3 = 0; }
    }
    if (g_provoking) {
        pvkCmdSetProvokingVertexModeEXT = (PFN_vkCmdSetProvokingVertexModeEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetProvokingVertexModeEXT");
        if (!pvkCmdSetProvokingVertexModeEXT) g_provoking = 0;
    }
    nvlog("vk: provoking vertex %s", g_provoking ? "dynamic, first or last (Apple GL's setProvokingVertexMode:)" : "first only");
    if (g_clip) {
        pvkCmdSetDepthClipEnableEXT = (PFN_vkCmdSetDepthClipEnableEXT)pvkGetDeviceProcAddr(g_dev, "vkCmdSetDepthClipEnableEXT");
        if (!pvkCmdSetDepthClipEnableEXT) { nvlog("vk: vkCmdSetDepthClipEnableEXT is missing — depth clip mode stays static"); g_clip = 0; }
    }
    pvkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)pvkGetDeviceProcAddr(g_dev, "vkCmdBindVertexBuffers2");
    pvkCreateRenderPass2 = (PFN_vkCreateRenderPass2)pvkGetDeviceProcAddr(g_dev, "vkCreateRenderPass2");
    pvkCreateBufferView = (PFN_vkCreateBufferView)pvkGetDeviceProcAddr(g_dev, "vkCreateBufferView");
    pvkDestroyBufferView = (PFN_vkDestroyBufferView)pvkGetDeviceProcAddr(g_dev, "vkDestroyBufferView");
    { VkPhysicalDeviceDepthStencilResolveProperties dsp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES };
      VkPhysicalDeviceProperties2 pp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dsp };
      pvkGetPhysicalDeviceProperties2(g_pdev, &pp2);
      g_dsr_depth_modes = dsp.supportedDepthResolveModes; g_dsr_stencil_modes = dsp.supportedStencilResolveModes;
      g_dsr_indep = dsp.independentResolve; g_dsr_indep_none = dsp.independentResolveNone;
      nvlog("vk: par1 vkCreateRenderPass2 %s; depth resolve modes 0x%x, stencil 0x%x, independent %u/%u", pvkCreateRenderPass2 ? "loaded" : "ABSENT",
            g_dsr_depth_modes, g_dsr_stencil_modes, g_dsr_indep, g_dsr_indep_none); }
    nvlog("vk: apps-dyn dynamic vertex strides (vkCmdBindVertexBuffers2): %s", pvkCmdBindVertexBuffers2 ? "yes" : "NO — MTLBufferLayoutStrideDynamic pipelines are refused");
    pvkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);

    atomic_store(&g_up_ns, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
    g_state = 1;
    nvlog("vk: UP in this Metal process — \"%s\" api %u.%u.%u, queue family %u", g_name,
          VK_VERSION_MAJOR(pp.apiVersion), VK_VERSION_MINOR(pp.apiVersion), VK_VERSION_PATCH(pp.apiVersion), g_qfam);
    return 0;
}
static pthread_once_t g_vk_once = PTHREAD_ONCE_INIT;
static void nvmtl_vk_initialize_once(void)
{
    (void)nvmtl_vk_initialize();
    if (g_exported_cache_dir) unsetenv("MESA_SHADER_CACHE_DIR");
}
/* 1 once the backend is down in this process: a failed submit or fence wait disabled it, or it never started. */
int nvmtl_vk_lost(void) { return atomic_load(&g_state) == -1; }
/* Report device removal as soon as a running backend is disabled, even before loss logging finishes on its thread. */
int nvmtl_vk_device_removed(void)
{
    return nvmtl_vk_lost() && atomic_load(&g_up_ns) != 0;
}

/* Keep Vulkan dispatch immutable: existing recordings can still own real Vulkan resources. */
static void nvmtl_vk_note_loss(const char *where, int vkresult, long waited_ms)
{
    if (atomic_exchange(&g_lost_after_up, 1)) return;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), up = atomic_load(&g_up_ns);
    char cause[512];
    nvmtl_loss_cause(cause, sizeof cause, where, vkresult, waited_ms, g_last_submit_who, up ? (long)((now - up) / 1000000000ull) : -1, getprogname());
    nvlog("vk: %s", cause);
    nvlog("vk: backend lost; subsequent Metal command buffers complete with device-removed errors");
}
int nvmtl_vk_init(void) {
    pthread_once(&g_vk_once, nvmtl_vk_initialize_once);
    return g_state == 1 ? 0 : -1;
}
const char *nvmtl_vk_device_name(void) { return g_state == 1 ? g_name : "(vulkan down)"; }
void nvmtl_vk_limits(uint32_t *layers, uint32_t *shared_bytes, uint32_t wg[3], uint32_t *wg_inv, uint32_t *sm) {
    const bool initialized = atomic_load(&g_up_ns) != 0;
    if (layers) *layers = initialized ? g_lim.maxImageArrayLayers : 0;
    if (shared_bytes) *shared_bytes = initialized ? g_lim.maxComputeSharedMemorySize : 0;
    if (wg) {
        wg[0] = initialized ? g_lim.maxComputeWorkGroupSize[0] : 0;
        wg[1] = initialized ? g_lim.maxComputeWorkGroupSize[1] : 0;
        wg[2] = initialized ? g_lim.maxComputeWorkGroupSize[2] : 0;
    }
    if (wg_inv) *wg_inv = initialized ? g_lim.maxComputeWorkGroupInvocations : 0;
    if (sm) *sm = initialized ? g_sm_count : 0;
}

void nvmtl_vk_pubcaps(uint32_t *color_samples, uint32_t *depth_samples, uint64_t *max_storage_range, uint64_t *linear_align) {
    int up = g_state == 1;
    if (color_samples) *color_samples = up ? (uint32_t)(g_lim.framebufferColorSampleCounts & g_lim.sampledImageColorSampleCounts) : 0;
    if (depth_samples) *depth_samples = up ? (uint32_t)(g_lim.framebufferDepthSampleCounts & g_lim.sampledImageDepthSampleCounts) : 0;
    if (max_storage_range) *max_storage_range = up ? (uint64_t)g_lim.maxStorageBufferRange : 0;
    if (linear_align) {
        uint64_t a = up ? (uint64_t)g_lim.optimalBufferCopyRowPitchAlignment : 0;
        uint64_t t = up ? (uint64_t)g_lim.minTexelBufferOffsetAlignment : 0;
        *linear_align = a > t ? a : t;
    }
}

static int memtype(uint32_t bits, VkMemoryPropertyFlags want)
{
    if (want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
        for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want
                && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)i;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_memp.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

#define NVMTL_POOL_BLOCK (32u << 20)
#define NVMTL_POOL_MAX   (4u << 20)
#define NVMTL_POOL_KEEP  2
static size_t g_bar1_bytes; static int g_bar1_off;
static int bar1_on(void)
{
    static int env = -1;
    if (env < 0) { const char *e = getenv("NVMTL_SHARED_VRAM"); env = nvmtl_shared_vram_enabled(e, getenv("NVMTL_WS_SHARED_VRAM"), getprogname());
        if (!env) nvlog("vk: shared-in-VRAM off - Shared stays in system RAM at every size (batch 56 default; NVMTL_SHARED_VRAM=1 opts in)"); }
    return env;
}
static int bar1_memtype(uint32_t bits, VkDeviceSize size)
{
    if (g_bar1_off) return -1;
    if (!bar1_on()) { g_bar1_off = 1; return -1; }
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) {
        if (!(bits & (1u << i)) || (g_memp.memoryTypes[i].propertyFlags & want) != want) continue;
        VkDeviceSize heap = g_memp.memoryHeaps[g_memp.memoryTypes[i].heapIndex].size;
        VkDeviceSize budget = heap > (256ull << 20) ? heap - (256ull << 20) : 0;
        { static long long cap = -2; if (cap == -2) { const char *e = getenv("NVMTL_SHARED_VRAM_BUDGET_MB"); cap = (e && *e) ? atoll(e) : -1; }
          if (cap >= 0 && ((VkDeviceSize)cap << 20) < budget) budget = (VkDeviceSize)cap << 20; }
        { static int said; if (!said++) nvlog("vk: shared-in-VRAM: memory type %u flags 0x%x heap %u of %llu MB, budget %llu MB",
              i, g_memp.memoryTypes[i].propertyFlags, g_memp.memoryTypes[i].heapIndex, (unsigned long long)(heap >> 20), (unsigned long long)(budget >> 20)); }
        if (g_bar1_bytes + size > budget) { static int full; if (!full++) nvlog("vk: shared-in-VRAM budget full (%zu + %llu > %llu bytes) - system RAM from here", g_bar1_bytes, (unsigned long long)size, (unsigned long long)budget); return -1; }
        return (int)i;
    }
    { static int said; if (!said++) nvlog("vk: shared-in-VRAM: no DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT type in bits 0x%x", bits); }
    return -1;
}
static int  pool_buffer_create(size_t size, nvk_buffer *out);
static int  pool_buffer_create_in(int vram, size_t size, nvk_buffer *out);
static int  vpool_on(void);
static void pool_buffer_release(nvk_buffer *b);
static int  private_pool_on(void);
static int  private_pool_buffer_create(size_t size, nvk_buffer *out);
static int  image_pool_bind(nvk_image *out);
static void image_pool_release(nvk_image *out);
#define NVMTL_BUFPARK_N     32
#define NVMTL_BUFPARK_BYTES (1024ull << 20)
#define NVMTL_BUFPARK_MAX1  (512ull << 20)
#define NVMTL_BUFPARK_AGE_NS (5000000000ull)   /* parked memory (system RAM is wired) is let go after 5 s unused */
static pthread_mutex_t g_bpark_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_bpark[NVMTL_BUFPARK_N];
static unsigned g_bpark_n;
static uint64_t g_bpark_bytes;
static _Atomic uint64_t g_bpark_parked, g_bpark_reused, g_bpark_evicted, g_bpark_drained;
static int bpark_on(void)
{
    static int on = -1;
    if (on < 0) { on = !getenv("NVMTL_NO_BUFREUSE");
        nvlog("buffer park: %s (NVMTL_NO_BUFREUSE=%s)", on ? "a dead MTLBuffer's memory is reused by the next create of its exact size and placement"
              : "OFF - every dead buffer is freed", getenv("NVMTL_NO_BUFREUSE") ?: "unset"); }
    return on;
}
static int bpark_kind(const nvk_buffer *b) { return b->bar1 ? 2 : b->map ? 1 : 0; }
static void bpark_census(const char *what)
{
    const uint64_t n = atomic_load(&g_bpark_parked) + atomic_load(&g_bpark_reused);
    if (n & (n - 1)) return;
    nvlog("buffer park (%s): %llu parked, %llu reused, %llu evicted, %llu drained; %u held, %llu bytes", what,
          (unsigned long long)atomic_load(&g_bpark_parked), (unsigned long long)atomic_load(&g_bpark_reused),
          (unsigned long long)atomic_load(&g_bpark_evicted), (unsigned long long)atomic_load(&g_bpark_drained),
          g_bpark_n, (unsigned long long)g_bpark_bytes);
}
static void bpark_free(nvk_buffer *b)
{
    nvmtl_fx_note_buffer_gone(b, NVMTL_FX_PARKED);
    nvmtl_live_remove(b);
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->map && pvkUnmapMemory) pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem);
    if (b->bar1) g_bar1_bytes -= b->alloc;
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc;
    // The park holds device-local memory, so draining it has to be visible to the gate.
    if (!b->map && !b->bar1) nvmtl_vk_budget_discharge(b->alloc);
    memset(b, 0, sizeof *b);
}
static int bpark_take(size_t size, int host_visible, nvk_buffer *out)
{
    if (!bpark_on()) return -1;
    const int want = host_visible == 2 ? 2 : host_visible ? 1 : 0;
    int hit = -1; nvk_buffer got;
    pthread_mutex_lock(&g_bpark_lock);
    for (unsigned k = g_bpark_n; k-- > 0; ) {
        const int kind = bpark_kind(&g_bpark[k]);
        if (g_bpark[k].size == size && (kind == want || (want == 2 && kind == 1 && g_bar1_off))) { hit = (int)k; break; } }
    if (hit >= 0) {
        got = g_bpark[hit]; g_bpark_bytes -= got.alloc;
        memmove(&g_bpark[hit], &g_bpark[hit + 1], (g_bpark_n - (unsigned)hit - 1) * sizeof got); g_bpark_n--;
    }
    pthread_mutex_unlock(&g_bpark_lock);
    if (hit < 0) return -1;
    *out = got; g_buf_made++;
    out->fresh = 0;   // recycled memory holds the last owner's bytes: it is cleared like any other
    atomic_fetch_add(&g_bpark_reused, 1); bpark_census("reuse");
    return 0;
}
static void bpark_drain_private(void)
{
    nvk_buffer out[NVMTL_BUFPARK_N]; unsigned nout = 0;
    pthread_mutex_lock(&g_bpark_lock);
    unsigned w = 0;
    for (unsigned k = 0; k < g_bpark_n; k++) {
        if (bpark_kind(&g_bpark[k]) == 0) { g_bpark_bytes -= g_bpark[k].alloc; out[nout++] = g_bpark[k]; }
        else g_bpark[w++] = g_bpark[k]; }
    g_bpark_n = w;
    pthread_mutex_unlock(&g_bpark_lock);
    for (unsigned k = 0; k < nout; k++) bpark_free(&out[k]);
    if (nout) { atomic_fetch_add(&g_bpark_drained, nout);
        nvlog("buffer park: VRAM wall refused - drained %u parked Private buffers", nout); }
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out);
static pthread_mutex_t nvmtl_submit_mutex;
static uint64_t g_res3_made, g_res3_madesys, g_res3_off, g_res3_on, g_res3_off_b, g_res3_on_b;
void nvmtl_vk_res3_stats(uint64_t out[6]) { out[0] = g_res3_made; out[1] = g_res3_madesys; out[2] = g_res3_off; out[3] = g_res3_on;
    out[4] = g_res3_off_b >> 20; out[5] = g_res3_on_b >> 20; }
static int nvmtl_vk_sparse_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SPARSE_BUF"), *r = getenv("NVMTL_NO_RES2");
        on = g_sparse && g_qsparse && !(e && e[0] == '1') && !(r && r[0] == '1');
        nvlog("residency (res3): Private buffers >= 1 MiB %s (NVK sparse bind %s, queue sparse %s, NVMTL_NO_SPARSE_BUF=%s)",
              on ? "get a STABLE GPU address whose memory pages" : "as before (fixed memory)",
              g_sparse ? "present" : "ABSENT", g_qsparse ? "yes" : "no", e ? e : "unset");
    }
    return on;
}
// Outcomes of a sparse bind. The only distinction that is true of this backend is whether the batch
// ever reached the queue:
//   NOT_SUBMITTED - we never called vkQueueBindSparse (no fence, or the backend is already down), so
//                   nothing changed and the range still holds what it held before.
//   FAILED        - the batch was submitted and did not succeed. Two things follow, and both matter:
//                   nvkmd_nvrm_bind_ctx_bind applies the binds IN ORDER and returns on the first
//                   failure, so an unbind may already have been applied; and nvk_queue_submit turns a
//                   failed bind into vk_queue_set_lost("Bind operation failed"), which means every
//                   later submit on this queue returns VK_ERROR_DEVICE_LOST. res3 binds on g_queue,
//                   the same queue every command buffer uses, so after this the process is finished -
//                   there is no repair to attempt and nothing useful left to submit.
// Both failures are non-zero, so a caller that only tests for failure keeps working.
#define NVMTL_SPARSE_OK            0
#define NVMTL_SPARSE_NOT_SUBMITTED 1
#define NVMTL_SPARSE_FAILED        2
static int nvmtl_vk_sparse_bind(VkBuffer b, int unbind_first, VkDeviceMemory mem, VkDeviceSize size)
{
    VkSparseMemoryBind mb[2]; uint32_t n = 0;
    if (unbind_first) mb[n++] = (VkSparseMemoryBind){ 0, size, VK_NULL_HANDLE, 0, 0 };
    if (mem) mb[n++] = (VkSparseMemoryBind){ 0, size, mem, 0, 0 };
    VkSparseBufferMemoryBindInfo bbi = { b, n, mb };
    VkBindSparseInfo bsi = { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 1, &bbi, 0, NULL, 0, NULL, 0, NULL };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 }; VkFence f = VK_NULL_HANDLE;
    if (pvkCreateFence(g_dev, &fci, NULL, &f) != VK_SUCCESS) return NVMTL_SPARSE_NOT_SUBMITTED;
    if (g_state != 1) { pvkDestroyFence(g_dev, f, NULL); return NVMTL_SPARSE_NOT_SUBMITTED; }
    pthread_mutex_lock(&nvmtl_submit_mutex);
    // NVK performs sparse binds on the CPU the moment they are submitted, without waiting for the GPU,
    // so an unbind would pull pages out from under any command buffer still executing on this queue.
    // The migrate's copy only orders the work submitted before it; another thread can submit work
    // that uses this buffer's (stable) address after the copy and before this bind. Draining the
    // queue here, under the lock every command-buffer submit takes, closes that window. (The dummy
    // zero-fill submits without this lock, so it is not excluded; it writes textures, never this
    // buffer's range.) The lock is recursive, so a migrate on a thread already holding it would not be
    // serialised; today migrates run only from the residency pass, outside any submit. The drain is an empty
    // submit with a fence and a bounded wait rather than vkQueueWaitIdle, because a hung channel would
    // otherwise hold this lock - and with it every encoder thread - forever. Metal event waits cannot
    // deadlock it: a part that waits on an event is only submitted after the event is signalled.
    if (unbind_first) {
        VkFence d = VK_NULL_HANDLE;
        VkResult dr = pvkCreateFence(g_dev, &fci, NULL, &d);
        if (dr == VK_SUCCESS) dr = pvkQueueSubmit(g_queue, 0, NULL, d);
        if (dr == VK_SUCCESS) dr = pvkWaitForFences(g_dev, 1, &d, VK_TRUE, 2000000000ull);
        if (d) pvkDestroyFence(g_dev, d, NULL);
        if (dr != VK_SUCCESS) {
            pthread_mutex_unlock(&nvmtl_submit_mutex);
            pvkDestroyFence(g_dev, f, NULL);
            nvlog("residency (res3): the queue did not drain before an unbind (%d) - the bind was not submitted, nothing changed", dr);
            return NVMTL_SPARSE_NOT_SUBMITTED;
        }
    }
    VkResult r = pvkQueueBindSparse(g_queue, 1, &bsi, f);
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    int outcome, refused = r != VK_SUCCESS;
    if (refused) outcome = NVMTL_SPARSE_FAILED;
    else {
        r = pvkWaitForFences(g_dev, 1, &f, VK_TRUE, 5000000000ull);
        outcome = r == VK_SUCCESS ? NVMTL_SPARSE_OK : NVMTL_SPARSE_FAILED;
    }
    pvkDestroyFence(g_dev, f, NULL);
    // Say only what is known. A bind that failed - reported by vkQueueBindSparse itself, or as
    // DEVICE_LOST on the fence when the runtime submits on a worker thread - failed part way: the bound
    // state is indeterminate and NVK has marked the queue lost. A fence that merely timed out after an
    // accepted batch leaves the bound state unknown, but says nothing about the queue.
    const int lost = refused || r == VK_ERROR_DEVICE_LOST;
    if (outcome != NVMTL_SPARSE_OK)
        nvlog("residency (res3): vkQueueBindSparse(%s%s, %llu MB) -> %d, %s", unbind_first ? "unbind + " : "",
              mem ? "bind" : "nothing", (unsigned long long)(size >> 20), r,
              lost ? "the bind failed after submission: the bound state is indeterminate and NVK marks the "
                     "queue lost, so later submits on it return DEVICE_LOST"
                   : "accepted, but its fence did not signal: the bound state is unknown");
    return outcome;
}
static int nvmtl_vk_sysmem_type(uint32_t bits)
{
    for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
        if ((bits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return (int)k;
    return -1;
}
static int nvmtl_vk_buffer_create_sparse(size_t size, nvk_buffer *out)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, VK_BUFFER_CREATE_SPARSE_BINDING_BIT, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
    uint64_t bfree = 0, bbud = 0, bused = 0; int bmeas = 0;
    int sys = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, 0 };
    VkDeviceMemory m = VK_NULL_HANDLE; VkResult ar = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!sys) { int mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS) { int mt = nvmtl_vk_sysmem_type(mr.memoryTypeBits); sys = 1;
                            if (mt >= 0) { mai.memoryTypeIndex = (uint32_t)mt; ar = pvkAllocateMemory(g_dev, &mai, NULL, &m); } }
    if (ar != VK_SUCCESS || nvmtl_vk_sparse_bind(b, 0, m, mr.size)) {
        if (m) pvkFreeMemory(g_dev, m, NULL);
        pvkDestroyBuffer(g_dev, b, NULL);
        static unsigned n; if (n++ < 4) nvlog("residency (res3): a %zu-byte stable-address buffer was refused (alloc %d) - the old path", size, ar);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = size; out->alloc = mr.size; out->sparse = 1; out->sysmem = sys;
    g_alloc_bytes += mr.size; g_buf_made++; g_res3_made++;
    if (!sys) nvmtl_vk_budget_charge(mr.size);
    else { g_res3_madesys++; g_buf_vram_refused++;
           nvlog("vk: private buffer of %zu bytes REFUSED VRAM (our soft gate) -> system memory under a stable address (res3): %llu MB free, "
                 "heapUsage %llu of budget %llu MB, %llu refused so far", size, (unsigned long long)(bfree >> 20),
                 (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20), (unsigned long long)g_buf_vram_refused); }
    return 0;
}

int nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_buffer pending = {0};
    const int r = nvmtl_vk_buffer_create_body(size, host_visible, &pending);
    if (r) {
        if (pending.buf) pvkDestroyBuffer(g_dev, (VkBuffer)pending.buf, NULL);
        if (pending.mem) {
            if (pending.map) pvkUnmapMemory(g_dev, (VkDeviceMemory)pending.mem);
            pvkFreeMemory(g_dev, (VkDeviceMemory)pending.mem, NULL);
            if (!host_visible) g_budget_stale = 1;
        }
        memset(out, 0, sizeof *out);
    } else { *out = pending; nvmtl_live_add(out, out->pool ? NVMTL_LV_POOLED : NVMTL_LV_BUFFER); }
    nvmtl_perf_note(r == 0 && out->pool ? NVP_BUFPOOL : NVP_BUFNEW, t0, size);
    return r;
}
static int nvmtl_vk_buffer_create_body(size_t size, int host_visible, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->size = size;
    if (!host_visible && size <= NVMTL_POOL_MAX && private_pool_on() && private_pool_buffer_create(size, out) == 0) return 0;
    if (host_visible == 2 && size <= NVMTL_POOL_MAX && vpool_on() && pool_buffer_create_in(1, size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (host_visible && size <= NVMTL_POOL_MAX && pool_buffer_create(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (bpark_take(size, host_visible, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    if (!host_visible && size >= (1u << 20) && nvmtl_vk_sparse_on() && nvmtl_vk_buffer_create_sparse(size, out) == 0) return 0;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    int mt = memtype(mr.memoryTypeBits, host_visible
        ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type for buffer (host_visible=%d)", host_visible); return -1; }
    if (host_visible == 2 && size > NVMTL_POOL_MAX) { int bt = bar1_memtype(mr.memoryTypeBits, mr.size); if (bt >= 0) {
        VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
        VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, mr.size + nvmtl_buf_guard(), (uint32_t)bt };
        VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
        VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
        VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
        VkResult r3 = r2 == VK_SUCCESS ? pvkBindBufferMemory(g_dev, out->buf, bm, 0) : r2;
        if (r3 == VK_SUCCESS) {
            out->mem = bm; out->map = bp; out->alloc = mr.size; out->bar1 = 1; out->mtype1 = bt + 1; g_alloc_bytes += mr.size; g_bar1_bytes += mr.size; g_buf_made++;
            { static int said; if (!said++) nvlog("vk: shared buffer of %zu bytes placed in VRAM through BAR1 (type %d)", size, bt); }
            return 0; }
        if (bp) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("vk: shared-in-VRAM REFUSED (alloc %d, map %d, bind %d) at %zu BAR bytes - system RAM for this process", r1, r2, r3, g_bar1_bytes); } }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size + nvmtl_buf_guard(), (uint32_t)mt };
    if (!host_visible) {
        uint64_t bbud = 0, bused = 0, bfree = 0; int bmeas = 0;
        int bgate = nvmtl_vk_vram_wall(mr.size, &bfree, &bbud, &bused, &bmeas);
        VkResult br = bgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                            : nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem);
        if (br != VK_SUCCESS) {
            g_buf_vram_refused++;
            bpark_drain_private();
            nvlog("vk: private buffer of %zu bytes REFUSED VRAM (%s) -> %d: %llu MB free, %llu MB headroom, "
                  "heapUsage %llu of budget %llu MB (%s), %llu buffers live, %llu refused so far "
                  "- the caller places it in system memory",
                  size, bgate ? "our soft gate" : "RM refused it", br,
                  (unsigned long long)(bfree >> 20), (unsigned long long)(nvmtl_vk_headroom_eff(bbud, bmeas) >> 20),
                  (unsigned long long)(bused >> 20), (unsigned long long)(bbud >> 20),
                  bmeas ? "measured" : "estimated",
                  (unsigned long long)(g_buf_made - g_buf_gone),
                  (unsigned long long)g_buf_vram_refused);
            return -1;
        }
    } else VKCK(nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem), "vkAllocateMemory(buffer)");
    out->alloc = mr.size; out->mtype1 = mt + 1;
    if (!host_visible) nvmtl_vk_budget_charge(mr.size);
    VKCK(pvkBindBufferMemory(g_dev, out->buf, out->mem, 0), "vkBindBufferMemory");
    if (host_visible) { VkResult mr_ = pvkMapMemory(g_dev, out->mem, 0, VK_WHOLE_SIZE, 0, &out->map); if (mr_ != VK_SUCCESS) {
        nvlog("vk: vkMapMemory -> %d with %llu buffers live (%llu made, %llu gone), %zu bytes allocated, memory type %d", mr_,
              (unsigned long long)(g_buf_made - g_buf_gone), (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, g_alloc_bytes, mt);
        return -1; } }
    g_alloc_bytes += mr.size;
    g_buf_made++;
    if (host_visible && out->map) out->fresh = 1;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    { static int said[2]; if (!said[!!host_visible]) { said[!!host_visible] = 1;
        nvlog("vk: buffers (host_visible=%d) take memory type %d flags 0x%x heap %u", host_visible, mt,
              g_memp.memoryTypes[mt].propertyFlags, g_memp.memoryTypes[mt].heapIndex); } }
    return 0;
}

size_t nvmtl_vk_host_import_align(void) { return g_host_align; }
const char *nvmtl_image_ident(const void *addr, char *out, size_t n)
{
    Dl_info di;
    if (!out || !n) return "";
    snprintf(out, n, "?");
    if (!addr || !dladdr(addr, &di) || !di.dli_fbase) return out;
    const char *path = di.dli_fname ? di.dli_fname : "?";
    const struct mach_header_64 *mh = (const struct mach_header_64 *)di.dli_fbase;
    if (mh->magic != MH_MAGIC_64) { snprintf(out, n, "not-64-bit %s", path); return out; }
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds && lc->cmdsize; i++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_UUID) continue;
        const uint8_t *u = ((const struct uuid_command *)lc)->uuid;
        snprintf(out, n, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X %s", u[0], u[1], u[2], u[3], u[4], u[5],
                 u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], path);
        return out;
    }
    snprintf(out, n, "no-uuid %s", path);
    return out;
}

int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    if (!g_host_import || !pvkGetMemoryHostPointerPropertiesEXT || !g_host_align || !ptr || !size) return -1;
    if (((uintptr_t)ptr & (g_host_align - 1)) || (size & (g_host_align - 1))) {
        static int said; if (!said++) nvlog("vk: host-pointer import refused — ptr %p / size %zu are not both a multiple of %zu; that buffer is COPIED",
                                            ptr, size, g_host_align);
        return -1;
    }
    VkMemoryHostPointerPropertiesEXT mhp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, NULL, 0 };
    if (pvkGetMemoryHostPointerPropertiesEXT(g_dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &mhp) != VK_SUCCESS
        || !mhp.memoryTypeBits) { nvlog("vk: this pointer reports no importable memory type"); return -1; }
    out->size = size;
    VkExternalMemoryBufferCreateInfo emb = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    if (nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf) != VK_SUCCESS) {
        nvlog("vk: vkCreateBuffer refused an external-memory buffer of %zu bytes", size); out->buf = NULL; return -1; }
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)out->buf, &mr);
    int mt = memtype(mr.memoryTypeBits & mhp.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) { nvlog("vk: no host-visible memory type is both importable and valid for this buffer");
                  pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                       VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &mafi,
                                             VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, size, (uint32_t)mt };
    const VkResult imported = nvmtl_opaque_AllocateMemory(g_dev, &mai, NULL, &out->mem);
    if (imported != VK_SUCCESS) {
        // result code, the alignment the driver demands and where this pointer sits in a page: #667 only had the pointer
        nvlog("vk: vkAllocateMemory refused the imported host pointer %p (%zu bytes, memory type %d, VkResult %d, required alignment %zu, "
              "offset in page 0x%lx)", ptr, size, mt, (int)imported, (size_t)g_host_align, (unsigned long)((uintptr_t)ptr & 0xfff));
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); out->buf = NULL; out->mem = NULL; return -1; }
    if (pvkBindBufferMemory(g_dev, (VkBuffer)out->buf, (VkDeviceMemory)out->mem, 0) != VK_SUCCESS) {
        nvlog("vk: vkBindBufferMemory refused the imported allocation");
        pvkFreeMemory(g_dev, (VkDeviceMemory)out->mem, NULL); pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL);
        out->buf = NULL; out->mem = NULL; return -1; }
    out->map = ptr; out->alloc = size; out->imported = 1; out->mtype1 = mt + 1;
    g_alloc_bytes += size; g_buf_made++;
    nvmtl_live_add(out, NVMTL_LV_IMPORTED);
    { static int said; if (!said++) nvlog("vk: imported the caller's pages as device memory — %zu bytes at %p, memory type %d", size, ptr, mt); }
    return 0;
}

static pthread_key_t g_stage_key; static pthread_once_t g_stage_once = PTHREAD_ONCE_INIT;
static void nvmtl_stage_free(void *p) { nvk_buffer *b = p; nvmtl_vk_buffer_destroy(b); free(b); }
static void nvmtl_stage_key_make(void) { if (pthread_key_create(&g_stage_key, nvmtl_stage_free)) nvlog("stage: pthread_key_create FAILED"); }
static int nvmtl_vk_stage(nvk_queue *q, size_t size, nvk_buffer *out)
{
    (void)q; pthread_once(&g_stage_once, nvmtl_stage_key_make);
    nvk_buffer *s = pthread_getspecific(g_stage_key);
    if (!s) { s = calloc(1, sizeof *s); if (!s) return -1; if (pthread_setspecific(g_stage_key, s)) { free(s); nvlog("stage: pthread_setspecific FAILED"); return -1; } }
    if (s->buf && s->size >= size) { *out = *s; return 0; }
    nvmtl_vk_buffer_destroy(s); memset(s, 0, sizeof *s);
    if (nvmtl_vk_buffer_create(size, 1, s)) { memset(s, 0, sizeof *s); return -1; }
    *out = *s;
    return 0;
}

int nvmtl_vk_format_is_storage(uint32_t vkfmt)
{
    if (nvmtl_vk_init()) return 0;
    // The instance dispatch is published by nvmtl_vk_init's pthread_once. A
    // separate tried flag could become visible before its function pointer,
    // incorrectly stripping storage usage from textures created on other threads.
    VkFormatProperties fpz; memset(&fpz, 0, sizeof fpz);
    pvkGetPhysicalDeviceFormatProperties(g_pdev, (VkFormat)vkfmt, &fpz);
    return (fpz.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
}
static int nvmtl_vk_cube_compat(uint32_t mtl_type, uint32_t w, uint32_t h, uint32_t layers)
{ return mtl_type == 3 && w == h && w <= 0x8000 && layers >= 6; }
static uint32_t nvmtl_vk_srgb_pair(uint32_t f)
{
    switch (f) {
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB;                          case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB;                      case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;              case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;              case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return 0;
    }
}

/*
 * The formats a texture may be viewed as, grouped by bytes per pixel.
 *
 * Metal allows newTextureViewWithPixelFormat: between any two formats of the same size, for a
 * buffer-backed texture as much as for an ordinary one, and rejects a format of a different size.
 * An ordinary image here already carries every such view, because it is created with
 * VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT and no format list, which permits all compatible formats. A
 * buffer alias has to name its formats instead, since a DRM-format-modifier image that is mutable
 * is required to carry a VkImageFormatListCreateInfo. Naming only the format's sRGB counterpart
 * refused every other view Metal allows, which leaves a client that views a BGRA8Unorm surface as
 * RGBA8Unorm - screen capture does exactly that - with no texture at all.
 *
 * These are the uncompressed formats this driver maps a MTLPixelFormat to. A format it does not
 * map cannot be asked for, and a buffer alias of a block-compressed format is refused earlier.
 */
static const VkFormat nvmtl_vk_view1[] = {
    VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, VK_FORMAT_R8_SNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT,
};
static const VkFormat nvmtl_vk_view2[] = {
    VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16_SINT, VK_FORMAT_R16_SFLOAT,
    VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8_SINT,
};
static const VkFormat nvmtl_vk_view4[] = {
    VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_SFLOAT,
    VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT,
    VK_FORMAT_R16G16_SFLOAT,
    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SNORM,
    VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT,
    VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32,
    VK_FORMAT_A2R10G10B10_UNORM_PACK32,
    VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
};
static const VkFormat nvmtl_vk_view8[] = {
    VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_SFLOAT,
    VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT,
    VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SFLOAT,
};
static const VkFormat nvmtl_vk_view16[] = {
    VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT,
};

/* The group a texture of this many bytes per pixel belongs to. The mask kept on an image is
   relative to the group its own size selects, so 32 bits is always enough for it. */
static uint32_t nvmtl_vk_view_group(uint32_t bpp, const VkFormat **out)
{
    switch (bpp) {
        case 1:  *out = nvmtl_vk_view1;  return (uint32_t)(sizeof nvmtl_vk_view1  / sizeof *nvmtl_vk_view1);
        case 2:  *out = nvmtl_vk_view2;  return (uint32_t)(sizeof nvmtl_vk_view2  / sizeof *nvmtl_vk_view2);
        case 4:  *out = nvmtl_vk_view4;  return (uint32_t)(sizeof nvmtl_vk_view4  / sizeof *nvmtl_vk_view4);
        case 8:  *out = nvmtl_vk_view8;  return (uint32_t)(sizeof nvmtl_vk_view8  / sizeof *nvmtl_vk_view8);
        case 16: *out = nvmtl_vk_view16; return (uint32_t)(sizeof nvmtl_vk_view16 / sizeof *nvmtl_vk_view16);
        default: *out = NULL; return 0;
    }
}

/* Every format named in an image's format list has to support what the image itself is used for:
   naming one that does not makes the whole vkCreateImage fail, which costs the texture rather than
   one view of it. */
static VkFormatFeatureFlags nvmtl_vk_usage_features(VkImageUsageFlags u)
{
    VkFormatFeatureFlags f = 0;
    if (u & VK_IMAGE_USAGE_SAMPLED_BIT)          f |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (u & VK_IMAGE_USAGE_STORAGE_BIT)          f |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) f |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    if (u & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)     f |= VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    if (u & VK_IMAGE_USAGE_TRANSFER_DST_BIT)     f |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    return f;
}

/* Does the format list this image was created with carry vkfmt? A view of a format absent from the
   list is undefined, so a format that did not make it in stays refused. */
static int nvmtl_vk_view_listed(const nvk_image *img, uint32_t vkfmt)
{
    const VkFormat *tbl = NULL;
    const uint32_t n = nvmtl_vk_view_group(img->bpp, &tbl);
    for (uint32_t i = 0; i < n; i++)
        if ((uint32_t)tbl[i] == vkfmt) return (int)((img->vfl >> i) & 1u);
    return 0;
}
static int nvmtl_vk_3d_slice_ok(VkFormat fmt, VkImageUsageFlags usage)
{
    static PFN_vkGetPhysicalDeviceImageFormatProperties2 gif; static int tried;
    if (!tried) { tried = 1;
        gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        if (!gif) nvlog("vk: vkGetPhysicalDeviceImageFormatProperties2 is MISSING — no 3D texture can take a per-slice attachment view"); }
    if (!gif) return 0;
    VkPhysicalDeviceImageFormatInfo2 in = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, NULL, fmt,
        VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL, usage,
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT };
    VkImageFormatProperties2 props = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
    VkResult r = gif(g_pdev, &in, &props);
    static int said;
    if (r != VK_SUCCESS && said++ < 4)
        nvlog("vk: a 3D VkFormat %u usage 0x%x cannot take 2D_ARRAY_COMPATIBLE (VkResult %d) — its depthPlane attachments stay REFUSED",
              (unsigned)fmt, (unsigned)usage, (int)r);
    return r == VK_SUCCESS;
}
static void nvmtl_vk_image_mutable(VkImageCreateInfo *ici, nvk_image *out)
{
    ici->flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_2D && ici->samples == VK_SAMPLE_COUNT_1_BIT
        && nvmtl_vk_cube_compat(out->mtl_type, ici->extent.width, ici->extent.height, ici->arrayLayers))
        ici->flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (ici->imageType == VK_IMAGE_TYPE_3D && (ici->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici->format, ici->usage))
        ici->flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    out->vkflags = (uint32_t)ici->flags; out->usage = (uint32_t)ici->usage;
}
static int nvmtl_vk_view_guard(const nvk_image *img, uint32_t vkfmt, int a8, VkImageViewType vt, uint32_t levelCount,
                               VkImageViewUsageCreateInfo *uci, const char *who)
{
    const uint32_t t = img->mtl_type;
    int ok;
    switch (vt) {
        case VK_IMAGE_VIEW_TYPE_1D: case VK_IMAGE_VIEW_TYPE_1D_ARRAY: ok = t <= 1; break;
        case VK_IMAGE_VIEW_TYPE_2D: case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
            ok = (t >= 2 && t <= 6) || t == 8
              || (t == 7 && (img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT) && levelCount == 1); break;
        case VK_IMAGE_VIEW_TYPE_3D: ok = t == 7; break;
        case VK_IMAGE_VIEW_TYPE_CUBE: case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            ok = t == 5 || t == 6 || (img->vkflags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) != 0; break;
        default: ok = 0; break;
    }
    if (!ok) { nvlog("%s: view type %d of a textureType-%u image refused (NVK asserts on it)", who, (int)vt, t); return -1; }
    if (vkfmt == img->fmt) return 0;
    if (!(img->vkflags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
        nvlog("%s: view format %u of a format-%u image that is not mutable (depth / buffer texture) refused", who, vkfmt, img->fmt); return -1; }
    if (img->vfl && !nvmtl_vk_view_listed(img, vkfmt)) {
        nvlog("%s: view format %u of a buffer texture (format %u, %u B) refused - its image's format list (mask 0x%x) does not carry it",
              who, vkfmt, img->fmt, img->bpp, img->vfl); return -1; }
    uint32_t bw = 1, bh = 1, bb = 0;
    if (img->bw > 1 && !nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb) && levelCount != 1) {
        nvlog("%s: uncompressed view of a block-compressed image over %u levels refused (NVK allows 1)", who, levelCount); return -1; }
    if (!(img->usage & VK_IMAGE_USAGE_STORAGE_BIT) || (!a8 && nvmtl_vk_format_is_storage(vkfmt))) return 0;
    *uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
                                         (VkImageUsageFlags)((img->usage & ~(uint32_t)VK_IMAGE_USAGE_STORAGE_BIT)
                                             | ((img->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0)) };
    return 1;
}
static uint32_t nvmtl_spirv_stex_hi(const void *p, size_t n)
{
    enum { STEX0 = 480, NSTEX = 128 };
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4; uint32_t hi = 0;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t b = w[i + 3];
            if (b >= STEX0 && b < STEX0 + NSTEX && b - STEX0 + 1 > hi) hi = b - STEX0 + 1;
        }
        i += wc;
    }
    return hi;
}
int nvmtl_vk_image_create_mips(uint32_t w, uint32_t h, int bgra, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex(w, h, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 4, 0, mips, out);
}
int nvmtl_vk_image_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_image_create_ex2(w, h, vkfmt, bpp, a8, mips, 0, out);
}
int nvmtl_vk_image_create_ex2(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, nvk_image *out)
{
    return nvmtl_vk_image_create_typed(w, h, vkfmt, bpp, a8, mips, storage, 2, 1, out);
}
uint64_t nvmtl_vk_vram_bytes(void)
{
    uint64_t best = 0;
    for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
        if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) best = g_memp.memoryHeaps[i].size;
    return best;
}
void nvmtl_vk_mem_split(uint64_t *vram, uint64_t *sys) { if (vram) *vram = g_vram_bytes; if (sys) *sys = g_sys_bytes; }
static int nvmtl_vk_vram_budget(uint64_t *budget, uint64_t *used)
{
    static uint64_t cb, cu, when; static int measured;
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (!when || g_budget_stale || now - when > 50000000ull) {
        g_budget_stale = 0;
        uint32_t heap = 0; uint64_t best = 0;
        for (uint32_t i = 0; i < g_memp.memoryHeapCount; i++)
            if ((g_memp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && g_memp.memoryHeaps[i].size > best) { best = g_memp.memoryHeaps[i].size; heap = i; }
        measured = 0; cb = best * 7 / 10; cu = g_vram_bytes;
        if (g_budget_ext && pvkGetPhysicalDeviceMemoryProperties2) {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT b = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT, NULL, { 0 }, { 0 } };
            VkPhysicalDeviceMemoryProperties2 mp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b, { 0 } };
            pvkGetPhysicalDeviceMemoryProperties2(g_pdev, &mp);
            if (b.heapBudget[heap]) { cb = b.heapBudget[heap]; cu = b.heapUsage[heap]; measured = 1; }
        }
        when = now;
        g_budget_delta = 0;
    }
    *budget = cb; *used = cu; return measured;
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out);
uint64_t (*nvmtl_reclaim_hook)(uint64_t need);
void (*nvmtl_res2_pressure_hook)(uint64_t want);
uint64_t (*nvmtl_res2_evict_hook)(uint64_t want);
static uint64_t g_res2_evict_calls, g_res2_evict_won;
static int nvmtl_res2_evict_off(void) {
    static int off = -1;
    if (off < 0) { const char *e = getenv("NVMTL_NO_RES2_EVICT"); off = (e && *e && *e != '0') ? 1 : 0; }
    return off;
}
static __thread int t_in_reclaim;
static uint64_t g_res1_calls, g_res1_credit, g_res1_seen_free, g_res1_admit;
static int nvmtl_vk_vram_wall(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    uint64_t fv = 0, bd = 0, us = 0; int ms = 0;
    int gate = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
    if (fv > g_res1_seen_free) { uint64_t up = fv - g_res1_seen_free; g_res1_credit = g_res1_credit > up ? g_res1_credit - up : 0; }
    g_res1_seen_free = fv;
    if (gate && nvmtl_reclaim_hook && !t_in_reclaim) {
        const uint64_t head1 = nvmtl_vk_headroom_eff(bd, ms);
        uint64_t need = want + head1 > fv + g_res1_credit ? want + head1 - fv - g_res1_credit : 0;
        if (need) {
            t_in_reclaim = 1; g_res1_calls++;
            g_res1_credit += nvmtl_reclaim_hook(need);
            t_in_reclaim = 0;
        }
        if (ms && want + head1 <= fv + g_res1_credit) {
            g_res1_credit = g_res1_credit > want ? g_res1_credit - want : 0; g_res1_admit++; gate = 0;
            { static unsigned said; if (said++ < 8 || said % 1000 == 0)
                nvlog("residency (res1): %llu MB admitted to VRAM on purged bytes RM has not shown yet (free %llu MB, credit left %llu MB, %llu admitted)",
                      (unsigned long long)(want >> 20), (unsigned long long)(fv >> 20), (unsigned long long)(g_res1_credit >> 20),
                      (unsigned long long)g_res1_admit); }
        }
    }
    if (gate && nvmtl_res2_pressure_hook && !t_in_reclaim) nvmtl_res2_pressure_hook(want);
    if (gate && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(want);
        t_in_reclaim = 0;
        if (freed) {
            g_budget_stale = 1;
            const int g2 = nvmtl_vk_vram_wall0(want, &fv, &bd, &us, &ms);
            if (!g2) { gate = 0; g_res2_evict_won++;
                { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                    nvlog("residency (res2): evicted %llu MB on the allocating thread and ADMITTED a %llu MB "
                          "resource to VRAM (free now %llu MB; Apple's order - the newest wins the card; %llu admitted)",
                          (unsigned long long)(freed >> 20), (unsigned long long)(want >> 20),
                          (unsigned long long)(fv >> 20), (unsigned long long)g_res2_evict_won); } }
            g_res2_evict_calls++;
        }
    }
    if (freev_out) *freev_out = fv;
    if (bud_out) *bud_out = bd;
    if (used_out) *used_out = us;
    if (measured_out) *measured_out = ms;
    return gate;
}
static int nvmtl_vk_vram_wall0(uint64_t want, uint64_t *freev_out, uint64_t *bud_out, uint64_t *used_out, int *measured_out)
{
    uint64_t bud = 0, used = 0;
    int measured = nvmtl_vk_vram_budget(&bud, &used);
    uint64_t card = nvmtl_vk_vram_bytes();
    uint64_t inv = bud / 9 * 10;
    uint64_t freev = card;
    // Measured on this card: a budget of 7276 MB gives a free ceiling of 808 MB against a 1024 MB
    // headroom, so with heapUsage pinned at the budget EVERY allocation was refused - a zero-byte one
    // included - while ~800 MB of the card sat unused and the classes with no system-memory fallback
    // handed the app nil. Half the slack keeps a real reserve and makes this a ramp, not a wall.
    uint64_t head = nvmtl_vk_headroom_eff(bud, measured);
    int gate;
    if (!measured || !bud) {
        // A REAL free figure here, not the whole card. res1 computes its reclaim target from
        // *freev_out, and leaving `card` on this branch made its `need` collapse to zero while the gate
        // refused - so res1 was a no-op whenever the budget is unmeasured, and the refusal log printed
        // the whole card as "free" beside a refusal.
        // NOT quite the same predicate as the old `used + delta + want + head > bud`, in exactly one
        // corner, measured: when the budget is already overspent AND want == 0 AND head == 0 (which
        // needs NVMTL_VRAM_HEADROOM_MB=0), the old sum always exceeded bud and refused, while this
        // saturates freev to 0 and admits. Admitting a zero-byte request that asks for zero headroom is
        // the defensible answer, so the behaviour stands - but it is a change, not an identity.
        // And this form cannot WRAP: the old sum could overflow on a garbage heapUsage and admit.
        const uint64_t spent = used + g_budget_delta;
        freev = bud > spent ? bud - spent : 0;
        gate = (want + head > freev);
    }
    else if (inv >= card) gate = 0;
    else { freev = inv > used ? inv - used : 0;

           freev = freev > g_budget_delta ? freev - g_budget_delta : 0;
           gate = (want + head > freev); }
    if (freev_out) *freev_out = freev;
    if (bud_out) *bud_out = bud;
    if (used_out) *used_out = used;
    if (measured_out) *measured_out = measured;
    return gate;
}
// The working set the app is told to budget against. Default: the budget less the allocator's headroom and the
// non-image reserve, filled to NVMTL_WS_FILL_PCT (92%) - the figure every clean benchmark run advertised (5.7 GB of
// 8 GB on the measured card). NVMTL_WS_FULL=1 advertises the whole budget instead (min of budget and card), as the
// ray-tracing batch did: measured, that figure (6.5 GB) made the game size its heaps at 4.8 GB instead of
// 0.75 GB, VRAM read 6.2 GB used at the first image census, and the first scene frame's compute chain faulted at the
// same address in five runs; with the default figure the same stack ran the whole benchmark clean.
static int nvmtl_ws_full_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_WS_FULL"); on = e && e[0] == '1';
        if (on) nvlog("working set: advertising the whole budget (NVMTL_WS_FULL=1)"); }
    return on;
}
uint64_t nvmtl_vk_working_set(void)
{
    if (nvmtl_vk_init()) return nvmtl_ws_full_on() ? 0 : 2ull << 30;
    uint64_t card = nvmtl_vk_vram_bytes();
    uint64_t b = 0, u = 0;
    nvmtl_vk_vram_budget(&b, &u);
    if (nvmtl_ws_full_on()) {
        // The budget already includes this process's live resources. Subtracting its
        // buffers again turns the public total recommendation into a remaining quota.
        if (!card || !b) return 0;
        // NVK's process budget already reserves ten percent against thrashing.
        // Keep the allocator's separate headroom guard out of this total-resource API.
        return b < card ? b : card;
    }
    { static int res2 = -1; if (res2 < 0) { const char *e = getenv("NVMTL_NO_RES2"), *w = getenv("NVMTL_RES2_WS");
          res2 = !(w && w[0] == '0') && g_sparse && !(e && e[0] == '1'); }
      if (res2 && card) return card; }
    static long long ovr = -2; if (ovr == -2) { const char *e = getenv("NVMTL_VRAM_WS_NONIMAGE_MB"); ovr = (e && *e) ? atoll(e) : -1; }
    uint64_t nonimg = ovr >= 0 ? (uint64_t)ovr << 20 : NVMTL_VRAM_NONIMAGE;
    if (u > g_vram_bytes && u - g_vram_bytes > nonimg) nonimg = u - g_vram_bytes;
    uint64_t reserve = NVMTL_VRAM_HEADROOM + nonimg;
    uint64_t room = b > reserve ? b - reserve : 0;
    { static long long pct = -2; if (pct == -2) { const char *e = getenv("NVMTL_WS_FILL_PCT"); pct = (e && *e) ? atoll(e) : 92;
          if (pct < 50 || pct > 100) pct = 92; }
      room = room / 100 * (uint64_t)pct; }
    return room > (1ull << 30) ? room : (1ull << 30);
}
// What the app is told to budget against. The reserve belongs here and not in
// nvmtl_vk_working_set, because that value is also the driver's own notion of
// capacity: maxBufferLength is three quarters of it, and holding memory back
// from a recommendation must not shrink a limit the app may treat as a hard
// capability. Measured: a 1536 MB reserve took maxBufferLength from 4095 MB,
// where NVK's maxStorageBufferRange was the binding limit, down to 3597 MB.
uint64_t nvmtl_vk_recommended_working_set(void)
{
    uint64_t limit = nvmtl_vk_working_set();
    const uint64_t reserve = nvmtl_vk_ws_reserve(), card = nvmtl_vk_vram_bytes();
    // the cap: never more than the card less the reserve, whatever the budget reads at this moment
    const uint64_t cap = card > reserve ? card - reserve : 0;
    uint64_t b = 0, u = 0; nvmtl_vk_vram_budget(&b, &u);
    static int said;
    if (!said++) nvlog("working set: formula %llu MB (budget %llu MB, used %llu MB at the query), cap %llu MB (card %llu MB less %llu MB reserve) -> recommending %llu MB",
                       (unsigned long long)(limit >> 20), (unsigned long long)(b >> 20), (unsigned long long)(u >> 20),
                       (unsigned long long)(cap >> 20), (unsigned long long)(card >> 20), (unsigned long long)(reserve >> 20),
                       (unsigned long long)((cap && limit > cap ? cap : limit) >> 20));
    if (cap && limit > cap) limit = cap;
    return limit;
}

unsigned long long nvmtl_tex_objs_live(void);
unsigned long long nvmtl_tex_objs_released(void);
static void nvmtl_vk_image_census(void)
{
    if ((g_img_made & 0xFFF) == 0)
    { uint64_t bud = 0, used = 0; int m = nvmtl_vk_vram_budget(&bud, &used);
        nvlog("image accounting: VRAM images asked %llu MB, 64K-aligned %llu MB (+%llu waste); system images %llu -> %llu MB; all our allocations %llu MB (BAR1 %llu MB); NVK charges heap0 %llu MB -> NON-IMAGE %llu MB",
              (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_img_align >> 20),
              (unsigned long long)((g_img_align > g_vram_bytes ? g_img_align - g_vram_bytes : 0) >> 20),
              (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)(g_sys_align >> 20),
              (unsigned long long)(((uint64_t)g_alloc_bytes) >> 20), (unsigned long long)(g_bar1_bytes >> 20),
              (unsigned long long)(used >> 20),
              (unsigned long long)((used > g_img_align ? used - g_img_align : 0) >> 20));
        nvlog("image census: %llu made, %llu gone, %llu live; VRAM %llu MB, system memory %llu MB (%llu spilled); card %llu MB; budget %llu MB used %llu MB (%s); MTLTexture objects %llu live, %llu released",
              (unsigned long long)g_img_made, (unsigned long long)g_img_gone, (unsigned long long)(g_img_made - g_img_gone),
              (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20), (unsigned long long)g_spilled,
              (unsigned long long)(nvmtl_vk_vram_bytes() >> 20), (unsigned long long)(bud >> 20), (unsigned long long)(used >> 20), m ? "measured" : "estimated",
              nvmtl_tex_objs_live(), nvmtl_tex_objs_released()); }
}
static VkResult nvmtl_vk_alloc_image_mem(const VkMemoryRequirements *mr, VkDeviceMemory *mem, uint32_t *sysmem,
                                        const char *what, VkImage dedicated_image)
{
    *sysmem = 0;
    int mt = memtype(mr->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no device-local memory type for the %s image", what); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr->size, (uint32_t)mt };
    uint64_t bud = 0, used = 0, freev = 0; int measured = 0;
    int gate = nvmtl_vk_vram_wall(mr->size, &freev, &bud, &used, &measured);
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!gate) {
        if (dedicated_image != VK_NULL_HANDLE &&
            !(g_memp.memoryTypes[mt].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            const VkMemoryDedicatedAllocateInfo dedicated = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                .image = dedicated_image,
            };
            mai.pNext = &dedicated;
            r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
            mai.pNext = NULL;
        }
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
    }
    else nvlog("vk: soft VRAM gate: %llu MB free on the card, this %s image wants %llu MB + %llu MB headroom -> SYSTEM MEMORY (heapUsage %llu of budget %llu MB, %s)",
               (unsigned long long)(freev >> 20), what, (unsigned long long)(mr->size >> 20),
               (unsigned long long)(nvmtl_vk_headroom_eff(bud, measured) >> 20), (unsigned long long)(used >> 20),
               (unsigned long long)(bud >> 20), measured ? "measured" : "estimated");
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && nvmtl_res2_evict_hook && !t_in_reclaim && !nvmtl_res2_evict_off()) {
        t_in_reclaim = 1;
        const uint64_t freed = nvmtl_res2_evict_hook(mr->size | (1ull << 63));
        t_in_reclaim = 0;
        if (freed) {
            mai.memoryTypeIndex = (uint32_t)mt;
            r = pvkAllocateMemory(g_dev, &mai, NULL, mem);
            g_res2_evict_calls++; if (r == VK_SUCCESS) g_res2_evict_won++;
            { static unsigned said; if (said++ < 8 || said % 4096 == 0)
                nvlog("residency (res2): evicted %llu MB on the allocating thread for a %llu MB %s image -> %s "
                      "(%llu of %llu retries won the card)",
                      (unsigned long long)(freed >> 20), (unsigned long long)(mr->size >> 20), what,
                      r == VK_SUCCESS ? "VRAM" : "still system memory",
                      (unsigned long long)g_res2_evict_won, (unsigned long long)g_res2_evict_calls); }
        }
    }
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        int mt2 = -1;
        for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++)
            if ((mr->memoryTypeBits & (1u << i)) && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt2 = (int)i; break; }
        if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r = pvkAllocateMemory(g_dev, &mai, NULL, mem); if (r == VK_SUCCESS) *sysmem = 1; }
        if (r == VK_SUCCESS) { g_spilled++;
            if (nvmtl_purge_report_hook) nvmtl_purge_report_hook(what);
            nvlog("vk: %s image SPILLED to system memory (%s): images hold %llu MB VRAM + %llu MB system, heapUsage %llu MB, %llu MB free, %llu spilled so far",
                  what, gate ? "our soft gate" : "RM refused it",
                  (unsigned long long)(g_vram_bytes >> 20), (unsigned long long)(g_sys_bytes >> 20),
                  (unsigned long long)(used >> 20), (unsigned long long)(freev >> 20),
                  (unsigned long long)g_spilled); }
        else nvlog("vk: %s image: VRAM full and no system-memory type takes it (bits 0x%x) -> %d", what, mr->memoryTypeBits, r);
    }
    return r;
}
static VkResult nvmtl_alloc_opaque_image_mem(const VkMemoryRequirements *mr, void **out, uint32_t *sysmem,
                                            const char *what, VkImage dedicated_image)
{
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkResult result = nvmtl_vk_alloc_image_mem(mr, &memory, sysmem, what, dedicated_image);
    if (result == VK_SUCCESS) {
        *out = memory;
        if (!*sysmem) nvmtl_vk_budget_charge(mr->size);
    }
    return result;
}
static void nvmtl_failed_image(nvk_image *image)
{
    if (image->view) pvkDestroyImageView(g_dev, (VkImageView)image->view, NULL);
    if (image->img) pvkDestroyImage(g_dev, (VkImage)image->img, NULL);
    if (image->pool) image_pool_release(image);
    if (image->mem && !image->placed) {
        pvkFreeMemory(g_dev, (VkDeviceMemory)image->mem, NULL);

        if (!image->sysmem) g_budget_stale = 1;
    }
    memset(image, 0, sizeof *image);
}
static VkImageViewType nvmtl_vk_view_type_of(const nvk_image *img);
static void nvmtl_commit_image(nvk_image *image)
{
    if (image->pool) { if (image->sysmem) g_sys_bytes += image->alloc; else g_vram_bytes += image->alloc; }
    if (image->mem && !image->placed) {
        uint64_t aligned = (image->alloc + 65535ull) & ~65535ull;
        g_alloc_bytes += image->alloc;
        if (image->sysmem) { g_sys_bytes += image->alloc; g_sys_align += aligned; }
        else { g_vram_bytes += image->alloc; g_img_align += aligned; }
    }
    g_img_made++;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock);
        {   const void *bmem = image->mem; uint64_t boff = image->placed ? image->hz_off : image->pool ? image->poff : 0;
            const uint64_t bsize = image->placed ? image->hz_len : image->alloc;   // placed: the bound range inside the heap; else the image's own allocation
            uint64_t avail = 0;
            pthread_mutex_lock(&g_mm_lock); nvmtl_mb_find(&g_mb, image->img, &bmem, &boff);   // the bind the image got, whichever path made it
            { const nvmtl_mm_entry *me = nvmtl_mm_by_mem(&g_mm, bmem); if (me && !me->died && me->size > boff) avail = me->size - boff; }
            pthread_mutex_unlock(&g_mm_lock);
            const uint32_t id = nvmtl_im_add(&g_im, image->img, bmem, boff, bsize, image->view, image->w, image->h, image->fmt, image->storage, image->placed ? 1u : 0u, image->pool ? 1u : 0u, g_cmd_submitted);
            nvmtl_im_set_params(&g_im, id, image->layers ? image->layers : 1, image->mips ? image->mips : 1, image->vkflags, image->usage, image->samples, avail);
            nvmtl_vw_add_ex(&g_vw, image->view, image->img, nvmtl_vk_view_type_of(image) + 1, 0, image->layers ? image->layers : 1, 0, image->mips ? image->mips : 1);
            nvmtl_vw_tic_note(image->view);
            if (avail && bsize > avail) nvlog("image: UNDERSIZED BIND - a %ux%u fmt %u image (%u layers, %u mips) needs %llu bytes but its bind at offset %llu of a %llu-byte memory leaves %llu",
                                              image->w, image->h, image->fmt, image->layers, image->mips, (unsigned long long)bsize, (unsigned long long)boff, (unsigned long long)(boff + avail), (unsigned long long)avail); }
        pthread_mutex_unlock(&g_sl_lock);
    }
    nvmtl_vk_image_census();
}

static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out);
int nvmtl_vk_image_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out)
{
    return nvmtl_vk_image_create_ms_full(w, h, vkfmt, bpp, samples, 4, 1, out);
}
static int nvmtl_vk_image_create_ms_lifetime(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_ms_lifetime_body(w, h, vkfmt, bpp, samples, mtl_type, layers, dedicated, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
int nvmtl_vk_image_create_ms_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    return nvmtl_vk_image_create_ms_lifetime(w, h, vkfmt, bpp, samples, mtl_type, layers, false, out);
}
int nvmtl_vk_image_create_ms_target(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, int dedicated_target, nvk_image *out)
{
    return nvmtl_vk_image_create_ms_lifetime(w, h, vkfmt, bpp, samples, mtl_type, layers, dedicated_target != 0 && g_msaa_compression && !t_ms_storage, out);
}
static int nvmtl_vk_image_create_ms_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out)
{
    if (!w || !h || !layers || (mtl_type != 4 && mtl_type != 8) || (mtl_type == 4 && layers != 1)) return -1;
    if (samples != 2 && samples != 4 && samples != 8) { nvlog("image_create: sampleCount %u is not carried (2, 4, 8)", samples); return -1; }
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4; out->mtl_type = mtl_type; out->layers = layers; out->samples = samples;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt, { w, h, 1 }, 1, layers,
        (VkSampleCountFlagBits)samples, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (t_ms_storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(ms)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    VkImage dedicated_image = dedicated ? (VkImage)out->img : VK_NULL_HANDLE;
    VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "multisample", dedicated_image), "vkAllocateMemory(ms)");
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(ms)");
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)vkfmt,
        { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(ms)");
    nvlog("image_create: %ux%u %u-sample colour target", w, h, samples);
    return 0;
}
int nvmtl_vk_ms_storage_ok(void) { return g_ms_storage; }
int nvmtl_vk_sparse_textures_ok(void) { return g_sparse_img; }
// ticks per second of the GPU timestamps (0 when the device has none); queried once the device exists
uint64_t nvmtl_vk_timestamp_frequency(void) { return nvmtl_vk_init() ? 0 : nvmtl_ts_frequency((double)g_lim.timestampPeriod, g_timestamp_bits); }
// A 2D (array) image whose memory is bound block by block. Its requirements say where the mip tail starts.
int nvmtl_vk_image_create_sparse(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t mips, uint32_t layers, nvk_image *out)
{
    memset(out, 0, sizeof *out);
    if (!g_sparse_img || nvmtl_vk_init() || !w || !h || !layers) return -1;
    if (!mips) mips = 1;
    const uint32_t storage = nvmtl_vk_format_is_storage(vkfmt) ? 1u : 0u;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt,
        { w, h, 1 }, mips, layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE;
    if (pvkCreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) { nvlog("sparse image %ux%u format %u: vkCreateImage refused it", w, h, vkfmt); return -1; }
    uint32_t nreq = 0; pvkGetImageSparseMemoryRequirements(g_dev, img, &nreq, NULL);
    VkSparseImageMemoryRequirements req[8]; if (nreq > 8) nreq = 8;
    pvkGetImageSparseMemoryRequirements(g_dev, img, &nreq, req);
    int found = -1; for (uint32_t i = 0; i < nreq; i++) if (req[i].formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) { found = (int)i; break; }
    if (found < 0) { pvkDestroyImage(g_dev, img, NULL); nvlog("sparse image: the device reports no sparse requirements for format %u", vkfmt); return -1; }
    nvmtl_vk_sparse_info *si = calloc(1, sizeof *si);
    if (!si) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    const VkSparseImageMemoryRequirements *r = &req[found];
    si->gran[0] = r->formatProperties.imageGranularity.width; si->gran[1] = r->formatProperties.imageGranularity.height; si->gran[2] = r->formatProperties.imageGranularity.depth;
    si->first_tail = r->imageMipTailFirstLod; si->mips = mips; si->layers = layers; si->w = w; si->h = h;
    si->tail_size = r->imageMipTailSize; si->tail_offset = r->imageMipTailOffset; si->tail_stride = r->imageMipTailStride;
    si->single_tail = (r->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;
    {   PFN_vkGetPhysicalDeviceProperties gpp = (PFN_vkGetPhysicalDeviceProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceProperties");
        VkPhysicalDeviceProperties pp; memset(&pp, 0, sizeof pp); if (gpp) gpp(g_pdev, &pp);
        si->strict = pp.sparseProperties.residencyNonResidentStrict == VK_TRUE; }
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)vkfmt,
        { 0, 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, layers } };
    void *view = NULL;
    if (nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); free(si); return -1; }
    out->img = (void *)img; out->view = view; out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4; out->mtl_type = layers > 1 ? 3u : 2u;
    out->layers = layers; out->samples = 1; out->storage = storage; out->sparse = si;
    nvlog("sparse image: %ux%u format %u, %u level(s), block %ux%u, mip tail from level %u (%llu bytes)", w, h, vkfmt, mips, si->gran[0], si->gran[1], si->first_tail, (unsigned long long)si->tail_size);
    return 0;
}
// One batch of binds, waited for. An unbind drains the queue first, as the buffer path does: NVK applies sparse binds on the CPU at
// submission, and an unbind would pull pages from under work still running. A failed bind leaves the queue lost (see
// nvmtl_vk_sparse_bind); the caller is told and nothing is retried.
int nvmtl_vk_image_sparse_bind(nvk_image *img, void *mem, const nvmtl_vk_sparse_blk *blk, uint32_t n, uint64_t tail_mem_off, int bind_tail)
{
    nvmtl_vk_sparse_info *si = img ? (nvmtl_vk_sparse_info *)img->sparse : NULL;
    if (!si || !img->img || g_state != 1 || (!n && !bind_tail) || n > 4096) return NVMTL_SPARSE_NOT_SUBMITTED;
    VkSparseImageMemoryBind *mb = calloc(n ? n : 1, sizeof *mb); VkSparseMemoryBind tb;
    if (!mb) return NVMTL_SPARSE_NOT_SUBMITTED;
    for (uint32_t i = 0; i < n; i++)
        mb[i] = (VkSparseImageMemoryBind){ { VK_IMAGE_ASPECT_COLOR_BIT, blk[i].mip, blk[i].layer }, { (int32_t)blk[i].x, (int32_t)blk[i].y, (int32_t)blk[i].z },
                                           { blk[i].w, blk[i].h, blk[i].d }, (VkDeviceMemory)mem, mem ? blk[i].mem_off : 0, 0 };
    VkSparseImageMemoryBindInfo ibi = { (VkImage)img->img, n, mb };
    VkSparseImageOpaqueMemoryBindInfo obi = { (VkImage)img->img, 0, &tb };
    if (bind_tail) {
        if (si->single_tail) { tb = (VkSparseMemoryBind){ si->tail_offset, si->tail_size, (VkDeviceMemory)mem, mem ? tail_mem_off : 0, 0 }; obi.bindCount = 1; }
        else { free(mb); nvlog("sparse image: a per-layer mip tail is not carried"); return NVMTL_SPARSE_NOT_SUBMITTED; }
    }
    VkBindSparseInfo bsi = { VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, NULL, 0, NULL, 0, NULL, bind_tail ? 1u : 0u, bind_tail ? &obi : NULL, n ? 1u : 0u, n ? &ibi : NULL, 0, NULL };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 }; VkFence f = VK_NULL_HANDLE;
    if (pvkCreateFence(g_dev, &fci, NULL, &f) != VK_SUCCESS) { free(mb); return NVMTL_SPARSE_NOT_SUBMITTED; }
    pthread_mutex_lock(&nvmtl_submit_mutex);
    if (!mem) {   // an unbind: drain first
        VkFence d = VK_NULL_HANDLE; VkResult dr = pvkCreateFence(g_dev, &fci, NULL, &d);
        if (dr == VK_SUCCESS) dr = pvkQueueSubmit(g_queue, 0, NULL, d);
        if (dr == VK_SUCCESS) dr = pvkWaitForFences(g_dev, 1, &d, VK_TRUE, 2000000000ull);
        if (d) pvkDestroyFence(g_dev, d, NULL);
        if (dr != VK_SUCCESS) { pthread_mutex_unlock(&nvmtl_submit_mutex); pvkDestroyFence(g_dev, f, NULL); free(mb); nvlog("sparse image: the queue did not drain before an unbind (%d) - nothing changed", dr); return NVMTL_SPARSE_NOT_SUBMITTED; }
    }
    VkResult r = pvkQueueBindSparse(g_queue, 1, &bsi, f);
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    int outcome = NVMTL_SPARSE_OK;
    if (r != VK_SUCCESS) outcome = NVMTL_SPARSE_FAILED;
    else { r = pvkWaitForFences(g_dev, 1, &f, VK_TRUE, 5000000000ull); if (r != VK_SUCCESS) outcome = NVMTL_SPARSE_FAILED; }
    if (outcome != NVMTL_SPARSE_OK) nvlog("sparse image: vkQueueBindSparse(%u block(s)%s, %s) -> %d: the bound state is indeterminate", n, bind_tail ? " + mip tail" : "", mem ? "bind" : "unbind", r);
    pvkDestroyFence(g_dev, f, NULL); free(mb);
    return outcome;
}
// The texel shape of one sparse block for a format / dimensionality / sample count, as the device reports it. 0 on success.
int nvmtl_vk_sparse_granularity(uint32_t vkfmt, int is3d, uint32_t samples, uint32_t out[3])
{
    out[0] = out[1] = out[2] = 0;
    if (nvmtl_vk_init()) return -1;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties f = (PFN_vkGetPhysicalDeviceSparseImageFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceSparseImageFormatProperties");
    if (!f) return -1;
    VkSampleCountFlagBits sc = samples >= 8 ? VK_SAMPLE_COUNT_8_BIT : samples >= 4 ? VK_SAMPLE_COUNT_4_BIT : samples >= 2 ? VK_SAMPLE_COUNT_2_BIT : VK_SAMPLE_COUNT_1_BIT;
    uint32_t n = 0; f(g_pdev, (VkFormat)vkfmt, is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, sc, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_TILING_OPTIMAL, &n, NULL);
    if (!n) return -1;
    VkSparseImageFormatProperties props[8]; if (n > 8) n = 8;
    f(g_pdev, (VkFormat)vkfmt, is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, sc, VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_TILING_OPTIMAL, &n, props);
    for (uint32_t i = 0; i < n; i++) if (props[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
        const uint32_t g[3] = { props[i].imageGranularity.width, props[i].imageGranularity.height, props[i].imageGranularity.depth };
        nvmtl_sparse_tile_size(1, g, out); return 0; }
    return -1;
}
int nvmtl_vk_cap_float32_filtering(void) { return g_cap_f32_filter; }
int nvmtl_vk_cap_float32_msaa(void) { return g_cap_f32_msaa; }
int nvmtl_vk_cap_pull_model(void) { return g_cap_pull; }
// A multisampled colour image that can also be a storage image: the twin a tile function reads and writes (the attachment itself is
// created without storage usage, which costs nothing for the passes that never run a tile function).
int nvmtl_vk_image_create_ms_storage(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, uint32_t samples, nvk_image *out)
{
    if (!g_ms_storage || !nvmtl_vk_format_is_storage(vkfmt)) return -1;
    t_ms_storage = 1;
    const int r = nvmtl_vk_image_create_ms_full(w, h, vkfmt, bpp, samples, 4, 1, out);
    t_ms_storage = 0;
    return r;
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out);
static int nvmtl_vk_image_create_typed_lifetime(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, dedicated, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
int nvmtl_vk_image_create_typed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_image *out)
{
    return nvmtl_vk_image_create_typed_lifetime(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, false, out);
}
int nvmtl_vk_image_create_typed_target(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, int dedicated_target, nvk_image *out)
{
    return nvmtl_vk_image_create_typed_lifetime(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, dedicated_target != 0 && g_color_compression && !storage && !a8, out);
}
// The a8 flag of a pixel format selects a fixed swizzle of its view: 1 = A8Unorm (alpha in the red lane), 2 = Apple's private
// ARGB8 format 84 (Apple's GL asks for it for GL_BGRA + GL_UNSIGNED_INT_8_8_8_8 uploads: bytes A,R,G,B, stored as RGBA8,
// so R<-G, G<-B, B<-A, A<-R). 0 = identity.
static VkComponentMapping nvmtl_a8_mapping(int a8)
{
    if (a8 == 1) return (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
    if (a8 == 2) return (VkComponentMapping){ VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R };
    return (VkComponentMapping){ 0, 0, 0, 0 };
}
static int nvmtl_vk_image_create_typed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, bool dedicated, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    const int wantStorage = storage;
    storage = storage && !a8 && nvmtl_vk_format_is_storage(vkfmt);
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->storage = storage ? 1 : 0; out->mtl_type = mtl_type; out->layers = layers;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; out->storage = 0; storage = 0; } }
    const int viewStorage = nvmtl_storage_view_needed(vkfmt, wantStorage, storage, a8, out->bw > 1);
    if (viewStorage) out->storage = 2;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        (out->bw > 1 ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | ((storage || viewStorage) ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    if (viewStorage) ici.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage");
    if (viewStorage && nvmtl_storage_view_add((VkImage)out->img, ici.usage | (nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0))) {
        pvkDestroyImage(g_dev, (VkImage)out->img, NULL); out->img = NULL; return -1;
    }
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    const bool use_dedicated = dedicated && !storage && !viewStorage && !a8 && out->bw <= 1;
    if (use_dedicated || image_pool_bind(out)) {
        VkImage dedicated_image = use_dedicated ? (VkImage)out->img : VK_NULL_HANDLE;
        VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "colour", dedicated_image), "vkAllocateMemory(image)");
        out->alloc = mr.size;
        VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory");
    }
    out->alias_a8 = (uint8_t)a8;
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView");

    return 0;
}
/* A GPU with no display of its own (laptops whose screen is on the Intel or AMD GPU; the kernel sets
   debug.nvaccel_headless) hands frames to that GPU's WindowServer, which reads an IOSurface from system memory and
   cannot page our VRAM copy off. Apple's two-GPU Macs copy the discrete GPU's frames the same way. So on such a GPU,
   IOSurface textures are private per process and copied out after every GPU write. */
static int nvmtl_gpu_headless(void)
{
    static int h = -1;
    /* AMD/Intel (NMXAccel): WindowServer draws into NMXGPU's framebuffer, so this device is always an app-only GPU */
    if (h < 0 && nvmtl_vk_vendor() != 0x10de) { h = 1; nvlog("AMD/Intel GPU: IOSurfaces are copied out to system memory"); }
    if (h < 0) { int v = 0; size_t n = sizeof v; h = sysctlbyname("debug.nvaccel_headless", &v, &n, NULL, 0) == 0 && v;
                 if (h) nvlog("headless GPU: the display belongs to another GPU - IOSurfaces are copied out to system memory"); }
    return h;
}
int nvmtl_vk_surface_share_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_SHARE");
        on = pnvk_stage_import && g_extfd && g_linmod && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("item 7: IOSurface textures %s (NVK import %s, VK_KHR_external_memory_fd %s, DRM linear %s, NVMTL_NO_SURFACE_SHARE=%s)",
              on ? "live in the surface's family VRAM (one per surface, every process)" : "private per process (copies)",
              pnvk_stage_import ? "present" : "ABSENT", g_extfd ? "present" : "ABSENT", g_linmod ? "present" : "ABSENT", e ?: "unset");
    }
    return on;
}
static int nvmtl_vk_surface_mark_newest(uint32_t surfaceID, uint32_t plane, uint32_t flags)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_NO_SURFACE_PAGEOFF");
        on = pnvk_surface_dirty && !(e && e[0] == '1') && !nvmtl_gpu_headless();
        nvlog("after a GPU write, IOSurface VRAM is %s (NVK dirty export %s, NVMTL_NO_SURFACE_PAGEOFF=%s)",
              on ? "marked newest; a CPU lock / the display pipe pages it off (Apple's page-off)" : "copied out eagerly (old)",
              pnvk_surface_dirty ? "present" : "ABSENT", e ?: "unset");
    }
    if (!on || !g_dev) return -1;
    uint32_t st = pnvk_surface_dirty(g_dev, surfaceID, plane | flags);
    if (st == 0x80000007u) return 1;    /* NVRM_SS_BUSY: a try that found the accelerator lock taken */
    if (st) { static unsigned n; if (n++ < 8 || n % 2000 == 0) nvlog("surface %u dirty refused (%#x) - copy-out (%u so far)", surfaceID, st, n); }
    return st ? -1 : 0;
}
int nvmtl_vk_surface_dirty(uint32_t surfaceID, uint32_t plane) { return nvmtl_vk_surface_mark_newest(surfaceID, plane, 0); }
/* the same mark, given up instead of waiting when the accelerator lock is taken (NVRM_SS_PLANE_TRYLOCK; only an NVAccel
   that publishes NVAccelSurfaceWait is asked): 0 marked, 1 the lock was taken, -1 refused */
int nvmtl_vk_surface_dirty_try(uint32_t surfaceID, uint32_t plane) { return nvmtl_vk_surface_mark_newest(surfaceID, plane, 0x40000000u); }
// WindowServer completion mark (NVAccel nvSurfGpuEscape), on NVK's surface escape: 0 = the kernel took it
uint32_t nvmtl_vk_surface_gpu_mark(uint32_t surfaceID, int pending)
{
    if (!pnvk_surface_dirty || !g_dev) return 0x80000002u;
    return pnvk_surface_dirty(g_dev, surfaceID, 0x80000000u | (pending ? 1u : 0u));
}
uint32_t nvmtl_vk_surface_gpu_mark_trace(uint32_t surfaceID, int pending)
{
    if (!pnvk_surface_dirty || !g_dev) return 0;
    const uint32_t status = pnvk_surface_dirty(g_dev, surfaceID,
        NVRM_SS_PLANE_GPU_MARK | NVRM_SS_PLANE_GPU_MARK_TRACE | (pending ? 1u : 0u));
    return status & 0x80000000u ? 0 : status;
}
static uint32_t nvmtl_vk_surface_gpu_group_plane(uint32_t operation, uint32_t cookie, int pending)
{
    return NVRM_SS_PLANE_GPU_MARK | NVRM_SS_PLANE_GPU_GROUP |
        ((operation << NVRM_SS_PLANE_GPU_GROUP_OP_SHIFT) & NVRM_SS_PLANE_GPU_GROUP_OP_MASK) |
        ((cookie << NVRM_SS_PLANE_GPU_GROUP_COOKIE_SHIFT) & NVRM_SS_PLANE_GPU_GROUP_COOKIE_MASK) |
        (pending ? 1u : 0u);
}
int nvmtl_vk_surface_gpu_group_supported(void)
{
    static int supported = -1;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        uint32_t status = 0;
        if (pnvk_surface_dirty && g_dev)
            status = pnvk_surface_dirty(g_dev, 0,
                nvmtl_vk_surface_gpu_group_plane(NVRM_SS_PLANE_GPU_GROUP_PROBE,
                    NVRM_SS_PLANE_GPU_GROUP_PROBE_COOKIE, 0));
        supported = status == NVRM_SS_PLANE_GPU_GROUP_CAPABILITY;
    });
    return supported;
}
uint32_t nvmtl_vk_surface_gpu_group(uint32_t surfaceID, uint32_t operation, uint32_t cookie, int pending)
{
    if (!surfaceID || !pnvk_surface_dirty || !g_dev || !nvmtl_vk_surface_gpu_group_supported() ||
        operation > NVRM_SS_PLANE_GPU_GROUP_ABORT || cookie > (NVRM_SS_PLANE_GPU_GROUP_COOKIE_MASK >> NVRM_SS_PLANE_GPU_GROUP_COOKIE_SHIFT)) return 0;
    return pnvk_surface_dirty(g_dev, surfaceID,
        nvmtl_vk_surface_gpu_group_plane(operation, cookie, pending));
}
/* 1 when NVAccel publishes NVAccelSurfaceWait: its page-off waits for a surface WindowServer's GPU is still writing */
int nvmtl_vk_accel_surface_wait(void)
{
    /* the card this process was bound to (nvmultigpu=1), else the first accelerator as always */
    io_service_t s = nvmtl_card_registry_id ? IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(nvmtl_card_registry_id))
                                            : IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NVAccel"));
    if (!s) return 0;
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR("NVAccelSurfaceWait"), kCFAllocatorDefault, 0);
    int on = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &on);
    if (v) CFRelease(v);
    IOObjectRelease(s);
    return on == 1;
}
int nvmtl_vk_surface_vram(uint32_t surfaceID, uint32_t plane, size_t need, nvk_buffer *out)
{
    memset(out, 0, sizeof *out);
    if (!nvmtl_vk_surface_share_on() || !need) return -1;
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    int mt = memtype(all, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) return -1;
    nvmtl_vram_rec r = { 3, surfaceID, plane, 0, (uint64_t)need };
    VkImportMemoryFdInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
                                    open("/dev/null", O_RDONLY | O_CLOEXEC) };
    if (imp.fd < 0) return -1;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, need, (uint32_t)mt };
    VkDeviceMemory m = VK_NULL_HANDLE;
    pnvk_stage_import(&r);
    VkResult vr = pvkAllocateMemory(g_dev, &mai, NULL, &m);
    pnvk_stage_import(NULL);
    if (vr != VK_SUCCESS) {
        close(imp.fd);
        static unsigned n; if (n++ < 8 || n % 1000 == 0)
            nvlog("item 7: surface %u plane %u: family VRAM import refused (%d) - private image + copies (%u so far)", surfaceID, plane, (int)vr, n);
        return -1;
    }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, need,
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) != VK_SUCCESS || pvkBindBufferMemory(g_dev, b, m, 0) != VK_SUCCESS) {
        if (b) pvkDestroyBuffer(g_dev, b, NULL);
        pvkFreeMemory(g_dev, m, NULL);
        nvlog("item 7: surface %u: a buffer over the imported VRAM was refused - private", surfaceID);
        return -1;
    }
    out->buf = b; out->mem = m; out->size = need; out->alloc = 0; out->imported = 1;
    g_buf_made++;
    return 0;
}
int nvmtl_vk_image_create_fmt(uint32_t w, uint32_t h, int bgra, nvk_image *out) { return nvmtl_vk_image_create_mips(w, h, bgra, 1, out); }

int nvmtl_vk_image_create(uint32_t w, uint32_t h, nvk_image *out) { return nvmtl_vk_image_create_fmt(w, h, 0, out); }

#define NVMTL_NBUF   32
#define NVMTL_NTEX   NVMTL_STAGE_TEXTURE_SLOTS
#define NVMTL_NSAMP  NVMTL_STAGE_SAMPLER_SLOTS
#define NVMTL_ADDRESS_BINDING (NVMTL_NBUF + NVMTL_NTEX + NVMTL_NSAMP)
#define NVMTL_ADDRESS_BINDING_NUMBER 640
#define NVMTL_GL_UNIFORM_BINDING 641
#define NVMTL_BINDING_NUMBER(i) ((i) == NVMTL_ADDRESS_BINDING ? NVMTL_ADDRESS_BINDING_NUMBER : \
                                 (i) >= NVMTL_STEX_BASE ? NVMTL_STEX_BINDING_NUMBER + ((i) - NVMTL_STEX_BASE) : (i))
#define NVMTL_SSBO_ALIGN 16
#define NVMTL_NSTEX 128
#define NVMTL_STEX_BASE (NVMTL_ADDRESS_BINDING + 1)
#define NVMTL_STEX_BINDING_NUMBER 480
#define NVMTL_NBIND (NVMTL_STEX_BASE + NVMTL_NSTEX)
#define NVMTL_BINDING_WORDS ((NVMTL_NBIND + 63) / 64)
#define NVMTL_DISPATCH_PC_BYTES 48
_Static_assert(NVMTL_STEX_BINDING_NUMBER == 480 && NVMTL_NSTEX == 128, "nvmtl_spirv_stex_hi() scans for this band by value");

#define NVMTL_MAX_SETS 4096
int nvmtl_vk_dual_src(void) { return g_dual; }
int nvmtl_spirv_has_index1(const void *p, size_t n)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) return 0;
        if (op == 71 && wc == 4 && w[i + 2] == 32 && w[i + 3] == 1) return 1;
        i += wc;
    }
    return 0;
}
static int nvmtl_spirv_bands_ok(const void *p, size_t n, const char *what)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return 1;
    const uint32_t bound = w[3];
    uint8_t *heap = bound && bound < (1u << 24) ? (uint8_t *)calloc(bound, 1) : NULL;
    for (size_t i = 5; heap && i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 34 && w[i + 3] == 2 && w[i + 1] < bound) heap[w[i + 1]] = 1;
        i += wc;
    }
    int ok = 1;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t id = w[i + 1], b = w[i + 3];
            int inheap = heap && id < bound && heap[id];
            if (!inheap && !(b < NVMTL_ADDRESS_BINDING || b == NVMTL_ADDRESS_BINDING_NUMBER || b == NVMTL_GL_UNIFORM_BINDING ||
                             (b >= NVMTL_STEX_BINDING_NUMBER && b < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX))) {
                const char *band = b >= 192 && b < 200 ? "[[color(n)]] framebuffer fetch (programmable blending)"
                                 : b >= 200 && b < 480 ? "imageblock / tile memory" : "no band this driver builds";
                static _Atomic int said;
                if (said++ < 8)
                    nvlog("vk: %s declares descriptor binding %u — %s, a band this device's set layout does not have; built "
                          "(a read that survives constant folding still stops in NVK's descriptor lowering)", what, b, band);
                break;
            }
        }
        i += wc;
    }
    free(heap);
    return ok;
}
static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch);
static int nvmtl_spirv_bmask(const void *p, size_t n, uint64_t out[4]) { return nvmtl_spirv_bmask_x(p, n, out, 0); }
static int nvmtl_heap_binding_refused(const void *p, size_t n, const char *what);
// The highest binding a module uses in the heap set (2), or -1 when it uses none: OpDecorate DescriptorSet 2 marks the
// variables, OpDecorate Binding gives their bindings. Read the decorations only; nothing else in the module is parsed.
static int nvmtl_spirv_heap_binding_max(const void *p, size_t n)
{
    const uint32_t *w = (const uint32_t *)p; const size_t nw = n / 4;
    if (!p || nw < 5 || w[0] != 0x07230203u) return -1;
    const uint32_t bound = w[3];
    uint8_t *inheap = bound && bound < (1u << 24) ? (uint8_t *)calloc(bound, 1) : NULL;
    if (!inheap) return -1;
    for (size_t i = 5; i < nw; ) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 34 && w[i + 3] == 2 && w[i + 1] < bound) inheap[w[i + 1]] = 1;
        i += wc;
    }
    int hi = -1;
    for (size_t i = 5; i < nw; ) {
        const uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33 && w[i + 1] < bound && inheap[w[i + 1]] && (int)w[i + 3] > hi) hi = (int)w[i + 3];
        i += wc;
    }
    free(inheap);
    return hi;
}
// NVMTL_DESC_MASK (on by default, =0 off): pipelines use the masks that also leave the framebuffer-fetch set out
// (skip_fetch below). With the set counted, a pipeline with framebuffer fetch had no mask, and every draw of it wrote
// all ~180 descriptors: CoreAnimation's pipelines use framebuffer fetch, so WindowServer wrote 2.2 million descriptors
// a second (~12k sets of ~180) where ~6 per set are needed.
static int nvmtl_desc_mask_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_DESC_MASK"); on = !(e && e[0] == '0'); nvlog("descriptor masks without the framebuffer-fetch set %s (NVMTL_DESC_MASK=%s)", on ? "on" : "off", e ? e : "unset"); }
    return on;
}
// skip_fetch: the framebuffer-fetch set (3: [[color(n)]] at binding 192+n, bound on its own) is left out like the heap.
// Counted, its binding 192 is no stage binding and voided the whole mask.
static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch)
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    memset(out, 0, 4 * sizeof *out);
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    // the bindless texture heap (set 2, bound once per command buffer) has bindings of its own: its binding 0 is not
    // the stage's buffer 0, and counting it put every textured draw on the slow descriptor path
    const uint32_t bound = w[3];
    uint8_t *heap = bound && bound < (1u << 24) ? (uint8_t *)calloc(bound, 1) : NULL;
    if (!heap) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) { free(heap); return 0; }
        if (op == 71 && wc == 4 && w[i + 2] == 34 && (w[i + 3] == 2 || (skip_fetch && w[i + 3] == 3)) && w[i + 1] < bound) heap[w[i + 1]] = 1;
        i += wc;
    }
    int ok = 1;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == 71 && wc == 4 && w[i + 2] == 33 && !(w[i + 1] < bound && heap[w[i + 1]])) {
            uint32_t b = w[i + 3];
            if (b == NVMTL_ADDRESS_BINDING_NUMBER) out[NVMTL_ADDRESS_BINDING >> 6] |= 1ull << (NVMTL_ADDRESS_BINDING & 63);
            else if (b < NVMTL_ADDRESS_BINDING) out[b >> 6] |= 1ull << (b & 63);
            else if (b != NVMTL_GL_UNIFORM_BINDING && !(b >= NVMTL_STEX_BINDING_NUMBER && b < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX)) { ok = 0; break; }
        }
        i += wc;
    }
    free(heap);
    return ok;
}
enum { NVMTL_SLOT_NONE = 0, NVMTL_SLOT_BUF, NVMTL_SLOT_TEX, NVMTL_SLOT_SAMP, NVMTL_SLOT_TEXBUF  };
typedef struct { uint8_t kind; void *h; size_t off; size_t size; uint64_t address; } nvmtl_slot;
// Every handle a slot holds is an NVK object pointer (VkBuffer, VkImageView, VkSampler, VkBufferView), and NVK reads
// through each one in vkUpdateDescriptorSets. A value that is not an 8-byte-aligned user address cannot be a live
// object, and NVK faults on it: WindowServer died a few seconds after each start on RTX 3060 machines with a buffer
// handle of 0x01006000000748c0 and a sampler handle of 0xa3 in a descriptor write. Such a slot binds the dummy instead
// and the log says whether the handle was bad when it was bound or the slot changed after binding.
static int nvmtl_handle_plausible(const void *h)
{
    const uintptr_t v = (uintptr_t)h;
    return v >= 0x10000 && v < (1ull << 47) && !(v & 7);
}
static const nvmtl_slot *nvmtl_slot_checked(const nvmtl_slot *sl, uint32_t which, uint32_t binding)
{
    if (!sl || sl->kind == NVMTL_SLOT_NONE || !sl->h || nvmtl_handle_plausible(sl->h)) return sl;
    static int said;
    if (said < 8) {
        said++;
        nvlog("vk: binding %u of set %u (kind %u) holds handle 0x%llx after it was bound, which cannot be a live object - "
              "the dummy is written instead (said up to 8 times)", binding, which, sl->kind, (unsigned long long)(uintptr_t)sl->h);
    }
    return NULL;
}
#define NVMTL_EMB_KEYMAX 480
static int nvmtl_dirty_only_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_DIRTYONLY"); on = !(e && *e && *e != '0');
        nvlog("vk: dirty-only bindings %s (NVMTL_NO_DIRTYONLY=%s)", on ? "ON - unchanged descriptors are copied, unchanged argument-buffer tables skipped" : "OFF", e ? e : "unset"); }
    return on;
}
typedef struct { void *mem; uint64_t lo, hi; uint8_t w, src, skip; } hz_ent;   // nvmtl_hazard.h: one access; mem NULL = any memory
typedef struct { nvmtl_slot s[2][NVMTL_NBIND];
                 uint8_t dirty[2]; VkDescriptorSet last[2]; unsigned last_idx[2]; uint32_t last_hi[2]; uint64_t lastw[2][4];
                 uint64_t chg[2][NVMTL_BINDING_WORDS]; uint64_t texgen[2]; const void *emb_fn[2]; uint64_t emb_gen[2]; uint32_t emb_n[2];
                 uint64_t address_tex[2][NVMTL_NTEX]; uint8_t address_tex_valid[2];
                 uint64_t address_tex_dirty[2][(NVMTL_NTEX + 63) / 64];   /* entries of a valid address_tex whose slot changed since */
                 uint64_t emb_key[2][NVMTL_EMB_KEYMAX];
                 uint32_t lastdyn[2]; void *lasttab[2];
                 uint64_t lasttb[2][4];   /* the texel-buffer mask the last set was written with */
                 uint32_t lastgl[2]; uint32_t last_storage_bias[2][3]; VkBuffer lastubuf[2]; VkDeviceSize lasturange[2];
                 /* samplers a shader brought itself, parked in sampler slots it leaves free, and what each displaced */
                 uint32_t park_mask[2]; uint8_t park_kind[2][NVMTL_NSAMP], park_saved_kind[2][NVMTL_NSAMP];
                 void *park_h[2][NVMTL_NSAMP], *park_saved[2][NVMTL_NSAMP];
                 hz_ent hk[2][NVMTL_NBIND]; const void *hkh[2][NVMTL_NBIND];   /* hazard keys of the bound resources */
                 uint64_t hzdirty[2][(NVMTL_NBIND + 63) / 64];
                 uint64_t hzbound[2][(NVMTL_NBIND + 63) / 64];   /* slots holding a tracked resource */
                 uint32_t hzseen[2][NVMTL_NBIND];   /* region<<1|write the slot was last collected in */
                 uint32_t hzany;   /* some dirty bit is set */
                 nvmtl_host_copy_bindings host_copies; } nvmtl_bindtable;
#define NVMTL_BINDTABLE_POOL_CAP 32u
static pthread_mutex_t g_btab_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_bindtable *g_btab_pool[NVMTL_BINDTABLE_POOL_CAP];
static unsigned g_btab_npool;
static int nvmtl_bindtable_pool_on(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_ACQUIRE);
    if (v < 0) {
        const char *e = getenv("NVMTL_BINDTABLE_POOL");
        v = !(e && e[0] == '0');
        __atomic_store_n(&on, v, __ATOMIC_RELEASE);
    }
    return v;
}
static nvmtl_bindtable *nvmtl_bindtable_alloc(void)
{
    if (nvmtl_bindtable_pool_on()) {
        nvmtl_bindtable *t = NULL;
        pthread_mutex_lock(&g_btab_lock);
        if (g_btab_npool)
            t = g_btab_pool[--g_btab_npool];
        pthread_mutex_unlock(&g_btab_lock);
        if (t) {
            memset(t, 0, sizeof(*t));
            return t;
        }
    }
    return (nvmtl_bindtable *)calloc(1, sizeof(nvmtl_bindtable));
}
static void nvmtl_bindtable_free(nvmtl_bindtable *t)
{
    if (!t)
        return;
    if (nvmtl_bindtable_pool_on()) {
        pthread_mutex_lock(&g_btab_lock);
        if (g_btab_npool < NVMTL_BINDTABLE_POOL_CAP) {
            g_btab_pool[g_btab_npool++] = t;
            t = NULL;
        }
        pthread_mutex_unlock(&g_btab_lock);
    }
    free(t);
}
// The model asks for the reads a barrier's destination must cover and for an image's access layout; this layer keeps
// the whole read mask and the optimized layouts.
static inline VkAccessFlags nvmtl_dst_reads(void) { return VK_ACCESS_MEMORY_READ_BIT; }
static inline VkImageLayout nvmtl_image_access_layout(VkImageLayout optimized) { return optimized; }
#include "nvmtl_hazard.h"

static VkDescriptorSetLayout g_setLayout;
static VkDescriptorSetLayout g_glUniformLayout;
#define NVMTL_MAX_POOLS 64
static VkDescriptorPool      g_descPools[NVMTL_MAX_POOLS];
static unsigned              g_ndescPools;
static pthread_mutex_t       g_desc_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned              g_peak_sets, g_peak_fbs;
static nvk_buffer            g_dummyBuf;
static nvk_image             g_dummyImg;
#define NVMTL_BINDLESS_SLOTS      131072
#define NVMTL_BINDLESS_QUARANTINE 1024
#define NVMTL_BINDLESS_SAMPLER_SLOTS 2048   /* the translator's reflect::BINDLESS_SAMPLER_SLOTS; slot 0 stays the dummy */
static VkDescriptorSetLayout g_heapLayout; static VkDescriptorPool g_heapPool; static VkDescriptorSet g_heapSet;
static int g_heap_sampler_binding;   /* 1 = binding 1 holds samplers (NVMTL_ARGBUF_SAMPLERS=1) */
static int g_heap_storage_binding;   /* 1 = bindings 2-4 hold storage images / uniform + storage texel buffers */
static uint32_t g_heap_nbind;        /* how many bindings the heap layout was created with (1, 2 or 5) */
static pthread_mutex_t g_heap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_heap_next = 1;
static uint32_t g_heap_fifo[NVMTL_BINDLESS_SLOTS]; static uint32_t g_heap_fifo_head, g_heap_fifo_n, g_heap_live;

static nvk_image             g_dummyStex;
static nvk_image             g_dummyStexArray;   /* the heap's storage dummy: a 2D ARRAY, the type the game's handle writes declare */
static inline void *nvmtl_heap_storage_dummy(void) { return g_dummyStexArray.view ? g_dummyStexArray.view : g_dummyStex.view; }
/* Typed dummies for the heap's reserved slots 1..5 (the translator's BINDLESS_DUMMY_SLOT_*): 3D, cube and cube array.
   Slot 1 holds the 2D dummies, slot 2 the 2D array one. A null resource id is redirected by the translated shader to the
   slot whose dummy has the dimensionality it declares, so its reads are zeros and its writes are discarded for every
   type, as on Apple. NVMTL_TYPED_DUMMIES=0 keeps slot 0 alone and tells the translator nothing. */
static nvk_image g_dummyStex3D, g_dummyStexCube, g_dummyStexCubeArray;
static int g_heap_typed_dummies;
int nvmtl_typed_dummies_wanted(void) { static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_TYPED_DUMMIES"); on = !(e && e[0] == '0'); } return on; }
int nvmtl_vk_heap_typed_dummies(void) { return g_heap_typed_dummies; }
static VkSampler             g_dummySampler;

#define NVMTL_SAMPLER_INTERN_CAP 4096u
#define NVMTL_SAMPLER_INTERN_BUCKETS 8192u
typedef struct { uint32_t words[16]; } nvmtl_sampler_key;
typedef struct {
    nvmtl_sampler_key key;
    VkSampler handle;
    uint64_t refs;
    uint32_t state_next, handle_next;
} nvmtl_sampler_intern_entry;
static nvmtl_sampler_intern_entry g_sampler_entries[NVMTL_SAMPLER_INTERN_CAP + 1];
static uint32_t g_sampler_state_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_handle_heads[NVMTL_SAMPLER_INTERN_BUCKETS];
static uint32_t g_sampler_intern_next = 1, g_sampler_intern_free, g_sampler_intern_live;
static pthread_mutex_t g_sampler_intern_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t nvmtl_sampler_float_bits(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static int nvmtl_sampler_make_key(const VkSamplerCreateInfo *s, nvmtl_sampler_key *key)
{

    if (!s || s->sType != VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO || s->pNext)
        return -1;
    *key = (nvmtl_sampler_key){{
        s->flags, s->magFilter, s->minFilter, s->mipmapMode,
        s->addressModeU, s->addressModeV, s->addressModeW,
        nvmtl_sampler_float_bits(s->mipLodBias), s->anisotropyEnable,
        nvmtl_sampler_float_bits(s->maxAnisotropy), s->compareEnable,
        s->compareOp, nvmtl_sampler_float_bits(s->minLod),
        nvmtl_sampler_float_bits(s->maxLod), s->borderColor,
        s->unnormalizedCoordinates
    }};
    return 0;
}

static uint32_t nvmtl_sampler_key_bucket(const nvmtl_sampler_key *key)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < sizeof(key->words) / sizeof(key->words[0]); ++i)
        hash = (hash ^ key->words[i]) * 16777619u;
    hash ^= hash >> 16;
    return hash & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

static uint32_t nvmtl_sampler_handle_bucket(VkSampler handle)
{
    uint64_t bits = (uint64_t)(uintptr_t)handle;
    bits ^= bits >> 33;
    bits *= UINT64_C(0xff51afd7ed558ccd);
    bits ^= bits >> 33;
    return (uint32_t)bits & (NVMTL_SAMPLER_INTERN_BUCKETS - 1);
}

static VkResult nvmtl_sampler_acquire(const VkSamplerCreateInfo *info, VkSampler *out)
{
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    nvmtl_sampler_key key;
    if (nvmtl_sampler_make_key(info, &key)) return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t state_bucket = nvmtl_sampler_key_bucket(&key);
    pthread_mutex_lock(&g_sampler_intern_lock);
    for (uint32_t i = g_sampler_state_heads[state_bucket]; i; i = g_sampler_entries[i].state_next) {
        nvmtl_sampler_intern_entry *entry = &g_sampler_entries[i];
        if (memcmp(&entry->key, &key, sizeof(key)) != 0) continue;
        if (entry->refs == UINT64_MAX) {
            pthread_mutex_unlock(&g_sampler_intern_lock);
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        ++entry->refs;
        *out = entry->handle;
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_SUCCESS;
    }
    uint32_t capacity = g_lim.maxSamplerAllocationCount;
    if (capacity > NVMTL_SAMPLER_INTERN_CAP) capacity = NVMTL_SAMPLER_INTERN_CAP;
    if (g_sampler_intern_live >= capacity) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    VkSampler handle = VK_NULL_HANDLE;
    VkResult result = pvkCreateSampler(g_dev, info, NULL, &handle);
    if (result != VK_SUCCESS || handle == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        return result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    }
    uint32_t index;
    if (g_sampler_intern_free) {
        index = g_sampler_intern_free;
        g_sampler_intern_free = g_sampler_entries[index].state_next;
    } else {
        index = g_sampler_intern_next++;
    }
    uint32_t handle_bucket = nvmtl_sampler_handle_bucket(handle);
    g_sampler_entries[index] = (nvmtl_sampler_intern_entry){
        .key = key, .handle = handle, .refs = 1,
        .state_next = g_sampler_state_heads[state_bucket],
        .handle_next = g_sampler_handle_heads[handle_bucket]
    };
    g_sampler_state_heads[state_bucket] = index;
    g_sampler_handle_heads[handle_bucket] = index;
    ++g_sampler_intern_live;
    *out = handle;
    pthread_mutex_unlock(&g_sampler_intern_lock);
    return VK_SUCCESS;
}

static void nvmtl_sampler_release(VkSampler handle)
{
    if (handle == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_sampler_intern_lock);
    uint32_t *handle_link = &g_sampler_handle_heads[nvmtl_sampler_handle_bucket(handle)];
    while (*handle_link && g_sampler_entries[*handle_link].handle != handle)
        handle_link = &g_sampler_entries[*handle_link].handle_next;
    if (!*handle_link) {
        pthread_mutex_unlock(&g_sampler_intern_lock);
        nvlog("sampler release: handle is not owned by the sampler interner");
        return;
    }
    uint32_t index = *handle_link;
    nvmtl_sampler_intern_entry *entry = &g_sampler_entries[index];
    if (--entry->refs == 0) {
        *handle_link = entry->handle_next;
        uint32_t *state_link = &g_sampler_state_heads[nvmtl_sampler_key_bucket(&entry->key)];
        while (*state_link != index)
            state_link = &g_sampler_entries[*state_link].state_next;
        *state_link = entry->state_next;

        pvkDestroySampler(g_dev, handle, NULL);
        *entry = (nvmtl_sampler_intern_entry){ .state_next = g_sampler_intern_free };
        g_sampler_intern_free = index;
        --g_sampler_intern_live;
    }
    pthread_mutex_unlock(&g_sampler_intern_lock);
}


static int nvmtl_table_ubo(void)
{
    static int v = -1;
    if (v < 0) {
        (void)nvmtl_xlate_ready();
        const char *e = getenv("NVMTL_TABLE_SSBO");
        v = g_scalar_layout && xlate_lower_ex && !(e && e[0] == '1');
        nvlog("G1: address table (binding 640) is %s (NVMTL_TABLE_SSBO=%s, scalarBlockLayout %d, translator lower_ex %s)",
              v ? "a UNIFORM_BUFFER_DYNAMIC - an NVK constant bank, read with ldc" : "a STORAGE buffer (as before)", e ? e : "unset",
              g_scalar_layout, xlate_lower_ex ? "yes" : "NO");
    }
    return v;
}
static int nvmtl_uniform_cbuf_on(void)
{
    const char *e = getenv("NVMTL_UNIFORM_CBUF");
    return !(e && e[0] == '0') && g_cbuf_limit >= 4 && g_cbuf_alignment
        && g_cbuf_dynamic_limit >= 4 && g_cbuf_stage_limit >= 4
        && xlate_promote_uniform && nvmtl_table_ubo();
}
static nvk_pipeline *nvmtl_uniform_cbuf_pick(nvk_cmdbuf *c, nvk_pipeline *base)
{
    nvk_pipeline *p = base ? base->gl_uniform_alt : NULL;
    if (!p || !c->table) return base;
    const nvmtl_bindtable *t = c->table;
    for (unsigned stage = 0; stage < 2; stage++) {
        if (!p->gl_uniform_slot[stage]) continue;
        const nvmtl_slot *s = &t->s[stage][p->gl_uniform_slot[stage] - 1];
        if (s->kind != NVMTL_SLOT_BUF || !s->h || s->off > UINT32_MAX
            || s->off % g_cbuf_alignment || s->off > s->size
            || p->gl_uniform_range[stage] > s->size - s->off) return base;
    }
    static _Atomic int logged;
    if (!atomic_load_explicit(&logged, memory_order_relaxed)
        && !atomic_exchange_explicit(&logged, 1, memory_order_relaxed))
        syslog(LOG_NOTICE, "NullMoth: uniform-cbuf: first GL draw uses constant buffers (v%u/%u B, f%u/%u B)",
               p->gl_uniform_slot[0], p->gl_uniform_range[0], p->gl_uniform_slot[1], p->gl_uniform_range[1]);
    return p;
}
static VkDescriptorType binding_type(uint32_t i)
{
    if (i == NVMTL_ADDRESS_BINDING && nvmtl_table_ubo()) return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    if (i >= NVMTL_STEX_BASE) return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (i < NVMTL_NBUF || i == NVMTL_ADDRESS_BINDING) return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (i < NVMTL_NBUF + NVMTL_NTEX) return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    return VK_DESCRIPTOR_TYPE_SAMPLER;
}

// Diagnostics are opt-in and count commands actually recorded, rather than
// counting each call to the picker (also used for pipeline binding). Keep the
// policy in the picker; this only explains an already selected fallback.
static uint32_t nvmtl_uniform_cbuf_result(nvk_cmdbuf *c, nvk_pipeline *base, nvk_pipeline *selected)
{
    if (!base->gl_uniform_tracked) return CBUF_NONE;
    if (selected != base) return CBUF_USED;
    nvk_pipeline *p = base->gl_uniform_alt;
    if (!p) return CBUF_NO_VARIANT;
    const nvmtl_bindtable *t = c->table;
    if (!t) return CBUF_NO_TABLE;
    for (unsigned stage = 0; stage < 2; stage++) {
        if (!p->gl_uniform_slot[stage]) continue;
        const nvmtl_slot *s = &t->s[stage][p->gl_uniform_slot[stage] - 1];
        if (s->kind != NVMTL_SLOT_BUF || !s->h) return CBUF_MISSING_BUFFER;
        if (s->off > UINT32_MAX) return CBUF_OFFSET;
        if (s->off % g_cbuf_alignment) return CBUF_ALIGNMENT;
        if (s->off > s->size || p->gl_uniform_range[stage] > s->size - s->off) return CBUF_SHORT_RANGE;
    }
    return CBUF_NONE;
}
static void nvmtl_uniform_cbuf_stats_draw(nvk_cmdbuf *c)
{
    uint32_t result = c->gl_uniform_result;
    if (!result || result >= CBUF_RESULT_COUNT) return;
    atomic_fetch_add_explicit(&g_cbuf_draws[result], 1, memory_order_relaxed);
    uint64_t total = atomic_fetch_add_explicit(&g_cbuf_draws[CBUF_NONE], 1, memory_order_relaxed) + 1;
    if (total != 1 && total != 1024 && (total & 65535u)) return;
    uint64_t values[CBUF_RESULT_COUNT];
    for (unsigned i = 0; i < CBUF_RESULT_COUNT; i++)
        values[i] = atomic_load_explicit(&g_cbuf_draws[i], memory_order_relaxed);
    syslog(LOG_NOTICE, "NullMoth: uniform-cbuf stats: recorded=%llu used=%llu no_variant=%llu no_table=%llu "
           "missing=%llu offset=%llu misaligned=%llu short=%llu pipelines=%llu promoted=%llu",
           (unsigned long long)total, (unsigned long long)values[CBUF_USED],
           (unsigned long long)values[CBUF_NO_VARIANT], (unsigned long long)values[CBUF_NO_TABLE],
           (unsigned long long)values[CBUF_MISSING_BUFFER], (unsigned long long)values[CBUF_OFFSET],
           (unsigned long long)values[CBUF_ALIGNMENT], (unsigned long long)values[CBUF_SHORT_RANGE],
           (unsigned long long)atomic_load_explicit(&g_cbuf_pipeline_attempts, memory_order_relaxed),
           (unsigned long long)atomic_load_explicit(&g_cbuf_pipeline_promoted, memory_order_relaxed));
}

static int nvmtl_desc_pool_open(void)
{
    if (g_ndescPools == NVMTL_MAX_POOLS) {
        nvlog("vk: descriptor pool CEILING: %u pools x %d sets all live in one frame — draws are being skipped", g_ndescPools, NVMTL_MAX_SETS);
        return -1;
    }
    VkDescriptorPoolSize sizes[5] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, (g_glUniformLayout ? 2u : 1u) * NVMTL_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (NVMTL_NBUF + 1) * NVMTL_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  NVMTL_NTEX  * NVMTL_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        NVMTL_NSAMP * NVMTL_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  NVMTL_NSTEX * NVMTL_MAX_SETS } };
    VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
        VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, NVMTL_MAX_SETS, 5, sizes };
    static const VkDescriptorType mut4[4] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    VkMutableDescriptorTypeListEXT plists[5] = { { 0, NULL }, { 0, NULL }, { 4, mut4 }, { 0, NULL }, { 4, mut4 } };
    VkMutableDescriptorTypeCreateInfoEXT pmi = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, 5, plists };
    if (g_mutable_layout) { sizes[2].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; sizes[4].type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; pci.pNext = &pmi; }
    VKCK(pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_descPools[g_ndescPools]), "vkCreateDescriptorPool");
    g_ndescPools++;
    if (g_ndescPools > 1)
        nvlog("vk: descriptor pool %u opened — one frame needed more than %u sets (%u draws)",
              g_ndescPools, (g_ndescPools - 1) * NVMTL_MAX_SETS, (g_ndescPools - 1) * NVMTL_MAX_SETS / 2);
    return 0;
}

static int g_descriptor_state;
static void nvmtl_vk_zero_dummies(void);
static int ensure_descriptors_locked(void)
{
    if (g_descriptor_state) return g_descriptor_state == 1 ? 0 : -1;
    g_descriptor_state = -1;
    const char *cbuf_stats = getenv("NVMTL_UNIFORM_CBUF_STATS");
    g_cbuf_stats = cbuf_stats && cbuf_stats[0] == '1';
    VkDescriptorSetLayoutBinding b[NVMTL_NBIND + 1];
    for (uint32_t i = 0; i < NVMTL_NBIND; i++) {
        b[i].binding = NVMTL_BINDING_NUMBER(i); b[i].descriptorType = binding_type(i); b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_ALL; b[i].pImmutableSamplers = NULL;
    }
    VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NBIND, b };
    static const VkDescriptorType texTypes[2] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER };
    static const VkDescriptorType stexTypes[2] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };
    static VkMutableDescriptorTypeListEXT mlists[NVMTL_NBIND + 1];
    VkMutableDescriptorTypeCreateInfoEXT mci = { VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT, NULL, NVMTL_NBIND, mlists };
    g_mutable_layout = g_mutable;
    if (g_mutable_layout) {
        for (uint32_t i = 0; i < NVMTL_NBIND; i++) {
            mlists[i] = (VkMutableDescriptorTypeListEXT){ 0, NULL };
            if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, texTypes }; }
            else if (b[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) { b[i].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT; mlists[i] = (VkMutableDescriptorTypeListEXT){ 2, stexTypes }; }
        }
        lci.pNext = &mci;
    }
    VKCK(pvkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_setLayout), "vkCreateDescriptorSetLayout");
    if (nvmtl_uniform_cbuf_on()) {
        b[NVMTL_NBIND] = (VkDescriptorSetLayoutBinding){ NVMTL_GL_UNIFORM_BINDING,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL, NULL };
        lci.bindingCount = NVMTL_NBIND + 1; mci.mutableDescriptorTypeListCount = NVMTL_NBIND + 1;
        // Separate layout: ordinary Metal/MoltenVK sets and dynamic-offset counts are unchanged.
        if (pvkCreateDescriptorSetLayout(g_dev, &lci, NULL, &g_glUniformLayout) != VK_SUCCESS)
            g_glUniformLayout = VK_NULL_HANDLE;
    }
    if (nvmtl_desc_pool_open()) return -1;
    if (nvmtl_vk_buffer_create(256, 1, &g_dummyBuf)) return -1;
    if (nvmtl_vk_image_create_fmt(1, 1, 0, &g_dummyImg)) return -1;
    if (nvmtl_vk_image_create_ex2(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, &g_dummyStex) || !g_dummyStex.storage) {
        nvlog("vk: NO storage dummy image (RGBA8 storage refused) — a declared-but-unbound storage texture stays unwritten");
        g_dummyStex.view = NULL;
    }
    // The bindless heap's storage dummy is a 2D ARRAY (1x1, one layer), not the 2D image above: a kernel that stores through
    // a heap slot declares the type the handle's texture has, and in Cyberpunk 584 of 609 such kernels write 2D arrays
    // (23 write 3D, 1 writes 2D). A store whose declared dimensionality differs from the descriptor's header is undefined
    // on NVIDIA and walked off the 1x1 2D image into unmapped memory (a clear kernel storing through resource ID 0 = slot
    // 0, a FAULT_PDE in the image region). The per-draw storage dummy stays 2D: declared 2D storage arguments use it.
    if (nvmtl_vk_image_create_typed(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, 3, 1, &g_dummyStexArray) || !g_dummyStexArray.storage) {
        nvlog("vk: NO 2D-array storage dummy (RGBA8 storage refused) - heap slot 0 keeps the 2D storage dummy");
        if (g_dummyStexArray.img) nvmtl_vk_image_destroy(&g_dummyStexArray);
        memset(&g_dummyStexArray, 0, sizeof g_dummyStexArray);
    }
    if (nvmtl_typed_dummies_wanted()) {
        struct { nvk_image *img; uint32_t mtl_type, layers; const char *what; } typed[3] = {
            { &g_dummyStex3D, 7, 1, "3D" }, { &g_dummyStexCube, 5, 6, "cube" }, { &g_dummyStexCubeArray, 6, 6, "cube array" } };
        for (int k = 0; k < 3; k++) {
            if (nvmtl_vk_image_create_typed(1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4, 0, 1, 1, typed[k].mtl_type, typed[k].layers, typed[k].img) || !typed[k].img->storage) {
                nvlog("vk: NO %s storage dummy (RGBA8 storage refused) - its reserved heap slot keeps the 2D-array dummy", typed[k].what);
                if (typed[k].img->img) nvmtl_vk_image_destroy(typed[k].img);
                memset(typed[k].img, 0, sizeof *typed[k].img);
            }
        }
    }
    if (g_mutable && nvmtl_vk_texel_view_create(&g_dummyBuf, 0, 256, VK_FORMAT_R8G8B8A8_UNORM, 1, &g_dummyTexAlias, &g_dummyTexView, NULL)) {
        nvlog("vk: par3 NO texel dummy — texture buffers are turned OFF for this process (the layout stays mutable)"); g_mutable = 0; }
    /* The sampler a shader gets at a slot nothing was bound to. A Metal constexpr sampler defaults to mip_filter::none,
     * so this one reads level 0 only: with maxLod unclamped it picked a mip level, and CoreAnimation's Dock badge digit (a
     * 108x108 texture with seven never-filled levels, drawn into 46 px) sampled an empty level and vanished (I-057, N-127). */
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR; sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; sci.maxLod = 0.25f;
    VKCK(nvmtl_sampler_acquire(&sci, &g_dummySampler), "sampler acquire (dummy)");
    nvmtl_vk_zero_dummies();
    if (g_bindless) {
        VkDescriptorBindingFlags hf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                      VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
        // binding 0: sampled images; binding 1: samplers, the translator's BINDLESS_SAMPLER_BINDING (a sampler an argument
        // buffer holds is read as the slot in the low word of its gpuResourceID, nvmtl_vk_bindless_sampler_slot)
        // NVMTL_NO_ARGBUF_SAMPLERS=1 leaves the sampler binding out. A device that refuses the two-binding heap gets the
        // one-binding heap (below), never none: a heap that fails to create turns every bindless texture off.
        // bindings 2-4: storage images, uniform texel buffers, storage texel buffers - the translator's
        // BINDLESS_STORAGE/UTEXEL/STEXEL_BINDING. A shader reaches a texture it writes, or a texture buffer, through
        // these; a heap without them leaves those descriptors unbound (Cyberpunk: 621 modules write storage images
        // through the heap, and every one of them drew with undefined descriptors - wrong colors).
        // NVMTL_NO_HEAP_STORAGE=1 keeps the two-binding heap.
        const char *nas = getenv("NVMTL_NO_ARGBUF_SAMPLERS"), *nhs = getenv("NVMTL_NO_HEAP_STORAGE");
        uint32_t hnb = (nas && nas[0] == '1') ? 1u : (nhs && nhs[0] == '1') ? 2u : 5u;
        const VkDescriptorBindingFlags hfs[5] = { hf, hf, hf, hf, hf };
        VkDescriptorSetLayoutBindingFlagsCreateInfo hfi = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, NULL, hnb, hfs };
        VkDescriptorSetLayoutBinding hb[5] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL },
                                               { 1, VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_BINDLESS_SAMPLER_SLOTS, VK_SHADER_STAGE_ALL, NULL },
                                               { 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL },
                                               { 3, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL },
                                               { 4, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NVMTL_BINDLESS_SLOTS, VK_SHADER_STAGE_ALL, NULL } };
        VkDescriptorSetLayoutCreateInfo hli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &hfi,
                                                VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, hnb, hb };
        VkDescriptorPoolSize hs[5] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_BINDLESS_SLOTS }, { VK_DESCRIPTOR_TYPE_SAMPLER, NVMTL_BINDLESS_SAMPLER_SLOTS },
                                       { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, NVMTL_BINDLESS_SLOTS }, { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NVMTL_BINDLESS_SLOTS },
                                       { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NVMTL_BINDLESS_SLOTS } };
        VkDescriptorPoolCreateInfo hpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL,
                                           VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, 1, hnb, hs };
        VkDescriptorSetLayout hl = VK_NULL_HANDLE; VkDescriptorPool hp = VK_NULL_HANDLE; VkDescriptorSet hset = VK_NULL_HANDLE;
        VkResult hr = VK_ERROR_UNKNOWN;
        for (;;) {
            hfi.bindingCount = hli.bindingCount = hpi.poolSizeCount = hnb;
            hr = pvkCreateDescriptorSetLayout(g_dev, &hli, NULL, &hl);
            if (hr == VK_SUCCESS) hr = pvkCreateDescriptorPool(g_dev, &hpi, NULL, &hp);
            if (hr == VK_SUCCESS) { VkDescriptorSetAllocateInfo hai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, hp, 1, &hl };
                                    hr = pvkAllocateDescriptorSets(g_dev, &hai, &hset); }
            if (hr == VK_SUCCESS || hnb == 1) break;
            nvlog("vk: BINDLESS heap with %u bindings refused (vk result %d) - %s", hnb, (int)hr,
                  hnb == 5 ? "two bindings instead; kernels that write a texture they read from memory are refused"
                           : "the texture-only heap instead; argument-buffer samplers read the default");
            if (hp) { pvkDestroyDescriptorPool(g_dev, hp, NULL); hp = VK_NULL_HANDLE; }
            if (hl) { pvkDestroyDescriptorSetLayout(g_dev, hl, NULL); hl = VK_NULL_HANDLE; }
            hset = VK_NULL_HANDLE; hnb = hnb == 5 ? 2u : 1u;
        }
        VkDescriptorImageInfo *fill = hr == VK_SUCCESS ? (VkDescriptorImageInfo *)malloc(sizeof *fill * NVMTL_BINDLESS_SLOTS) : NULL;
        if (fill && g_dummyImg.view) {
            for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++)
                fill[k] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet hw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 0, 0, NVMTL_BINDLESS_SLOTS,
                                        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, fill, NULL, NULL };
            pvkUpdateDescriptorSets(g_dev, 1, &hw, 0, NULL);
            pthread_mutex_lock(&g_sl_lock);
            if (nvmtl_fx_records_on() && !nvmtl_sl_init(&g_sl, NVMTL_BINDLESS_SLOTS)) for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++) nvmtl_sl_write(&g_sl, k, 0, g_dummyImg.view, 0);
            pthread_mutex_unlock(&g_sl_lock);
            static VkDescriptorImageInfo sfill[NVMTL_BINDLESS_SAMPLER_SLOTS];
            for (uint32_t k = 0; k < NVMTL_BINDLESS_SAMPLER_SLOTS; k++)
                sfill[k] = (VkDescriptorImageInfo){ (VkSampler)g_dummySampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
            VkWriteDescriptorSet sw = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 1, 0, NVMTL_BINDLESS_SAMPLER_SLOTS,
                                        VK_DESCRIPTOR_TYPE_SAMPLER, sfill, NULL, NULL };
            if (hnb >= 2) { pvkUpdateDescriptorSets(g_dev, 1, &sw, 0, NULL); g_heap_sampler_binding = 1; }
            g_heap_nbind = hnb;
            if (hnb == 5) g_heap_storage_binding = 1;
            // Bindings 2-4 used to stay unwritten for every slot no texture filled (partially bound, "never read"). A
            // kernel indexes them with a slot number it reads from app memory; a stale or foreign number then reads an
            // undefined storage-image descriptor and writes through it to an address nothing maps. Every slot now holds
            // the dummies at 2-4 from the start, as binding 0 always has. NVMTL_HEAP_PREFILL=0 restores the old state.
            { const char *e = getenv("NVMTL_HEAP_PREFILL"); const int prefill = !(e && e[0] == '0');
              if (hnb == 5 && prefill && nvmtl_heap_storage_dummy()) {
                  for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++) fill[k] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)nvmtl_heap_storage_dummy(), VK_IMAGE_LAYOUT_GENERAL };
                  VkWriteDescriptorSet w2 = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 2, 0, NVMTL_BINDLESS_SLOTS, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, fill, NULL, NULL };
                  pvkUpdateDescriptorSets(g_dev, 1, &w2, 0, NULL);
                  VkBufferView *tf = g_dummyTexView ? (VkBufferView *)malloc(sizeof *tf * NVMTL_BINDLESS_SLOTS) : NULL;
                  if (tf) { for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++) tf[k] = (VkBufferView)g_dummyTexView;
                            VkWriteDescriptorSet w3 = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 3, 0, NVMTL_BINDLESS_SLOTS, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, tf };
                            VkWriteDescriptorSet w4 = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 4, 0, NVMTL_BINDLESS_SLOTS, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, tf };
                            pvkUpdateDescriptorSets(g_dev, 1, &w3, 0, NULL); pvkUpdateDescriptorSets(g_dev, 1, &w4, 0, NULL); free(tf); }
                  nvlog("vk: BINDLESS heap prefilled - every slot holds the storage dummy at binding 2%s (NVMTL_HEAP_PREFILL=1)", tf ? " and the texel dummy at 3-4" : "; no texel dummy yet, 3-4 stay unwritten");
                  { const nvk_image *sd = g_dummyStexArray.view ? &g_dummyStexArray : &g_dummyStex;
                    nvlog("vk: the heap's storage dummy is image %p view %p: %ux%u, %u layer%s, vk format %u, metal type %u (%s)",
                          sd->img, sd->view, sd->w, sd->h, sd->layers ? sd->layers : 1, sd->layers == 1 ? "" : "s", sd->fmt, sd->mtl_type,
                          sd == &g_dummyStexArray ? "a 2D array: the type the game's handle writes declare" : "2D only: the array dummy was not created"); }
                  pthread_mutex_lock(&g_sl_lock);
                  if (nvmtl_fx_records_on() && !nvmtl_sl_init(&g_sl, NVMTL_BINDLESS_SLOTS))
                      for (uint32_t k = 0; k < NVMTL_BINDLESS_SLOTS; k++) { nvmtl_sl_write(&g_sl, k, 2, nvmtl_heap_storage_dummy(), 0); if (tf) { nvmtl_sl_write(&g_sl, k, 3, g_dummyTexView, 0); nvmtl_sl_write(&g_sl, k, 4, g_dummyTexView, 0); } }
                  pthread_mutex_unlock(&g_sl_lock);
              } else if (hnb == 5) nvlog("vk: BINDLESS heap bindings 2-4 left unwritten for unfilled slots (%s)", prefill ? "no storage dummy" : "NVMTL_HEAP_PREFILL=0"); }
            if (nvmtl_typed_dummies_wanted() && hnb == 5) {
                // slots 1..5 = the typed dummies (translator's BINDLESS_DUMMY_SLOT_2D .. _CUBE_ARRAY); a type whose dummy
                // failed to create keeps the array dummy, and the slot stays reserved so no texture can land there
                void *sampled[5] = { g_dummyImg.view, g_dummyStexArray.view, g_dummyStex3D.view, g_dummyStexCube.view, g_dummyStexCubeArray.view };
                void *storage[5] = { g_dummyStex.view, g_dummyStexArray.view, g_dummyStex3D.view, g_dummyStexCube.view, g_dummyStexCubeArray.view };
                for (uint32_t k = 0; k < 5; k++) {
                    const uint32_t slot = 1 + k;
                    void *sv = sampled[k] ? sampled[k] : g_dummyImg.view, *tv = storage[k] ? storage[k] : nvmtl_heap_storage_dummy();
                    VkDescriptorImageInfo si = { VK_NULL_HANDLE, (VkImageView)sv, k ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                    VkDescriptorImageInfo ti = { VK_NULL_HANDLE, (VkImageView)tv, VK_IMAGE_LAYOUT_GENERAL };
                    VkWriteDescriptorSet w[2] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 0, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &si, NULL, NULL },
                                                  { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, hset, 2, slot, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ti, NULL, NULL } };
                    pvkUpdateDescriptorSets(g_dev, tv ? 2 : 1, w, 0, NULL);
                    pthread_mutex_lock(&g_sl_lock); nvmtl_sl_write(&g_sl, slot, 0, sv, 0); if (tv) nvmtl_sl_write(&g_sl, slot, 2, tv, 0); pthread_mutex_unlock(&g_sl_lock);
                }
                pthread_mutex_lock(&g_heap_lock); if (g_heap_next < 6) g_heap_next = 6; pthread_mutex_unlock(&g_heap_lock);
                g_heap_typed_dummies = 1;
                nvlog("vk: BINDLESS heap slots 1-5 reserved for typed dummies (2D, 2D array%s, 3D%s, cube%s, cube array%s) - a null resource id reads/writes the dummy of its declared type",
                      g_dummyStexArray.view ? "" : " MISSING", g_dummyStex3D.view ? "" : " MISSING", g_dummyStexCube.view ? "" : " MISSING", g_dummyStexCubeArray.view ? "" : " MISSING");
            }
            g_heapLayout = hl; g_heapPool = hp; g_heapSet = hset;
            {   static const char *const tn[] = { "SAMPLER", "COMBINED", "SAMPLED_IMAGE", "STORAGE_IMAGE", "UNIFORM_TEXEL", "STORAGE_TEXEL" };
                for (uint32_t i = 0; i < hnb; i++)
                    nvlog("vk: BINDLESS heap layout binding %u: type %u (%s), count %u, flags 0x%x%s%s%s", hb[i].binding, hb[i].descriptorType, hb[i].descriptorType < 6 ? tn[hb[i].descriptorType] : "?", hb[i].descriptorCount, hfs[i],
                          hfs[i] & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT ? " UPDATE_AFTER_BIND" : "", hfs[i] & VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT ? " PARTIALLY_BOUND" : "", hfs[i] & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT ? " VARIABLE_COUNT" : "");
                nvlog("vk: BINDLESS heap set %p (layout %p, pool %p, UPDATE_AFTER_BIND pool) created once at seq %llu; it is never reallocated or moved", (void *)hset, (void *)hl, (void *)hp, (unsigned long long)g_cmd_submitted); }
            nvlog("vk: BINDLESS heap ready - set 2, %d sampled images, every slot the dummy until a texture asks for its gpuResourceID", NVMTL_BINDLESS_SLOTS);
        } else {
            nvlog("vk: BINDLESS heap NOT created (vk result %d, fill %s) - gpuResourceID stays a lookup token, a runtime-indexed texture reads element 0",
                  (int)hr, fill ? "ok" : "none");
        }
        free(fill);
    }

    nvlog("vk: descriptor model ready — set 0, %d bindings (buffers 0-%d, textures %d-%d, samplers %d-%d)",
          NVMTL_NBIND, NVMTL_NBUF - 1, NVMTL_NBUF, NVMTL_NBUF + NVMTL_NTEX - 1, NVMTL_NBUF + NVMTL_NTEX, NVMTL_ADDRESS_BINDING - 1);
    nvlog("vk: + address table at %d, storage textures %d-%d (dummy %s)", NVMTL_ADDRESS_BINDING_NUMBER,
          NVMTL_STEX_BINDING_NUMBER, NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX - 1, g_dummyStex.view ? "ok" : "MISSING");
    g_descriptor_state = 1;
    return 0;
}

static int ensure_descriptors(void) {
    pthread_mutex_lock(&g_desc_lock);
    int result = ensure_descriptors_locked();
    pthread_mutex_unlock(&g_desc_lock);
    return result;
}

static void nvmtl_slots_alloc(uint32_t slot)
{ if (!nvmtl_fx_records_on()) return; pthread_mutex_lock(&g_sl_lock); if (!nvmtl_sl_init(&g_sl, NVMTL_BINDLESS_SLOTS)) nvmtl_sl_alloc(&g_sl, slot, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock); }
static void nvmtl_slots_write(uint32_t slot, uint32_t binding, const void *view)
{ if (!nvmtl_fx_records_on()) return; pthread_mutex_lock(&g_sl_lock); if (!nvmtl_sl_init(&g_sl, NVMTL_BINDLESS_SLOTS)) nvmtl_sl_write(&g_sl, slot, binding, view, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock); }
static void nvmtl_slots_drop(uint32_t slot)
{ if (!nvmtl_fx_records_on()) return; pthread_mutex_lock(&g_sl_lock); if (!nvmtl_sl_init(&g_sl, NVMTL_BINDLESS_SLOTS)) nvmtl_sl_drop(&g_sl, slot, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock); }
// NVMTL_HEAP_WRITE_FENCE=1: after every heap descriptor write, a full fence drains the CPU's write-combining buffers
// (the descriptor pool is device memory mapped through the BAR, and the ICD's sync-to-GPU does nothing for it), so a
// just-written element is visible to the GPU before the submit that reads it. A diagnostic arm, off by default.
static void nvmtl_heap_write_fence(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_HEAP_WRITE_FENCE"); on = e && e[0] == '1'; if (on) nvlog("vk: heap descriptor writes are fenced (NVMTL_HEAP_WRITE_FENCE=1)"); }
    if (!on) return;
#if defined(__x86_64__)
    __asm__ __volatile__("sfence; mfence" ::: "memory");
#else
    __sync_synchronize();
#endif
}
static void nvmtl_heap_write_locked(uint32_t slot, void *view)
{
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, (VkImageView)view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 0, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, NULL, NULL };
    pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL); nvmtl_heap_write_fence();
    nvmtl_slots_write(slot, 0, view);
}
// A heap slot for a sampler an argument buffer carries (Metal argument buffers hold samplers by gpuResourceID). Samplers
// come from nvmtl_sampler_acquire's cache, so one VkSampler per distinct state: slots are kept for the process and shared
// by every sampler object with that state. 0 = no slot (no heap, or 2047 distinct states already placed).
static void *g_heap_samplers[NVMTL_BINDLESS_SAMPLER_SLOTS]; static uint32_t g_heap_sampler_n = 1;
uint32_t nvmtl_vk_bindless_sampler_slot(void *vksampler)
{
    if (!vksampler || ensure_descriptors() || !g_heapSet || !g_heap_sampler_binding) return 0;
    uint32_t slot = 0;
    pthread_mutex_lock(&g_heap_lock);
    for (uint32_t k = 1; k < g_heap_sampler_n; k++) if (g_heap_samplers[k] == vksampler) { slot = k; break; }
    if (!slot && g_heap_sampler_n < NVMTL_BINDLESS_SAMPLER_SLOTS) {
        slot = g_heap_sampler_n++; g_heap_samplers[slot] = vksampler;
        VkDescriptorImageInfo ii = { (VkSampler)vksampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 1, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &ii, NULL, NULL };
        pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
    }
    pthread_mutex_unlock(&g_heap_lock);
    if (!slot) { static int said; if (!said++) nvlog("vk: BINDLESS sampler heap FULL (%d states) - an argument-buffer sampler reads the default", NVMTL_BINDLESS_SAMPLER_SLOTS - 1); }
    return slot;
}
uint32_t nvmtl_vk_bindless_put(void *view)
{
    if (!view || ensure_descriptors() || !g_heapSet) return 0;
    uint32_t slot = 0, live = 0;
    pthread_mutex_lock(&g_heap_lock);
    if (g_heap_next < NVMTL_BINDLESS_SLOTS) slot = g_heap_next++;
    else if (g_heap_fifo_n > NVMTL_BINDLESS_QUARANTINE) {
        slot = g_heap_fifo[g_heap_fifo_head]; g_heap_fifo_head = (g_heap_fifo_head + 1) % NVMTL_BINDLESS_SLOTS; g_heap_fifo_n--;
    }
    if (slot) { nvmtl_slots_alloc(slot); nvmtl_heap_write_locked(slot, view); live = ++g_heap_live; }
    pthread_mutex_unlock(&g_heap_lock);
    if (!slot) { static int said; if (!said++) nvlog("vk: BINDLESS heap FULL (%d live) - this texture gets a lookup token, not a slot", NVMTL_BINDLESS_SLOTS); }
    else if ((live & 0xFFF) == 0) nvlog("vk: BINDLESS heap census - %u textures hold slots", live);
    return slot;
}
// The storage descriptor of a heap slot: the texture's identity view when it can be a storage image, else the storage
// dummy, so a slot recycled from a storage texture never keeps a dead view. No-op without bindings 2-4.
void nvmtl_vk_bindless_put_storage(uint32_t slot, void *view)
{
    if (!slot || !g_heapSet || !g_heap_storage_binding) return;
    void *v = view ? view : nvmtl_heap_storage_dummy();
    if (!v) return;
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, (VkImageView)v, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 2, slot, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii, NULL, NULL };
    pthread_mutex_lock(&g_heap_lock);
    pvkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL); nvmtl_heap_write_fence();
    pthread_mutex_unlock(&g_heap_lock);
    nvmtl_slots_write(slot, 2, v);
    { static int said; if (view && !said++) nvlog("vk: BINDLESS storage heap - first storage texture at slot %u", slot); }
}
// A texture buffer's heap slot: its VkBufferView at binding 3 (uniform texel, reads) and, when the view can be written,
// binding 4 (storage texel, writes). The translator reads a texture-buffer handle from memory as that slot. 0 = no slot.
uint32_t nvmtl_vk_bindless_put_texel(void *bufview, int storage)
{
    if (!bufview || ensure_descriptors() || !g_heapSet || !g_heap_storage_binding) return 0;
    uint32_t slot = 0;
    pthread_mutex_lock(&g_heap_lock);
    if (g_heap_next < NVMTL_BINDLESS_SLOTS) slot = g_heap_next++;
    else if (g_heap_fifo_n > NVMTL_BINDLESS_QUARANTINE) {
        slot = g_heap_fifo[g_heap_fifo_head]; g_heap_fifo_head = (g_heap_fifo_head + 1) % NVMTL_BINDLESS_SLOTS; g_heap_fifo_n--;
    }
    if (slot) {
        VkBufferView bv = (VkBufferView)bufview;
        VkDescriptorImageInfo di = { VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet w[3]; uint32_t n = 0;
        if (g_dummyImg.view) w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 0, slot, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &di, NULL, NULL };
        w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 3, slot, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &bv };
        if (storage) w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 4, slot, 1, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, &bv };
        pvkUpdateDescriptorSets(g_dev, n, w, 0, NULL); nvmtl_heap_write_fence();
        g_heap_live++;
        nvmtl_slots_alloc(slot); nvmtl_slots_write(slot, 0, g_dummyImg.view); nvmtl_slots_write(slot, 3, bufview); if (storage) nvmtl_slots_write(slot, 4, bufview);
    }
    pthread_mutex_unlock(&g_heap_lock);
    { static int said; if (slot && !said++) nvlog("vk: BINDLESS texel heap - first texture buffer at slot %u%s", slot, storage ? " (writable)" : ""); }
    return slot;
}
void nvmtl_vk_bindless_drop(uint32_t slot);
#define NVMTL_BL_CAP (1u << 18)
static void **g_bl_key; static uint32_t *g_bl_val; static uint32_t g_bl_n; static pthread_mutex_t g_bl_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t nvmtl_bl_hash(const void *p) { uint64_t x = (uint64_t)(uintptr_t)p; x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return (uint32_t)x & (NVMTL_BL_CAP - 1); }
static int nvmtl_bl_find_locked(const void *v) { uint32_t h = nvmtl_bl_hash(v); while (g_bl_key[h]) { if (g_bl_key[h] == v) return (int)h; h = (h + 1) & (NVMTL_BL_CAP - 1); } return -1; }
uint32_t nvmtl_bl_slot(void *view)
{
    if (!view || !g_heapSet) return 0;
    pthread_mutex_lock(&g_bl_lock);
    if (!g_bl_key) { g_bl_key = (void **)calloc(NVMTL_BL_CAP, sizeof *g_bl_key); g_bl_val = (uint32_t *)calloc(NVMTL_BL_CAP, sizeof *g_bl_val);
        if (!g_bl_key || !g_bl_val) { free(g_bl_key); free(g_bl_val); g_bl_key = NULL; g_bl_val = NULL; pthread_mutex_unlock(&g_bl_lock); return 0; } }
    int at = nvmtl_bl_find_locked(view);
    if (at >= 0) { uint32_t s = g_bl_val[at]; pthread_mutex_unlock(&g_bl_lock); return s; }
    const int full = g_bl_n >= NVMTL_BL_CAP / 2;
    pthread_mutex_unlock(&g_bl_lock);
    if (full) { static int said; if (!said++) nvlog("vk: bindless-all map FULL - this texture reads the dummy"); return 0; }
    uint32_t s = nvmtl_vk_bindless_put(view);
    if (!s) return 0;
    pthread_mutex_lock(&g_bl_lock);
    at = nvmtl_bl_find_locked(view);
    if (at >= 0) { uint32_t won = g_bl_val[at]; pthread_mutex_unlock(&g_bl_lock); nvmtl_vk_bindless_drop(s); return won; }
    uint32_t h = nvmtl_bl_hash(view); while (g_bl_key[h]) h = (h + 1) & (NVMTL_BL_CAP - 1);
    g_bl_key[h] = view; g_bl_val[h] = s; g_bl_n++;
    pthread_mutex_unlock(&g_bl_lock);
    { static unsigned said; if (said++ < 2) nvlog("vk: bindless-all - textures reach shaders as heap slots in the per-draw table (first slot %u)", s); }
    return s;
}
static void nvmtl_bl_forget(const void *view)
{
    if (!view) return;
    pthread_mutex_lock(&g_bl_lock);
    int at = g_bl_key ? nvmtl_bl_find_locked(view) : -1;
    if (at < 0) { pthread_mutex_unlock(&g_bl_lock); return; }
    uint32_t slot = g_bl_val[at], i = (uint32_t)at, j = i;
    g_bl_key[i] = NULL; g_bl_n--;
    for (;;) {
        j = (j + 1) & (NVMTL_BL_CAP - 1);
        if (!g_bl_key[j]) break;
        uint32_t k = nvmtl_bl_hash(g_bl_key[j]);
        if ((j > i && (k <= i || k > j)) || (j < i && (k <= i && k > j))) { g_bl_key[i] = g_bl_key[j]; g_bl_val[i] = g_bl_val[j]; g_bl_key[j] = NULL; i = j; }
    }
    pthread_mutex_unlock(&g_bl_lock);
    nvmtl_vk_bindless_drop(slot);
}
static PFN_vkDestroyImageView g_bl_real_destroy_view;
static VKAPI_ATTR void VKAPI_CALL nvmtl_bl_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a)
{ nvmtl_bl_forget((const void *)v); g_bl_real_destroy_view(d, v, a); }
void nvmtl_bl_hook_destroy(void) { if (!g_bl_real_destroy_view && pvkDestroyImageView) { g_bl_real_destroy_view = pvkDestroyImageView; pvkDestroyImageView = nvmtl_bl_destroy_view; } }
static void nvmtl_vk_bindless_drop_now(uint32_t slot);
// A texture's heap slot is dropped when the texture object dies. With the image grace on, the image itself outlives
// that death until the submits in flight have completed, but the slot's descriptors went to the dummies at once - a
// kernel already submitted that writes through the slot then wrote the dummy (lost writes). The drop now waits for
// the same completion the image does; the quarantine on reuse starts from the real drop.
typedef struct nvmtl_slot_drop { uint32_t slot; nvmtl_pl_node life; } nvmtl_slot_drop;
static nvmtl_pl_state g_sd; static pthread_mutex_t g_sd_lock = PTHREAD_MUTEX_INITIALIZER;
void nvmtl_vk_bindless_drop(uint32_t slot)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS) return;
    pthread_mutex_lock(&g_fx_lock); nvmtl_fx_slot_gone(&g_fx, g_cmd_submitted, slot); pthread_mutex_unlock(&g_fx_lock);
    if (nvmtl_image_grace_on()) {
        nvmtl_slot_drop *d = calloc(1, sizeof *d);
        if (d) {
            d->slot = slot; nvmtl_pl_stamp(&d->life, g_cmd_submitted);
            pthread_mutex_lock(&g_sd_lock); nvmtl_pl_made(&g_sd);
            const int now = nvmtl_pl_release(&g_sd, &d->life, __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE), 0);
            pthread_mutex_unlock(&g_sd_lock);
            if (now) { nvmtl_vk_bindless_drop_now(slot); free(d); }
            return;
        }
    }
    nvmtl_vk_bindless_drop_now(slot);
}
static void nvmtl_slot_drop_reap(void)
{
    nvmtl_pl_node *due; unsigned n;
    pthread_mutex_lock(&g_sd_lock); n = nvmtl_pl_reap(&g_sd, __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE), &due); pthread_mutex_unlock(&g_sd_lock);
    while (due) { nvmtl_pl_node *e = due; due = e->cool; nvmtl_slot_drop *d = (nvmtl_slot_drop *)((char *)e - offsetof(nvmtl_slot_drop, life)); nvmtl_vk_bindless_drop_now(d->slot); free(d); }
    if (n && (g_sd.reaped & 0xFFF) < n) nvlog("vk: heap slots dropped after their submits completed: %llu so far, %llu waiting", (unsigned long long)g_sd.reaped, (unsigned long long)g_sd.ncool);
}
static void nvmtl_vk_bindless_drop_now(uint32_t slot)
{
    pthread_mutex_lock(&g_heap_lock);
    nvmtl_heap_write_locked(slot, g_dummyImg.view);
    // The slot's storage-image and texel-buffer descriptors (bindings 2-4) go back to the dummies too. They stayed as
    // the dead resource left them: a slot reused after the quarantine then still carried the old storage descriptor at
    // binding 2 (a new sampled texture rewrites binding 0 only), and a kernel writing through it stored into the old
    // image's memory - a page fault once that memory was freed (the first-scene fault with the five-binding heap on).
    if (g_heap_storage_binding) {
        VkDescriptorImageInfo si = { VK_NULL_HANDLE, (VkImageView)nvmtl_heap_storage_dummy(), VK_IMAGE_LAYOUT_GENERAL };
        VkBufferView tv = (VkBufferView)g_dummyTexView;
        VkWriteDescriptorSet w[3]; uint32_t n = 0;
        if (nvmtl_heap_storage_dummy()) w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 2, slot, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &si, NULL, NULL };
        if (tv) { w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 3, slot, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &tv };
                  w[n++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, g_heapSet, 4, slot, 1, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, &tv }; }
        if (n) { pvkUpdateDescriptorSets(g_dev, n, w, 0, NULL); nvmtl_heap_write_fence(); }
        if (nvmtl_heap_storage_dummy()) nvmtl_slots_write(slot, 2, nvmtl_heap_storage_dummy());
        if (tv) { nvmtl_slots_write(slot, 3, tv); nvmtl_slots_write(slot, 4, tv); }
    }
    nvmtl_slots_drop(slot);
    g_heap_fifo[(g_heap_fifo_head + g_heap_fifo_n) % NVMTL_BINDLESS_SLOTS] = slot; g_heap_fifo_n++;
    if (g_heap_live) g_heap_live--;
    pthread_mutex_unlock(&g_heap_lock);
}

int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset);

// Each texture change dirties its own cached address entry. Buffer-only changes
// leave these entries intact; each GPU snapshot still receives its own copy.
// Keep a full-rebuild fallback and an optional comparison for diagnostics.
static int g_addr_tex_inc, g_addr_tex_verify;
static pthread_once_t g_addr_tex_once = PTHREAD_ONCE_INIT;
static void nvmtl_addr_tex_options(void)
{
    const char *inc = getenv("NVMTL_ADDR_TEX_INC"), *verify = getenv("NVMTL_ADDR_TEX_VERIFY");
    g_addr_tex_inc = !(inc && inc[0] == '0');
    g_addr_tex_verify = verify && verify[0] == '1';
}
static int nvmtl_addr_tex_inc_on(void)
{
    pthread_once(&g_addr_tex_once, nvmtl_addr_tex_options);
    return g_addr_tex_inc;
}
static int nvmtl_addr_tex_verify_on(void)
{
    pthread_once(&g_addr_tex_once, nvmtl_addr_tex_options);
    return g_addr_tex_verify;
}

static int nvmtl_bind_slot(nvk_cmdbuf *c, uint32_t set, uint32_t binding, uint8_t kind, void *h, size_t off)
{
    if (set > 1 || binding >= NVMTL_NBIND) return -1;
    if (kind != NVMTL_SLOT_NONE && h && !nvmtl_handle_plausible(h)) {
        static int said;
        if (said < 8) {
            said++;
            nvlog("vk: binding %u of set %u (kind %u) was given handle 0x%llx, which cannot be a live object - the slot is "
                  "left empty (said up to 8 times)", binding, set, kind, (unsigned long long)(uintptr_t)h);
        }
        kind = NVMTL_SLOT_NONE; h = NULL; off = 0;
    }
    if (!c->table) {
        c->table = nvmtl_bindtable_alloc();
        if (!c->table) { nvlog("vk: out of memory for the binding table"); return -1; }
    }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    nvmtl_slot *sl = &t->s[set][binding];
    if (sl->kind != kind || sl->h != h || sl->off != off) {
        t->dirty[set] = 1;
        t->chg[set][binding >> 6] |= 1ull << (binding & 63);
        if (kind != NVMTL_SLOT_BUF || sl->kind != NVMTL_SLOT_BUF) t->texgen[set]++;
        if (binding >= NVMTL_NBUF && binding < NVMTL_NBUF + NVMTL_NTEX) {
            const uint32_t k = binding - NVMTL_NBUF;
            if (nvmtl_addr_tex_inc_on()) t->address_tex_dirty[set][k >> 6] |= 1ull << (k & 63);
            else t->address_tex_valid[set] = 0;
        }
    }
    if (sl->kind != kind || sl->h != h) nvmtl_hz_slot_bound(c, t, set, binding, kind, h);   // hazard keys change only with the handle
    sl->kind = kind; sl->h = h; sl->off = off;
    return 0;
}

int nvmtl_vk_emb_same(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1 || !fn || n > NVMTL_EMB_KEYMAX || !nvmtl_dirty_only_on()) return 0;
    return t->emb_fn[set] == fn && t->emb_gen[set] == t->texgen[set] && t->emb_n[set] == n && !memcmp(t->emb_key[set], key, (size_t)n * 8);
}
void nvmtl_vk_emb_note(nvk_cmdbuf *c, uint32_t set, const void *fn, const uint64_t *key, uint32_t n)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1) return;
    if (!fn || n > NVMTL_EMB_KEYMAX) { t->emb_fn[set] = NULL; return; }
    t->emb_fn[set] = fn; t->emb_gen[set] = t->texgen[set]; t->emb_n[set] = n; memcpy(t->emb_key[set], key, (size_t)n * 8);
}
int nvmtl_vk_bind_buffer_offset(nvk_cmdbuf *c, uint32_t set, uint32_t index, size_t offset)
{
    if (set > 1 || index >= NVMTL_NBUF || !c->table) return -1;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (t->s[set][index].kind != NVMTL_SLOT_BUF) return -1;
    if (offset >= t->s[set][index].size) { nvlog("buffer offset %zu exceeds buffer length %zu", offset, t->s[set][index].size); return -1; }
    if (t->s[set][index].off != offset) { t->dirty[set] = 1; t->chg[set][index >> 6] |= 1ull << (index & 63); }
    t->s[set][index].off = offset;
    return 0;
}

#define NVMTL_TABLES_PER_PAGE 256
#define NVMTL_TABLE_BYTES ((2 * NVMTL_NBUF + NVMTL_NTEX) * sizeof(uint64_t))
typedef struct nvmtl_address_page { nvk_buffer buffer; struct nvmtl_address_page *next; nvmtl_pl_node life; uint8_t self_ready; } nvmtl_address_page;
// A cached command pool keeps its NVK memory chunks, and every chunk holds a user-client connection
// for as long as it lives: nvrm_xnu maps with IOConnectMapMemory64(conn, 0, ...), which is ONE mapping
// per connection by design, so live mappings and live connections are the same number. macOS refuses
// past roughly 1024 of them, and at 256 cached pools of ~16 chunks each that ceiling is reached
// mid-run: measured 4,084 opens against 8 closes, then 1,025 IOServiceOpen failures, each surfacing to
// the app as VK_ERROR_OUT_OF_DEVICE_MEMORY until it aborted. Caching 32 pools keeps the reuse that
// matters (the hot path takes one straight back) while staying far under the ceiling - with reuse
// switched off entirely the failures went 1,025 -> 0, which is what proved the mechanism.
// NVMTL_KEEP_POOLS tunes it without a rebuild.
#include "nvmtl_pool_cost.inc"
#define NVMTL_KEEP 256
static unsigned nvmtl_keep_cap(void)
{
    static int cap = -1;
    if (cap < 0) {
        const char *e = getenv("NVMTL_KEEP_POOLS");
        pthread_once(&nvmtl_pool_cost_once, nvmtl_pool_cost_load);
        long v = (e && *e) ? strtol(e, NULL, 10) : (nvmtl_pool_mapping_cost ? NVMTL_KEEP : 32);
        if (v < 1) v = 1;
        if (v > NVMTL_KEEP) v = NVMTL_KEEP;
        cap = (int)v;
        nvlog("vk: command-pool cache capped at %d (each cached pool holds NVK chunks, and each chunk "
              "holds a user-client connection; macOS refuses past ~1024)", cap);
    }
    return (unsigned)cap;
}
static pthread_mutex_t g_keep_lock = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool g_keep_pool[NVMTL_KEEP]; static unsigned g_keep_npool;
static unsigned g_keep_pool_cost[NVMTL_KEEP], g_keep_pool_maps;
static unsigned long long g_keep_pool_hit, g_keep_pool_miss, g_keep_pool_drop, g_keep_pool_unproven;
// Every miss here is a fresh NVK pool whose 64 KB chunks are each an RM allocation, a VA bind, and a user-client open + map
// on the recording thread, and every drop or unproven pool is the matching close + unmap + free on the completion thread.
// In a 20 s Cyberpunk sample that was ~3,000 recording-thread and ~1,800 completion-thread samples, so the cache's hit
// rate is logged (every 4096 command buffers) to tell which of the three is costing it: misses (cache too small for
// the burst), drops (cache full at retire), or unproven (no witness, so the pool cannot be reused at all).
static void nvmtl_keep_pool_census(void)
{
    static _Atomic unsigned long long n;
    if ((atomic_fetch_add_explicit(&n, 1, memory_order_relaxed) & 4095) != 4095) return;
    pthread_mutex_lock(&g_keep_lock);
    const unsigned long long h = g_keep_pool_hit, m = g_keep_pool_miss, d = g_keep_pool_drop, u = g_keep_pool_unproven;
    const unsigned np = g_keep_npool;
    pthread_mutex_unlock(&g_keep_lock);
    nvlog("vk: command-pool cache: hits=%llu misses=%llu (%.1f%%) drops=%llu unproven=%llu cached=%u/%u (NVMTL_KEEP_POOLS)",
          h, m, (h + m) ? 100.0 * (double)m / (double)(h + m) : 0.0, d, u, np, nvmtl_keep_cap());
}
static nvmtl_address_page *g_keep_page[NVMTL_KEEP]; static unsigned g_keep_npage;
// Set once a process has lost NVMTL_WIT_LOST_MAX witnesses: reuse stops and every pool is destroyed after its fence
// signals, so a witness that keeps going missing costs speed, never memory. Each lost witness has already cost its
// submit thread the verdict's wait (1 s), unless a later witness already holds its slot, so the cap is small.
#define NVMTL_WIT_LOST_MAX 8
static int g_keep_retired;
static int nvmtl_keep_on(void)
{
    static int on = -1;
    if (__atomic_load_n(&g_keep_retired, __ATOMIC_ACQUIRE)) return 0;
    if (on < 0) {
        const char *e = getenv("NVMTL_POOL_REUSE");
        on = (!e || e[0] == '1') && getenv("NVMTL_NO_POOL_REUSE") == NULL;
        if (on) nvlog("vk: pool reuse ON (witness-guarded default) - empty command pools and address pages kept (<= %d), reused only on THE WITNESS", NVMTL_KEEP);
        else nvlog("vk: pool reuse OFF by environment - command pools and address pages are created and destroyed per commit");
    }
    return on;
}
static VkCommandPool nvmtl_keep_pool_pop(void)
{
    VkCommandPool p = VK_NULL_HANDLE;
    if (!nvmtl_keep_on()) return p;
    pthread_once(&nvmtl_pool_cost_once, nvmtl_pool_cost_load);
    pthread_mutex_lock(&g_keep_lock);
    if (g_keep_npool) {
        unsigned i = --g_keep_npool; p = g_keep_pool[i];
        g_keep_pool_maps -= g_keep_pool_cost[i]; g_keep_pool_hit++;
    } else g_keep_pool_miss++;
    pthread_mutex_unlock(&g_keep_lock);
    nvmtl_keep_pool_census();
    return p;
}
static int nvmtl_keep_pool_push(VkCommandPool p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    pthread_once(&nvmtl_pool_cost_once, nvmtl_pool_cost_load);
    unsigned cost = nvmtl_pool_mapping_cost ? nvmtl_pool_mapping_cost(p) : 0;
    pthread_mutex_lock(&g_keep_lock);
    if (g_keep_npool < nvmtl_keep_cap() && (!nvmtl_pool_mapping_cost ||
        (cost <= nvmtl_pool_mapping_budget() && g_keep_pool_maps <= nvmtl_pool_mapping_budget() - cost))) {
        unsigned i = g_keep_npool++; g_keep_pool[i] = p; g_keep_pool_cost[i] = cost;
        g_keep_pool_maps += cost; kept = 1;
    } else g_keep_pool_drop++;
    unsigned npool = g_keep_npool, maps = g_keep_pool_maps;
    unsigned long long hits = g_keep_pool_hit, misses = g_keep_pool_miss, drops = g_keep_pool_drop;
    pthread_mutex_unlock(&g_keep_lock);
    if (nvmtl_pool_mapping_cost && npool && !(npool & (npool - 1)))
        nvlog("vk: weighted pool cache pools=%u mappings=%u/%u hits=%llu misses=%llu drops=%llu",npool,maps,nvmtl_pool_mapping_budget(),hits,misses,drops);
    return kept;
}
static nvmtl_address_page *nvmtl_keep_page_pop(void)
{
    nvmtl_address_page *p = NULL;
    if (!nvmtl_keep_on()) return p;
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage) p = g_keep_page[--g_keep_npage]; pthread_mutex_unlock(&g_keep_lock);
    return p;
}
static int nvmtl_keep_page_push(nvmtl_address_page *p)
{
    int kept = 0;
    if (!nvmtl_keep_on()) return 0;
    // The page cache is deliberately still NVMTL_KEEP, not nvmtl_keep_cap(): an address page is one
    // nvk_buffer, so if its allocation holds a connection too, 256 cached pages are 256 more against
    // the same ceiling. The measurement does not implicate them - every failing nvRmApiMapMemory stack
    // in the 10-28 dtrace was nvk_cmd_pool_alloc_mem (1,018) or nvk_CreateQueryPool (6), and no
    // address-page stack appeared - so this is left alone rather than capped on a guess. Measure
    // connections per page (IOServiceOpen against the nvmtl_keep_page_push stack) before changing it.
    pthread_mutex_lock(&g_keep_lock); if (g_keep_npage < NVMTL_KEEP) { p->next = NULL; g_keep_page[g_keep_npage++] = p; kept = 1; } pthread_mutex_unlock(&g_keep_lock);
    return kept;
}
#define NVMTL_WIT_SLOTS 4096u
#define NVMTL_WSEQ_BLIND 0xFFFFFFFFu
/* The fence signalled but the witness never landed: the GPU is done with the command buffer, but its pool and address
 * pages are not certified for reuse, so retire leaks them instead of keeping or destroying them. */
#define NVMTL_WSEQ_LOST 0xFFFFFFFEu
static nvk_buffer g_wit; static int g_wit_state;
static uint32_t g_wit_seq;
static uint64_t g_wit_ok, g_wit_waited, g_wit_leak, g_wit_lapped, g_wit_blind, g_wit_ctl_run, g_wit_ctl_fired, g_wit_lost;
static int nvmtl_wit_ready(void)
{
    int st = __atomic_load_n(&g_wit_state, __ATOMIC_ACQUIRE);
    if (st) return st > 0;
    pthread_mutex_lock(&g_keep_lock);
    st = g_wit_state;
    if (!st) {
        if (nvmtl_vk_buffer_create(NVMTL_WIT_SLOTS * 4, 1, &g_wit) == 0 && g_wit.map) { memset(g_wit.map, 0, NVMTL_WIT_SLOTS * 4); st = 1; }
        else { nvmtl_vk_buffer_destroy(&g_wit); st = -1;
               nvlog("vk: keep witness buffer REFUSED - command pools and address pages go back to create/destroy per commit"); }
        __atomic_store_n(&g_wit_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_keep_lock);
    return st > 0;
}
static uint32_t nvmtl_wit_read(uint32_t s) { return ((volatile uint32_t *)g_wit.map)[s % NVMTL_WIT_SLOTS]; }
// The per-dispatch witness: after every compute dispatch (and every render pass end) a 4-byte fill of a host-visible
// ring word with (the command buffer's begin ordinal << 16 | the dispatch ordinal), ordered after the dispatch, so a
// device loss can say which dispatch of the dying command buffer completed last - the faulting one is the next.
// A barrier and a fill per dispatch: a diagnostic. NVMTL_DISPATCH_WITNESS=1/0 overrides the build's default.
#define NVMTL_DWIT_N 65536u
static nvk_buffer g_dwit; static int g_dwit_state; static _Atomic uint32_t g_dwit_next;
static int nvmtl_dwit_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_DISPATCH_WITNESS");
#if NVMTL_RELEASE
        on = e && e[0] == '1';
#else
        on = !(e && e[0] == '0');
#endif
        if (on) nvlog("vk: per-dispatch witness ON - a barrier + 4-byte fill after every compute dispatch names the last completed dispatch at device loss (NVMTL_DISPATCH_WITNESS=%s)", e ? e : "unset"); }
    return on;
}
static int nvmtl_dwit_ready(void)
{
    int st = __atomic_load_n(&g_dwit_state, __ATOMIC_ACQUIRE);
    if (st) return st > 0;
    pthread_mutex_lock(&g_keep_lock);
    st = g_dwit_state;
    if (!st) {
        if (nvmtl_vk_buffer_create(NVMTL_DWIT_N * 4, 1, &g_dwit) == 0 && g_dwit.map) { memset(g_dwit.map, 0, NVMTL_DWIT_N * 4); st = 1; }
        else { nvmtl_vk_buffer_destroy(&g_dwit); st = -1; nvlog("vk: per-dispatch witness buffer REFUSED - no last-completed-dispatch line at a loss"); }
        __atomic_store_n(&g_dwit_state, st, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_keep_lock);
    return st > 0;
}
// The ordering barrier: the same barrier the per-dispatch witness emits, without the witness's 4-byte record.
// In measurement the witness was the only configuration in which Cyberpunk's benchmark completed every time
// (3 of 3, 37.55-39.44 fps) and rendered the bar's lighting correctly; with its barrier absent the game
// faulted at addresses no buffer covers and over-lit interiors - a pass reading what an earlier compute
// dispatch or render pass had not finished writing. Turning off the plugin's concurrent-encoder rule (H7)
// alone removed most of it but one run in two still faulted, because the witness also orders the end of
// every RENDER PASS: render-target writes must land before a following compute pass reads them, and the
// narrow compute->compute barrier never covers color-attachment output. This keeps exactly the witness's
// stages and access so the measured behaviour carries over unchanged. NVMTL_NO_ORDER_BARRIER=1 removes it for
// an A/B.
static int nvmtl_order_barrier_state(void)
{
    static int st = -2;
    if (st == -2) {
        const char *e = getenv("NVMTL_NO_ORDER_BARRIER");
        st = (e && e[0] == '1') ? 0 : (e && e[0] == '0') ? 1 : -1;
        nvlog("vk: ordering barrier after every compute dispatch and render pass %s",
              st == 0 ? "OFF (NVMTL_NO_ORDER_BARRIER=1)" :
              st == 1 ? "ON (NVMTL_NO_ORDER_BARRIER=0)" :
              nvmtl_hz_mode() == 1 ? "deferred to hazard model on tracked paths" : "ON");
    }
    return st;
}
static void nvmtl_order_barrier_tracked(nvk_cmdbuf *c, int hz_tracked)
{
    if (!c->cb) return;
    const int st = nvmtl_order_barrier_state();
    const char *env = st == 0 ? "1" : st == 1 ? "0" : NULL;
    if (!nvmtl_order_barrier_needed(env, nvmtl_hz_mode(), hz_tracked)) return;
    VkMemoryBarrier after = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &after, 0, NULL, 0, NULL);
}
static void nvmtl_order_barrier(nvk_cmdbuf *c)
{
    nvmtl_order_barrier_tracked(c, 0);
}
static void nvmtl_dwit_mark(nvk_cmdbuf *c, uint32_t ordinal)
{
    if (!nvmtl_dwit_on() || !nvmtl_dwit_ready() || !c->cb) return;
    const uint32_t idx = atomic_fetch_add(&g_dwit_next, 1) % NVMTL_DWIT_N;
    const uint32_t value = ((c->begin_id & 0xFFFFu) << 16) | (ordinal & 0xFFFFu);
    VkMemoryBarrier after = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &after, 0, NULL, 0, NULL);
    pvkCmdFillBuffer(c->cb, (VkBuffer)g_dwit.buf, (VkDeviceSize)idx * 4, 4, value);
}
// The highest completed dispatch ordinal of command buffer c the witness ring holds (0 = none seen).
static uint32_t nvmtl_dwit_last(const nvk_cmdbuf *c)
{
    if (__atomic_load_n(&g_dwit_state, __ATOMIC_ACQUIRE) <= 0 || !g_dwit.map) return 0;
    const volatile uint32_t *w = (const volatile uint32_t *)g_dwit.map; uint32_t best = 0;
    for (uint32_t i = 0; i < NVMTL_DWIT_N; i++) {
        const uint32_t v = w[i];
        if ((v >> 16) != (c->begin_id & 0xFFFFu) || (v & 0x8000u)) continue;   // another command buffer, or a render-pass end mark
        const uint32_t o = v & 0x7FFFu;
        if (o > best && o <= c->fx.total) best = o;
    }
    return best;
}
static uint32_t nvmtl_wit_record(nvk_cmdbuf *c)
{
    /* A command buffer that ran compiled machine code is never certified for reuse: the program, its
     * constant bank and its launch descriptor come from this pool's upload memory outside what the
     * witness proves finished, so a kept pool could be overwritten while the GPU still reads them. */
    if (c->in_rp || c->direct_sass || !nvmtl_wit_ready()) { __atomic_add_fetch(&g_wit_blind, 1, __ATOMIC_RELAXED); return NVMTL_WSEQ_BLIND; }
    uint32_t s;
    do s = __atomic_add_fetch(&g_wit_seq, 1, __ATOMIC_RELAXED); while (s == 0 || s >= NVMTL_WSEQ_LOST);
    VkMemoryBarrier toT = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &toT, 0, NULL, 0, NULL);
    // NVMTL_WIT_SKIP_EVERY=N leaves every Nth witness unwritten: the test that a lost witness costs one pool, not the process
    static long skip_every = -1; if (skip_every < 0) { const char *e = getenv("NVMTL_WIT_SKIP_EVERY"); skip_every = e ? atol(e) : 0; }
    if (!(skip_every > 0 && s % (uint32_t)skip_every == 0))
        pvkCmdFillBuffer(c->cb, (VkBuffer)g_wit.buf, (VkDeviceSize)(s % NVMTL_WIT_SLOTS) * 4, 4, s);
    VkMemoryBarrier toH = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toH, 0, NULL, 0, NULL);
    return s;
}
static void nvmtl_wit_control(uint32_t s)
{
    static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_KEEP_WITNESS_CONTROL"); on = e && e[0] == '1'; }
    if (!on || s == 0 || s >= NVMTL_WSEQ_LOST) return;
    __atomic_add_fetch(&g_wit_ctl_run, 1, __ATOMIC_RELAXED);
    if (nvmtl_wit_read(s) != s) __atomic_add_fetch(&g_wit_ctl_fired, 1, __ATOMIC_RELAXED);
    else nvlog("vk: keep witness CONTROL DID NOT FIRE - slot already held %u before its submit; the witness proves nothing", s);
}
static int nvmtl_keep_verdict(uint32_t s)
{
    if (!nvmtl_keep_on() || s == NVMTL_WSEQ_BLIND) return 0;
    if (s == 0) return 1;
    if (s == NVMTL_WSEQ_LOST) return -1;
    if (g_state != 1 || g_wit_state <= 0) return -1;
    if (nvmtl_wit_read(s) == s) { __atomic_add_fetch(&g_wit_ok, 1, __ATOMIC_RELAXED); return 1; }
    // Sequence allocation precedes the submit lock, and pre-submit hooks may submit recursively.
    // A later sequence in the same slot therefore does not prove that this command ran first.
    // Require this command's exact witness; uncertain pools retain the existing lost-witness policy.
    static long wait_ms = -1; if (wait_ms < 0) { const char *e = getenv("NVMTL_WIT_WAIT_MS"); wait_ms = e ? atol(e) : 1000; }
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (;;) {
        const uint32_t v = nvmtl_wit_read(s);
        const uint64_t us = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000;
        if (v != s && v % NVMTL_WIT_SLOTS == s % NVMTL_WIT_SLOTS && (int32_t)(v - s) > 0) {
            if (!__atomic_fetch_add(&g_wit_lapped, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u overwritten by %u before its verdict - pool and pages LEAKED, not reused", s, v);
            return -1;
        }
        if (v == s) {
            if (!__atomic_fetch_add(&g_wit_waited, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u landed only %llu us AFTER the flush returned - the flush is not synchronous any more", s, (unsigned long long)us);
            return 1;
        }
        if (us >= (uint64_t)wait_ms * 1000) {
            if (!__atomic_fetch_add(&g_wit_leak, 1, __ATOMIC_RELAXED))
                nvlog("vk: keep witness %u NOT seen after %ld ms (slot holds %u) - pool and pages LEAKED, not reused", s, wait_ms, v);
            return -1;
        }
        if (us < 1000) sched_yield(); else usleep(50);
    }
}
static int g_perf_on = -1;
static pthread_mutex_t g_perf_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t n, ns, bytes; } nvmtl_perf_acc;
static nvmtl_perf_acc g_perf[NVP_N]; static uint64_t g_perf_last;
static __thread int g_perf_kind;
uint64_t nvmtl_perf_now(void)
{
    if (g_perf_on < 0) { const char *e = getenv("NVMTL_PERF_LOG"); g_perf_on = e && e[0] && e[0] != '0'; }
    return g_perf_on ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
}
void nvmtl_perf_note(int what, uint64_t t0, uint64_t bytes)
{
    if (!t0 || what < 0 || what >= NVP_N) return;
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - t0;
    pthread_mutex_lock(&g_perf_lock); g_perf[what].n++; g_perf[what].ns += dt; g_perf[what].bytes += bytes; pthread_mutex_unlock(&g_perf_lock);
}
static void nvmtl_perf_submit(unsigned sets, const uint64_t *pt)
{
    if (!pt[0]) return;
    static const char *const nm[NVP_N] = { "begin", "bufnew", "bufpool", "bufdel", "heap", "syncin", "syncout", "copy" };
    char s[640]; int k = 0; s[0] = 0;
    pthread_mutex_lock(&g_perf_lock);
    const double gap = !g_perf_kind && g_perf_last ? (double)(pt[0] - g_perf_last) / 1e3 : 0;
    for (int i = 0; i < NVP_N; i++) if (g_perf[i].n && k < (int)sizeof s - 64)
        k += snprintf(s + k, sizeof s - (size_t)k, " %s %llu:%.1f:%lluK", nm[i], (unsigned long long)g_perf[i].n,
                      (double)g_perf[i].ns / 1e3, (unsigned long long)(g_perf[i].bytes >> 10));
    memset(g_perf, 0, sizeof g_perf);
    if (!g_perf_kind) g_perf_last = pt[7];
    pthread_mutex_unlock(&g_perf_lock);
    fprintf(stderr, "PERFSUB k%d sets %u gap %.1f hook %.1f end %.1f fence %.1f submit %.1f wait %.1f retire %.1f wit %llu:%llu:%llu:%llu ctl %llu/%llu |%s\n",
            g_perf_kind, sets, gap, (double)(pt[1] - pt[0]) / 1e3, (double)(pt[2] - pt[1]) / 1e3, (double)(pt[3] - pt[2]) / 1e3,
            (double)(pt[4] - pt[3]) / 1e3, (double)(pt[5] - pt[4]) / 1e3, (double)(pt[7] - pt[6]) / 1e3,
            (unsigned long long)g_wit_ok, (unsigned long long)g_wit_waited, (unsigned long long)g_wit_leak,
            (unsigned long long)g_wit_blind, (unsigned long long)g_wit_ctl_fired, (unsigned long long)g_wit_ctl_run, s);
}
static int nvmtl_address_snapshot(nvk_cmdbuf *c, uint32_t which, VkDescriptorBufferInfo *out) {
    if (c->icb_slot && c->icb_slot <= c->icb_ntabs && which < 2 && c->icb_tabs[which]) {   // GPU-encoded ICB replay: this slot's prepared table
        const uint64_t *e = c->icb_tabs[which] + 2u * (c->icb_slot - 1u);
        *out = (VkDescriptorBufferInfo){ (VkBuffer)(uintptr_t)e[0], (VkDeviceSize)e[1], NVMTL_TABLE_BYTES };
        return 0;
    }
    static int addr_fast = -1;
    if (addr_fast < 0) { const char *e = getenv("NVMTL_ADDR_FAST"); addr_fast = !(e && e[0] == '0'); }
    unsigned slot = c->address_count % NVMTL_TABLES_PER_PAGE;
    nvmtl_address_page *page = c->address_pages;
    if (slot == 0) {
        page = nvmtl_keep_page_pop();
        if (!page) {
            page = calloc(1, sizeof(*page));
            if (!page) return -1;
            if (nvmtl_vk_buffer_create(NVMTL_TABLE_BYTES * NVMTL_TABLES_PER_PAGE, 1, &page->buffer)) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); return -1; }
            nvmtl_live_relabel(&page->buffer, NVMTL_LV_PAGE);
        }
        if (addr_fast && !page->self_ready) {
            const uint64_t base = nvmtl_vk_buffer_address(&page->buffer);
            if (base) {
                for (unsigned s = 0; s < NVMTL_TABLES_PER_PAGE; ++s) {
                    uint64_t *sa = (uint64_t *)((uint8_t *)page->buffer.map + s * NVMTL_TABLE_BYTES);
                    const uint64_t sbase = base + (uint64_t)s * NVMTL_TABLE_BYTES;
                    for (unsigned i = 0; i < NVMTL_NBUF; ++i) sa[NVMTL_NBUF + i] = sbase + i * sizeof(uint64_t);
                }
                page->self_ready = 1;
            }
        }
        page->next = c->address_pages; c->address_pages = page;
        pthread_mutex_lock(&g_pl_lock); nvmtl_pl_made(&g_pl); pthread_mutex_unlock(&g_pl_lock);
    }
    uint64_t *addresses = (uint64_t *)((uint8_t *)page->buffer.map + slot * NVMTL_TABLE_BYTES);
    nvmtl_bindtable *t = c->table;
    // Every unbound buffer uses the same address. Query it once, rather than
    // calling through NVK for each of the usual 31 empty slots on every draw.
    const uint64_t dummy = nvmtl_vk_buffer_address(&g_dummyBuf);
    for (unsigned i = 0; i < NVMTL_NBUF; ++i) {
        nvmtl_slot *s = t ? &t->s[which][i] : NULL;
        addresses[i] = s && s->kind == NVMTL_SLOT_BUF ? s->address + s->off : dummy;
    }
    if (!addr_fast || !page->self_ready) {
        uint64_t self = nvmtl_vk_buffer_address(&page->buffer);
        if (!self) nvlog("address table: page has no device address - array_ref<void> arguments will read 0");
        else self += slot * NVMTL_TABLE_BYTES;
        for (unsigned i = 0; i < NVMTL_NBUF; ++i) addresses[NVMTL_NBUF + i] = self ? self + i * sizeof(uint64_t) : 0;
    }
    // Buffer offsets change much more often than texture bindings. Cache the
    // texture-index portion in this recording's bind table, then copy it into
    // each immutable GPU snapshot. Texture/view/texel transitions invalidate it
    // in nvmtl_bind_slot; nvmtl_vk_bind_texture_view fills size before a snapshot.
    // A changed slot marks its entry (nvmtl_addr_tex_inc_on); only the marked entries are recomputed here, after
    // nvmtl_vk_bind_texture_view has written their size.
    if (t) {
        if (!t->address_tex_valid[which]) {
            for (unsigned i = 0; i < NVMTL_NTEX; ++i) {
                const nvmtl_slot *s = &t->s[which][NVMTL_NBUF + i];
                t->address_tex[which][i] = s->kind == NVMTL_SLOT_TEX && s->h ? (uint64_t)s->size : 0;
            }
            t->address_tex_valid[which] = 1;
            memset(t->address_tex_dirty[which], 0, sizeof t->address_tex_dirty[which]);
        } else {
            for (unsigned w = 0; w < (NVMTL_NTEX + 63) / 64; w++) {
                for (uint64_t bits = t->address_tex_dirty[which][w]; bits; bits &= bits - 1) {
                    const unsigned i = w * 64 + (unsigned)__builtin_ctzll(bits);
                    if (i >= NVMTL_NTEX) break;
                    const nvmtl_slot *s = &t->s[which][NVMTL_NBUF + i];
                    t->address_tex[which][i] = s->kind == NVMTL_SLOT_TEX && s->h ? (uint64_t)s->size : 0;
                }
                t->address_tex_dirty[which][w] = 0;
            }
            if (nvmtl_addr_tex_verify_on()) {
                static _Atomic unsigned said;
                for (unsigned i = 0; i < NVMTL_NTEX; ++i) {
                    const nvmtl_slot *s = &t->s[which][NVMTL_NBUF + i];
                    const uint64_t want = s->kind == NVMTL_SLOT_TEX && s->h ? (uint64_t)s->size : 0;
                    if (t->address_tex[which][i] != want && atomic_fetch_add(&said, 1) < 16)
                        nvlog("vk: address-table texture entry %u of set %u FAILED its check: cached %llu, slot says %llu", i, which,
                              (unsigned long long)t->address_tex[which][i], (unsigned long long)want);
                }
            }
        }
        memcpy(addresses + 2 * NVMTL_NBUF, t->address_tex[which], sizeof t->address_tex[which]);
    } else memset(addresses + 2 * NVMTL_NBUF, 0, NVMTL_NTEX * sizeof(uint64_t));
    *out = (VkDescriptorBufferInfo){ page->buffer.buf, slot * NVMTL_TABLE_BYTES, NVMTL_TABLE_BYTES };
    c->address_count++;
    return 0;
}

static void nvmtl_spirv_retarget_set(uint32_t *w, size_t words, uint32_t newSet)
{
    if (words < 5 || w[0] != 0x07230203u) return;
    size_t i = 5;
    while (i < words) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return;
        if (op == 71  && count >= 4 && w[i + 2] == 34  && w[i + 3] == 0) w[i + 3] = newSet;
        i += count;
    }
}

static uint32_t nvmtl_spirv_has_specid(const void *code, size_t words, uint32_t id)
{
    const uint32_t *w = code;
    for (size_t i = 5; i < words; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > words) return 0;
        if (op == 71 && wc >= 4 && w[i + 2] == 1 && w[i + 3] == id) return 1;
        if (op == 54) return 0;
        i += wc;
    }
    return 0;
}
static int nvmtl_spirv_uses_set(const void *code, size_t words, uint32_t set)
{
    const uint32_t *w = (const uint32_t *)code;
    if (!w || words < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < words; ) {
        uint32_t count = w[i] >> 16, op = w[i] & 0xffff;
        if (count == 0 || i + count > words) return 0;
        if (op == 71 && count >= 4 && w[i + 2] == 34 && w[i + 3] == set) return 1;
        i += count;
    }
    return 0;
}

#define NVMTL_DESC_BATCH_MAX 32
static unsigned nvmtl_desc_batch(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("NVMTL_DESC_BATCH");
        n = e && *e ? atoi(e) : NVMTL_DESC_BATCH_MAX;
        if (n < 1) n = 1;
        if (n > NVMTL_DESC_BATCH_MAX) n = NVMTL_DESC_BATCH_MAX;
    }
    return (unsigned)n;
}
/* Retired snapshot sets go to a free list instead of back to their pool. NVK's vkAllocateDescriptorSets walks every
 * binding number of the layout looking for immutable samplers, and this layout's numbers reach 641: that walk was most
 * of WindowServer's per-draw recording cost (one set per draw). A set taken from the list is no different from a fresh
 * one: Vulkan leaves a new set's descriptors undefined and NVK does not clear pool memory, and every snapshot writes or
 * copies each binding the pipeline reads. The pools are never destroyed, so a listed set stays valid. */
static nvk_setref *g_set_recycle[2];
static unsigned g_nset_recycle[2], g_capset_recycle[2];   // bounded by the pools' capacity (NVMTL_MAX_POOLS x NVMTL_MAX_SETS)
static int nvmtl_set_recycle_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_SET_RECYCLE"); on = !(e && *e && *e != '0');
        nvlog("vk: descriptor set reuse %s (NVMTL_NO_SET_RECYCLE=%s)", on ? "ON - retired snapshot sets are reused" : "OFF - retired sets go back to their pools", e ? e : "unset"); }
    return on;
}
/* g_desc_lock held. Keeps n sets of one kind for reuse, or frees them to their pools when the list is full. */
static void nvmtl_sets_put_locked(const nvk_setref *s, unsigned n)
{
    VkDescriptorSet run[256]; VkDescriptorPool rp = VK_NULL_HANDLE; unsigned nr = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned k = s[i].kind;
        // Without the storage dummy a declared-but-unbound storage texture is left unwritten (see the snapshot):
        // a reused set would then keep the previous draw's live image there, so such a process does not reuse sets.
        if (k >= 1 && k <= 2 && g_dummyStex.view && nvmtl_set_recycle_on()) {
            unsigned l = k - 1;
            if (g_nset_recycle[l] == g_capset_recycle[l]) {
                unsigned cap = g_capset_recycle[l] ? g_capset_recycle[l] * 2 : 1024;
                nvk_setref *grown = (nvk_setref *)realloc(g_set_recycle[l], cap * sizeof *grown);
                if (grown) { g_set_recycle[l] = grown; g_capset_recycle[l] = cap; }
            }
            if (g_nset_recycle[l] < g_capset_recycle[l]) { g_set_recycle[l][g_nset_recycle[l]++] = s[i]; continue; }
        }
        if (nr && ((VkDescriptorPool)s[i].pool != rp || nr == 256)) { pvkFreeDescriptorSets(g_dev, rp, nr, run); nr = 0; }
        rp = (VkDescriptorPool)s[i].pool; run[nr++] = (VkDescriptorSet)s[i].set;
    }
    if (nr) pvkFreeDescriptorSets(g_dev, rp, nr, run);
}
/* g_desc_lock held. Returns the command buffer's unused batch to the list (or the pools). */
static void nvmtl_dcache_release_locked(nvk_cmdbuf *c)
{
    nvk_setref back[NVMTL_DESC_BATCH_MAX];
    unsigned n = c->ndcache < NVMTL_DESC_BATCH_MAX ? c->ndcache : NVMTL_DESC_BATCH_MAX;
    for (unsigned k = 0; k < n; k++) back[k] = (nvk_setref){ c->dcachepools[k], c->dcache[k], c->dcache_gl_uniform ? 2u : 1u };
    nvmtl_sets_put_locked(back, n);
    c->ndcache = 0;
}
/* g_desc_lock held. Takes up to n listed sets of one layout (0 = snapshot, 1 = GL uniform); returns how many. */
static unsigned nvmtl_sets_take_locked(unsigned gl, unsigned n, VkDescriptorSet *got, VkDescriptorPool *gotpool)
{
    if (n > g_nset_recycle[gl]) n = g_nset_recycle[gl];
    for (unsigned k = 0; k < n; k++) {
        nvk_setref s = g_set_recycle[gl][--g_nset_recycle[gl]];
        got[k] = (VkDescriptorSet)s.set; gotpool[k] = (VkDescriptorPool)s.pool;
    }
    return n;
}
/* g_desc_lock held. Returns at most 1024 of one layout's listed sets to their pools (the pools are full and those sets
 * may be what fills them); returns how many. Bounded so the lock, which retirement also takes, is held briefly. */
static unsigned nvmtl_sets_drain_locked(unsigned gl)
{
    unsigned chunk = g_nset_recycle[gl] < 1024 ? g_nset_recycle[gl] : 1024;
    if (!chunk) return 0;   // an untouched layout has no backing allocation yet
    nvk_setref *tail = g_set_recycle[gl] + (g_nset_recycle[gl] - chunk);
    for (unsigned k = 0; k < chunk; k++) tail[k].kind = 0;
    g_nset_recycle[gl] -= chunk;
    nvmtl_sets_put_locked(tail, chunk);
    return chunk;
}
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb);
static VkDescriptorSet nvmtl_snapshot_set(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, NULL);
}
static VkDescriptorSet nvmtl_snapshot_set_t(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *tb)
{
    return nvmtl_snapshot_set_m(c, which, stex_hi, NULL, tb);
}
#define NVMTL_E78_HAS(m, i) (!(m) || (((m)[(i) >> 6] >> ((i) & 63)) & 1))
static VkDescriptorSet nvmtl_snapshot_set_md(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                             VkDescriptorSet from, const uint64_t *copym, const VkDescriptorBufferInfo *uniform, const uint32_t *storage_bias);
static VkDescriptorSet nvmtl_snapshot_set_m(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb)
{ return nvmtl_snapshot_set_md(c, which, stex_hi, mask, tb, VK_NULL_HANDLE, NULL, NULL, 0); }
#define NVMTL_COPY_HAS(m, i) ((m) && (((m)[(i) >> 6] >> ((i) & 63)) & 1))
static int g_snap_walk;
static pthread_once_t g_snap_walk_once = PTHREAD_ONCE_INIT;
static void nvmtl_snap_walk_options(void)
{
    const char *e = getenv("NVMTL_SNAP_WALK"); g_snap_walk = !(e && e[0] == '0');
}
static int nvmtl_snap_walk_on(void)
{
    pthread_once(&g_snap_walk_once, nvmtl_snap_walk_options);
    return g_snap_walk;
}
static VkDescriptorSet nvmtl_snapshot_set_md(nvk_cmdbuf *c, uint32_t which, uint32_t stex_hi, const uint64_t *mask, const uint64_t *tb,
                                             VkDescriptorSet from, const uint64_t *copym, const VkDescriptorBufferInfo *uniform, const uint32_t *storage_bias)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    const unsigned gl = uniform != NULL;
    if (c->ndcache && c->dcache_gl_uniform != gl) {
        pthread_mutex_lock(&g_desc_lock);
        nvmtl_dcache_release_locked(c);
        pthread_mutex_unlock(&g_desc_lock);
    }
    if (c->ndcache) {
        --c->ndcache;
        set = (VkDescriptorSet)c->dcache[c->ndcache];
        pool = (VkDescriptorPool)c->dcachepools[c->ndcache];
        r = VK_SUCCESS;
        if (c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else { c->ndcache++; c->skipped++; return VK_NULL_HANDLE; }
        }
    } else {
        pthread_mutex_lock(&g_desc_lock);
        if (ensure_descriptors_locked()) { pthread_mutex_unlock(&g_desc_lock); c->skipped++; return VK_NULL_HANDLE; }
        unsigned n = nvmtl_desc_batch();
        VkDescriptorSetLayout ls[NVMTL_DESC_BATCH_MAX];
        VkDescriptorSet got[NVMTL_DESC_BATCH_MAX];
        VkDescriptorPool gotpool[NVMTL_DESC_BATCH_MAX];
        for (unsigned k = 0; k < NVMTL_DESC_BATCH_MAX; k++) ls[k] = gl ? g_glUniformLayout : g_setLayout;
        if (g_nset_recycle[gl]) {
            n = nvmtl_sets_take_locked(gl, n, got, gotpool);
            r = VK_SUCCESS;
        } else for (;;) {
            r = VK_ERROR_OUT_OF_POOL_MEMORY;
            for (unsigned k = g_ndescPools; k-- > 0 && r != VK_SUCCESS;) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[k], n, ls };
                pool = g_descPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
            }
            // The other layout's kept sets may be what fills the pools: return some before opening another pool.
            // The list shrinks on every pass, so this ends.
            if (r != VK_SUCCESS && nvmtl_sets_drain_locked(!gl)) continue;
            if (r != VK_SUCCESS && nvmtl_desc_pool_open() == 0) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_descPools[g_ndescPools - 1], n, ls };
                pool = g_descPools[g_ndescPools - 1]; r = pvkAllocateDescriptorSets(g_dev, &ai, got);
            }
            if (r == VK_SUCCESS) for (unsigned k = 0; k < n; k++) gotpool[k] = pool;
            if (r == VK_SUCCESS || n == 1) break;
            n = 1;
        }
        if (r == VK_SUCCESS) {
            set = got[0]; pool = gotpool[0];
            c->dcache_gl_uniform = gl;
            for (unsigned k = 1; k < n; k++) { c->dcachepools[c->ndcache] = (void *)gotpool[k]; c->dcache[c->ndcache++] = (void *)got[k]; }
        }
        if (r == VK_SUCCESS && c->nsets == c->capsets) {
            unsigned cap = c->capsets ? c->capsets * 2 : 64;
            nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
            if (grown) { c->sets = grown; c->capsets = cap; }
            else {
                nvk_setref back = { pool, set, gl ? 2u : 1u };
                nvmtl_sets_put_locked(&back, 1);
                nvmtl_dcache_release_locked(c);
                r = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
        }
        pthread_mutex_unlock(&g_desc_lock);
    }
    if (r != VK_SUCCESS) {
        nvlog("vk: descriptor set allocation FAILED (%d) with %u pools — this draw is SKIPPED, not recorded blind", r, g_ndescPools);
        c->skipped++; return VK_NULL_HANDLE;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set, gl ? 2u : 1u };
    VkWriteDescriptorSet w[NVMTL_NBIND + 1];
    VkCopyDescriptorSet cp[NVMTL_NBIND]; uint32_t ncp = 0;
    if (!from) copym = NULL;
    VkDescriptorBufferInfo bi[NVMTL_NBIND];
    VkDescriptorImageInfo  ii[NVMTL_NBIND];
    VkBufferView tv[NVMTL_NBIND];
    VkDescriptorBufferInfo addressInfo;
    if (!g_mutable) tb = NULL;
    uint32_t dyn = 0; void *tab = NULL;
    if (NVMTL_E78_HAS(mask, NVMTL_ADDRESS_BINDING)) {
        if (nvmtl_address_snapshot(c, which, &addressInfo)) { c->skipped++; return VK_NULL_HANDLE; }
        // A dynamic-offset table is described from its page start and located per bind, so a set whose other
        // descriptors still hold can be bound again with a newer table on the same page (nvmtl_snapshot_set_c).
        if (nvmtl_table_ubo()) { dyn = (uint32_t)addressInfo.offset; tab = (void *)addressInfo.buffer; addressInfo.offset = 0; }
    }
    if (which < 2) { c->dyn_out[which] = dyn; c->tab_out[which] = tab; }
    VkDescriptorBufferInfo dummyB = { (VkBuffer)g_dummyBuf.buf, 0, VK_WHOLE_SIZE };
    VkDescriptorImageInfo  dummyI = { VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo  dummyS = { g_dummySampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    uint32_t nw = 0;
    // Sparse masks visit only named bindings, preserving ascending write order.
    // A null mask or NVMTL_SNAP_WALK=0 retains the full walk.
    uint64_t walk[(NVMTL_STEX_BASE + 63) / 64];
    const int sparse = mask && nvmtl_snap_walk_on();
    for (uint32_t k = 0; k < (NVMTL_STEX_BASE + 63) / 64; k++) walk[k] = sparse ? mask[k] : ~0ull;
    if (NVMTL_STEX_BASE & 63) walk[NVMTL_STEX_BASE >> 6] &= (1ull << (NVMTL_STEX_BASE & 63)) - 1;
    for (uint32_t wi = 0; wi < (NVMTL_STEX_BASE + 63) / 64; wi++) for (uint64_t bits = walk[wi]; bits; ) {
        const uint32_t i = wi * 64 + (uint32_t)__builtin_ctzll(bits); bits &= bits - 1;
        if (!NVMTL_E78_HAS(mask, i)) continue;
        VkDescriptorType ty = binding_type(i);
        const nvmtl_slot *sl = nvmtl_slot_checked(t ? &t->s[which][i] : NULL, which, i);
        const VkDescriptorBufferInfo *pb = NULL; const VkDescriptorImageInfo *pi = NULL;
        if (ty == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || ty == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            const uint32_t slot_bit = i < NVMTL_NBUF ? 1u << i : 0;
            const bool rebased = storage_bias && sl &&
                ((storage_bias[0] & slot_bit) ||
                 ((storage_bias[1] & slot_bit) && !(sl->off & 1)) ||
                 ((storage_bias[2] & slot_bit) && !(sl->off & 3)));
            if (i == NVMTL_ADDRESS_BINDING) pb = &addressInfo;
            else if (sl && sl->kind == NVMTL_SLOT_BUF && ((sl->off % NVMTL_SSBO_ALIGN) == 0 || rebased)) {
                bi[i] = (VkDescriptorBufferInfo){ (VkBuffer)sl->h, sl->off & ~(size_t)(NVMTL_SSBO_ALIGN - 1), VK_WHOLE_SIZE };
                pb = &bi[i];
            } else {
                if (sl && sl->kind == NVMTL_SLOT_BUF) { static int said; if (!said++) nvlog("vk: buffer slot %u is bound at offset %zu, not a multiple of %d — reachable only through the address table", i, sl->off, NVMTL_SSBO_ALIGN); }
                pb = &dummyB;
            }
        } else if (ty == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) {
            const uint32_t k = i - NVMTL_NBUF; const int wantT = tb && ((tb[k >> 6] >> (k & 63)) & 1);
            if (wantT) {
                tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView);
                w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &tv[i] };
                continue;
            }
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
            // A texture slot whose sampled view could not be built is recorded with a null handle. The descriptor
            // written for it is the dummy image, never the null handle: a null view reads as zero in NVK, and a
            // debug NVK asserts on any handle that is not a live image view.
            if (sl && sl->kind == NVMTL_SLOT_TEX && sl->h) { ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)sl->h, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }; pi = &ii[i]; }
            else {
                if (sl && sl->kind == NVMTL_SLOT_TEX) { static int said; if (!said++) nvlog("vk: texture slot %u is bound to a texture with no sampled view - the dummy image is bound instead (said once)", i - NVMTL_NBUF); }
                pi = &dummyI;
            }
        } else {
            if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
            // Same for a sampler slot: a sampler state whose VkSampler was never created binds the dummy sampler.
            if (sl && sl->kind == NVMTL_SLOT_SAMP && sl->h) { ii[i] = (VkDescriptorImageInfo){ (VkSampler)sl->h, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED }; pi = &ii[i]; }
            else {
                if (sl && sl->kind == NVMTL_SLOT_SAMP) { static int said; if (!said++) nvlog("vk: sampler slot %u is bound to a sampler state with no VkSampler - the dummy sampler is bound instead (said once)", i - NVMTL_NBUF - NVMTL_NTEX); }
                pi = &dummyS;
            }
        }
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, ty, pi, pb, NULL };
    }
    if (stex_hi > NVMTL_NSTEX) stex_hi = NVMTL_NSTEX;
    for (uint32_t j = 0; j < stex_hi; j++) {
        uint32_t i = NVMTL_STEX_BASE + j;
        const nvmtl_slot *sl = nvmtl_slot_checked(t ? &t->s[which][i] : NULL, which, i);
        if (tb && ((tb[2 + (j >> 6)] >> (j & 63)) & 1)) {
            tv[i] = (VkBufferView)(sl && sl->kind == NVMTL_SLOT_TEXBUF && sl->h ? sl->h : g_dummyTexView);
            w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, NULL, NULL, &tv[i] };
            continue;
        }
        if (NVMTL_COPY_HAS(copym, i)) { cp[ncp++] = (VkCopyDescriptorSet){ VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, NULL, from, NVMTL_BINDING_NUMBER(i), 0, set, NVMTL_BINDING_NUMBER(i), 0, 1 }; continue; }
        int bound = sl && sl->kind == NVMTL_SLOT_TEX && sl->h;
        void *view = bound ? sl->h : g_dummyStex.view;
        if (!bound) { static int said; if (!said++) nvlog("vk: storage texture %u is declared by the shader (through %u) but nothing writable is bound there — %s", j, stex_hi - 1, view ? "dummy" : "left UNWRITTEN"); }
        if (!view) continue;
        ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)view, VK_IMAGE_LAYOUT_GENERAL };
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_BINDING_NUMBER(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[i], NULL, NULL };
    }
    if (uniform)
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set,
            NVMTL_GL_UNIFORM_BINDING, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, uniform, NULL };
    nvmtl_enc78_count(E78C_WRITES, nw);
    pvkUpdateDescriptorSets(g_dev, nw, w, ncp, cp);
    return set;
}
static VkDescriptorSet nvmtl_snapshot_set_c(nvk_cmdbuf *c, uint32_t which, const nvk_pipeline *p)
{
    if (which > 1) return VK_NULL_HANDLE;
    // A command buffer that has bound nothing yet still gets a (zeroed, all-empty) table: without one no set could be
    // reused, and every draw of a resource-free pipeline made and wrote a whole set. An empty slot and a missing table
    // write the same dummies.
    if (!c->table && nvmtl_enc78_on(NVMTL_E78_H3)) c->table = nvmtl_bindtable_alloc();
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    VkDescriptorBufferInfo uniformInfo, *uniform = NULL;
    if (p->gl_uniform_layout) {
        uniformInfo = (VkDescriptorBufferInfo){ (VkBuffer)g_dummyBuf.buf, 0, 16 };
        c->gl_uniform_dyn[which] = 0;
        if (p->gl_uniform_slot[which] && t) {
            // The one buffer descriptor that read its slot raw: no kind check, no handle check, no dummy. A slot that
            // holds a texture, a sampler or a handle that cannot be a live object reached NVK here, and
            // nvk_UpdateDescriptorSets+1836 read through it - WindowServer died seconds after each login (field
            // crashes on macOS 15 and 26 from 10-23, the same 0x0100... handle the bound-slot guard already refuses).
            const uint32_t b = p->gl_uniform_slot[which] - 1;
            const nvmtl_slot *sl = nvmtl_slot_checked(&t->s[which][b], which, b);
            if (sl && sl->kind == NVMTL_SLOT_BUF && sl->h) {
                uniformInfo.buffer = (VkBuffer)sl->h; uniformInfo.range = p->gl_uniform_range[which];
                c->gl_uniform_dyn[which] = (uint32_t)sl->off;
            } else {
                static int said;
                if (said < 8) { said++; nvlog("vk: the GL uniform buffer (binding %u of set %u) holds no live buffer (kind %u) - "
                                              "the dummy is bound instead (said up to 8 times)", b, which, sl ? sl->kind : 0); }
            }
        }
        uniform = &uniformInfo;
    }
    const uint32_t no_bias[3] = {0};
    const uint32_t *storage_bias = which == 0 ? p->storage_bias : no_bias;
    if (!t || !nvmtl_enc78_on(NVMTL_E78_H3))
        return nvmtl_snapshot_set_md(c, which, p->stex_hi[which], p->gmask_ok ? p->gmask[which] : NULL,
            p->tbany ? p->tbm[which] : NULL, VK_NULL_HANDLE, NULL, uniform, storage_bias);
    const uint64_t all[4] = { ~0ull, ~0ull, ~0ull, ~0ull };
    // The masks without the framebuffer-fetch set when they exist; otherwise the masks that count it, which are a
    // superset and so always safe. Falling straight to "all" would write every descriptor on every draw of a pipeline
    // that has only the older mask, the per-draw cost these masks exist to remove.
    const int m2 = nvmtl_desc_mask_on();
    const uint64_t *pm = (m2 && p->bmask2_ok) ? p->bmask2 : (m2 && p->gmask2_ok && which < 2) ? p->gmask2[which]
                       : p->bmask_ok ? p->bmask : (p->gmask_ok && which < 2) ? p->gmask[which] : all;
    uint32_t hi = p->stex_hi[which];
    // A texture binding holds an image or, for a shader that reads a texel buffer there, a texel buffer (the layout's
    // descriptors are mutable). The last set can be bound again, or copied from, only by a pipeline that reads the same
    // bindings as texel buffers. WAS: any texel-buffer pipeline rebuilt its whole set for every draw (Sodium's terrain:
    // ~60k sets a second).
    static const uint64_t notb[4] = { 0, 0, 0, 0 };
    const uint64_t *tb = p->tbany ? p->tbm[which] : notb;
    const int sametb = !memcmp(t->lasttb[which], tb, sizeof notb)
        && t->lastgl[which] == p->gl_uniform_layout && !memcmp(t->last_storage_bias[which], storage_bias, sizeof no_bias)
        && (!uniform || (t->lastubuf[which] == uniform->buffer && t->lasturange[which] == uniform->range));
    int live = sametb && t->last[which] && !t->dirty[which] && t->last_idx[which] < c->nsets
               && (VkDescriptorSet)c->sets[t->last_idx[which]].set == t->last[which];
    if (live && hi <= t->last_hi[which]) {
        int covered = 1;
        for (int k = 0; k < 4; k++) if (pm[k] & ~t->lastw[which][k]) covered = 0;
        if (covered) {
            c->dyn_out[which] = t->lastdyn[which]; c->tab_out[which] = t->lasttab[which];
            nvmtl_enc78_count(E78C_SETREUSE, 1); return t->last[which];
        }
    }
    // Only buffer slots changed (Apple's GL rebinds its uniform bytes for every draw). A pipeline that reaches every
    // buffer through the address table (no buffer binding in its mask) still has all its descriptors in the last set;
    // what changed is the table. On the same table page that is a new dynamic offset, not a new set.
    const int was = sametb && t->last[which] && t->dirty[which] && t->last_idx[which] < c->nsets
                    && (VkDescriptorSet)c->sets[t->last_idx[which]].set == t->last[which];
    uint64_t nonbuffer_changes = t->chg[which][0] >> NVMTL_NBUF;
    for (unsigned k = 1; k < NVMTL_BINDING_WORDS; k++) nonbuffer_changes |= t->chg[which][k];
    if (was && nvmtl_table_ubo() && hi <= t->last_hi[which] && !(pm[0] & 0xffffffffull)
        && !nonbuffer_changes) {
        int covered = 1;
        for (int k = 0; k < 4; k++) if (pm[k] & ~t->lastw[which][k]) covered = 0;
        const int table = NVMTL_E78_HAS(pm, NVMTL_ADDRESS_BINDING);
        const nvmtl_address_page *page = (const nvmtl_address_page *)c->address_pages;
        const int samePage = !table || (t->lasttab[which] && page && (c->address_count % NVMTL_TABLES_PER_PAGE) != 0
                                        && (void *)page->buffer.buf == t->lasttab[which]);
        VkDescriptorBufferInfo ai;
        if (covered && samePage && !c->icb_slot && (!table || !nvmtl_address_snapshot(c, which, &ai))) {
            if (table) t->lastdyn[which] = (uint32_t)ai.offset;
            t->dirty[which] = 0; memset(t->chg[which], 0, sizeof t->chg[which]);
            c->dyn_out[which] = t->lastdyn[which]; c->tab_out[which] = t->lasttab[which];
            nvmtl_enc78_count(E78C_SETREUSE, 1);
            return t->last[which];
        }
    }
    uint64_t m[4];
    for (int k = 0; k < 4; k++) m[k] = pm[k] | (live ? t->lastw[which][k] : 0);
    if (live && t->last_hi[which] > hi) hi = t->last_hi[which];
    VkDescriptorSet from = VK_NULL_HANDLE; uint64_t cm[NVMTL_BINDING_WORDS] = { 0 };
    if (live && nvmtl_dirty_only_on()) {
        from = t->last[which];
        for (int k = 0; k < 4; k++) cm[k] = t->lastw[which][k];
        for (uint32_t j = 0; j < NVMTL_NSTEX; j++) {
            const uint32_t i = NVMTL_STEX_BASE + j;
            if (j < t->last_hi[which]) cm[i >> 6] |= 1ull << (i & 63); else cm[i >> 6] &= ~(1ull << (i & 63));
        }
        for (unsigned k = 0; k < NVMTL_BINDING_WORDS; k++) cm[k] &= ~t->chg[which][k];
    }
    VkDescriptorSet s = nvmtl_snapshot_set_md(c, which, hi, m, p->tbany ? tb : NULL, from, from ? cm : NULL, uniform, storage_bias);
    if (!s) return s;
    t->last[which] = s; t->last_idx[which] = c->nsets - 1; t->last_hi[which] = hi; t->dirty[which] = 0;
    memcpy(t->lasttb[which], tb, sizeof notb);
    t->lastgl[which] = p->gl_uniform_layout;
    memcpy(t->last_storage_bias[which], storage_bias, sizeof no_bias);
    t->lastubuf[which] = uniform ? uniform->buffer : VK_NULL_HANDLE;
    t->lasturange[which] = uniform ? uniform->range : 0;
    t->lastdyn[which] = c->dyn_out[which]; t->lasttab[which] = c->tab_out[which];
    memset(t->chg[which], 0, sizeof t->chg[which]);
    memcpy(t->lastw[which], m, sizeof m);
    nvmtl_enc78_count(E78C_SETNEW, 1);
    return s;
}

void nvmtl_vk_get_host_copy_bindings(const nvk_cmdbuf *c, unsigned encoders, nvmtl_host_copy_bindings *out)
{
    if (!encoders || encoders != c->compute_encoders || c->host_copy_untracked || c->direct_sass) return;
    const nvmtl_bindtable *table = c->table;
    if (table && table->host_copies.count) *out = table->host_copies;
}

__attribute__((cold, noinline))
void nvmtl_vk_note_host_copy_binding(nvk_cmdbuf *c, const void *handle, uint32_t index)
{
    nvmtl_bindtable *table = c->table;
    if (c->host_copy_untracked || !table) return;
    nvmtl_host_copy_bindings *access = &table->host_copies;
    unsigned i = 0;
    while (i < access->count && access->buffers[i] != handle) i++;
    if (i == access->count) {
        if (i == NVMTL_HOST_COPY_TRACK_LIMIT) {
            c->host_copy_untracked = 1;
            return;
        }
        access->buffers[access->count++] = handle;
    }
    // A later rebind cannot remove an earlier possible write.
    access->slots[i] |= 1u << index;
}

int nvmtl_vk_bind_buffer(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_buffer *b, size_t offset)
{
    if (index >= NVMTL_NBUF) { nvlog("bind buffer: index %u is outside [0,%d)", index, NVMTL_NBUF); return -1; }
    if (!b || !b->buf || offset >= b->size) { nvlog("bind buffer: offset %zu outside length %zu", offset, b ? b->size : 0); return -1; }
    // A rebind of the slot's buffer (the setBytes ring at a new offset, GL's per-draw rebinds) keeps its device address:
    // the buffer is retained by this recording, so its handle names the same memory until the table is freed.
    uint64_t known = 0;
    if (c->table && set <= 1) { const nvmtl_slot *was = &((nvmtl_bindtable *)c->table)->s[set][index];
        if (was->kind == NVMTL_SLOT_BUF && was->h == b->buf && was->size == b->size) known = was->address; }
    nvmtl_hz_pend_res(c, b, 1, c->hzp_bskip);
    int r = nvmtl_bind_slot(c, set, index, NVMTL_SLOT_BUF, b->buf, offset);
    nvmtl_hz_pend_clear(c);
    if (!r) { nvmtl_bindtable *t = (nvmtl_bindtable *)c->table; nvmtl_slot *sl = &t->s[set][index];
              uint64_t a = known ? known : nvmtl_vk_buffer_address(b);
              if (sl->size != b->size || sl->address != a) t->dirty[set] = 1;
              sl->size = b->size; sl->address = a; }
    return r;
}
int nvmtl_vk_trace_buffers(nvk_cmdbuf *c, char *out, size_t cap)
{
    if (!out || cap < 16) return 0;
    out[0] = 0;
    if (!c || !c->table) { snprintf(out, cap, " (no bind table)"); return 0; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    size_t n = 0, lim = cap - 8;
    int k = 0;
    for (int set = 0; set < 2; set++)
        for (int i = 0; i < NVMTL_NBUF; i++) {
            nvmtl_slot *s = &t->s[set][i];
            if (s->kind != NVMTL_SLOT_BUF) continue;
            int w = snprintf(out + n, lim - n, " %c%d 0x%llx+%zu/%zu", set ? 'f' : 'v', i,
                             (unsigned long long)s->address, s->off, s->size);
            if (w < 0 || (size_t)w >= lim - n) { out[n] = 0; snprintf(out + n, cap - n, " +more"); return k; }
            n += (size_t)w; k++;
        }
    if (!k) snprintf(out, cap, " (none)");
    return k;
}
int nvmtl_vk_bind_texture(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_image *img)
{
    if (index >= NVMTL_NTEX) { nvlog("bind texture: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    return nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEX, img->view, 0);
}
int nvmtl_vk_bind_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
    if (index >= NVMTL_NSAMP) { nvlog("bind sampler: index %u is outside [0,%d)", index, NVMTL_NSAMP); return -1; }
    // the app set this slot itself, so a sampler parked here has nothing to hand back
    if (set <= 1 && c->table) ((nvmtl_bindtable *)c->table)->park_mask[set] &= ~(1u << index);
    return nvmtl_bind_slot(c, set, NVMTL_NBUF + NVMTL_NTEX + index, s ? NVMTL_SLOT_SAMP : NVMTL_SLOT_NONE, s ? s->s : NULL, 0);
}
/* Metal keeps an app's sampler in its slot while a shader with its own constexpr or argument-buffer sampler draws. Vulkan
   has no such samplers, so the translator parks them in slots the shader leaves free. Keep what each one displaced and put
   it back once a shader no longer needs the slot: Core Animation binds a linear sampler once, then its Dock upscale read a
   parked nearest sampler and drew 32x32 blocks (#363). NVMTL_NO_SAMPLER_RESTORE=1 keeps the old behaviour. */
static int nvmtl_sampler_restore_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_SAMPLER_RESTORE"); on = !(e && *e && *e != '0');
        nvlog("vk: app samplers displaced by a shader's own sampler are %s (NVMTL_NO_SAMPLER_RESTORE=%s)", on ? "put back" : "left overwritten (OLD)", e ? e : "unset"); }
    return on;
}
int nvmtl_vk_bind_parked_sampler(nvk_cmdbuf *c, uint32_t set, uint32_t index, nvk_sampler *s)
{
    if (!nvmtl_sampler_restore_on()) return nvmtl_vk_bind_sampler(c, set, index, s);
    if (index >= NVMTL_NSAMP || set > 1) { nvlog("bind parked sampler: index %u set %u out of range", index, set); return -1; }
    const uint32_t b = NVMTL_NBUF + NVMTL_NTEX + index, bit = 1u << index;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    const uint8_t kind = t ? t->s[set][b].kind : NVMTL_SLOT_NONE;
    void *h = t ? t->s[set][b].h : NULL;
    const int parked = t && (t->park_mask[set] & bit) && kind == t->park_kind[set][index] && h == t->park_h[set][index];
    int r = nvmtl_bind_slot(c, set, b, s ? NVMTL_SLOT_SAMP : NVMTL_SLOT_NONE, s ? s->s : NULL, 0);
    if (r) return r;
    t = (nvmtl_bindtable *)c->table;
    if (!parked) { t->park_saved_kind[set][index] = kind; t->park_saved[set][index] = h; }
    t->park_kind[set][index] = t->s[set][b].kind; t->park_h[set][index] = t->s[set][b].h;
    t->park_mask[set] |= bit;
    return 0;
}
void nvmtl_vk_parked_samplers_keep(nvk_cmdbuf *c, uint32_t set, uint32_t keep)
{
    nvmtl_bindtable *t = c ? (nvmtl_bindtable *)c->table : NULL;
    if (!t || set > 1) return;
    for (uint32_t drop = t->park_mask[set] & ~keep; drop; drop &= drop - 1) {
        const uint32_t i = (uint32_t)__builtin_ctz(drop), b = NVMTL_NBUF + NVMTL_NTEX + i;
        const nvmtl_slot *sl = &t->s[set][b];
        if (sl->kind == t->park_kind[set][i] && sl->h == t->park_h[set][i])
            nvmtl_bind_slot(c, set, b, t->park_saved_kind[set][i], t->park_saved[set][i], 0);
        t->park_mask[set] &= ~(1u << i);
    }
}

int nvmtl_vk_sample_positions_backend(void) { return nvmtl_vk_init() == 0 && g_sample_locations; }
int nvmtl_vk_state_cache_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_STATE_CACHE"); on = !(e && e[0] == '0'); }
    return on;
}
int nvmtl_vk_sample_positions_default(uint32_t count, nvmtl_sample_pattern *out)
{
    /* Without the programmable-position backend the hardware still draws the standard pattern, which is Metal's default.
       Apps read these positions and pass them back to setSamplePositions; returning nothing left their array
       uninitialised, the pass then failed validation and drew nothing (Chess). */
    if (nvmtl_vk_sample_positions_backend() && count != 1 && !(g_sample_props.sampleLocationSampleCounts & count)) return -1;
    return nvmtl_sample_default(count, out);
}
static VkSampleLocationsInfoEXT nvmtl_sample_info(const nvmtl_sample_pattern *p, VkSampleLocationEXT vk[8])
{
    for (uint32_t i = 0; i < p->count; ++i) vk[i] = (VkSampleLocationEXT){ nvmtl_sample_raster_coordinate(p->position[i].x), nvmtl_sample_raster_coordinate(p->position[i].y) };
    return (VkSampleLocationsInfoEXT){ VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, NULL,
        (VkSampleCountFlagBits)p->count, {1,1}, p->count, vk };
}

/*
 * Framebuffer fetch ([[color(n)]] reads, Apple's programmable blending): the translator gives each read colour attachment an
 * input attachment at set 3, binding 192+n. Every render pass in an app declares its colour attachments as input
 * attachments too (in GENERAL layout, with a self-dependency), so a pipeline that reads them stays compatible with every
 * other pipeline of the pass; a draw with such a pipeline binds set 3 to the open pass's colour views behind a by-region
 * barrier, so it reads what the earlier draws wrote. Blender's Eevee resolves its lighting that way on Apple GPUs (the
 * identity this driver answers with), and read nothing before: every lit surface came out black (#152). WindowServer keeps
 * its passes as they were (NVMTL_FBFETCH_WS=1 opts it in) until this is proven on the desktop; NVMTL_NO_FBFETCH=1 turns it off.
 */
#define NVMTL_FETCH_SET 3
#define NVMTL_FETCH_BINDING 192
#include "nvmtl_a8_fetch.h"
static VkDescriptorSetLayout g_fetchLayout, g_emptyLayout;
static VkDescriptorPool g_emptyPool;
static VkDescriptorSet g_emptySet;
static int nvmtl_compute_skip_set1_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_COMPUTE_SKIP_SET1"); on = !(e && e[0] == '0'); }
    return on;
}
static int nvmtl_layout_intern_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_LAYOUT_INTERN"); on = !(e && e[0] == '0'); }
    return on;
}
static int nvmtl_empty_set_ensure_locked(void)
{
    if (!g_emptyLayout) {
        VkDescriptorSetLayoutCreateInfo eli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL };
        if (pvkCreateDescriptorSetLayout(g_dev, &eli, NULL, &g_emptyLayout) != VK_SUCCESS) { g_emptyLayout = VK_NULL_HANDLE; return -1; }
    }
    if (!g_emptySet) {
        if (!g_emptyPool) {
            VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 };
            VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps };
            if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_emptyPool) != VK_SUCCESS) { g_emptyPool = VK_NULL_HANDLE; return -1; }
        }
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_emptyPool, 1, &g_emptyLayout };
        if (pvkAllocateDescriptorSets(g_dev, &ai, &g_emptySet) != VK_SUCCESS) { g_emptySet = VK_NULL_HANDLE; return -1; }
    }
    return 0;
}
#define NVMTL_PL_CACHE_CAP 64
typedef struct {
    uint32_t nsl, npc;
    VkDescriptorSetLayout sl[4];
    VkPushConstantRange pc[2];
    void *layout;
} nvmtl_pl_ent;
static pthread_mutex_t g_playout_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_pl_ent g_playout_cache[NVMTL_PL_CACHE_CAP];
static unsigned g_playout_cache_n;
static VkResult nvmtl_pipeline_layout_get(uint32_t nsl, const VkDescriptorSetLayout *sl,
                                          uint32_t npc, const VkPushConstantRange *pc,
                                          void **out, uint8_t *shared)
{
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, nsl, sl, npc, npc ? pc : NULL };
    if (!nvmtl_layout_intern_on() || nsl > 4 || npc > 2) {
        *shared = 0;
        return nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, out);
    }
    nvmtl_pl_ent want; memset(&want, 0, sizeof want);
    want.nsl = nsl; want.npc = npc;
    if (nsl) memcpy(want.sl, sl, nsl * sizeof(VkDescriptorSetLayout));
    if (npc) memcpy(want.pc, pc, npc * sizeof(VkPushConstantRange));
    pthread_mutex_lock(&g_playout_lock);
    for (unsigned i = 0; i < g_playout_cache_n; i++) {
        const nvmtl_pl_ent *e = &g_playout_cache[i];
        if (e->nsl == want.nsl && e->npc == want.npc
            && !memcmp(e->sl, want.sl, sizeof want.sl)
            && !memcmp(e->pc, want.pc, sizeof want.pc)) {
            *out = e->layout; *shared = 1;
            pthread_mutex_unlock(&g_playout_lock);
            return VK_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_playout_lock);
    void *created = NULL;
    VkResult r = nvmtl_opaque_CreatePipelineLayout(g_dev, &plci, NULL, &created);
    if (r != VK_SUCCESS) return r;
    pthread_mutex_lock(&g_playout_lock);
    for (unsigned i = 0; i < g_playout_cache_n; i++) {
        const nvmtl_pl_ent *e = &g_playout_cache[i];
        if (e->nsl == want.nsl && e->npc == want.npc
            && !memcmp(e->sl, want.sl, sizeof want.sl)
            && !memcmp(e->pc, want.pc, sizeof want.pc)) {
            *out = e->layout; *shared = 1;
            pthread_mutex_unlock(&g_playout_lock);
            pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)created, NULL);
            return VK_SUCCESS;
        }
    }
    if (g_playout_cache_n < NVMTL_PL_CACHE_CAP) {
        want.layout = created;
        g_playout_cache[g_playout_cache_n++] = want;
        *out = created; *shared = 1;
    } else {
        *out = created; *shared = 0;
    }
    pthread_mutex_unlock(&g_playout_lock);
    return VK_SUCCESS;
}
static VkDescriptorPool g_fetchPools[64]; static unsigned g_nfetchPools;
static int nvmtl_fbfetch_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *off = getenv("NVMTL_NO_FBFETCH"), *ws = getenv("NVMTL_FBFETCH_WS");
        const int is_ws = getprogname() && !strcmp(getprogname(), "WindowServer");
        on = !(off && off[0] == '1') && (!is_ws || (ws && ws[0] == '1'));
        nvlog("vk: framebuffer fetch %s", on ? "ON - render passes declare their colour attachments as input attachments"
                                           : is_ws ? "off in WindowServer (NVMTL_FBFETCH_WS=1 opts in)" : "OFF (NVMTL_NO_FBFETCH=1)");
    }
    return on;
}
#define NVMTL_STENCIL_EMU_OFFSET 160u   /* the translator's native::stencil_export::STENCIL_EXPORT_PUSH_OFFSET */
/* Match the dedicated uint32 PushConstant block emitted by native::stencil_export.
 * Ordinary uniform blocks also have members at offset 160; treating those as stencil
 * exports changes their stencil references and replays normal draws (NVMTL_SEMU_DRAW).
 */
uint32_t nvmtl_spirv_stencil_emu(const void *code, size_t bytes)
{
    const uint32_t *w = (const uint32_t *)code; const size_t nw = bytes / 4;
    if (!w || bytes % 4 || nw < 5 || w[0] != 0x07230203u) return 0;
    uint32_t ptr = 0, block = 0, member = 0;
    /* Validate instruction boundaries and find the lowering's sole PushConstant variable. */
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || wc > nw - i) return 0;
        if (op == 59 && wc >= 4 && w[i + 3] == 9) {   // OpVariable .. PushConstant
            if (ptr) return 0;   // the lowering skips modules that already have push constants
            ptr = w[i + 1];
        }
        i += wc;
    }
    if (!ptr) return 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == 32 && wc == 4 && w[i + 1] == ptr && w[i + 2] == 9) {   // OpTypePointer .. PushConstant
            block = w[i + 3];
            break;
        }
    }
    if (!block) return 0;
    int is_block = 0, at_offset = 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == 30 && wc == 3 && w[i + 1] == block) member = w[i + 2];   // OpTypeStruct with one member
        if (op == 71 && wc == 3 && w[i + 1] == block && w[i + 2] == 2) is_block = 1;   // OpDecorate .. Block
        if (op == 72 && wc == 5 && w[i + 1] == block && w[i + 2] == 0 && w[i + 3] == 35 &&
            w[i + 4] == NVMTL_STENCIL_EMU_OFFSET) at_offset = 1;   // OpMemberDecorate block 0 Offset 160
    }
    if (!is_block || !at_offset || !member) return 0;
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (op == 21 && wc == 4 && w[i + 1] == member) return w[i + 2] == 32 && w[i + 3] == 0;   // OpTypeInt 32 unsigned
    }
    return 0;
}
uint32_t nvmtl_spirv_fetch_mask(const void *code, size_t bytes)
{
    const uint32_t *w = (const uint32_t *)code; const size_t nw = bytes / 4; uint32_t m = 0;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) break;
        if (op == 71 && wc == 4 && w[i + 2] == 33 && w[i + 3] >= NVMTL_FETCH_BINDING && w[i + 3] < NVMTL_FETCH_BINDING + NVMTL_NCOL)
            m |= 1u << (w[i + 3] - NVMTL_FETCH_BINDING);
        i += wc;
    }
    return m;
}
static int nvmtl_fetch_layouts_locked(void)
{
    if (g_fetchLayout) return 0;
    VkDescriptorSetLayoutBinding fb[NVMTL_NCOL];
    for (uint32_t i = 0; i < NVMTL_NCOL; i++)
        fb[i] = (VkDescriptorSetLayoutBinding){ NVMTL_FETCH_BINDING + i, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo fli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NCOL, fb };
    VkDescriptorSetLayoutCreateInfo eli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL };
    if (pvkCreateDescriptorSetLayout(g_dev, &fli, NULL, &g_fetchLayout) != VK_SUCCESS) { g_fetchLayout = VK_NULL_HANDLE; return -1; }
    if (!g_emptyLayout && pvkCreateDescriptorSetLayout(g_dev, &eli, NULL, &g_emptyLayout) != VK_SUCCESS) { g_emptyLayout = VK_NULL_HANDLE; return -1; }
    return 0;
}
static void nvmtl_fetch_barrier(nvk_cmdbuf *c)
{
    // what the earlier draws (or triangles) of this pass wrote is what the next one reads (the pass's self-dependency)
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
}
static VkDescriptorSet nvmtl_fetch_set_make(nvk_cmdbuf *c, uint32_t mask);
static VkDescriptorSet nvmtl_fetch_set(nvk_cmdbuf *c, uint32_t mask)
{
    // One set per pass and mask, not one per draw: the set only names the pass's colour views, which do not change
    // between the draws of a pass, and allocating and writing it for each draw cost WindowServer about a millisecond
    // per frame of window drag.
    if (c->fetch_last_set && c->fetch_last_mask == mask && !memcmp(c->fetch_last_view, c->fetchview, sizeof c->fetchview))
        return (VkDescriptorSet)c->fetch_last_set;
    VkDescriptorSet set = nvmtl_fetch_set_make(c, mask);
    c->fetch_last_set = (void *)set; c->fetch_last_mask = mask;
    memcpy(c->fetch_last_view, c->fetchview, sizeof c->fetchview);
    return set;
}
static VkDescriptorSet nvmtl_fetch_set_make(nvk_cmdbuf *c, uint32_t mask)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_desc_lock);
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    for (unsigned k = g_nfetchPools; k-- > 0 && r != VK_SUCCESS;) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[k], 1, &g_fetchLayout };
        pool = g_fetchPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
    }
    if (r != VK_SUCCESS && g_nfetchPools < 64) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, NVMTL_NCOL * 1024 };
        VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &ps };
        if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_fetchPools[g_nfetchPools]) == VK_SUCCESS) {
            pool = g_fetchPools[g_nfetchPools++];
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &g_fetchLayout };
            r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
        }
    }
    pthread_mutex_unlock(&g_desc_lock);
    if (r != VK_SUCCESS) return VK_NULL_HANDLE;
    if (c->nsets == c->capsets) {
        unsigned cap = c->capsets ? c->capsets * 2 : 64;
        nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
        if (!grown) { pthread_mutex_lock(&g_desc_lock); pvkFreeDescriptorSets(g_dev, pool, 1, &set); pthread_mutex_unlock(&g_desc_lock); return VK_NULL_HANDLE; }
        c->sets = grown; c->capsets = cap;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set, 0 };   // freed with the command buffer's other sets
    VkDescriptorImageInfo ii[NVMTL_NCOL]; VkWriteDescriptorSet w[NVMTL_NCOL]; uint32_t nw = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!(mask & (1u << i))) continue;
        // A [[color(n)]] the pass has no attachment for reads the zeroed dummy image (Metal leaves that read undefined).
        // Core Animation's fragment shaders declare color(0), color(1) and color(2) and draw in passes with one colour
        // attachment: refusing those draws dropped every background fill, so in Terminal cleared screens, erased lines
        // and backspaced letters stayed on screen (2.1.0, which added framebuffer fetch).
        void *view = c->fetchview[i] ? c->fetchview[i] : g_dummyImg.view;
        if (!view) return VK_NULL_HANDLE;
        ii[nw] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)view,
                                          c->fetchview[i] ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        w[nw] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_FETCH_BINDING + i, 0, 1,
                                        VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii[nw], NULL, NULL };
        nw++;
    }
    if (nw) pvkUpdateDescriptorSets(g_dev, nw, w, 0, NULL);
    return set;
}


/* Framebuffer fetch emulated by copies (nvmtl_fetch_copy.h). On with fetch off and either NVMTL_FETCH_COPY=1 in the
   environment or boot-arg nvfetchcopy=1 in WindowServer (a boot-arg, so booting without it is the rollback). Only a
   pipeline whose fragment shader reads [[color(n)]] is changed; every other pipeline and pass stays as it was. */
static int nvmtl_fetch_copy_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_FETCH_COPY");
        on = e && e[0] == '1';
        if (!on && getprogname() && !strcmp(getprogname(), "WindowServer")) {
            char ba[1024] = { 0 }; size_t n = sizeof ba - 1;
            if (sysctlbyname("kern.bootargs", ba, &n, NULL, 0) == 0 && strstr(ba, "nvfetchcopy=1")) on = 1;
        }
        if (on) nvlog("vk: framebuffer fetch emulated by copies");
    }
    return on && !nvmtl_fbfetch_on();
}
static VkDescriptorSetLayout g_fcopyLayout;
static VkDescriptorPool g_fcopyPools[64]; static unsigned g_nfcopyPools;
static int nvmtl_fcopy_layout_locked(void)
{
    if (g_fcopyLayout) return 0;
    VkDescriptorSetLayoutBinding fb[NVMTL_NCOL];
    for (uint32_t i = 0; i < NVMTL_NCOL; i++)
        fb[i] = (VkDescriptorSetLayoutBinding){ NVMTL_FETCH_BINDING + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, NVMTL_NCOL, fb };
    if (pvkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_fcopyLayout) != VK_SUCCESS) { g_fcopyLayout = VK_NULL_HANDLE; return -1; }
    if (!g_emptyLayout) {
        VkDescriptorSetLayoutCreateInfo eli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL };
        if (pvkCreateDescriptorSetLayout(g_dev, &eli, NULL, &g_emptyLayout) != VK_SUCCESS) { g_emptyLayout = VK_NULL_HANDLE; return -1; }
    }
    return 0;
}
/* Copy images are pooled by format and size; a command buffer holds the ones it used until it retires, so a copy is
   never overwritten while a draw that reads it may still run. */
typedef struct { nvk_image img; uint32_t fmt, bpp, w, h; int busy; } nvmtl_fcopy_entry;
static nvmtl_fcopy_entry *g_fcopy[64]; static unsigned g_nfcopy;
static pthread_mutex_t g_fcopy_lock = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_fcopy_entry *nvmtl_fcopy_get(uint32_t fmt, uint32_t bpp, uint32_t w, uint32_t h)
{
    nvmtl_fcopy_entry *e = NULL;
    pthread_mutex_lock(&g_fcopy_lock);
    for (unsigned k = 0; k < g_nfcopy && !e; k++)
        if (!g_fcopy[k]->busy && g_fcopy[k]->fmt == fmt && g_fcopy[k]->w == w && g_fcopy[k]->h == h) e = g_fcopy[k];
    if (e) e->busy = 1;
    pthread_mutex_unlock(&g_fcopy_lock);
    if (e) return e;
    e = (nvmtl_fcopy_entry *)calloc(1, sizeof *e);
    if (!e) return NULL;
    if (nvmtl_vk_image_create_typed(w, h, fmt, bpp, 0, 1, 0, 2, 1, &e->img)) { free(e); return NULL; }
    e->fmt = fmt; e->bpp = bpp; e->w = w; e->h = h; e->busy = 1;
    pthread_mutex_lock(&g_fcopy_lock);
    if (g_nfcopy < 64) g_fcopy[g_nfcopy++] = e;
    else {   /* pool full: the first idle entry of another shape makes room */
        unsigned k = 0; while (k < g_nfcopy && g_fcopy[k]->busy) k++;
        if (k < g_nfcopy) { nvmtl_fcopy_entry *old = g_fcopy[k]; g_fcopy[k] = e; pthread_mutex_unlock(&g_fcopy_lock);
                            nvmtl_vk_image_destroy(&old->img); free(old); pthread_mutex_lock(&g_fcopy_lock); }
    }
    pthread_mutex_unlock(&g_fcopy_lock);
    { static int said; if (said++ < 8) nvlog("vk: fetch copy image %ux%u format %u made (%u in the pool)", w, h, fmt, g_nfcopy); }
    return e;
}
static void nvmtl_fcopy_release(nvk_cmdbuf *c)
{
    if (!c->nfcp) return;
    pthread_mutex_lock(&g_fcopy_lock);
    for (unsigned i = 0; i < c->nfcp; i++) ((nvmtl_fcopy_entry *)c->fcp[i])->busy = 0;
    pthread_mutex_unlock(&g_fcopy_lock);
    c->nfcp = 0;
}
/* After the pass has ended (colour attachments in TRANSFER_SRC_OPTIMAL, the pass's final layout): copy each attachment in
   mask to a pooled image and leave the copy in SHADER_READ_ONLY_OPTIMAL and the attachment as the resumed pass expects. */
int nvmtl_vk_fetch_copy(nvk_cmdbuf *c, const nvk_pass *ps, uint32_t mask)
{
    if (!c || !ps || c->in_rp) return -1;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        c->fcopyview[i] = NULL;
        if (!(mask & (1u << i))) continue;
        nvk_image *src = ps->col[i];
        if (src && src->samples > 1) return -1;
        const int stand_in = !src || !ps->colw[i] || !ps->colh[i];   /* the shader reads a colour this pass does not have */
        nvk_image *ref = src ? src : ps->col[0];
        const uint32_t fmt = stand_in ? (ref ? (ps->colfmt[0] ? ps->colfmt[0] : ref->fmt) : (uint32_t)VK_FORMAT_B8G8R8A8_UNORM)
                                      : (ps->colfmt[i] ? ps->colfmt[i] : src->fmt);
        nvmtl_fcopy_entry *e = nvmtl_fcopy_get(fmt, ref && ref->bpp ? ref->bpp : 4, stand_in ? 1u : ps->colw[i], stand_in ? 1u : ps->colh[i]);
        if (!e) return -1;
        if (c->nfcp == c->capfcp) {
            unsigned cap = c->capfcp ? c->capfcp * 2 : 8;
            void **g = (void **)realloc(c->fcp, cap * sizeof *g);
            if (!g) { pthread_mutex_lock(&g_fcopy_lock); e->busy = 0; pthread_mutex_unlock(&g_fcopy_lock); return -1; }
            c->fcp = g; c->capfcp = cap;
        }
        c->fcp[c->nfcp++] = e;
        VkImageSubresourceRange dr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (stand_in) {   /* Metal leaves such a read undefined: a cleared 1x1 image, not a skipped draw */
            VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)e->img.img, dr };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
            VkClearColorValue zero; memset(&zero, 0, sizeof zero);
            pvkCmdClearColorImage(c->cb, (VkImage)e->img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &dr);
            VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)e->img.img, dr };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
            e->img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            c->fcopyview[i] = e->img.view;
            continue;
        }
        VkImageSubresourceRange sr = { VK_IMAGE_ASPECT_COLOR_BIT, ps->col_level[i], 1, ps->col_layer[i], 1 };
        VkImageMemoryBarrier pre[2] = {
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)src->img, sr },
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)e->img.img, dr } };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);
        VkImageCopy rg = { { VK_IMAGE_ASPECT_COLOR_BIT, ps->col_level[i], ps->col_layer[i], 1 }, { 0, 0, 0 },
                           { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { ps->colw[i], ps->colh[i], 1 } };
        pvkCmdCopyImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkImage)e->img.img,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        VkImageMemoryBarrier post[2] = {
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)src->img, sr },
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)e->img.img, dr } };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, post);
        e->img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        c->fcopyview[i] = e->img.view;
    }
    return 0;
}
static VkDescriptorSet nvmtl_fcopy_set(nvk_cmdbuf *c, uint32_t mask)
{
    VkDescriptorSet set = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_desc_lock);
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    for (unsigned k = g_nfcopyPools; k-- > 0 && r != VK_SUCCESS;) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fcopyPools[k], 1, &g_fcopyLayout };
        pool = g_fcopyPools[k]; r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
    }
    if (r != VK_SUCCESS && g_nfcopyPools < 64) {
        VkDescriptorPoolSize psz = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NVMTL_NCOL * 1024 };
        VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &psz };
        if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_fcopyPools[g_nfcopyPools]) == VK_SUCCESS) {
            pool = g_fcopyPools[g_nfcopyPools++];
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &g_fcopyLayout };
            r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
        }
    }
    pthread_mutex_unlock(&g_desc_lock);
    if (r != VK_SUCCESS) return VK_NULL_HANDLE;
    if (c->nsets == c->capsets) {
        unsigned cap = c->capsets ? c->capsets * 2 : 64;
        nvk_setref *grown = (nvk_setref *)realloc(c->sets, cap * sizeof *grown);
        if (!grown) { pthread_mutex_lock(&g_desc_lock); pvkFreeDescriptorSets(g_dev, pool, 1, &set); pthread_mutex_unlock(&g_desc_lock); return VK_NULL_HANDLE; }
        c->sets = grown; c->capsets = cap;
    }
    c->sets[c->nsets++] = (nvk_setref){ pool, set };
    VkDescriptorImageInfo ii[NVMTL_NCOL]; VkWriteDescriptorSet w[NVMTL_NCOL]; uint32_t nw = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!(mask & (1u << i))) continue;
        if (!c->fcopyview[i]) return VK_NULL_HANDLE;
        ii[nw] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)c->fcopyview[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        w[nw] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_FETCH_BINDING + i, 0, 1,
                                        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii[nw], NULL, NULL };
        nw++;
    }
    if (nw) pvkUpdateDescriptorSets(g_dev, nw, w, 0, NULL);
    return set;
}

/* With framebuffer fetch off (the WindowServer default) a fragment shader that reads [[color(n)]] still has the input
 * attachment descriptors at set 3, and nothing was bound there: the read was undefined. Core Animation's uber fragment
 * shader reads color(0..2) at its entry, so every compositor pass that uses it depends on that read. One set, made once,
 * points every binding at the zeroed dummy image, the same image a fetch pass uses for an attachment it does not have. */
static VkDescriptorSet nvmtl_fetch_zero_set(void)
{
    static VkDescriptorSet zero;
    if (zero) return zero;
    if (!g_dummyImg.view) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_desc_lock);
    if (!zero && !nvmtl_fetch_layouts_locked()) {
        VkDescriptorSet set = VK_NULL_HANDLE; VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
        for (unsigned k = g_nfetchPools; k-- > 0 && r != VK_SUCCESS;) {
            VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[k], 1, &g_fetchLayout };
            r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
        }
        if (r != VK_SUCCESS && g_nfetchPools < 64) {
            VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, NVMTL_NCOL * 1024 };
            VkDescriptorPoolCreateInfo pci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, 1024, 1, &ps };
            if (pvkCreateDescriptorPool(g_dev, &pci, NULL, &g_fetchPools[g_nfetchPools]) == VK_SUCCESS) {
                VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, g_fetchPools[g_nfetchPools++], 1, &g_fetchLayout };
                r = pvkAllocateDescriptorSets(g_dev, &ai, &set);
            }
        }
        if (r == VK_SUCCESS) {
            VkDescriptorImageInfo ii[NVMTL_NCOL]; VkWriteDescriptorSet w[NVMTL_NCOL];
            for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
                ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, (VkImageView)g_dummyImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                w[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, NVMTL_FETCH_BINDING + i, 0, 1, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii[i], NULL, NULL };
            }
            pvkUpdateDescriptorSets(g_dev, NVMTL_NCOL, w, 0, NULL);
            zero = set;
            nvlog("vk: framebuffer fetch is off and a pipeline reads [[color(n)]] - those reads see the dummy image, not an unbound descriptor");
        }
    }
    pthread_mutex_unlock(&g_desc_lock);
    return zero;
}

static void nvmtl_bind_graphics_sets(nvk_cmdbuf *c, VkPipelineLayout layout, uint32_t count,
                                    const VkDescriptorSet *sets, uint32_t offset_count, const uint32_t *offsets)
{
    int same = c->graphics_layout == (void *)layout && c->graphics_set_count == count
        && c->graphics_offset_count == offset_count;
    for (uint32_t i = 0; same && i < count; i++) same = c->graphics_sets[i] == (void *)sets[i];
    for (uint32_t i = 0; same && i < offset_count; i++) same = c->graphics_offsets[i] == offsets[i];
    if (same) return;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, count, sets, offset_count, offsets);
    // Binding lower sets with a different layout can disturb the higher fetch set.
    if (c->fetch_bound_layout != (void *)layout) c->fetch_bound_set = NULL;
    c->graphics_layout = (void *)layout; c->graphics_set_count = count; c->graphics_offset_count = offset_count;
    for (uint32_t i = 0; i < count; i++) c->graphics_sets[i] = (void *)sets[i];
    for (uint32_t i = 0; i < offset_count; i++) c->graphics_offsets[i] = offsets[i];
}

static void nvmtl_bind_fetch_set(nvk_cmdbuf *c, VkPipelineLayout layout, VkDescriptorSet set)
{
    if (c->fetch_bound_layout == (void *)layout && c->fetch_bound_set == (void *)set) return;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, NVMTL_FETCH_SET, 1, &set, 0, NULL);
    // Conversely, a fetch bind with an incompatible layout disturbs the lower sets.
    if (c->graphics_layout != (void *)layout) c->graphics_layout = NULL;
    c->fetch_bound_layout = (void *)layout; c->fetch_bound_set = (void *)set;
}

void nvmtl_vk_cmd_bind_set(nvk_cmdbuf *c, nvk_pipeline *p)
{
    nvk_pipeline *selected = nvmtl_uniform_cbuf_pick(c, p);
    c->gl_uniform_result = g_cbuf_stats ? nvmtl_uniform_cbuf_result(c, p, selected) : CBUF_NONE;
    if (p->gl_uniform_alt) nvmtl_vk_cmd_bind_pipeline(c, selected);
    p = selected;
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p), nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    if (!s[0] || !s[1]) { c->nobind = 1; return; }
    c->nobind = 0;
    if (g_sample_locations && c->sample_pattern.count) {
        if (!nvmtl_vk_state_cache_on() || !c->sample_pos_valid || c->sample_pos_layout != p->layout
            || memcmp(&c->sample_pos_pat, &c->sample_pattern, sizeof c->sample_pattern)) {
            pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
                               NVMTL_SAMPLE_POSITION_BYTES, c->sample_pattern.position);
            c->sample_pos_layout = p->layout;
            c->sample_pos_pat = c->sample_pattern;
            c->sample_pos_valid = 1;
        }
    }
    if (p->gl_uniform_layout) {
        const uint32_t offsets[4] = { c->dyn_out[0], c->gl_uniform_dyn[0], c->dyn_out[1], c->gl_uniform_dyn[1] };
        nvmtl_bind_graphics_sets(c, (VkPipelineLayout)p->layout, g_heapSet ? 3 : 2, s, 4, offsets);
    } else
        nvmtl_bind_graphics_sets(c, (VkPipelineLayout)p->layout, g_heapSet ? 3 : 2, s, nvmtl_table_ubo() ? 2 : 0, c->dyn_out);
    c->semu_layout = p->stencil_emu ? p->layout : NULL;
    c->fetch_draw = 0;
    if (p->skip_draws) { c->nobind = 1; return; }
    if (p->fetch_copy && c->in_rp) {
        /* the encoder copied the attachments just before this draw (nvmtlFetchCopy) */
        VkDescriptorSet cs = nvmtl_fcopy_set(c, p->fetch_copy);
        if (!cs) { static int said; if (said++ < 4) nvlog("vk: fetch copy set could not be made (mask 0x%x) - this draw is skipped", p->fetch_copy); c->nobind = 1; return; }
        pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipelineLayout)p->layout, NVMTL_FETCH_SET, 1, &cs, 0, NULL);
    }
    if (p->fetch_zero) {
        VkDescriptorSet zs = nvmtl_fetch_zero_set();
        if (zs) nvmtl_bind_fetch_set(c, (VkPipelineLayout)p->layout, zs);
        else { static int said; if (said++ < 4) nvlog("vk: no descriptor set for the [[color(n)]] reads of a pipeline with fetch off - they stay undefined"); }
    }
    if (p->fetch_mask && c->in_rp) {
        VkDescriptorSet fs = nvmtl_fetch_set(c, p->fetch_mask);
        if (!fs) { static int said; if (said++ < 4) nvlog("vk: framebuffer fetch set could not be made (mask 0x%x) - this draw is skipped", p->fetch_mask); c->nobind = 1; return; }
        nvmtl_bind_fetch_set(c, (VkPipelineLayout)p->layout, fs);
        nvmtl_fetch_barrier(c);
        c->fetch_draw = 1;
    }
}

#define NVMTL_DEPTH_USAGE (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | \
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
int nvmtl_vk_depth_create(uint32_t w, uint32_t h, nvk_image *out)
{
    return nvmtl_vk_depth_create_ex(w, h, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT, out);
}
int nvmtl_vk_depth_create_ex(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_image *out)
{ return nvmtl_vk_depth_create_ms(w, h, vkfmt, aspect, 1, out); }
int nvmtl_vk_depth_create_ms(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, nvk_image *out)
{ return nvmtl_vk_depth_create_full(w, h, vkfmt, aspect, samples, samples > 1 ? 4u : 2u, 1u, 1u, out); }
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, bool dedicated, nvk_image *out);
static int nvmtl_vk_depth_create_full_lifetime(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, bool dedicated, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_depth_create_full_lifetime_body(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, dedicated, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
int nvmtl_vk_depth_create_full(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, nvk_image *out)
{
    return nvmtl_vk_depth_create_full_lifetime(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, false, out);
}
int nvmtl_vk_depth_create_target(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, int dedicated_target, nvk_image *out)
{
    return nvmtl_vk_depth_create_full_lifetime(w, h, vkfmt, aspect, samples, mtl_type, layers, mips, dedicated_target != 0 && g_depth_compression, out);
}
static int nvmtl_vk_depth_create_full_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, uint32_t samples, uint32_t mtl_type,
                               uint32_t layers, uint32_t mips, bool dedicated, nvk_image *out)
{
    if (nvmtl_vk_init()) return -1;
    if (!layers) layers = 1;
    if (!mips) mips = 1;
    if (mtl_type == 5 && layers != 6) layers = 6;
    const int cube = mtl_type == 5 || mtl_type == 6;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->samples = samples > 1 ? samples : 1;
    /* bytes per texel of a buffer copy of this aspect: Depth16 2, Stencil8 1, the 32-bit depths (and D24, packed in 32 bits) 4.
     * WAS: 4 for all, so a buffer upload to a Depth16 texture had its 8-byte rows refused (Dome Keeper's 4x4 Depth16) */
    out->bpp = vkfmt == VK_FORMAT_D16_UNORM ? 2 : vkfmt == VK_FORMAT_S8_UINT ? 1 : 4;
    out->mtl_type = mtl_type == 3 || cube || mtl_type == 8 ? mtl_type : (samples > 1 ? 4 : 2); out->layers = layers; out->mips = mips;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, mips, layers, (VkSampleCountFlagBits)out->samples, VK_IMAGE_TILING_OPTIMAL,
        NVMTL_DEPTH_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    const bool use_dedicated = dedicated && !(g_sample_locations && out->samples > 1);
    VkImage dedicated_image = use_dedicated ? (VkImage)out->img : VK_NULL_HANDLE;
    VKCK(nvmtl_alloc_opaque_image_mem(&mr, &out->mem, &out->sysmem, "depth", dedicated_image), "vkAllocateMemory(depth)");
    out->alloc = mr.size;
    VKCK(pvkBindImageMemory(g_dev, out->img, out->mem, 0), "vkBindImageMemory(depth)");
    VkImageViewType vt = out->mtl_type == 3 || out->mtl_type == 8 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : out->mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE
                       : out->mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, vt,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, mips, 0, layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(depth)");
    return 0;
}

void nvmtl_vk_cmd_set_depth(nvk_cmdbuf *c, int test, int write, int compare)
{
    const uint32_t dt = test ? 1u : 0u, dw = write ? 1u : 0u, dc = (uint32_t)compare;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_DEPTH)
        && c->dyn_depth_test == dt && c->dyn_depth_write == dw && c->dyn_depth_cmp == dc) return;
    c->depth_write = write;
    pvkCmdSetDepthTestEnable(c->cb, dt ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthWriteEnable(c->cb, dw ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthCompareOp(c->cb, (VkCompareOp)compare);
    c->dyn_depth_test = dt; c->dyn_depth_write = dw; c->dyn_depth_cmp = dc;
    c->dyn_valid |= NVMTL_DYN_DEPTH;
}

int nvmtl_vk_pipeline_create_depth(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex(vs, vn, fs, fn, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, hasDepth, out);
}
int nvmtl_vk_pipeline_create_ex(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, int hasDepth, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_ex2(vs, vn, fs, fn, vkfmt, hasDepth ? VK_FORMAT_D32_SFLOAT : 0, out);
}
#include "nvmtl_physical_bounds.h"
#include "nvmtl_independent_helpers.h"
static NSData *nvmtl_safe_physical_shader(const void *data, size_t len) {
    if (len % sizeof(uint32_t)) { nvlog("physical bounds: malformed shader size"); return nil; }
    NSMutableData *result = [NSMutableData dataWithBytes:data length:len];
    int n = nvmtl_relax_physical_bounds(result.mutableBytes, len / sizeof(uint32_t));
    if (n < 0) { nvlog("physical bounds: malformed shader or allocation failure"); return nil; }
    if (n) nvlog("physical bounds: relaxed %d allocation-relative access chains", n);
    return nvmtl_independent_helpers(result);
}
#include "nvmtl_readonly_metadata.h"
static int nvmtl_align_guard_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_NO_ALIGN_GUARD"); on = !(e && e[0] == '1');
        nvlog("align guard: %s (NVMTL_NO_ALIGN_GUARD=%s, translator %s)", on ? "ON - a misaligned binding runs the SAFE module, as Apple runs it" : "OFF",
              e ? e : "unset", xlate_lower_ex ? "reports promises" : "has NO nvmtl_lower_buffer_addresses_ex - guard inert"); }
    return on;
}
static _Atomic unsigned long long g_ag_render_safe, g_ag_untraceable, g_ag_guarded, g_ag_switched;
static int nvmtl_spirv_ssbo_table(const void *spv, size_t n)
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4;
    if (nw < 5 || w[0] != 0x07230203u) return 0;
    uint32_t tid = 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 71 && len >= 4 && w[i + 2] == 33 && w[i + 3] == 640) tid = w[i + 1];
        i += len; }
    if (!tid) return 0;
    for (size_t i = 5; i < nw; ) { uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) return 0;
        if (op == 59 && len >= 4 && w[i + 2] == tid) return w[i + 3] == 12;
        i += len; }
    return 0;
}
static _Atomic unsigned long long g_g1_refused;
static NSData *nvmtl_address_shader_g0(const void *data, size_t len, uint32_t flags, uint32_t *info);
static NSData *nvmtl_address_shader_g_uncached(const void *data, size_t len, uint32_t flags, uint32_t *info);
#ifndef NVMTL_ADDRESS_CACHE_BYTES
#define NVMTL_ADDRESS_CACHE_BYTES (128ull << 20)
#endif
static NSData *nvmtl_address_shader_key(const void *data, size_t len, uint32_t flags) {
    if (!data && len) return nil;
    NSMutableData *key = [NSMutableData dataWithBytes:&flags length:sizeof flags];
    [key appendBytes:data length:len];
    return key;
}
static NSData *nvmtl_address_shader_g(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    // Keep the existing byte-exact lookup without hashing large shaders on each
    // pipeline build. Bound both the input keys and lowered results: 4096 large
    // modules can otherwise keep hundreds of MB alive after compilation.
    static NSMutableDictionary *cache; static NSMutableArray *lru;
    static NSUInteger retained;
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    NSData *key = nvmtl_address_shader_key(data, len, flags);
    if (!key) { if (info) memset(info, 0, 4 * sizeof *info); return nil; }
    pthread_mutex_lock(&lk);
    NSArray *hit = cache[key];
    if (hit) { [lru removeObjectIdenticalTo:hit[3]]; [lru addObject:hit[3]]; }
    pthread_mutex_unlock(&lk);
    if (hit) {
        if (info) memcpy(info, [hit[1] bytes], 4 * sizeof *info);
        return hit[0] == (id)[NSNull null] ? nil : hit[0];
    }
    uint32_t got[4] = {0};
    NSData *d = nvmtl_address_shader_g_uncached(data, len, flags, got);
    if (info) memcpy(info, got, sizeof got);
    // The byte ceiling covers input keys, lowered data, info and an allowance for
    // entry bookkeeping. Oversized results remain usable without being cached.
    const NSUInteger budget = NVMTL_ADDRESS_CACHE_BYTES;
    const NSUInteger fixed = key.length + sizeof got + 256;
    if (fixed > budget || d.length > budget - fixed) return d;
    const NSUInteger cost = fixed + d.length;
    // Lowering may build a growable NSMutableData. Cache exact immutable bytes
    // instead of its spare capacity; callers consume the same read-only result.
    NSData *stored = [d copy];
    // Share one immutable key between the dictionary and LRU. Retaining the
    // scratch NSMutableData as well would keep another full input allocation.
    NSData *ownedKey = [key copy];
    NSArray *entry = @[stored ?: (id)[NSNull null], [NSData dataWithBytes:got length:sizeof got], @(cost), ownedKey];
    pthread_mutex_lock(&lk);
    // Another caller can finish the same miss while lowering runs unlocked.
    // Reuse its result and matching info without charging the entry twice.
    hit = cache[key];
    if (hit) {
        [lru removeObjectIdenticalTo:hit[3]]; [lru addObject:hit[3]];
        pthread_mutex_unlock(&lk);
        if (info) memcpy(info, [hit[1] bytes], 4 * sizeof *info);
        return hit[0] == (id)[NSNull null] ? nil : hit[0];
    }
    if (!cache) { cache = [NSMutableDictionary new]; lru = [NSMutableArray new]; }
    while (lru.count && (cache.count >= 4096 || retained > budget - cost)) {
        NSData *old = lru.firstObject;
        retained -= [cache[old][2] unsignedIntegerValue];
        [cache removeObjectForKey:old]; [lru removeObjectAtIndex:0];
    }
    cache[ownedKey] = entry; [lru addObject:ownedKey]; retained += cost;
    pthread_mutex_unlock(&lk);
    return stored;
}
static _Atomic unsigned long long g_g1_descriptors;
static NSData *nvmtl_address_shader_g_uncached(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    NSData *d = nvmtl_address_shader_g0(data, len, flags, info);
    if (d && nvmtl_table_ubo() && nvmtl_spirv_ssbo_table(d.bytes, d.length)) {
        // Address lowering refused this module, so its buffers are still descriptors and its table at 640 is still a
        // storage buffer. The descriptor path serves such a module as it did before the table became a Uniform block;
        // only the table has to move with it.
        uint8_t *out = NULL; size_t n = 0; char err[512] = {0};
        if (xlate_to_uniform && !xlate_to_uniform(d.bytes, d.length, &out, &n, err, sizeof err)) {
            NSData *moved = [NSData dataWithBytes:out length:n]; xlate_free(out, n);
            if (!nvmtl_spirv_ssbo_table(moved.bytes, moved.length)) {
                const unsigned long long k = atomic_fetch_add(&g_g1_descriptors, 1) + 1;
                if (k <= 16 || !(k & (k - 1))) nvlog("G1: a module address lowering refused keeps its buffer descriptors; its table at 640 moved to a Uniform block (%llu so far)", k);
                return moved;
            }
        }
        const unsigned long long k = atomic_fetch_add(&g_g1_refused, 1) + 1;
        if (k <= 16 || !(k & (k - 1))) nvlog("G1: a module still declares a STORAGE-buffer table at 640 while the table is Uniform - REFUSED (%llu so far; %s; NVMTL_TABLE_SSBO=1 restores it)", k,
                                             xlate_to_uniform ? (err[0] ? err : "the table did not move") : "the translator has no nvmtl_table_to_uniform");
        return nil;
    }
    return d;
}
static NSData *nvmtl_address_shader_g0(const void *data, size_t len, uint32_t flags, uint32_t *info) {
    if (info) memset(info, 0, 4 * sizeof *info);
    __attribute__((objc_precise_lifetime)) NSData *prepared = nvmtl_preserve_readonly_metadata([NSData dataWithBytes:data length:len]);
    data = prepared.bytes; len = prepared.length;
    static unsigned said;
    if (!nvmtl_xlate_ready() || !xlate_lower || !xlate_free) {
        if (said++ < 40) nvlog("address lowering UNAVAILABLE (translator exports no nvmtl_lower_buffer_addresses): shader kept as-is");
        return nvmtl_safe_physical_shader(data, len);
    }
    uint8_t *out = NULL; size_t n = 0; char err[512] = {0};
    const int ubo = nvmtl_table_ubo();
    const int ex = xlate_lower_ex && (nvmtl_align_guard_on() || ubo);
    if (ex ? xlate_lower_ex(data, len, flags | (ubo ? 2u : 0u), &out, &n, info, err, sizeof err) : xlate_lower(data, len, &out, &n, err, sizeof err)) {
        if (info) memset(info, 0, 4 * sizeof *info);
        if (said++ < 40) nvlog("address lowering REFUSED, shader kept as-is: %s", err);
        return nvmtl_safe_physical_shader(data, len);
    }
    if (info && !nvmtl_align_guard_on()) memset(info, 0, 4 * sizeof *info);
    NSData *result = nvmtl_safe_physical_shader(out, n); xlate_free(out, n); return result;
}
static NSData *nvmtl_address_shader(const void *data, size_t len) {
    uint32_t info[4];
    NSData *d = nvmtl_address_shader_g(data, len, 0, info);
    if (d && (info[0] || info[2])) {
        const unsigned long long k = atomic_fetch_add(&g_ag_render_safe, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu render module(s) built SAFE - %u access(es) rested on a promised %u-byte alignment (bindings %#x%s)",
                                  k, info[3], info[1], info[0], info[2] ? ", untraceable" : "");
        d = nvmtl_address_shader_g(data, len, 1, NULL);
    }
    return d;
}
int nvmtl_vk_pipeline_create_ex2(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, nvk_pipeline *out)
{
    return nvmtl_vk_pipeline_create_blend(vs, vn, fs, fn, vkfmt, depthfmt, NULL, out);
}
static void nvmtl_spv_input_kinds(const void *spv, size_t n, uint8_t kind[32])
{
    const uint32_t *w = (const uint32_t *)spv; size_t nw = n / 4; memset(kind, 0, 32);
    if (nw < 5 || w[0] != 0x07230203u) return;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return;
    uint8_t *tk = calloc(bound, 1), *loc = calloc(bound, 1);
    if (tk && loc) for (size_t i = 5; i < nw; ) {
        uint32_t len = w[i] >> 16, op = w[i] & 0xffffu; if (!len || i + len > nw) break;
        const uint32_t *a = w + i + 1;
        if (op == 71 && len >= 4 && a[0] < bound && a[1] == 30 && a[2] < 32) loc[a[0]] = (uint8_t)(a[2] + 1);
        else if (op == 22 && len >= 3 && a[0] < bound) tk[a[0]] = 1;
        else if (op == 21 && len >= 4 && a[0] < bound) tk[a[0]] = a[2] ? 2 : 3;
        else if (op == 23 && len >= 4 && a[0] < bound && a[1] < bound) tk[a[0]] = tk[a[1]];
        else if (op == 32 && len >= 4 && a[0] < bound && a[2] < bound) tk[a[0]] = tk[a[2]];
        else if (op == 59 && len >= 4 && a[0] < bound && a[1] < bound && a[2] == 1 && loc[a[1]]) kind[loc[a[1]] - 1] = tk[a[0]] ? tk[a[0]] : 1;
        i += len;
    }
    free(tk); free(loc);
}
static int nvmtl_vk_format_is_vertex(VkFormat f)
{
    static void (*fp)(VkPhysicalDevice, VkFormat, VkFormatProperties *); static int tried;
    if (!tried) { tried = 1; fp = (void (*)(VkPhysicalDevice, VkFormat, VkFormatProperties *))pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
                  if (!fp) nvlog("G16 vk: vkGetPhysicalDeviceFormatProperties is missing — vertex formats are taken on trust"); }
    if (!fp) return 1;
    VkFormatProperties p; memset(&p, 0, sizeof p); fp(g_pdev, f, &p);
    return (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
}
_Static_assert(VK_FORMAT_R8G8_UINT - 2 == VK_FORMAT_R8G8_USCALED && VK_FORMAT_R8G8_SINT - 2 == VK_FORMAT_R8G8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R8_UINT - 2 == VK_FORMAT_R8_USCALED && VK_FORMAT_R8G8B8A8_SINT - 2 == VK_FORMAT_R8G8B8A8_SSCALED, "INT-2 = SCALED (8-bit)");
_Static_assert(VK_FORMAT_R16_UINT - 2 == VK_FORMAT_R16_USCALED && VK_FORMAT_R16G16B16A16_SINT - 2 == VK_FORMAT_R16G16B16A16_SSCALED, "INT-2 = SCALED (16-bit)");
_Static_assert(VK_FORMAT_R8G8B8_UNORM + 14 == VK_FORMAT_R8G8B8A8_UNORM && VK_FORMAT_R8G8B8_SINT + 14 == VK_FORMAT_R8G8B8A8_SINT, "RGB8+14 = RGBA8");
_Static_assert(VK_FORMAT_R16G16B16_UNORM + 7 == VK_FORMAT_R16G16B16A16_UNORM && VK_FORMAT_R16G16B16_SFLOAT + 7 == VK_FORMAT_R16G16B16A16_SFLOAT, "RGB16+7 = RGBA16");
static VkFormat nvmtl_vertex_vkformat(uint32_t mtl, int kind)
{
    static const struct { uint8_t mtl, isint; VkFormat vk; } T[] = {
        { 1, 1, VK_FORMAT_R8G8_UINT }, { 2, 1, VK_FORMAT_R8G8B8_UINT }, { 3, 1, VK_FORMAT_R8G8B8A8_UINT },
        { 4, 1, VK_FORMAT_R8G8_SINT }, { 5, 1, VK_FORMAT_R8G8B8_SINT }, { 6, 1, VK_FORMAT_R8G8B8A8_SINT },
        { 7, 0, VK_FORMAT_R8G8_UNORM }, { 8, 0, VK_FORMAT_R8G8B8_UNORM }, { 9, 0, VK_FORMAT_R8G8B8A8_UNORM },
        { 10, 0, VK_FORMAT_R8G8_SNORM }, { 11, 0, VK_FORMAT_R8G8B8_SNORM }, { 12, 0, VK_FORMAT_R8G8B8A8_SNORM },
        { 13, 1, VK_FORMAT_R16G16_UINT }, { 14, 1, VK_FORMAT_R16G16B16_UINT }, { 15, 1, VK_FORMAT_R16G16B16A16_UINT },
        { 16, 1, VK_FORMAT_R16G16_SINT }, { 17, 1, VK_FORMAT_R16G16B16_SINT }, { 18, 1, VK_FORMAT_R16G16B16A16_SINT },
        { 19, 0, VK_FORMAT_R16G16_UNORM }, { 20, 0, VK_FORMAT_R16G16B16_UNORM }, { 21, 0, VK_FORMAT_R16G16B16A16_UNORM },
        { 22, 0, VK_FORMAT_R16G16_SNORM }, { 23, 0, VK_FORMAT_R16G16B16_SNORM }, { 24, 0, VK_FORMAT_R16G16B16A16_SNORM },
        { 25, 0, VK_FORMAT_R16G16_SFLOAT }, { 26, 0, VK_FORMAT_R16G16B16_SFLOAT }, { 27, 0, VK_FORMAT_R16G16B16A16_SFLOAT },
        { 28, 0, VK_FORMAT_R32_SFLOAT }, { 29, 0, VK_FORMAT_R32G32_SFLOAT }, { 30, 0, VK_FORMAT_R32G32B32_SFLOAT }, { 31, 0, VK_FORMAT_R32G32B32A32_SFLOAT },
        { 32, 2, VK_FORMAT_R32_SINT }, { 33, 2, VK_FORMAT_R32G32_SINT }, { 34, 2, VK_FORMAT_R32G32B32_SINT }, { 35, 2, VK_FORMAT_R32G32B32A32_SINT },
        { 36, 2, VK_FORMAT_R32_UINT }, { 37, 2, VK_FORMAT_R32G32_UINT }, { 38, 2, VK_FORMAT_R32G32B32_UINT }, { 39, 2, VK_FORMAT_R32G32B32A32_UINT },
        { 40, 0, VK_FORMAT_A2B10G10R10_SNORM_PACK32 }, { 41, 0, VK_FORMAT_A2B10G10R10_UNORM_PACK32 }, { 42, 0, VK_FORMAT_B8G8R8A8_UNORM },
        { 45, 1, VK_FORMAT_R8_UINT }, { 46, 1, VK_FORMAT_R8_SINT }, { 47, 0, VK_FORMAT_R8_UNORM }, { 48, 0, VK_FORMAT_R8_SNORM },
        { 49, 1, VK_FORMAT_R16_UINT }, { 50, 1, VK_FORMAT_R16_SINT }, { 51, 0, VK_FORMAT_R16_UNORM }, { 52, 0, VK_FORMAT_R16_SNORM },
        { 53, 0, VK_FORMAT_R16_SFLOAT }, { 54, 0, VK_FORMAT_B10G11R11_UFLOAT_PACK32 }, { 55, 0, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 } };
    VkFormat v = VK_FORMAT_UNDEFINED; int isint = 0;
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) if (T[i].mtl == mtl) { v = T[i].vk; isint = T[i].isint; break; }
    if (v == VK_FORMAT_UNDEFINED) return v;
    if (isint == 1 && kind == 1) v = (VkFormat)(v - 2);
    else if (isint == 2 && kind == 1) { static int said; if (said++ < 4) nvlog("G16 vertex format %u: a 32-bit integer read as float has no Vulkan format — bound as integer, values will be WRONG", mtl); }
    if (!nvmtl_vk_format_is_vertex(v)) {
        VkFormat wide = (v >= VK_FORMAT_R8G8B8_UNORM && v <= VK_FORMAT_R8G8B8_SINT) ? (VkFormat)(v + 14)
                      : (v >= VK_FORMAT_R16G16B16_UNORM && v <= VK_FORMAT_R16G16B16_SFLOAT) ? (VkFormat)(v + 7) : VK_FORMAT_UNDEFINED;
        if (wide != VK_FORMAT_UNDEFINED && nvmtl_vk_format_is_vertex(wide)) return wide;
        nvlog("G16 vertex format %u -> VkFormat %d is not a vertex-buffer format on this device", mtl, (int)v); return VK_FORMAT_UNDEFINED;
    }
    return v;
}
static int nvmtl_vertex_input_build(const nvk_vertex_input *vin, const void *vs, size_t vn, VkVertexInputBindingDescription *vib, uint32_t *nvib,
                                    VkVertexInputAttributeDescription *via, uint32_t *nvia, VkVertexInputBindingDivisorDescriptionKHR *vdiv,
                                    uint32_t *ndiv, uint32_t *mask, uint32_t *dyn, uint32_t stv[32])
{
    *nvib = *nvia = *ndiv = *mask = *dyn = 0; memset(stv, 0, 32 * sizeof *stv);
    uint8_t kind[32]; nvmtl_spv_input_kinds(vs, vn, kind);
    uint32_t described = 0;
    for (uint32_t k = 0; vin && k < vin->nattr && k < NVMTL_NVIN; k++) {
        uint32_t loc = vin->attr[k].location, buf = vin->attr[k].buffer;
        if (loc >= NVMTL_NVIN || buf >= NVMTL_NVIN) { nvlog("G16 pipeline: vertex attribute %u / buffer %u is outside [0,%d)", loc, buf, NVMTL_NVIN); return -1; }
        described |= 1u << loc;
        if (!kind[loc]) continue;
        VkFormat f = nvmtl_vertex_vkformat(vin->attr[k].mtlfmt, kind[loc]);
        if (f == VK_FORMAT_UNDEFINED) { nvlog("G16 pipeline: MTLVertexFormat %u at attribute %u is not carried", vin->attr[k].mtlfmt, loc); return -1; }
        via[*nvia] = (VkVertexInputAttributeDescription){ loc, buf, f, vin->attr[k].offset }; (*nvia)++;
        if (*mask & (1u << buf)) continue;
        *mask |= 1u << buf;
        uint32_t step = vin->layout[buf].step, stride = step == 0 ? 0 : vin->layout[buf].stride;
        if (stride == NVMTL_STRIDE_DYNAMIC) { *dyn |= 1u << buf; stride = 0; }
        stv[buf] = stride;
        if (step > 2) { nvlog("G16 pipeline: vertex step function %u (per patch) is tessellation — not carried", step); return -1; }
        const uint32_t rate = vin->layout[buf].rate;
        if (step == 2 && rate != 1) {
            if (g_divisor && rate && rate <= g_max_divisor) vdiv[(*ndiv)++] = (VkVertexInputBindingDivisorDescriptionKHR){ buf, rate };
            else { static int said; if (said++ < 4) nvlog("G16 pipeline: per-instance step rate %u needs VK_KHR_vertex_attribute_divisor "
                "(%s) — stepping once per instance", rate, g_divisor ? "beyond its limit" : "absent"); }
        }
        vib[*nvib] = (VkVertexInputBindingDescription){ buf, stride, step == 2 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX }; (*nvib)++;
    }
    for (uint32_t l = 0; l < NVMTL_NVIN; l++) if (kind[l] && !(described & (1u << l))) { static int said; if (said++ < 8)
        nvlog("G16 pipeline: the vertex shader reads attribute %u and the vertex descriptor does not describe it — it reads undefined values", l); }
    return 0;
}
static uint32_t nvmtl_rt_shape(const nvk_pipeline *p, uint32_t cf[NVMTL_NCOL], uint32_t *rmask)
{
    memset(cf, 0, NVMTL_NCOL * sizeof *cf);
    *rmask = p->rmask;
    if (!p->ncol && p->cfmt) { cf[0] = p->cfmt; *rmask = p->samples > 1 ? 1u : 0u; return 1; }
    uint32_t n = p->ncol > NVMTL_NCOL ? NVMTL_NCOL : p->ncol;
    for (uint32_t i = 0; i < n; i++) cf[i] = p->cfmts[i];
    return n;
}
uint32_t nvmtl_vk_multiview_views(void) { return g_mv_views; }
static VkResult nvmtl_make_render_pass(const nvk_pipeline *p, uint32_t load, VkRenderPass *out)
{
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription atts[2 * NVMTL_NCOL + 1]; uint32_t n = 0;
    VkAttachmentReference cref[NVMTL_NCOL], rref[NVMTL_NCOL], dref = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            ld ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(rmask & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        atts[n++] = (VkAttachmentDescription){ 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    // framebuffer fetch: the colour attachments are input attachments of the same subpass, in GENERAL layout (the feedback
    // loop Vulkan allows), and every pass declares them so every pipeline of the pass stays compatible
    VkAttachmentReference iref[NVMTL_NCOL];
    const int fetch = nvmtl_fbfetch_on() && ncol;
    for (uint32_t i = 0; fetch && i < ncol; i++) {
        if (cref[i].attachment != VK_ATTACHMENT_UNUSED) cref[i].layout = VK_IMAGE_LAYOUT_GENERAL;
        iref[i] = (VkAttachmentReference){ cref[i].attachment, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkSubpassDescription sp = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS, fetch ? ncol : 0, fetch ? iref : NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL,
        p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency deps[3] = {
        { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0 },
        { 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0 },
        { 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT | (p->view_mask ? VK_DEPENDENCY_VIEW_LOCAL_BIT : 0u) } };
    // vertex amplification: one subpass that runs every view of the mask; all views are correlated (they see one scene)
    VkRenderPassMultiviewCreateInfo mv = { VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO, NULL, 1, &p->view_mask, 0, NULL, 1, &p->view_mask };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, p->view_mask ? (const void *)&mv : NULL, 0, n, atts, 1, &sp, fetch ? 3u : 2u, deps };
    return pvkCreateRenderPass(g_dev, &rpci, NULL, out);
}
int nvmtl_vk_pipeline_create_blend(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin(vs, vn, fs, fn, vkfmt, depthfmt, blend, NULL, out); }
int nvmtl_vk_pipeline_create_vin(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const nvk_blend_state *blend,
                                 const nvk_vertex_input *vin, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_vin_ms(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, 1, out); }
#define NVMTL_TESS_NVB 8
#define NVMTL_TESS_PC_BYTES 96
_Static_assert(NVMTL_SAMPLE_POSITION_OFFSET >= NVMTL_TESS_PC_BYTES, "fragment and TESC push ranges must not overlap");

typedef struct { uint32_t *w; size_t n, cap; int bad; } nvtsb;
static void nvt_put(nvtsb *b, uint32_t v) {
    if (b->bad) return;
    if (b->n == b->cap) { size_t nc = b->cap ? b->cap * 2 : 256; uint32_t *nw = (uint32_t *)realloc(b->w, nc * 4);
        if (!nw) { b->bad = 1; return; } b->w = nw; b->cap = nc; }
    b->w[b->n++] = v;
}
static void nvt_ins(nvtsb *b, uint32_t op, const uint32_t *a, uint32_t na) { nvt_put(b, ((na + 1) << 16) | op); for (uint32_t i = 0; i < na; i++) nvt_put(b, a[i]); }
#define NVT(b, op, ...) do { const uint32_t a_[] = { __VA_ARGS__ }; nvt_ins((b), (op), a_, (uint32_t)(sizeof a_ / sizeof a_[0])); } while (0)
static void nvt_str(nvtsb *b, uint32_t op, const uint32_t *pre, uint32_t npre, const char *s, const uint32_t *post, uint32_t npost) {
    size_t sl = strlen(s), sw = sl / 4 + 1;
    nvt_put(b, (uint32_t)((1 + npre + sw + npost) << 16) | op);
    for (uint32_t i = 0; i < npre; i++) nvt_put(b, pre[i]);
    for (size_t i = 0; i < sw; i++) { uint32_t v = 0; for (int k = 0; k < 4; k++) { size_t j = i * 4 + k; if (j < sl) v |= (uint32_t)(uint8_t)s[j] << (8 * k); } nvt_put(b, v); }
    for (uint32_t i = 0; i < npost; i++) nvt_put(b, post[i]);
}

typedef struct {
    nvtsb caps, ep, deco, glob, fn;
    uint32_t id, glsl, cur;
    uint32_t t_void, t_fn, t_bool, t_u64, t_vec[3][5];
    struct { uint32_t ty, lo, hi, id; } k[96]; int nk;
    struct { uint32_t sc, ty, id; } p[48]; int np;
    int err;
} nvtc;
static uint32_t nvt_id(nvtc *c) { return c->id++; }
static uint32_t nvt_ptr(nvtc *c, uint32_t sc, uint32_t ty) {
    for (int i = 0; i < c->np; i++) if (c->p[i].sc == sc && c->p[i].ty == ty) return c->p[i].id;
    if (c->np == 48) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c); NVT(&c->glob, 32, id, sc, ty); c->p[c->np].sc = sc; c->p[c->np].ty = ty; c->p[c->np++].id = id; return id;
}
static uint32_t nvt_k2(nvtc *c, uint32_t ty, uint32_t lo, uint32_t hi, int wide) {
    for (int i = 0; i < c->nk; i++) if (c->k[i].ty == ty && c->k[i].lo == lo && c->k[i].hi == hi) return c->k[i].id;
    if (c->nk == 96) { c->err = 1; return 0; }
    uint32_t id = nvt_id(c);
    if (wide) NVT(&c->glob, 43, ty, id, lo, hi); else NVT(&c->glob, 43, ty, id, lo);
    c->k[c->nk].ty = ty; c->k[c->nk].lo = lo; c->k[c->nk].hi = hi; c->k[c->nk++].id = id; return id;
}
#define NVT_F 0
#define NVT_I 1
#define NVT_U 2
static uint32_t nvt_ku(nvtc *c, uint32_t v) { return nvt_k2(c, c->t_vec[NVT_U][1], v, 0, 0); }
static uint32_t nvt_ki(nvtc *c, int32_t v) { return nvt_k2(c, c->t_vec[NVT_I][1], (uint32_t)v, 0, 0); }
static uint32_t nvt_kf(nvtc *c, float f) { uint32_t v; memcpy(&v, &f, 4); return nvt_k2(c, c->t_vec[NVT_F][1], v, 0, 0); }
static uint32_t nvt_k64(nvtc *c, uint64_t v) { return nvt_k2(c, c->t_u64, (uint32_t)v, (uint32_t)(v >> 32), 1); }
static uint32_t nvt_op1(nvtc *c, uint32_t op, uint32_t ty, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a); return r; }
static uint32_t nvt_op2(nvtc *c, uint32_t op, uint32_t ty, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, op, ty, r, a, b); return r; }
static uint32_t nvt_ext1(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a); return r; }
static uint32_t nvt_ext2(nvtc *c, uint32_t ty, uint32_t inst, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 12, ty, r, c->glsl, inst, a, b); return r; }
static uint32_t nvt_sel(nvtc *c, uint32_t ty, uint32_t cond, uint32_t a, uint32_t b) { uint32_t r = nvt_id(c); NVT(&c->fn, 169, ty, r, cond, a, b); return r; }
static uint32_t nvt_ex(nvtc *c, uint32_t ty, uint32_t comp, uint32_t i) { uint32_t r = nvt_id(c); NVT(&c->fn, 81, ty, r, comp, i); return r; }
static uint32_t nvt_add64(nvtc *c, uint32_t a, uint32_t b) { return nvt_op2(c, 128, c->t_u64, a, b); }
static uint32_t nvt_widen(nvtc *c, uint32_t u32) { return nvt_op1(c, 113, c->t_u64, u32); }
static uint32_t nvt_load32(nvtc *c, uint32_t addr) {
    uint32_t pt = nvt_ptr(c, 5349, c->t_vec[NVT_U][1]), p = nvt_op1(c, 120, pt, addr), v = nvt_id(c);
    NVT(&c->fn, 61, c->t_vec[NVT_U][1], v, p, 2, 4);
    return v;
}
static void nvt_types(nvtc *c, int wide) {
    c->id = 1;
    c->t_void = nvt_id(c); NVT(&c->glob, 19, c->t_void);
    c->t_fn = nvt_id(c); NVT(&c->glob, 33, c->t_fn, c->t_void);
    c->t_bool = nvt_id(c); NVT(&c->glob, 20, c->t_bool);
    c->t_vec[NVT_F][1] = nvt_id(c); NVT(&c->glob, 22, c->t_vec[NVT_F][1], 32);
    c->t_vec[NVT_I][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_I][1], 32, 1);
    c->t_vec[NVT_U][1] = nvt_id(c); NVT(&c->glob, 21, c->t_vec[NVT_U][1], 32, 0);
    if (wide) { c->t_u64 = nvt_id(c); NVT(&c->glob, 21, c->t_u64, 64, 0); }
    for (int k = 0; k < 3; k++) for (uint32_t n = 2; n <= 4; n++) { c->t_vec[k][n] = nvt_id(c); NVT(&c->glob, 23, c->t_vec[k][n], c->t_vec[k][1], n); }
}
static uint32_t *nvt_link(nvtc *c, size_t *outn) {
    nvtsb *s[5] = { &c->caps, &c->ep, &c->deco, &c->glob, &c->fn };
    size_t n = 5; for (int i = 0; i < 5; i++) { if (s[i]->bad) c->err = 1; n += s[i]->n; }
    uint32_t *w = c->err ? NULL : (uint32_t *)malloc(n * 4);
    if (w) {
        w[0] = 0x07230203; w[1] = 0x00010300; w[2] = 0; w[3] = c->id; w[4] = 0;
        size_t o = 5; for (int i = 0; i < 5; i++) { if (s[i]->n) memcpy(w + o, s[i]->w, s[i]->n * 4); o += s[i]->n; }
        *outn = n;
    }
    for (int i = 0; i < 5; i++) free(s[i]->w);
    return w;
}

typedef struct { uint32_t op, a, b; } nvt_def;
typedef struct { uint32_t var, loc, patch, kind, comps, arrlen; } nvt_in;
typedef struct { uint32_t model, domain, spacing_at, order_at, pid_deco_at, pid_var, pid_kind, maxloc; int has_loc; int nin; nvt_in in[40]; } nvt_tese;
static int nvt_scan_tese(const uint32_t *w, size_t n, nvt_tese *t) {
    memset(t, 0, sizeof *t); t->model = ~0u;
    if (n < 5 || w[0] != 0x07230203) return -1;
    uint32_t bound = w[3]; if (!bound || bound > (1u << 22)) return -1;
    nvt_def *d = (nvt_def *)calloc(bound, sizeof *d); uint32_t *loc = (uint32_t *)calloc(bound, 4), *fl = (uint32_t *)calloc(bound, 4);
    if (!d || !loc || !fl) { free(d); free(loc); free(fl); return -1; }
    int rc = 0;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > n) { rc = -1; break; }
        const uint32_t *o = w + i + 1;
        #define NVT_ID_OK(x) ((x) < bound)
        if (op == 15 && wc >= 3) t->model = o[0];
        else if (op == 16 && wc >= 3) {
            if (o[1] == 22 || o[1] == 24 || o[1] == 25) t->domain = o[1];
            else if (o[1] >= 1 && o[1] <= 3) t->spacing_at = (uint32_t)(i + 2);
            else if (o[1] == 4 || o[1] == 5) t->order_at = (uint32_t)(i + 2);
        } else if (op == 71 && wc >= 3 && NVT_ID_OK(o[0])) {
            if (o[1] == 30 && wc >= 4) loc[o[0]] = o[2] + 1;
            else if (o[1] == 15) fl[o[0]] |= 1;
            else if (o[1] == 11 && wc >= 4) { fl[o[0]] |= 2; if (o[2] == 7) { t->pid_deco_at = (uint32_t)i; t->pid_var = o[0]; } }
        } else if ((op == 21 || op == 22 || op == 23 || op == 28 || op == 32) && wc >= 3 && NVT_ID_OK(o[0])) {
            d[o[0]].op = op; d[o[0]].a = o[1]; d[o[0]].b = wc >= 4 ? o[2] : 0;
        } else if (op == 43 && wc >= 4 && NVT_ID_OK(o[1])) { d[o[1]].op = 43; d[o[1]].a = o[0]; d[o[1]].b = o[2]; }
        else if (op == 59 && wc >= 4 && NVT_ID_OK(o[1]) && o[2] == 1) { d[o[1]].op = 59; d[o[1]].a = o[0]; }
        i += wc;
    }
    for (uint32_t id = 0; rc == 0 && id < bound; id++) {
        if (d[id].op != 59 || !loc[id] || (fl[id] & 2)) continue;
        uint32_t L = loc[id] - 1; if (!t->has_loc || L > t->maxloc) t->maxloc = L; t->has_loc = 1;
        if (t->nin == 40) { rc = -2; break; }
        nvt_in *e = &t->in[t->nin++]; e->var = id; e->loc = L; e->patch = fl[id] & 1;
        uint32_t ty = d[id].a < bound && d[d[id].a].op == 32 ? d[d[id].a].b : 0;
        if (ty < bound && d[ty].op == 28) {
            uint32_t len = d[ty].b; e->arrlen = len < bound && d[len].op == 43 ? d[len].b : 0; ty = d[ty].a;
        }
        e->comps = 1;
        if (ty < bound && d[ty].op == 23) { e->comps = d[ty].b; ty = d[ty].a; }
        if (ty < bound && d[ty].op == 22 && d[ty].a == 32) e->kind = NVT_F;
        else if (ty < bound && d[ty].op == 21 && d[ty].a == 32) e->kind = d[ty].b ? NVT_I : NVT_U;
        else e->kind = 99;
    }
    if (rc == 0 && t->pid_var) {
        uint32_t pt = t->pid_var < bound ? d[t->pid_var].a : 0, ty = pt < bound && d[pt].op == 32 ? d[pt].b : 0;
        t->pid_kind = ty < bound && d[ty].op == 21 && d[ty].a == 32 ? (d[ty].b ? NVT_I : NVT_U) : 99;
    }
    #undef NVT_ID_OK
    free(d); free(loc); free(fl);
    return rc;
}
int nvmtl_spirv_tess_info(const void *spv, size_t bytes, uint32_t *patchType, uint32_t *cps) {
    nvt_tese t; if (!spv || nvt_scan_tese((const uint32_t *)spv, bytes / 4, &t) || t.model != 2) return 0;
    *patchType = t.domain == 22 ? 1 : t.domain == 24 ? 2 : 0; *cps = 0;
    for (int i = 0; i < t.nin; i++) if (!t.in[i].patch && t.in[i].arrlen) { *cps = t.in[i].arrlen; break; }
    return *patchType != 0;
}

static uint32_t *nvmtl_tess_patch_tese(const uint32_t *w, size_t n, uint32_t spacing, uint32_t order, size_t *outn, uint32_t *pidloc, const char **why) {
    nvt_tese t; *pidloc = ~0u;
    if (nvt_scan_tese(w, n, &t)) { *why = "the post-tessellation module does not parse"; return NULL; }
    if (t.model != 2) { *why = "the vertex function is not a post-tessellation (TessellationEvaluation) module"; return NULL; }
    if (!t.spacing_at || !t.order_at) { *why = "the post-tessellation module declares no spacing or vertex order to set"; return NULL; }
    uint32_t *o = (uint32_t *)malloc((n + 3) * 4); if (!o) { *why = "out of memory"; return NULL; }
    size_t at = t.pid_deco_at;
    if (!at) { memcpy(o, w, n * 4); *outn = n; }
    else {
        memcpy(o, w, (at + 4) * 4);
        *pidloc = t.has_loc ? t.maxloc + 1 : 0;
        o[at + 2] = 30; o[at + 3] = *pidloc;
        o[at + 4] = (3u << 16) | 71; o[at + 5] = t.pid_var; o[at + 6] = 15;
        memcpy(o + at + 7, w + at + 4, (n - at - 4) * 4); *outn = n + 3;
    }
    size_t sh = at && t.spacing_at > at ? 3 : 0, oh = at && t.order_at > at ? 3 : 0;
    o[t.spacing_at + sh] = spacing; o[t.order_at + oh] = order;
    return o;
}

typedef struct { uint8_t fmt, kind, bits, comps, bgra; } nvt_fmt;
static const nvt_fmt k_nvt_fmt[] = {
    { 1, 4, 8, 2, 0 }, { 2, 4, 8, 3, 0 }, { 3, 4, 8, 4, 0 }, { 4, 5, 8, 2, 0 }, { 5, 5, 8, 3, 0 }, { 6, 5, 8, 4, 0 },
    { 7, 2, 8, 2, 0 }, { 8, 2, 8, 3, 0 }, { 9, 2, 8, 4, 0 }, { 10, 3, 8, 2, 0 }, { 11, 3, 8, 3, 0 }, { 12, 3, 8, 4, 0 },
    { 13, 4, 16, 2, 0 }, { 14, 4, 16, 3, 0 }, { 15, 4, 16, 4, 0 }, { 16, 5, 16, 2, 0 }, { 17, 5, 16, 3, 0 }, { 18, 5, 16, 4, 0 },
    { 19, 2, 16, 2, 0 }, { 20, 2, 16, 3, 0 }, { 21, 2, 16, 4, 0 }, { 22, 3, 16, 2, 0 }, { 23, 3, 16, 3, 0 }, { 24, 3, 16, 4, 0 },
    { 25, 1, 16, 2, 0 }, { 26, 1, 16, 3, 0 }, { 27, 1, 16, 4, 0 }, { 28, 0, 32, 1, 0 }, { 29, 0, 32, 2, 0 }, { 30, 0, 32, 3, 0 },
    { 31, 0, 32, 4, 0 }, { 32, 5, 32, 1, 0 }, { 33, 5, 32, 2, 0 }, { 34, 5, 32, 3, 0 }, { 35, 5, 32, 4, 0 }, { 36, 4, 32, 1, 0 },
    { 37, 4, 32, 2, 0 }, { 38, 4, 32, 3, 0 }, { 39, 4, 32, 4, 0 }, { 42, 2, 8, 4, 1 }, { 45, 4, 8, 1, 0 }, { 46, 5, 8, 1, 0 },
    { 47, 2, 8, 1, 0 }, { 48, 3, 8, 1, 0 }, { 49, 4, 16, 1, 0 }, { 50, 5, 16, 1, 0 }, { 51, 2, 16, 1, 0 }, { 52, 3, 16, 1, 0 },
    { 53, 1, 16, 1, 0 },
};
static const nvt_fmt *nvt_fmt_of(uint32_t f) { for (size_t i = 0; i < sizeof k_nvt_fmt / sizeof k_nvt_fmt[0]; i++) if (k_nvt_fmt[i].fmt == f) return &k_nvt_fmt[i]; return NULL; }
static int nvt_fmt_class(const nvt_fmt *f) { return f->kind <= 3 ? NVT_F : f->kind == 4 ? NVT_U : NVT_I; }

static uint32_t nvt_pull(nvtc *c, const nvt_fmt *f, uint32_t addr, uint32_t kind, uint32_t m) {
    uint32_t wd[4] = { 0 }, comp[4] = { 0 }, nw = (f->comps * f->bits / 8 + 3) / 4, F = c->t_vec[NVT_F][1], U = c->t_vec[NVT_U][1], I = c->t_vec[NVT_I][1];
    for (uint32_t i = 0; i < nw; i++) wd[i] = nvt_load32(c, i ? nvt_add64(c, addr, nvt_k64(c, 4 * i)) : addr);
    for (uint32_t k = 0; k < f->comps; k++) {
        uint32_t word = wd[k * f->bits / 32], off = (k * f->bits) % 32;
        float scale = f->kind == 2 ? (float)((1u << f->bits) - 1) : f->kind == 3 ? (float)((1u << (f->bits - 1)) - 1) : 1.0f;
        switch (f->kind) {
        case 0: comp[k] = nvt_op1(c, 124, F, word); break;
        case 1: comp[k] = nvt_ex(c, F, nvt_ext1(c, c->t_vec[NVT_F][2], 62, word), off / 16); break;
        case 2: comp[k] = nvt_op2(c, 133, F, nvt_op1(c, 112, F, f->bits == 32 ? word :
                    ({ uint32_t r = nvt_id(c); NVT(&c->fn, 203, U, r, word, nvt_ku(c, off), nvt_ku(c, f->bits)); r; })), nvt_kf(c, 1.0f / scale)); break;
        case 3: { uint32_t s = nvt_id(c); NVT(&c->fn, 202, I, s, nvt_op1(c, 124, I, word), nvt_ku(c, off), nvt_ku(c, f->bits));
                  comp[k] = nvt_ext2(c, F, 40, nvt_op2(c, 133, F, nvt_op1(c, 111, F, s), nvt_kf(c, 1.0f / scale)), nvt_kf(c, -1.0f)); break; }
        case 4: if (f->bits == 32) comp[k] = word; else { comp[k] = nvt_id(c); NVT(&c->fn, 203, U, comp[k], word, nvt_ku(c, off), nvt_ku(c, f->bits)); } break;
        default: { uint32_t iw = nvt_op1(c, 124, I, word); if (f->bits == 32) comp[k] = iw;
                   else { comp[k] = nvt_id(c); NVT(&c->fn, 202, I, comp[k], iw, nvt_ku(c, off), nvt_ku(c, f->bits)); } break; }
        }
    }
    if (f->bgra) { uint32_t s = comp[0]; comp[0] = comp[2]; comp[2] = s; }
    uint32_t have = (uint32_t)nvt_fmt_class(f), v[4];
    for (uint32_t j = 0; j < m; j++) {
        if (j < f->comps) v[j] = have == kind ? comp[j] : nvt_op1(c, 124, c->t_vec[kind][1], comp[j]);
        else v[j] = kind == NVT_F ? nvt_kf(c, j == 3 ? 1.0f : 0.0f) : kind == NVT_I ? nvt_ki(c, j == 3) : nvt_ku(c, j == 3);
    }
    if (m == 1) return v[0];
    uint32_t r = nvt_id(c);
    if (m == 2) NVT(&c->fn, 80, c->t_vec[kind][2], r, v[0], v[1]);
    else if (m == 3) NVT(&c->fn, 80, c->t_vec[kind][3], r, v[0], v[1], v[2]);
    else NVT(&c->fn, 80, c->t_vec[kind][4], r, v[0], v[1], v[2], v[3]);
    return r;
}
static uint32_t nvt_load_if(nvtc *c, uint32_t cond, uint32_t addr, uint32_t other) {
    uint32_t lt = nvt_id(c), lm = nvt_id(c), from = c->cur;
    NVT(&c->fn, 247, lm, 0); NVT(&c->fn, 250, cond, lt, lm);
    NVT(&c->fn, 248, lt); c->cur = lt; uint32_t v = nvt_load32(c, addr); NVT(&c->fn, 249, lm);
    NVT(&c->fn, 248, lm); uint32_t r = nvt_id(c); NVT(&c->fn, 245, c->t_vec[NVT_U][1], r, v, lt, other, from); c->cur = lm;
    return r;
}

#ifndef NVMTL_TESS_DESC_DEFINED
#define NVMTL_TESS_DESC_DEFINED
typedef struct { uint32_t patch_type, n, partition, winding, stepfn, scale_en, cpidx; float maxf; int32_t inst_loc; } nvk_tess_desc;
#endif

static uint32_t *nvmtl_tess_make_vs(size_t *n) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 0);
    NVT(&c.caps, 17, 1); NVT(&c.caps, 14, 0, 1);
    uint32_t I = c.t_vec[NVT_I][1], U2 = c.t_vec[NVT_U][2];
    uint32_t pin = nvt_ptr(&c, 1, I), pout = nvt_ptr(&c, 3, U2);
    uint32_t vi = nvt_id(&c), ii = nvt_id(&c), out = nvt_id(&c), main_ = nvt_id(&c);
    NVT(&c.glob, 59, pin, vi, 1); NVT(&c.glob, 59, pin, ii, 1); NVT(&c.glob, 59, pout, out, 3);
    NVT(&c.deco, 71, vi, 11, 42); NVT(&c.deco, 71, ii, 11, 43); NVT(&c.deco, 71, out, 30, 0);
    { const uint32_t pre[2] = { 0, main_ }, post[3] = { vi, ii, out }; nvt_str(&c.ep, 15, pre, 2, "main", post, 3); }
    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); NVT(&c.fn, 248, nvt_id(&c));
    uint32_t a = nvt_id(&c), b = nvt_id(&c); NVT(&c.fn, 61, I, a, vi); NVT(&c.fn, 61, I, b, ii);
    uint32_t v = nvt_id(&c); NVT(&c.fn, 80, U2, v, nvt_op1(&c, 124, c.t_vec[NVT_U][1], a), nvt_op1(&c, 124, c.t_vec[NVT_U][1], b));
    NVT(&c.fn, 62, out, v); NVT(&c.fn, 253); NVT(&c.fn, 56);
    return nvt_link(&c, n);
}

static uint32_t *nvmtl_tess_make_tcs(const nvt_tese *t, const nvk_tess_desc *td, const nvk_vertex_input *vin, uint32_t pidloc,
                                     uint32_t *vbmap, uint32_t *nvb, size_t *n, char *why, size_t wl) {
    nvtc c; memset(&c, 0, sizeof c); nvt_types(&c, 1);
    uint32_t F = c.t_vec[NVT_F][1], U = c.t_vec[NVT_U][1], I = c.t_vec[NVT_I][1], U64 = c.t_u64, quad = td->patch_type == 2;
    *nvb = 0;
    struct { const nvt_in *in; const nvt_fmt *f; uint32_t off, slot, stride, step; int sys; } pl[40]; int npl = 0;
    int inst_found = 0;
    for (int i = 0; i < t->nin; i++) {
        const nvt_in *e = &t->in[i];
        if (e->loc == pidloc && e->patch) continue;
        if (e->kind == 99) { snprintf(why, wl, "TESE input Location %u is not a 32-bit scalar/vector", e->loc); goto refuse; }
        if (!e->patch && e->arrlen != td->n) { snprintf(why, wl, "TESE control-point input Location %u has %u elements, the patch has %u", e->loc, e->arrlen, td->n); goto refuse; }
        int a = -1; for (uint32_t k = 0; vin && k < vin->nattr; k++) if (vin->attr[k].location == e->loc) a = (int)k;
        int is_inst = e->patch && ((td->inst_loc >= 0 && (uint32_t)td->inst_loc == e->loc) ||
                                   (td->inst_loc < 0 && a < 0 && !inst_found && e->comps == 1 && e->kind != NVT_F));
        if (is_inst) { if (e->comps != 1 || e->kind == NVT_F) { snprintf(why, wl, "instance_id Location %u is not an integer scalar", e->loc); goto refuse; }
            pl[npl].in = e; pl[npl++].sys = 1; inst_found = 1; continue; }
        if (a < 0) { snprintf(why, wl, "TESE reads Location %u and the vertex descriptor has no attribute %u", e->loc, e->loc); goto refuse; }
        const nvt_fmt *f = nvt_fmt_of(vin->attr[a].mtlfmt);
        if (!f) { snprintf(why, wl, "attribute %u: MTLVertexFormat %u is not carried for tessellation", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        if ((nvt_fmt_class(f) == NVT_F) != (e->kind == NVT_F)) { snprintf(why, wl, "attribute %u: format %u and the shader's type disagree on float vs integer", e->loc, vin->attr[a].mtlfmt); goto refuse; }
        uint32_t b = vin->attr[a].buffer, step = vin->layout[b].step, rate = vin->layout[b].rate;
        if (step == 1) { snprintf(why, wl, "attribute %u: buffer %u steps PER VERTEX, which a post-tessellation function cannot fetch", e->loc, b); goto refuse; }
        if (step == 2 && rate != 1) { snprintf(why, wl, "attribute %u: per-instance step rate %u is not carried for tessellation", e->loc, rate); goto refuse; }
        if (step && vin->layout[b].stride == NVMTL_STRIDE_DYNAMIC) { snprintf(why, wl, "attribute %u: buffer %u has a dynamic stride "
            "(MTLBufferLayoutStrideDynamic), which the tessellation pull does not carry", e->loc, b); goto refuse; }
        if (vin->attr[a].offset & 3 || (step && vin->layout[b].stride & 3)) { snprintf(why, wl, "attribute %u: offset/stride not 4-byte aligned", e->loc); goto refuse; }
        uint32_t s = 0; while (s < *nvb && vbmap[s] != b) s++;
        if (s == *nvb) { if (*nvb == NVMTL_TESS_NVB) { snprintf(why, wl, "more than %d vertex buffers feed one tessellation pipeline", NVMTL_TESS_NVB); goto refuse; } vbmap[(*nvb)++] = b; }
        pl[npl].in = e; pl[npl].f = f; pl[npl].off = vin->attr[a].offset; pl[npl].slot = s; pl[npl].stride = step ? vin->layout[b].stride : 0;
        pl[npl].step = step; pl[npl++].sys = 0;
    }

    NVT(&c.caps, 17, 1); NVT(&c.caps, 17, 3); NVT(&c.caps, 17, 11); NVT(&c.caps, 17, 5347);
    { const uint32_t none[1] = { 0 }; nvt_str(&c.caps, 10, none, 0, "SPV_KHR_physical_storage_buffer", none, 0);
      c.glsl = nvt_id(&c); const uint32_t pre[1] = { c.glsl }; nvt_str(&c.caps, 11, pre, 1, "GLSL.std.450", none, 0); }
    NVT(&c.caps, 14, 5348, 1);
    uint32_t arr8 = nvt_id(&c); NVT(&c.glob, 28, arr8, U64, nvt_ku(&c, NVMTL_TESS_NVB)); NVT(&c.deco, 71, arr8, 6, 8);
    uint32_t pcs = nvt_id(&c); NVT(&c.glob, 30, pcs, U64, U64, U64, U, F, arr8);
    NVT(&c.deco, 71, pcs, 2);
    { const uint32_t offs[6] = { 0, 8, 16, 24, 28, 32 }; for (uint32_t m = 0; m < 6; m++) NVT(&c.deco, 72, pcs, m, 35, offs[m]); }
    uint32_t pc = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 9, pcs), pc, 9);
    uint32_t inids_t = nvt_id(&c); NVT(&c.glob, 28, inids_t, c.t_vec[NVT_U][2], nvt_ku(&c, 32));
    uint32_t inids = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, inids_t), inids, 1); NVT(&c.deco, 71, inids, 30, 0);
    uint32_t invid = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 1, I), invid, 1); NVT(&c.deco, 71, invid, 11, 8);
    uint32_t f4 = nvt_id(&c); NVT(&c.glob, 28, f4, F, nvt_ku(&c, 4)); uint32_t f2 = nvt_id(&c); NVT(&c.glob, 28, f2, F, nvt_ku(&c, 2));
    uint32_t outer = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f4), outer, 3); NVT(&c.deco, 71, outer, 11, 11); NVT(&c.deco, 71, outer, 15);
    uint32_t inner = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, f2), inner, 3); NVT(&c.deco, 71, inner, 11, 12); NVT(&c.deco, 71, inner, 15);
    uint32_t iface[48]; uint32_t nif = 0; iface[nif++] = inids; iface[nif++] = invid; iface[nif++] = outer; iface[nif++] = inner;
    uint32_t outv[40], pidout = 0;
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps];
        if (!e->patch) { uint32_t at = nvt_id(&c); NVT(&c.glob, 28, at, ty, nvt_ku(&c, td->n)); ty = at; }
        outv[i] = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, ty), outv[i], 3); NVT(&c.deco, 71, outv[i], 30, e->loc);
        if (e->patch) NVT(&c.deco, 71, outv[i], 15);
        iface[nif++] = outv[i];
    }
    if (pidloc != ~0u && t->pid_kind == 99) { snprintf(why, wl, "the post-tessellation patch_id is not a 32-bit integer"); goto refuse; }
    if (pidloc != ~0u) { pidout = nvt_id(&c); NVT(&c.glob, 59, nvt_ptr(&c, 3, c.t_vec[t->pid_kind][1]), pidout, 3); NVT(&c.deco, 71, pidout, 30, pidloc); NVT(&c.deco, 71, pidout, 15); iface[nif++] = pidout; }
    uint32_t main_ = nvt_id(&c);
    { const uint32_t pre[2] = { 1, main_ }; nvt_str(&c.ep, 15, pre, 2, "main", iface, nif); }
    NVT(&c.ep, 16, main_, 26, td->n);

    NVT(&c.fn, 54, c.t_void, main_, 0, c.t_fn); c.cur = nvt_id(&c); NVT(&c.fn, 248, c.cur);
    uint32_t pu64 = nvt_ptr(&c, 9, U64), pu32 = nvt_ptr(&c, 9, U), pf32 = nvt_ptr(&c, 9, F);
    #define NVT_PC(ptrty, ty, ...) ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, ptrty, p_, pc, __VA_ARGS__); NVT(&c.fn, 61, ty, v_, p_); v_; })
    uint32_t fac = NVT_PC(pu64, U64, nvt_ku(&c, 0)), cpx = NVT_PC(pu64, U64, nvt_ku(&c, 1)), pix = NVT_PC(pu64, U64, nvt_ku(&c, 2));
    uint32_t istr = NVT_PC(pu32, U, nvt_ku(&c, 3)), scl = NVT_PC(pf32, F, nvt_ku(&c, 4));
    uint32_t ids = ({ uint32_t p_ = nvt_id(&c), v_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 1, c.t_vec[NVT_U][2]), p_, inids, nvt_ku(&c, 0)); NVT(&c.fn, 61, c.t_vec[NVT_U][2], v_, p_); v_; });
    uint32_t pos = nvt_ex(&c, U, ids, 0), iid = nvt_ex(&c, U, ids, 1);
    uint32_t inv = ({ uint32_t v_ = nvt_id(&c); NVT(&c.fn, 61, I, v_, invid); nvt_op1(&c, 124, U, v_); });
    uint32_t z64 = nvt_k64(&c, 0);
    uint32_t pid = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, pix, z64),
                               nvt_add64(&c, pix, nvt_op2(&c, 132, U64, nvt_widen(&c, pos), nvt_k64(&c, 4))), pos);
    uint32_t cpv = nvt_op2(&c, 128, U, nvt_op2(&c, 132, U, pid, nvt_ku(&c, td->n)), inv);
    if (td->cpidx) {
        uint32_t w4 = td->cpidx == 1 ? 2 : 4, byte = nvt_op2(&c, 132, U64, nvt_widen(&c, cpv), nvt_k64(&c, w4));
        uint32_t ea = nvt_add64(&c, cpx, byte), wa = nvt_op2(&c, 199, U64, ea, nvt_k64(&c, ~3ull));
        uint32_t word = nvt_load_if(&c, nvt_op2(&c, 171, c.t_bool, cpx, z64), wa, cpv);
        if (td->cpidx == 1) {
            uint32_t sh = nvt_op2(&c, 132, U, nvt_op2(&c, 199, U, nvt_op1(&c, 113, U, ea), nvt_ku(&c, 2)), nvt_ku(&c, 8));
            uint32_t hv = nvt_id(&c); NVT(&c.fn, 203, U, hv, word, sh, nvt_ku(&c, 16));
            cpv = nvt_sel(&c, U, nvt_op2(&c, 171, c.t_bool, cpx, z64), hv, cpv);
        } else cpv = word;
    }
    for (int i = 0; i < npl; i++) {
        const nvt_in *e = pl[i].in; uint32_t ty = c.t_vec[e->kind][e->comps], val;
        if (pl[i].sys) val = e->kind == NVT_U ? iid : nvt_op1(&c, 124, I, iid);
        else {
            uint32_t idx = pl[i].step == 4 ? cpv : pl[i].step == 3 ? pid : pl[i].step == 2 ? iid : nvt_ku(&c, 0);
            uint32_t vb = NVT_PC(pu64, U64, nvt_ku(&c, 5), nvt_ku(&c, pl[i].slot));
            uint32_t addr = nvt_add64(&c, nvt_add64(&c, vb, nvt_op2(&c, 132, U64, nvt_widen(&c, idx), nvt_k64(&c, pl[i].stride))), nvt_k64(&c, pl[i].off));
            val = nvt_pull(&c, pl[i].f, addr, e->kind, e->comps);
        }
        if (e->patch) NVT(&c.fn, 62, outv[i], val);
        else { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, ty), p_, outv[i], inv); NVT(&c.fn, 62, p_, val); }
    }
    if (pidout) NVT(&c.fn, 62, pidout, t->pid_kind == NVT_U ? pid : nvt_op1(&c, 124, I, pid));
    uint32_t fsz = quad ? 12 : 8, fa = fac;
    if (td->stepfn & 2) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, iid), nvt_widen(&c, istr)));
    if (td->stepfn & 1) fa = nvt_add64(&c, fa, nvt_op2(&c, 132, U64, nvt_widen(&c, pos), nvt_k64(&c, fsz)));
    uint32_t h[3], e[6], ne = quad ? 4 : 3, ni = quad ? 2 : 1;
    for (uint32_t k = 0; k < (quad ? 3u : 2u); k++) h[k] = nvt_ext1(&c, c.t_vec[NVT_F][2], 62, nvt_load32(&c, k ? nvt_add64(&c, fa, nvt_k64(&c, 4 * k)) : fa));
    for (uint32_t k = 0; k < ne + ni; k++) e[k] = nvt_ex(&c, F, h[k / 2], k % 2);
    uint32_t ok = 0;
    for (uint32_t k = 0; k < ne; k++) { uint32_t g = nvt_op2(&c, 186, c.t_bool, e[k], nvt_kf(&c, 0.0f)); ok = k ? nvt_op2(&c, 167, c.t_bool, ok, g) : g; }
    uint32_t kmax = nvt_kf(&c, td->maxf), z = nvt_kf(&c, 0.0f);
    for (uint32_t k = 0; k < ne + ni; k++) {
        uint32_t x = e[k];
        if (td->scale_en) x = nvt_op2(&c, 133, F, x, scl);
        x = nvt_sel(&c, F, nvt_op2(&c, 186, c.t_bool, x, kmax), kmax, x);
        if (td->partition == 0) x = nvt_ext1(&c, F, 29, nvt_ext1(&c, F, 9, nvt_ext1(&c, F, 30, x)));
        if (k < ne) x = nvt_sel(&c, F, ok, x, z);
        uint32_t p_ = nvt_id(&c), dst = k < ne ? outer : inner, di = k < ne ? k : k - ne;
        NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, dst, nvt_ki(&c, (int32_t)di)); NVT(&c.fn, 62, p_, x);
    }
    for (uint32_t k = ne; k < 4; k++) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, outer, nvt_ki(&c, (int32_t)k)); NVT(&c.fn, 62, p_, z); }
    if (!quad) { uint32_t p_ = nvt_id(&c); NVT(&c.fn, 65, nvt_ptr(&c, 3, F), p_, inner, nvt_ki(&c, 1)); NVT(&c.fn, 62, p_, z); }
    NVT(&c.fn, 253); NVT(&c.fn, 56);
    #undef NVT_PC
    uint32_t *out = nvt_link(&c, n);
    if (!out) snprintf(why, wl, "out of memory building the tessellation control stage");
    return out;
refuse:
    free(c.caps.w); free(c.ep.w); free(c.deco.w); free(c.glob.w); free(c.fn.w);
    return NULL;
}
_Static_assert(sizeof(((nvk_pipeline *)0)->tess_vb) / sizeof(uint32_t) == NVMTL_TESS_NVB, "nvk_pipeline.tess_vb holds NVMTL_TESS_NVB slots");
_Static_assert(NVMTL_LOAD_ALL == (1u << (NVMTL_NCOL + 2)) - 1u, "NVMTL_LOAD_ALL must be every load bit: NVMTL_NCOL colour + depth + stencil");
_Static_assert(NVMTL_RPX_MAX == (1u << (NVMTL_NCOL + 2)) - 4u, "NVMTL_RPX_MAX must be every nonzero load key minus the 3 that rpv[] holds");

static void nvmtl_failed_pipeline(nvk_pipeline *pipeline)
{
    if (pipeline->pipe) pvkDestroyPipeline(g_dev, (VkPipeline)pipeline->pipe, NULL);
    if (pipeline->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)pipeline->mod, NULL);
    if (pipeline->layout && !pipeline->layout_shared) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)pipeline->layout, NULL);
    if (pipeline->rp) { nvmtl_fb_cache_drop_rp((VkRenderPass)pipeline->rp); pvkDestroyRenderPass(g_dev, (VkRenderPass)pipeline->rp, NULL); }
    free(pipeline->ag_src);
    memset(pipeline, 0, sizeof *pipeline);
}
_Static_assert(sizeof(VkRenderPass) == sizeof(void *) && _Alignof(VkRenderPass) == _Alignof(void *), "VkRenderPass bridge ABI");
#define NVMTL_PIPELINE_STAGE(call, what) do { VkResult stage_result = (call); if (stage_result != VK_SUCCESS) { nvlog("vk: %s -> %d", what, stage_result); goto pipeline_failed; } } while (0)
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_);
int nvmtl_vk_pipeline_create_vin_ms(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                    const void *vin_, uint32_t samples, void *out_)
{ return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, NULL, NULL, out_); }
int nvmtl_vk_pipeline_create_tess(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend,
                                  const void *vin, uint32_t samples, const nvk_tess_desc *td, void *out)
{
    if (!td) { nvlog("tess pipeline REFUSED: no tessellation description"); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, vkfmt, depthfmt, blend, vin, samples, td, NULL, out);
}
int nvmtl_vk_pipeline_create_rt(const void *vs, size_t vn, const void *fs, size_t fn, const nvk_rt *rt, const void *vin, uint32_t samples,
                                const nvk_tess_desc *td, void *out)
{
    if (!rt || rt->ncol > NVMTL_NCOL) { nvlog("pipeline REFUSED: %u colour attachments (this driver carries %u)", rt ? rt->ncol : 0u, NVMTL_NCOL); return -1; }
    if (nvmtl_vk_init()) return -1;
    uint32_t f0 = 0; while (f0 < rt->ncol && !rt->cfmt[f0]) f0++;
    for (uint32_t i = f0 + 1; !g_indep && i < rt->ncol; i++)
        if (rt->cfmt[i] && memcmp(&rt->blend[i], &rt->blend[f0], sizeof rt->blend[i])) {
            nvlog("pipeline REFUSED: colour attachments %u and %u blend differently and this device has no independentBlend", f0, i); return -1; }
    return nvmtl_vk_pipeline_create_impl(vs, vn, fs, fn, rt->ncol ? rt->cfmt[0] : 0u, rt->dfmt, NULL, vin, samples, td, rt, out);
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_, int uniform_layout);
static int nvmtl_vk_pipeline_create_impl(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_)
{
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_pipeline_create_impl_lifetime_body(vs, vn, fs, fn, vkfmt, depthfmt, blend_, vin_, samples, td, rt, &pending, 0);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out_, 0, sizeof pending); }
    else *(nvk_pipeline *)out_ = pending;
    return result;
}
void nvmtl_vk_pipeline_try_gl_uniform(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vi, uint32_t fi,
                                     const nvk_rt *rt, const void *vin, uint32_t samples, nvk_pipeline *base)
{
    if ((vi >= 32 && fi >= 32) || !base || !base->pipe || base->gl_uniform_alt
        || !nvmtl_uniform_cbuf_on() || !g_glUniformLayout) return;
    base->gl_uniform_tracked = 1;
    if (g_cbuf_stats) atomic_fetch_add_explicit(&g_cbuf_pipeline_attempts, 1, memory_order_relaxed);
    NSData *original[2] = { [NSData dataWithBytes:vs length:vn], [NSData dataWithBytes:fs length:fn] };
    NSData *modules[2] = { original[0], original[1] };
    const uint32_t index[2] = { vi, fi };
    uint32_t extents[2] = { 0, 0 }, slots[2] = { 0, 0 };
    for (unsigned stage = 0; stage < 2; stage++) {
        if (index[stage] >= 32) continue;
        NSData *prepared = nvmtl_preserve_readonly_metadata(original[stage]);
        uint8_t *bytes = NULL; size_t size = 0; char error[256] = {0};
        if (!xlate_promote_uniform(prepared.bytes, prepared.length, index[stage], g_cbuf_limit,
                                  &bytes, &size, &extents[stage], error, sizeof error)) {
            modules[stage] = [NSData dataWithBytes:bytes length:size]; xlate_free(bytes, size);
            slots[stage] = index[stage] + 1;
        } else {
            nvlog("uniform-cbuf: %s slot %u stays physical: %s", stage ? "fragment" : "vertex", index[stage], error);
            if (g_cbuf_stats) syslog(LOG_NOTICE, "NullMoth: uniform-cbuf declined: %s slot %u: %s",
                                    stage ? "fragment" : "vertex", index[stage], error);
        }
    }
    if (!slots[0] && !slots[1]) return;
    nvk_pipeline *candidate = calloc(1, sizeof *candidate);
    if (!candidate) return;
    if (nvmtl_vk_pipeline_create_impl_lifetime_body(modules[0].bytes, modules[0].length,
            modules[1].bytes, modules[1].length, rt->ncol ? rt->cfmt[0] : 0, rt->dfmt,
            NULL, vin, samples, NULL, rt, candidate, 1)) {
        nvmtl_failed_pipeline(candidate); free(candidate);
        if (g_cbuf_stats) syslog(LOG_NOTICE, "NullMoth: uniform-cbuf: optimized pipeline compilation refused; original kept");
        nvlog("uniform-cbuf: optimized GL pipeline refused; original kept"); return;
    }
    memcpy(candidate->gl_uniform_slot, slots, sizeof slots);
    memcpy(candidate->gl_uniform_range, extents, sizeof extents);
    base->gl_uniform_alt = candidate;
    if (g_cbuf_stats) atomic_fetch_add_explicit(&g_cbuf_pipeline_promoted, 1, memory_order_relaxed);
    static _Atomic unsigned reported;
    if (atomic_fetch_add_explicit(&reported, 1, memory_order_relaxed) < 4 || g_cbuf_stats)
        syslog(LOG_NOTICE, "NullMoth: uniform-cbuf: GL pipeline ready (vertex slot %u, %u B; fragment slot %u, %u B); original retained",
               vi, extents[0], fi, extents[1]);
}
static int nvmtl_vk_pipeline_create_impl_lifetime_body(const void *vs, size_t vn, const void *fs, size_t fn, uint32_t vkfmt, uint32_t depthfmt, const void *blend_,
                                         const void *vin_, uint32_t samples, const nvk_tess_desc *td, const nvk_rt *rt, void *out_, int uniform_layout)
{
    if (nvmtl_heap_binding_refused(vs, vn, "vertex") || nvmtl_heap_binding_refused(fs, fn, "fragment")) return -1;
    const nvk_blend_state *blend = (const nvk_blend_state *)blend_; const nvk_vertex_input *vin = (const nvk_vertex_input *)vin_; nvk_pipeline *out = (nvk_pipeline *)out_;
    nvk_rt lrt;
    if (!rt) {
        memset(&lrt, 0, sizeof lrt); lrt.ncol = vkfmt ? 1u : 0u; lrt.cfmt[0] = vkfmt; lrt.dfmt = depthfmt;
        lrt.blend[0] = blend ? *blend : (nvk_blend_state){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                           VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0xf };
        rt = &lrt;
    }
    if (samples != 1 && samples != 2 && samples != 4 && samples != 8) { nvlog("pipeline: rasterSampleCount %u is not carried (1, 2, 4, 8)", samples); return -1; }
    NSData *a8data = nil;
    if (rt->a8_mask && nvmtl_fbfetch_on()) {
        uint32_t *patched = NULL; size_t patched_bytes = 0;
        int remapped = nvmtl_spirv_a8_fetch(fs, fn, rt->a8_mask, &patched, &patched_bytes);
        if (remapped < 0) { nvlog("pipeline: A8 framebuffer-fetch remap refused"); return -1; }
        if (remapped) {
            a8data = [NSData dataWithBytesNoCopy:patched length:patched_bytes freeWhenDone:YES];
            fs = a8data.bytes; fn = a8data.length;
        }
    }
    NSData *vdata = nvmtl_address_shader(vs, vn), *fdata = nvmtl_address_shader(fs, fn);
    if (!vdata || !fdata) return -1;
    vs = vdata.bytes; vn = vdata.length; fs = fdata.bytes; fn = fdata.length;
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    out->gl_uniform_layout = (uint32_t)uniform_layout;
    NSData *tvsd = nil, *ttcd = nil;
    if (td) {
        if (!g_tess) { nvlog("tess pipeline REFUSED: this device reports no tessellationShader"); return -1; }
        nvt_tese t0;
        if (nvt_scan_tese((const uint32_t *)vs, vn / 4, &t0) || t0.model != 2) { nvlog("tess pipeline REFUSED: the vertex module is not a TessellationEvaluation module after address lowering"); return -1; }
        uint32_t spacing = td->partition == 2 ? 3 : td->partition == 3 ? 2 : 1;
        const char *flip = getenv("NVMTL_TESS_ORDER_FLIP"); int fl = flip && *flip == '1';
        uint32_t order = ((td->winding == 0) != fl) ? 5 : 4;
        size_t ten = 0, tcn = 0, gvn = 0; uint32_t pidloc = ~0u, nvb = 0; const char *why = NULL; char why2[256] = "";
        uint32_t *te = nvmtl_tess_patch_tese((const uint32_t *)vs, vn / 4, spacing, order, &ten, &pidloc, &why);
        if (!te) { nvlog("tess pipeline REFUSED: %s", why ? why : "?"); return -1; }
        uint32_t *tc = nvmtl_tess_make_tcs(&t0, td, vin, pidloc, out->tess_vb, &nvb, &tcn, why2, sizeof why2);
        uint32_t *gv = tc ? nvmtl_tess_make_vs(&gvn) : NULL;
        if (!tc || !gv) { nvlog("tess pipeline REFUSED: %s", tc ? "out of memory building the tessellation vertex stage" : why2); free(te); free(tc); return -1; }
        vdata = [NSData dataWithBytesNoCopy:te length:ten * 4 freeWhenDone:YES];
        ttcd = [NSData dataWithBytesNoCopy:tc length:tcn * 4 freeWhenDone:YES];
        tvsd = [NSData dataWithBytesNoCopy:gv length:gvn * 4 freeWhenDone:YES];
        vs = vdata.bytes; vn = vdata.length;
        out->tess = 1; out->tess_n = td->n; out->tess_cpidx = td->cpidx; out->tess_nvb = nvb;
        nvlog("tess pipeline: %s patch, %u control points, partition %u, winding %u%s, factor step %u, scale %u, cp index %u, max %.0f, "
              "%u vertex buffer(s) pulled, patch_id at Location %d, instance_id Location %d",
              td->patch_type == 2 ? "quad" : "triangle", td->n, td->partition, td->winding, fl ? " (vertex order STRAIGHT by NVMTL_TESS_ORDER_FLIP - the negative control)" : "",
              td->stepfn, td->scale_en, td->cpidx, (double)td->maxf, nvb, (int)pidloc, (int)td->inst_loc);
    }
    VkVertexInputBindingDescription vib[NVMTL_NVIN]; VkVertexInputAttributeDescription via[NVMTL_NVIN]; uint32_t nvib = 0, nvia = 0;
    VkVertexInputBindingDivisorDescriptionKHR vdiv[NVMTL_NVIN]; uint32_t ndiv = 0;
    out->vin_dyn = 0;
    if (!td && nvmtl_vertex_input_build(vin, vs, vn, vib, &nvib, via, &nvia, vdiv, &ndiv, &out->vin_mask, &out->vin_dyn, out->vin_stride)) return -1;
    if (out->vin_dyn && !pvkCmdBindVertexBuffers2) { nvlog("apps-dyn pipeline: layout(s) %#x are MTLBufferLayoutStrideDynamic and "
        "vkCmdBindVertexBuffers2 is not loaded — REFUSED", out->vin_dyn); return -1; }
    int hasDepth = rt->dfmt != 0;
    out->has_depth = hasDepth; out->dfmt = rt->dfmt; out->cfmt = rt->ncol ? rt->cfmt[0] : 0u; out->samples = samples;
    out->ncol = rt->ncol; memcpy(out->cfmts, rt->cfmt, sizeof out->cfmts);
    out->has_stencil = rt->dfmt >= VK_FORMAT_S8_UINT && rt->dfmt <= VK_FORMAT_D32_SFLOAT_S8_UINT;
    out->view_mask = g_mv_views ? rt->view_mask : 0u;
    for (uint32_t i = 0; samples > 1 && i < rt->ncol; i++) if (rt->cfmt[i]) out->rmask |= 1u << i;
    out->stex_hi[0] = nvmtl_spirv_stex_hi(vs, vn); out->stex_hi[1] = nvmtl_spirv_stex_hi(fs, fn);
    if (!nvmtl_spirv_texel_mask(vs, vn, out->tbm[0]) || !nvmtl_spirv_texel_mask(fs, fn, out->tbm[1])) return -1;
    out->tbany = 0; for (int k = 0; k < 4; k++) out->tbany |= (out->tbm[0][k] | out->tbm[1][k]) != 0;
    (void)vkfmt;
    VkRenderPass pass = VK_NULL_HANDLE;
    VKCK(nvmtl_make_render_pass(out, 0, &pass), "vkCreateRenderPass");
    out->rp = pass;

    if (!nvmtl_spirv_ok(vs, vn, "vertex module") || !nvmtl_spirv_ok(fs, fn, "fragment module")) return -1;
    if (!td) out->gmask_ok = (uint32_t)(nvmtl_spirv_bmask(vs, vn, out->gmask[0]) && nvmtl_spirv_bmask(fs, fn, out->gmask[1]));
    if (!td) out->gmask2_ok = (uint32_t)(nvmtl_spirv_bmask_x(vs, vn, out->gmask2[0], 1) && nvmtl_spirv_bmask_x(fs, fn, out->gmask2[1], 1));
    VkShaderModuleCreateInfo vsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, vn, (const uint32_t *)vs };
    uint32_t *fcopy = (uint32_t *)malloc(fn);
    if (!fcopy) { nvlog("vk: out of memory copying the fragment module"); return -1; }
    memcpy(fcopy, fs, fn);
    if (ensure_descriptors()) { free(fcopy); return -1; }
    if (!g_heapSet && (nvmtl_spirv_uses_set(vs, vn / 4, 2) || nvmtl_spirv_uses_set(fs, fn / 4, 2))) {
        free(fcopy); nvlog("vk: render pipeline REFUSED - a shader indexes the bindless heap (set 2) and this device has none"); return -1; }
    nvmtl_spirv_retarget_set(fcopy, fn / 4, 1);
    size_t fbytes = fn; uint32_t fetch_copy_mask = 0;
    if (!nvmtl_fbfetch_on() && nvmtl_fetch_copy_on()) {   /* a colour-reading fragment shader: its reads become texel fetches of copies */
        const uint32_t m = nvmtl_spirv_fetch_mask(fs, fn);
        size_t nw2 = 0; uint32_t *rw = m ? nvmtl_spirv_fetch_to_texture(fcopy, fn / 4, &nw2) : NULL;
        if (rw) { free(fcopy); fcopy = rw; fbytes = nw2 * 4; fetch_copy_mask = m;
                  static int said; if (said++ < 8) nvlog("vk: fragment shader reads colour 0x%x through copies", m); }
        else if (m) { static int said; if (said++ < 8) nvlog("vk: could not rewrite a colour-reading fragment shader - it keeps the dummy image"); }
    }
    VkShaderModuleCreateInfo fsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fbytes, fcopy };
    VkShaderModule vmod = VK_NULL_HANDLE, fmod = VK_NULL_HANDLE, tvm = VK_NULL_HANDLE, tcm = VK_NULL_HANDLE;
    NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &vsm, NULL, &vmod), "vkCreateShaderModule(vertex)");
    NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &fsm, NULL, &fmod), "vkCreateShaderModule(fragment)");
    VkPipelineShaderStageCreateInfo stages[4] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, td ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : VK_SHADER_STAGE_VERTEX_BIT, vmod, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fmod, "main", NULL } };
    uint32_t nstages = 2;
    if (td) {
        VkShaderModuleCreateInfo tvi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, tvsd.length, (const uint32_t *)tvsd.bytes };
        VkShaderModuleCreateInfo tci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, ttcd.length, (const uint32_t *)ttcd.bytes };
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tvi, NULL, &tvm), "vkCreateShaderModule(tessellation vertex)");
        NVMTL_PIPELINE_STAGE(pvkCreateShaderModule(g_dev, &tci, NULL, &tcm), "vkCreateShaderModule(tessellation control)");
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, tvm, "main", NULL };
        stages[nstages++] = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, tcm, "main", NULL };
    }

    if (ensure_descriptors()) goto pipeline_failed;
    VkDescriptorSetLayout resourceLayout = uniform_layout ? g_glUniformLayout : g_setLayout;
    VkDescriptorSetLayout sl2[4] = { resourceLayout, resourceLayout, g_heapLayout, VK_NULL_HANDLE };
    uint32_t nsl = g_heapSet ? 3 : 2;
    out->fetch_mask = nvmtl_fbfetch_on() ? nvmtl_spirv_fetch_mask(fs, fn) : 0;
    out->fetch_zero = nvmtl_fbfetch_on() ? 0 : nvmtl_spirv_fetch_mask(fs, fn);
    out->fetch_copy = fetch_copy_mask;   /* decided before the module was made: the rewrite changes the module */
    if (out->fetch_copy) out->fetch_zero = 0;
    if (out->fetch_copy) {
        pthread_mutex_lock(&g_desc_lock); const int fl = nvmtl_fcopy_layout_locked(); pthread_mutex_unlock(&g_desc_lock);
        if (fl) { nvlog("vk: fetch copy layout could not be made - pipeline refused"); return -1; }
        if (!g_heapSet) sl2[2] = g_emptyLayout;
        sl2[3] = g_fcopyLayout; nsl = 4;
    } else if (out->fetch_mask || out->fetch_zero) {
        pthread_mutex_lock(&g_desc_lock); const int fl = nvmtl_fetch_layouts_locked(); pthread_mutex_unlock(&g_desc_lock);
        if (fl) { nvlog("vk: framebuffer fetch layouts could not be made - pipeline refused"); return -1; }
        if (!g_heapSet) sl2[2] = g_emptyLayout;
        sl2[3] = g_fetchLayout; nsl = 4;
    }
    VkPushConstantRange pc[2]; uint32_t npc = 0;
    if (td) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, NVMTL_TESS_PC_BYTES };
    out->stencil_emu = nvmtl_spirv_stencil_emu(fs, fn);
    // NVMTL_SKIP_FS=<hex>[,<hex>...]: draws with a fragment shader of that FNV-1a hash (the trace's "fs %08x") are skipped,
    // to find which shader hangs the GPU. A diagnostic only; unset, nothing is skipped.
    { const char *sk = getenv("NVMTL_SKIP_FS"); out->skip_draws = 0;
      if (sk && *sk) { uint32_t hh = 2166136261u; const uint8_t *bb = (const uint8_t *)fs; for (size_t i = 0; i < fn; i++) { hh ^= bb[i]; hh *= 16777619u; }
          char want[16]; snprintf(want, sizeof want, "%08x", hh); if (strstr(sk, want)) { out->skip_draws = 1; nvlog("NVMTL_SKIP_FS: fragment shader %s - its draws are skipped", want); } } }
    if (g_sample_locations) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_SAMPLE_POSITION_OFFSET,
        out->stencil_emu ? NVMTL_STENCIL_EMU_OFFSET + 4u - NVMTL_SAMPLE_POSITION_OFFSET : NVMTL_SAMPLE_POSITION_BYTES };
    else if (out->stencil_emu) pc[npc++] = (VkPushConstantRange){ VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4u };
    NVMTL_PIPELINE_STAGE(nvmtl_pipeline_layout_get(nsl, sl2, npc, npc ? pc : NULL, &out->layout, &out->layout_shared), "vkCreatePipelineLayout");

    VkPipelineVertexInputDivisorStateCreateInfoKHR vdi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR, NULL, ndiv, vdiv };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, ndiv ? &vdi : NULL, 0, nvib, vib, nvia, via };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
        td ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
    VkPipelineTessellationStateCreateInfo tss = { VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, NULL, 0, 1 };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL };
    // At most 25 states with stencil, depth bounds, dynamic vertex stride, line width, sample locations and dynamic-state3.
    VkDynamicState dyn[26] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_FRONT_FACE,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
    uint32_t ndyn = hasDepth ? (out->has_stencil ? 16u : 12u) : 9u;
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE; // core Vulkan 1.3, like primitive-restart enable
    // Metal's depth bounds test (macOS 26) is set on the encoder, not the pipeline, and compares the depth already STORED
    // in the attachment, which is Vulkan's depth bounds test exactly (measured on Apple silicon: stored 0.25 with a
    // fragment at 0.9 and bounds [0.5, 1] is discarded). Both the switch and the range are dynamic.
    out->db_dyn = hasDepth && g_depth_bounds;
    if (out->db_dyn) { dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE; dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS; }
    if (g_dyn3) {
        dyn[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (g_provoking) dyn[ndyn++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;
        if (g_clip) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;
    }
    if (out->vin_dyn) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
    if (g_wide) dyn[ndyn++] = VK_DYNAMIC_STATE_LINE_WIDTH;
    if (g_sample_locations && samples > 1) dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;
    VkPipelineDynamicStateCreateInfo dsci = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, ndyn, dyn };
    // Metal has no depth-bias enable switch. Enable it dynamically for nonzero bias, keeping the ordinary zero-bias
    // path disabled rather than making every pipeline use depth bias, and reset it for every new Metal encoder.
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, rt->discard ? VK_TRUE : VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f };
    if (rt->a2one && !g_a2one) { nvlog("pipeline REFUSED: alphaToOneEnabled and this device has no alphaToOne feature"); goto pipeline_failed; }
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
        (VkSampleCountFlagBits)(samples > 1 ? samples : 1), VK_FALSE, 0, NULL,
        rt->a2c ? VK_TRUE : VK_FALSE, rt->a2one ? VK_TRUE : VK_FALSE };
    nvmtl_sample_pattern default_sample;
    VkSampleLocationEXT default_vk[8];
    VkPipelineSampleLocationsStateCreateInfoEXT sample_state = { VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT };
    if (g_sample_locations && samples > 1) {
        if (nvmtl_sample_default(samples > 1 ? samples : 1, &default_sample)) goto pipeline_failed;
        sample_state.sampleLocationsEnable = VK_TRUE;
        sample_state.sampleLocationsInfo = nvmtl_sample_info(&default_sample, default_vk);
        ms.pNext = &sample_state;
    }
    VkPipelineColorBlendAttachmentState cba[NVMTL_NCOL];
    for (uint32_t i = 0; i < rt->ncol; i++) {
        const nvk_blend_state *b = &rt->blend[i];
        cba[i] = rt->cfmt[i]
            ? (VkPipelineColorBlendAttachmentState){ b->enabled, b->src_rgb, b->dst_rgb, b->op_rgb, b->src_alpha, b->dst_alpha, b->op_alpha, b->write_mask }
            : (VkPipelineColorBlendAttachmentState){ VK_FALSE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, 0 };
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0,
        VK_FALSE, VK_LOGIC_OP_COPY, rt->ncol, rt->ncol ? cba : NULL, { 0, 0, 0, 0 } };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0,
        VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS, VK_FALSE, VK_FALSE, { 0 }, { 0 }, 0.0f, 1.0f };
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, nstages, stages,
        &vi, &ia, td ? &tss : NULL, &vps, &rs, &ms, hasDepth ? &ds : NULL, &cb, &dsci, out->layout, out->rp, 0, VK_NULL_HANDLE, -1 };
    NVMTL_PIPELINE_STAGE(nvmtl_opaque_CreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gp, NULL, &out->pipe), "vkCreateGraphicsPipelines");
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    pvkDestroyShaderModule(g_dev, fmod, NULL);
    pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return 0;
pipeline_failed:
    if (tcm) pvkDestroyShaderModule(g_dev, tcm, NULL);
    if (tvm) pvkDestroyShaderModule(g_dev, tvm, NULL);
    if (fmod) pvkDestroyShaderModule(g_dev, fmod, NULL);
    if (vmod) pvkDestroyShaderModule(g_dev, vmod, NULL);
    free(fcopy);
    return -1;
}

int nvmtl_vk_pipeline_create_fmt(const void *vs, size_t vn, const void *fs, size_t fn, int bgra, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_depth(vs, vn, fs, fn, bgra, 0, out); }

int nvmtl_vk_pipeline_create(const void *vs, size_t vn, const void *fs, size_t fn, nvk_pipeline *out)
{ return nvmtl_vk_pipeline_create_fmt(vs, vn, fs, fn, 0, out); }

int nvmtl_vk_sampler_create(int linear, int repeat, nvk_sampler *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (nvmtl_vk_init()) return -1;
    VkSamplerAddressMode am = repeat ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = sci.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = am;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    VkSampler handle = VK_NULL_HANDLE;
    VKCK(nvmtl_sampler_acquire(&sci, &handle), "sampler acquire");
    out->s = (void *)handle;
    out->linear = linear; out->repeat = repeat; out->lod_max = VK_LOD_CLAMP_NONE;
    return 0;
}

int nvmtl_vk_sampler_create_desc(const nvmtl_sampler_desc *desc, nvk_sampler *out)
{
    if (!out) return -1;
    nvmtl_sampler_desc d = {0}; if (desc) d = *desc;
    memset(out, 0, sizeof *out);
    if (!desc || nvmtl_vk_init()) return -1;
    const nvmtl_sampler_caps caps = { g_sampler_anisotropy, g_sampler_mirror_clamp, g_lim.maxSamplerAnisotropy };
    VkSamplerCreateInfo sci;
    if (nvmtl_sampler_info(&d, &caps, &sci)) { nvlog("sampler descriptor unsupported or invalid - refused, not substituted"); return -1; }
    VkSampler h = VK_NULL_HANDLE;
    VkResult r = nvmtl_sampler_acquire(&sci, &h);
    if (r != VK_SUCCESS || h == VK_NULL_HANDLE) { nvlog("vkCreateSampler (full state) -> %d", r); return -1; }
    out->s = (void *)h; out->desc = d; out->full_state = 1; out->lod_min = d.lod_min; out->lod_max = d.lod_max;
    out->linear = d.min_filter || d.mag_filter; out->repeat = d.address_s == 2;
    return 0;
}

void nvmtl_vk_sampler_destroy(nvk_sampler *s)
{
    if (!s || !s->s) return;
    VkSampler handle = (VkSampler)s->s;
    s->s = NULL;
    nvmtl_sampler_release(handle);
}

static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
int nvmtl_vk_compute_pipeline_create(const void *cs, size_t n, nvk_pipeline *out) { return nvmtl_vk_compute_pipeline_create_g(cs, n, 0, out); }
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out);
// A module that indexes a heap binding the heap was not created with (NVMTL_NO_HEAP_STORAGE=1 keeps two bindings,
// NVMTL_NO_ARGBUF_SAMPLERS=1 one) reads its descriptor past the end of the set's descriptor memory: a garbage image
// descriptor, and a store through it is a channel fault at whatever address the garbage names (measured: the same
// address in five runs). Such a pipeline is refused here, before it can run, and the log names it.
static int nvmtl_heap_binding_refused(const void *p, size_t n, const char *what)
{
    if (ensure_descriptors() || !g_heapSet || !g_heap_nbind) return 0;
    const int hi = nvmtl_spirv_heap_binding_max(p, n);
    if (hi < (int)g_heap_nbind) return 0;
    nvlog("pipeline REFUSED: the %s module indexes heap binding %d but the heap was created with %u binding(s) "
          "(NVMTL_NO_HEAP_STORAGE / NVMTL_NO_ARGBUF_SAMPLERS) - it would read a garbage descriptor", what, hi, g_heap_nbind);
    return 1;
}
// Inspect the module before address lowering gives its ordinary descriptors
// physical pointers. A module that already addresses memory indirectly or
// writes storage images cannot use descriptor bindings to account for writes.
__attribute__((noinline))
static uint32_t nvmtl_spirv_compute_readonly(const void *code, size_t size)
{
    const uint32_t *w = code;
    const size_t words = size / sizeof *w;
    if (!w || size % sizeof *w || words < 5 || w[0] != 0x07230203u || !w[3] || w[3] > (1u << 20)) return 0;

    // The low bits hold a binding number plus one. Only explicit NonWritable
    // decorations on storage buffer variables in set 0 prove read-only use.
    enum { SLOT = 63, READONLY = 64, SET0 = 128 };
    uint8_t *annotations = calloc(w[3], 1);
    if (!annotations) return 0;
    uint32_t readonly = 0, seen = 0, result = 0;
    bool logical = false;
    for (size_t i = 5; i < words; ) {
        const uint32_t count = w[i] >> 16, op = w[i] & 0xffffu;
        if (!count || count > words - i) break;
        if (op == 14) { // OpMemoryModel
            if (count != 3 || w[i + 1] != 0) break;
            logical = true;
        } else if (op == 25) { // OpTypeImage, with Sampled=1 for sampled-only views
            if (count < 9 || w[i + 7] != 1) break;
        } else if (op == 71) { // OpDecorate
            if (count < 3 || w[i + 1] >= w[3]) break;
            uint8_t *a = &annotations[w[i + 1]];
            if (w[i + 2] == 24 && count == 3) *a |= READONLY;
            else if (w[i + 2] == 33 && count == 4 && w[i + 3] < NVMTL_NBUF)
                *a = (*a & ~SLOT) | (uint8_t)(w[i + 3] + 1);
            else if (w[i + 2] == 34) {
                if (count != 4 || w[i + 3] != 0) break;
                *a |= SET0;
            }
        } else if (op == 74 || op == 75 || op == 332) { // group or ID decorations
            break;
        } else if (op == 59) { // OpVariable
            if (count < 4 || w[i + 2] >= w[3]) break;
            const uint8_t a = annotations[w[i + 2]];
            const unsigned slot = a & SLOT;
            const bool storage = w[i + 3] == 12; // StorageBuffer
            if (storage && !slot) break;
            if (slot) {
                if (!(a & SET0)) break;
                const uint32_t bit = 1u << (slot - 1);
                if (storage && (a & READONLY) && !(seen & bit)) readonly |= bit;
                else readonly &= ~bit;
                seen |= bit;
            }
        } else if (op == 54) { // OpFunction: all global declarations have been seen
            if (logical) result = readonly;
            break;
        }
        i += count;
    }
    free(annotations);
    return result;
}

// Every compute pipeline is created here: a kernel's own module (fresh translation or shader-cache hit), a sampler or
// threadgroup-memory variant re-translated at dispatch, a mesh stage's kernel, and the align guard's SAFE rebuild, which
// starts again from the module kept below. The threadgroup-size variants are built later from the shader module made
// here. So the application profile's kernel edit is applied here, once, and reaches every one of them.
static _Atomic unsigned long long g_app_edits;
static int nvmtl_vk_compute_pipeline_create_g(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    g_app_edit_last = 0;
    size_t en = 0;
    uint32_t *ew = g_app_profile ? nvmtl_app_profile_edit_module(g_app_profile, cs, n, &en) : NULL;
    NSData *edited = ew ? [NSData dataWithBytesNoCopy:ew length:en * 4 freeWhenDone:YES] : nil;
    if (edited) {
        cs = edited.bytes; n = edited.length; g_app_edit_last = 1;
        const unsigned long long k = atomic_fetch_add(&g_app_edits, 1) + 1;
        if (!(k & (k - 1))) nvlog("profile: kernel edit applied to %llu compute pipeline(s) so far", k);
    }
    nvk_pipeline pending = {0};
    int result = nvmtl_vk_compute_pipeline_create_g_lifetime_body(cs, n, flags, &pending);
    if (result) { nvmtl_failed_pipeline(&pending); memset(out, 0, sizeof pending); }
    else *(nvk_pipeline *)out = pending;
    return result;
}
static int nvmtl_vk_compute_pipeline_create_g_lifetime_body(const void *cs, size_t n, uint32_t flags, nvk_pipeline *out)
{
    if (nvmtl_heap_binding_refused(cs, n, "compute")) return -1;
    const void *const ag_src = cs; const size_t ag_srcn = n; uint32_t ag[4];
    NSData *data = nvmtl_address_shader_g(cs, n, flags, ag); if (!data) return -1;
    if (!(flags & 1) && ag[2]) {
        const unsigned long long k = atomic_fetch_add(&g_ag_untraceable, 1) + 1;
        if (!(k & (k - 1))) nvlog("align guard: %llu compute module(s) built SAFE - a promised access could not be traced to a binding", k);
        data = nvmtl_address_shader_g(cs, n, 1, NULL); if (!data) return -1;
        ag[0] = 0;
    }
    if (nvmtl_vk_init()) return -1;
    uint32_t storage_bias[3] = {0};
    if (g_robust_buffer && g_lim.minStorageBufferOffsetAlignment == NVMTL_SSBO_ALIGN &&
        (xlate_rebase_storage || xlate_rebase_storage16)) {
        static BOOL include_image_formats;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            include_image_formats = [[[NSBundle mainBundle] bundleIdentifier] isEqualToString:@"com.adobe.Photoshop"];
        });
        uint8_t *rebased = NULL;
        size_t rebased_size = 0;
        int result = xlate_rebase_storage
            ? xlate_rebase_storage(data.bytes, data.length, &rebased, &rebased_size, storage_bias, include_image_formats)
            : xlate_rebase_storage16(data.bytes, data.length, &rebased, &rebased_size, &storage_bias[1]);
        if (!result) {
            data = [NSData dataWithBytes:rebased length:rebased_size];
            xlate_free(rebased, rebased_size);
        }
    }
    cs = data.bytes; n = data.length;
    if (ensure_descriptors()) return -1;
    if (!g_heapSet && nvmtl_spirv_uses_set(cs, n / 4, 2)) {
        nvlog("vk: compute pipeline REFUSED - the kernel indexes the bindless heap (set 2) and this device has none"); return -1; }
    memset(out, 0, sizeof *out);
    out->compute_readonly_slots = nvmtl_spirv_compute_readonly(ag_src, ag_srcn);
    memcpy(out->storage_bias, storage_bias, sizeof storage_bias);
    if (!(flags & 1) && ag[0]) {
        if (!(out->ag_src = malloc(ag_srcn))) { nvlog("align guard: out of memory keeping a module's source - pipeline REFUSED"); return -1; }
        memcpy(out->ag_src, ag_src, ag_srcn); out->ag_srcn = ag_srcn; out->ag_mask = ag[0]; out->ag_req = ag[1] >= 8 ? ag[1] : 8;
        atomic_fetch_add(&g_ag_guarded, 1);
    }
    if (!nvmtl_spirv_ok(cs, n, "compute module")) return -1;
    out->stex_hi[0] = nvmtl_spirv_stex_hi(cs, n);
    if (!nvmtl_spirv_texel_mask(cs, n, out->tbm[0])) return -1;
    memset(out->tbm[1], 0, sizeof out->tbm[1]);
    out->tbany = (out->tbm[0][0] | out->tbm[0][1] | out->tbm[0][2] | out->tbm[0][3]) != 0;
    out->lin = nvmtl_spirv_has_specid(cs, n / 4, 3);
    out->bmask_ok = (uint32_t)nvmtl_spirv_bmask(cs, n, out->bmask);
    out->bmask2_ok = (uint32_t)nvmtl_spirv_bmask_x(cs, n, out->bmask2, 1);
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, n, (const uint32_t *)cs };
    VkShaderModule mod = VK_NULL_HANDLE;
    VKCK(pvkCreateShaderModule(g_dev, &smi, NULL, &mod), "vkCreateShaderModule(compute)");
    out->mod = mod;
    VkDescriptorSetLayout sl2c[3] = { g_setLayout, g_setLayout, g_heapLayout };
    uint32_t nslc = g_heapSet ? 3u : 2u;
    if (nvmtl_compute_skip_set1_on() && !nvmtl_spirv_uses_set(cs, n / 4, 1)) {
        pthread_mutex_lock(&g_desc_lock);
        const int ok = nvmtl_empty_set_ensure_locked() == 0;
        pthread_mutex_unlock(&g_desc_lock);
        if (ok) {
            out->compute_no_set1 = 1;
            sl2c[1] = g_emptyLayout;
            nslc = g_heapSet ? 3u : 1u;
        }
    }
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES };
    VKCK(nvmtl_pipeline_layout_get(nslc, sl2c, 1, &pcr, &out->layout, &out->layout_shared), "vkCreatePipelineLayout(compute)");
    VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL },
        out->layout, VK_NULL_HANDLE, -1 };
    VKCK(nvmtl_opaque_CreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpi, NULL, &out->pipe, nvmtl_compute_has_storage_bias(out)), "vkCreateComputePipelines");
    out->mod = mod;
    return 0;
}

int nvmtl_vk_tg_reject(const uint32_t l[3], const uint32_t *t, const char *kernel, uint32_t lin)
{
    static _Atomic unsigned zero_n, over_n, lin_n;
    if (!l[0] || !l[1] || !l[2] || (t && (!t[0] || !t[1] || !t[2]))) {
        if (!zero_n++) nvlog("dispatch: zero dimension (%s grid %ux%ux%u tg %ux%ux%u) is a silent no-op, as on Apple - first of its kind in this process",
            kernel ? kernel : "-", t ? t[0] : 0, t ? t[1] : 0, t ? t[2] : 0, l[0], l[1], l[2]);
        return 1;
    }
    if (g_state != 1) return 0;
    const uint32_t *w = g_lim.maxComputeWorkGroupSize;
    if (lin && (l[0] > w[0] || l[1] > w[1] || l[2] > w[2]) && (uint64_t)l[0] * l[1] * l[2] <= g_lim.maxComputeWorkGroupInvocations) {
        if (!lin_n++) nvlog("dispatch: %s threadgroup %ux%ux%u runs LINEARIZED as %ux1x1 (SpecId 3) - over the per-dimension limit %ux%ux%u, inside %u invocations",
            kernel ? kernel : "-", l[0], l[1], l[2], l[0] * l[1] * l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations);
        return 0;
    }
    if (l[0] > w[0] || l[1] > w[1] || l[2] > w[2] || (uint64_t)l[0] * l[1] * l[2] > g_lim.maxComputeWorkGroupInvocations) {
        unsigned n = ++over_n;
        if (n <= 16 || !(n & 1023))
            nvlog("dispatch REFUSED: %s threadgroup %ux%ux%u exceeds the hardware limit %ux%ux%u (%u invocations) - launched, QMD CTA_THREAD_DIMENSION2 (8 bits) wraps and SKEDCHECK16 kills the channel (Xid 13); skipped [%u so far]",
                  kernel ? kernel : "-", l[0], l[1], l[2], w[0], w[1], w[2], g_lim.maxComputeWorkGroupInvocations, n);
        return 1;
    }
    return 0;
}
// Variant creation and retirement for one pipeline share a lock. Spread
// different pipelines across locks so their first dispatches can compile
// concurrently, even when another recording is building a long variant.
static os_unfair_lock *nvmtl_variant_lock(const nvk_pipeline *pipeline)
{
    static os_unfair_lock locks[8];
    const uintptr_t address = (uintptr_t)pipeline;
    return &locks[((address >> 5) ^ (address >> 13)) & 7];
}
static pthread_mutex_t g_ag_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_pipeline *nvmtl_align_guard_pick(nvk_cmdbuf *c, nvk_pipeline *p)
{
    if (!p->ag_mask) return p;
    const nvmtl_bindtable *t = (const nvmtl_bindtable *)c->table;
    const uint64_t m = (uint64_t)p->ag_req - 1;
    int bad = -1; uint64_t at = 0;
    for (uint32_t b = 0; b < 32 && b < NVMTL_NBUF; b++) {
        if (!(p->ag_mask & (1u << b))) continue;
        const nvmtl_slot *s = t ? &t->s[0][b] : NULL;
        if (s && s->kind == NVMTL_SLOT_BUF && ((s->address + s->off) & m)) { bad = (int)b; at = s->address + s->off; break; }
    }
    if (bad < 0) return p;
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *sp = (nvk_pipeline *)p->ag_safe;
    if (!sp && p->ag_src) {
        sp = calloc(1, sizeof *sp);
        if (sp && nvmtl_vk_compute_pipeline_create_g(p->ag_src, p->ag_srcn, 1, sp)) { free(sp); sp = NULL; }
        p->ag_safe = sp;
        nvlog("align guard: buffer %d bound at GPU address %#llx is not %u-aligned - %s", bad, (unsigned long long)at, p->ag_req,
              sp ? "this kernel now runs its SAFE module on such bindings (Apple runs a broken alignment promise exactly)" : "SAFE module FAILED - such dispatches are SKIPPED");
    }
    pthread_mutex_unlock(&g_ag_lock);
    const unsigned long long k = atomic_fetch_add(&g_ag_switched, 1) + 1;
    if (!(k & (k - 1))) nvlog("align guard: %llu dispatch(es) ran a SAFE module (%llu modules guarded)", k, (unsigned long long)atomic_load(&g_ag_guarded));
    return sp;
}
static VkPipeline nvmtl_compute_variant(nvk_pipeline *p, const uint32_t l[3])
{
    if (nvmtl_vk_tg_reject(l, NULL, "(variant)", p->lin)) return VK_NULL_HANDLE;
    if (!p->mod) return (VkPipeline)p->pipe;
    VkPipeline found = VK_NULL_HANDLE;
    os_unfair_lock *variant_lock = nvmtl_variant_lock(p);
    os_unfair_lock_lock(variant_lock);
    for (uint32_t i = 0; i < p->nvar; i++) if (!memcmp(p->var[i].l, l, sizeof p->var[i].l)) { found = (VkPipeline)p->var[i].pipe; break; }
    if (!found) {
        const uint32_t *wl = g_lim.maxComputeWorkGroupSize;
        uint32_t sd[4] = { l[0], l[1], l[2], (p->lin && (l[0] > wl[0] || l[1] > wl[1] || l[2] > wl[2])) ? 1u : 0u };
        VkSpecializationMapEntry me[4] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 }, { 3, 12, 4 } };
        VkSpecializationInfo si = { 4, me, 16, sd };
        VkComputePipelineCreateInfo cpi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, (VkShaderModule)p->mod, "main", &si },
            (VkPipelineLayout)p->layout, VK_NULL_HANDLE, -1 };
        VkResult r = nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &cpi, NULL, &found, nvmtl_compute_has_storage_bias(p));
        if (r != VK_SUCCESS) {
            if (found) pvkDestroyPipeline(g_dev, found, NULL);
            nvlog("vk: compute variant %ux%ux%u -> %d — this dispatch is SKIPPED", l[0], l[1], l[2], r); found = VK_NULL_HANDLE;
        }
        else {
            if (p->nvar == p->capvar && p->capvar < NVMTL_NVAR_MAX) {
                uint32_t cap = p->capvar ? p->capvar * 2 : NVMTL_NVAR;
                struct nvmtl_cvar *g = realloc(p->var, cap * sizeof *g);
                if (g) { p->var = g; p->capvar = cap;
                    if (cap > NVMTL_NVAR) nvlog("vk: cvar1 one kernel now has %u threadgroup-size variants (table grown to %u)", p->nvar, cap); }
            }
            if (p->nvar < p->capvar) { memcpy(p->var[p->nvar].l, l, sizeof p->var[p->nvar].l); p->var[p->nvar].pipe = found; p->nvar++; }
            else {
                static _Atomic unsigned said;
                if (!atomic_fetch_add_explicit(&said, 1, memory_order_relaxed))
                    nvlog("vk: one kernel was dispatched with more than %u threadgroup sizes — variants now leak", p->capvar);
            }
        }
    }
    os_unfair_lock_unlock(variant_lock);
    return found;
}

static VkPipeline nvmtl_compute_variant_cached(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t local[3])
{
    // A recording retains its pipelines, including their module and all successful variants.
    // Check recent threadgroup sizes without taking the process-wide variant compilation mutex.
    // Never cache a failed build, so allocation failures remain retryable.
    for (uint32_t n = 0; n < 8; n++) {
        uint32_t i = (c->compute_variant_next - 1 - n) & 7;
        if (c->compute_variants[i].owner == p &&
            !memcmp(c->compute_variants[i].local, local, sizeof c->compute_variants[i].local))
            return (VkPipeline)c->compute_variants[i].pipe;
    }
    VkPipeline found = nvmtl_compute_variant(p, local);
    if (found) {
        uint32_t i = c->compute_variant_next++ & 7;
        c->compute_variants[i].owner = p; c->compute_variants[i].pipe = (void *)found;
        memcpy(c->compute_variants[i].local, local, sizeof c->compute_variants[i].local);
    }
    return found;
}

static void nvmtl_bind_compute_pipeline(nvk_cmdbuf *c, VkPipeline pipeline)
{
    if (pipeline && c->compute_pipeline == (void *)pipeline) return;
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    c->compute_pipeline = (void *)pipeline;
}

static void nvmtl_bind_compute_sets(nvk_cmdbuf *c, VkPipelineLayout layout, uint32_t count,
                                   const VkDescriptorSet *sets, uint32_t offset_count, const uint32_t *offsets)
{
    int same = c->compute_layout == (void *)layout && c->compute_set_count == count
        && c->compute_offset_count == offset_count;
    for (uint32_t i = 0; same && i < count; i++) same = c->compute_sets[i] == (void *)sets[i];
    for (uint32_t i = 0; same && i < offset_count; i++) same = c->compute_offsets[i] == offsets[i];
    if (same) return;
    pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, count, sets, offset_count, offsets);
    c->compute_layout = (void *)layout; c->compute_set_count = count; c->compute_offset_count = offset_count;
    for (uint32_t i = 0; i < count; i++) c->compute_sets[i] = (void *)sets[i];
    for (uint32_t i = 0; i < offset_count; i++) c->compute_offsets[i] = offsets[i];
}

static void nvmtl_compute_bindings_invalidate(nvk_cmdbuf *c)
{
    c->compute_pipeline = NULL; c->compute_layout = NULL;
}

int nvmtl_vk_cmd_dispatch_sass(nvk_cmdbuf *c,
                               const void *sass, uint32_t sass_len,
                               uint32_t regs, uint32_t smem, uint32_t barriers, uint32_t nparams,
                               const uint32_t threads[3], const uint32_t tg[3])
{
    static int (*hook)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                       const uint64_t *, uint32_t, const uint32_t *, const uint32_t *);
    static int looked;
    uint64_t params[16];
    uint32_t grid[3];

    if (!c || !c->cb || !sass || !sass_len) return -1;
    if (nvmtl_vk_vendor() != 0x10de) return -3;     /* NVIDIA machine code: the caller dispatches the SPIR-V instead */
    if (nparams > 16) { nvlog("sass dispatch: %u parameters is more than 16 — REFUSED", nparams); return -2; }

    if (!looked) {

        const char *path = getenv("NVMTL_NVK_DYLIB");
        void *h = dlopen(path && *path && nvmtl_code_path_allowed(path) ? path : "/Library/GPUBundles/nvmtl/libvulkan_nouveau.dylib",
                         RTLD_NOW | RTLD_LOCAL);
        looked = 1;
        if (!h) nvlog("sass dispatch: cannot open NVK: %s", dlerror());
        else {
            hook = (int (*)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                            const uint64_t *, uint32_t, const uint32_t *, const uint32_t *))
                       dlsym(h, "nvmtl_nvk_dispatch_sass_v1");
            nvlog("sass dispatch: NVK hook %s", hook ? "found" : "MISSING — this NVK predates it");
        }
    }
    if (!hook) return -3;

    for (int d = 0; d < 3; d++) {
        if (!tg[d] || !threads[d]) return -4;
        if (threads[d] % tg[d]) {
            nvlog("sass dispatch: %u threads is not a whole number of %u-wide groups on axis %d — "
                  "REFUSED, the SPIR-V path owns the partial tail", threads[d], tg[d], d);
            return -5;
        }
        grid[d] = threads[d] / tg[d];
    }

    if (!c->table) { nvlog("sass dispatch: no bind table"); return -6; }
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < nparams; i++) {
        nvmtl_slot *s = &t->s[0][i];
        if (s->kind != NVMTL_SLOT_BUF || !s->address) {
            nvlog("sass dispatch: parameter %u wants a buffer at [[buffer(%u)]] and slot kind is %u "
                  "— REFUSED", i, i, s->kind);
            return -7;
        }
        params[i] = s->address + (uint64_t)s->off;
    }

    // The native hook bypasses Vulkan binding calls. Even a failed hook may have changed backend state.
    c->host_copy_untracked = 1;
    nvmtl_compute_bindings_invalidate(c);
    int rc = hook(c->cb, sass, sass_len, regs, smem, barriers, params, nparams, tg, grid);
    if (rc) { nvlog("sass dispatch: NVK refused it, rc=%d", rc); return -8; }
    if (nvmtl_trace_on())
        nvtrace("SASS DISPATCH %u B, regs %u, %u param(s) | tg %ux%ux%u grid %ux%ux%u | p0 0x%llx",
                sass_len, regs, nparams, tg[0], tg[1], tg[2], grid[0], grid[1], grid[2],
                nparams ? (unsigned long long)params[0] : 0ull);
    return 0;
}

#define NVMTL_DT_MAX 256
struct nvmtl_dt_rec { char name[48]; uint32_t t[3], l[3]; };
static __thread const char *t_dt_label;
void nvmtl_vk_dispatch_label(const char *name) { t_dt_label = name; }
static __thread uint32_t t_dt_key; static __thread uint64_t t_dt_air;
void nvmtl_vk_dispatch_key(uint32_t spv_fnv, uint64_t air) { t_dt_key = spv_fnv; t_dt_air = air; }
static void nvmtl_fx_emit_line(void *ctx, const char *line) { (void)ctx; nvlog_every("%s", line); }
static void nvmtl_fx_emit_both(void *ctx, const char *line) { nvlog_every("%s", line); if (ctx) fprintf((FILE *)ctx, "%s\n", line); }
static void nvmtl_fx_dump(const char *why)
{
    pthread_mutex_lock(&g_fx_lock);
    nvlog_every("fault context: %s", why);
    nvmtl_fx_report(&g_fx, g_cmd_submitted, 12, 256, nvmtl_fx_emit_line, NULL);
    pthread_mutex_unlock(&g_fx_lock);
}
// The per-dispatch binding snapshot and the live buffer registry exist only to make a device-loss report
// readable: every consumer of either is inside that report, and nothing reads them to decide what the GPU
// does. They are not free. The snapshot walks all NVMTL_NBUF binding slots and copies the whole root array
// on every dispatch and draw, and the registry takes one global mutex on every buffer create, free and
// relabel - with an app running several encoder threads that serialises allocation across all of them.
// A release build therefore keeps them off and a development build keeps them on, the same split the
// dispatch witness and the indirect grid witness already use. The dispatch witness reads fx.total to name
// the last completed dispatch, so asking for the witness asks for these records too.
// The knob is NVMTL_LOSS_RECORDS and not NVMTL_FAULT_RECORDS, and this function logs only when the records
// are ON, because run_gpu.sh watches the driver log with FAULTS='FAULT|info32|DEVICE_LOST|disabling|TIMEOUT'
// and kills the run on the first match. The earlier spelling printed the knob's name on every process
// start, so the word FAULT appeared in the log of a perfectly healthy run: the rig killed Cyberpunk six
// seconds in, wrote gpu.fault, and the latch then refused every later launch until a reboot. Any string
// this driver logs must avoid those five tokens.
// This gate must never be extended to nvmtl_heap_register: that one is not diagnostic. It feeds
// NVMTLHeapPin, which is what retains a heap's members for the lifetime of submitted work, and without it
// a heap's memory can be freed under work the GPU has not finished - a page fault, not a thinner report.
static int nvmtl_fx_records_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_LOSS_RECORDS");
#if NVMTL_RELEASE
        on = (e && e[0] == '1') || nvmtl_dwit_on();
#else
        on = !(e && e[0] == '0') || nvmtl_dwit_on();
#endif
        if (on) nvlog("vk: device-loss records ON - the per-dispatch binding snapshot and the live buffer registry that resolve an address in the loss report (NVMTL_LOSS_RECORDS)"); }
    return on;
}
static inline void nvmtl_fx_note_dispatch(nvk_cmdbuf *c, const nvk_pipeline *p)
{
    if (!nvmtl_fx_records_on()) return;
    c->fx.tab[0] = c->tab_out[0]; c->fx.tab[1] = c->tab_out[1]; c->fx.dyn[0] = c->dyn_out[0]; c->fx.dyn[1] = c->dyn_out[1];
    c->fx.nroot = 0; c->fx.heap_set = g_heapSet;
    if (c->table) for (unsigned i = 0; i < NVMTL_NBUF && c->fx.nroot < NVMTL_FX_ROOT; i++) {
        const nvmtl_slot *s = &((const nvmtl_bindtable *)c->table)->s[0][i];
        if (s->kind != NVMTL_SLOT_BUF || !s->address) continue;
        c->fx.root[c->fx.nroot++] = (nvmtl_fx_root){ s->address + s->off, s->address + s->off + (s->size ? s->size : 1), i };
    }
    nvmtl_fx_dispatch(&c->fx, t_dt_label, p, t_dt_key, t_dt_air);
    t_fx_cb = c->cb; t_fx_ord = c->fx.total;
}
static void nvmtl_live_add(nvk_buffer *b, uint32_t kind)
{
    if (!nvmtl_fx_records_on()) return;
    if (!b || !b->buf) return;
    const uint64_t a = nvmtl_vk_buffer_address(b);
    pthread_mutex_lock(&g_lv_lock); b->reg = nvmtl_lv_add(&g_lv, a, b->size ? b->size : b->alloc, kind, g_cmd_submitted, b->map); pthread_mutex_unlock(&g_lv_lock);
}
static void nvmtl_live_remove(nvk_buffer *b)
{
    if (!nvmtl_fx_records_on()) return;
    if (!b || !b->reg) return;
    pthread_mutex_lock(&g_lv_lock); nvmtl_lv_remove(&g_lv, b->reg, g_cmd_submitted); pthread_mutex_unlock(&g_lv_lock);
    b->reg = 0;
}
static void nvmtl_live_relabel(nvk_buffer *b, uint32_t kind)
{
    if (!nvmtl_fx_records_on()) return;
    if (!b || !b->reg) return;
    pthread_mutex_lock(&g_lv_lock); nvmtl_lv_relabel(&g_lv, b->reg, kind); pthread_mutex_unlock(&g_lv_lock);
}
// One root address of a dispatch's binding table, resolved: L = live buffer/page, D = died (seq), P = this command
// buffer's own page, - = the dummy, ? = nothing this plugin ever mapped (an image, NVK's own memory, or a bad pointer).
// The device-loss report must never hang or crash the process it is reporting on: every lock it takes is bounded (a
// lock another thread holds for 250 ms is reported and the section proceeds without it - read-only, a torn read
// accepted), every host read of app or GPU-visible memory goes through the kernel (an unmapped or bus-faulting
// mapping comes back as an error, not a signal), and every section is flushed and announced, so a truncated dump
// names the section it died in.
static int nvmtl_loss_mutex_lock(pthread_mutex_t *m, const char *name)
{
    if (nvmtl_fx_lock_bounded(m, 250)) return 1;
    nvlog_every("fault context: %s is held by another thread (250 ms) - this section reads without it", name);
    return 0;
}
static void nvmtl_igw_report(const nvk_cmdbuf *c, FILE *f);
static int nvmtl_loss_read(const void *src, void *dst, size_t n, FILE *f)
{
    if (nvmtl_fx_read_safe(src, dst, n)) return 1;
    char line[160]; snprintf(line, sizeof line, "fault context: host read of %p (%zu bytes) refused by the kernel - unreadable mapping, skipped", src, n);
    nvmtl_fx_emit_both(f, line);
    return 0;
}
static void nvmtl_loss_section(FILE *f, const char *name)
{
    fflush(f);
    nvlog_every("fault context: section written: %s", name);
}
static int nvmtl_fault_resolve(nvk_cmdbuf *c, uint64_t a, char *out, size_t cap)
{
    int lk;
    if (!a) return snprintf(out, cap, "0");
    if (a == nvmtl_vk_buffer_address(&g_dummyBuf)) return snprintf(out, cap, "-");
    for (nvmtl_address_page *pg = c->address_pages; pg; pg = pg->next) {
        const uint64_t lo = nvmtl_vk_buffer_address(&pg->buffer);
        if (a >= lo && a < lo + (uint64_t)NVMTL_TABLES_PER_PAGE * NVMTL_TABLE_BYTES) return snprintf(out, cap, "0x%llx=P", (unsigned long long)a);
    }
    lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const nvmtl_lv_entry *e = nvmtl_lv_find(&g_lv, a); const nvmtl_lv_entry ec = e ? *e : (nvmtl_lv_entry){0}; if (lk) pthread_mutex_unlock(&g_lv_lock);
    if (ec.lo) return snprintf(out, cap, "0x%llx=L(%s %lluK seq %llu)", (unsigned long long)a, nvmtl_lv_kind_name(ec.kind), (unsigned long long)((ec.hi - ec.lo) >> 10), (unsigned long long)ec.seq);
    lk = nvmtl_loss_mutex_lock(&g_fx_lock, "g_fx_lock"); const nvmtl_fx_buf *d = nvmtl_fx_buffer_at(&g_fx, a); const nvmtl_fx_buf dc = d ? *d : (nvmtl_fx_buf){0}; if (lk) pthread_mutex_unlock(&g_fx_lock);
    if (dc.lo) return snprintf(out, cap, "0x%llx=D(died seq %llu, %lluK)", (unsigned long long)a, (unsigned long long)dc.seq, (unsigned long long)((dc.hi - dc.lo) >> 10));
    return snprintf(out, cap, "0x%llx=?", (unsigned long long)a);
}
// At device loss: the fault file (every live range, every recorded death, every page, and the root addresses of this
// command buffer's last dispatches) for tools/fault_resolve.py, and the dispatch roots in the log as well.
// A root's pointee that is host-readable: the u32 at +8 is a texture's gpuResourceID (the slot in its low 17 bits), the
// way a kernel that writes a texture through an argument-buffer struct reads it. Reports the slot once per loss.
// An NVK image view carries a copy of the descriptor words it put in the heap (nvk_image_view_descriptor.desc): the
// texture header holds the image's GPU address in its first two words (low 32 | high bits). The struct layout is
// NVK's own and version-bound, so the words are found by scanning the view object for a pair that forms an address
// inside a memory this process mapped, and printed raw with that address - not decoded further.
static void nvmtl_fault_tic_scan(const void *view, const char *what, FILE *f)
{
    if (!view) return;
    uint32_t w[192]; char line[400];
    if (!nvmtl_fx_read_safe(view, w, sizeof w)) { snprintf(line, sizeof line, "fault context:     %s view %p: object unreadable, no descriptor words", what, view); nvmtl_fx_emit_both(f, line); return; }
    unsigned found = 0;
    for (unsigned i = 0; i + 8 <= 192 && found < 3; i++) {
        const uint64_t addr = ((uint64_t)(w[i + 1] & 0x1FFFFFFu) << 32) | (w[i] & 0xFFFFFE00u);   // TEXHEAD_V2_BL: bits 31:9 in word 0, 56:32 in word 1
        if (addr < 0x10000) continue;
        const int lm = nvmtl_fx_lock_bounded(&g_mm_lock, 50); const nvmtl_mm_entry *m = nvmtl_mm_at(&g_mm, addr); const nvmtl_mm_entry mc = m ? *m : (nvmtl_mm_entry){0}; if (lm) pthread_mutex_unlock(&g_mm_lock);
        if (!mc.mem) continue;
        char lv[40]; nvmtl_mm_liveness(mc.died, lv, sizeof lv);
        snprintf(line, sizeof line, "fault context:     %s view %p descriptor words at +%u: address 0x%llx = %s memory %p (base 0x%llx, size %llu, %s) + %llu; words %08x %08x %08x %08x %08x %08x %08x %08x",
                 what, view, i * 4, (unsigned long long)addr, mc.kind, mc.mem, (unsigned long long)mc.base, (unsigned long long)mc.size, lv, (unsigned long long)(addr - mc.base),
                 w[i], w[i + 1], w[i + 2], w[i + 3], w[i + 4], w[i + 5], w[i + 6], w[i + 7]);
        nvmtl_fx_emit_both(f, line); found++;
    }
    if (!found) { snprintf(line, sizeof line, "fault context:     %s view %p: no descriptor word pair forms an address inside a mapped memory (first words %08x %08x %08x %08x)", what, view, w[0], w[1], w[2], w[3]); nvmtl_fx_emit_both(f, line); }
}
// The installed NVK's texture headers, read through its private layout (nvmtl_nvk_layout.h) and only when the loaded
// ICD is the build those offsets were measured on: the view's own copy and index, the device table's header at that
// index, and the heap set's stored element for the slot - the three must agree, and their address must be the image's.
static int g_nvk_layout_state;   // 0 unknown, 1 the ICD matches the measured build, -1 it does not
static int nvmtl_nvk_layout_ok(void)
{
    if (g_nvk_layout_state) return g_nvk_layout_state > 0;
    Dl_info info; char uuid[48] = "?"; const char *path = "?";
    if (pvkGetInstanceProcAddr && dladdr((const void *)pvkGetInstanceProcAddr, &info) && info.dli_fbase) {
        path = info.dli_fname ? info.dli_fname : "?";
        const struct mach_header_64 *mh = (const struct mach_header_64 *)info.dli_fbase; const uint8_t *lc = (const uint8_t *)(mh + 1);
        for (uint32_t i = 0; i < mh->ncmds; i++) {
            const struct load_command *c = (const struct load_command *)lc;
            if (c->cmd == LC_UUID) { const uint8_t *u = ((const struct uuid_command *)c)->uuid;
                snprintf(uuid, sizeof uuid, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]); break; }
            lc += c->cmdsize;
        }
    }
    const int match = strcmp(uuid, NVMTL_NVK_LAYOUT_UUID) == 0;
    g_nvk_layout_state = match ? 1 : -1;
    nvlog("NVK layout reader: ICD %s uuid %s %s the measured build %s%s", path, uuid, match ? "MATCHES" : "does NOT match", NVMTL_NVK_LAYOUT_UUID, match ? "" : " - texture headers are not read");
    return match;
}
static int nvmtl_nvk_tic_read(uint32_t index, uint32_t w[8], uint64_t *table_gpu)
{
    const uint8_t *table = (const uint8_t *)g_dev + NVK_L_DEV_IMAGES; uint32_t desc_size = 0, alloc = 0, mem_count = 0;
    if (!nvmtl_fx_read_safe(table + NVK_L_TABLE_DESC_SIZE, &desc_size, 4) || !nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC, &alloc, 4) || desc_size != NVK_L_TIC_BYTES || index >= alloc) return 0;
    void *contig = NULL, *mem = NULL, *map = NULL; uint64_t base = 0;
    if (!nvmtl_fx_read_safe(table + NVK_L_ARENA_CONTIG_VA, &contig, 8) || !nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM_COUNT, &mem_count, 4)) return 0;
    if (contig) nvmtl_fx_read_safe((const uint8_t *)contig + NVK_L_NVKMD_VA_ADDR, &base, 8);
    const uint64_t off = (uint64_t)index * desc_size; const uint32_t mi = nvmtl_nvk_arena_mem_index(off);
    if (mi >= mem_count || !nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM + (size_t)mi * NVK_L_ARENA_MEM_STRIDE, &mem, 8) || !mem) return 0;
    if (!nvmtl_fx_read_safe((const uint8_t *)mem + NVK_L_NVKMD_MEM_MAP, &map, 8) || !map) return 0;
    if (!nvmtl_fx_read_safe((const uint8_t *)map + (off - nvmtl_nvk_arena_mem_offset(mi)), w, NVK_L_TIC_BYTES)) return 0;
    *table_gpu = base ? base + off : 0;
    return 1;
}
// A set's binding layout (offset in the set, element stride, element count) and host map, through the layout reader
static int nvmtl_nvk_set_binding(const void *set, uint32_t binding, uint32_t *off, uint32_t *stride, uint32_t *count, void **map)
{
    const uint8_t *sp = (const uint8_t *)set; void *layout = NULL, *m = NULL; uint8_t st = 0;
    if (!sp || !nvmtl_fx_read_safe(sp + NVK_L_SET_LAYOUT, &layout, 8) || !nvmtl_fx_read_safe(sp + NVK_L_SET_MAP, &m, 8) || !layout || !m) return 0;
    const uint8_t *b = (const uint8_t *)layout + NVK_L_LAYOUT_BINDING + (size_t)binding * NVK_L_BINDING_SIZE;
    if (!nvmtl_fx_read_safe(b + NVK_L_BINDING_OFFSET, off, 4) || !nvmtl_fx_read_safe(b + NVK_L_BINDING_STRIDE, &st, 1) || !nvmtl_fx_read_safe(b + NVK_L_BINDING_ARRAY_SIZE, count, 4) || !st) return 0;
    *stride = st; if (map) *map = m;
    return 1;
}
// The set's GPU address: its pool's memory base address + the set's offset in the pool (nvk_descriptor_set_addr)
static int nvmtl_nvk_set_gpu_addr(const void *set, uint64_t *addr)
{
    const uint8_t *sp = (const uint8_t *)set; void *pool = NULL, *mem = NULL, *va = NULL; uint64_t base = 0, off = 0;
    if (!sp || !nvmtl_fx_read_safe(sp + NVK_L_SET_POOL, &pool, 8) || !pool || !nvmtl_fx_read_safe((const uint8_t *)pool + NVK_L_POOL_MEM, &mem, 8) || !mem) return 0;
    if (!nvmtl_fx_read_safe((const uint8_t *)mem + NVK_L_NVKMD_MEM_VA, &va, 8) || !va || !nvmtl_fx_read_safe((const uint8_t *)va + NVK_L_NVKMD_VA_ADDR, &base, 8) || !base) return 0;
    if (!nvmtl_fx_read_safe(sp + NVK_L_SET_MEM_OFFSET, &off, 8)) return 0;
    *addr = base + off;
    return 1;
}
static int nvmtl_nvk_set_element(uint32_t binding, uint32_t slot, uint32_t *out)
{
    uint32_t off = 0, stride = 0, arr = 0; void *map = NULL;
    if (!nvmtl_nvk_set_binding(g_heapSet, binding, &off, &stride, &arr, &map) || slot >= arr) return 0;
    return nvmtl_fx_read_safe((const uint8_t *)map + off + (uint64_t)slot * stride, out, 4);
}
// At view creation: the indices and header addresses the view carries (only on the measured ICD build); at death: the seq.
static void nvmtl_vw_tic_note(const void *view)
{
    if (!view || !nvmtl_nvk_layout_ok()) return;
    uint32_t si = 0, ti = 0, w[8]; uint64_t sa = 0, ta = 0; nvmtl_tic t;
    if (nvmtl_fx_read_safe((const uint8_t *)view + NVK_L_VIEW_SAMPLED_INDEX, &si, 4) && nvmtl_fx_read_safe((const uint8_t *)view + NVK_L_VIEW_SAMPLED_DESC, w, 32)) { nvmtl_tic_decode(w, &t); sa = t.addr; }
    if (nvmtl_fx_read_safe((const uint8_t *)view + NVK_L_VIEW_STORAGE_INDEX, &ti, 4) && nvmtl_fx_read_safe((const uint8_t *)view + NVK_L_VIEW_STORAGE_DESC, w, 32)) { nvmtl_tic_decode(w, &t); ta = t.addr; }
    nvmtl_vw_set_tic(&g_vw, view, si, sa, ti, ta, g_cmd_submitted);   // callers hold g_sl_lock
}
static void nvmtl_vw_note_died(const void *view) { if (!nvmtl_fx_records_on()) return; pthread_mutex_lock(&g_sl_lock); nvmtl_vw_died(&g_vw, view, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock); }
// A GPU-side shadow of NVK's image descriptor table: a 64-wide kernel (plugin/nvmtl_tabcopy_spv.h, from
// tools/tabcopy.spvasm) copies the table's bytes from its GPU address into a host-visible buffer on the game's queue,
// every 64 submits and at every table growth. At device loss the shadow is what the GPU read through its page tables
// and header cache at that time; a header that differs from the host's copy names a mapping or cache the host did
// not write. Diagnostic builds only (NVMTL_TABLE_SHADOW=1/0 overrides); it needs the layout reader's ICD match.
#include "nvmtl_tabcopy_spv.h"
static struct { VkShaderModule mod; VkPipelineLayout layout; VkPipeline pipe; nvk_buffer dst; uint32_t words, alloc_seen, mem_seen; uint64_t base_seen, seq, runs, growths; int state;
                nvk_buffer set_dst; uint32_t set_words, b0_off, b0_stride, b0_count, b2_off, b2_stride, b2_count, b2_words_at; uint64_t set_addr, set_seq; } g_ts;
static __thread int t_ts_inside;
static int nvmtl_tabshadow_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_TABLE_SHADOW");
#if NVMTL_RELEASE
        on = e && e[0] == '1';
#else
        on = !(e && e[0] == '0');
#endif
        if (on) nvlog("vk: GPU-side shadow of NVK's image descriptor table ON - copied by a kernel every 64 submits and at every table growth (NVMTL_TABLE_SHADOW=%s)", e ? e : "unset"); }
    return on;
}
static int nvmtl_tabshadow_init(void)
{
    if (g_ts.state) return g_ts.state > 0;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_tabcopy_spv, nvmtl_tabcopy_spv };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 24 };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr };
    if (pvkCreateShaderModule(g_dev, &smci, NULL, &g_ts.mod) != VK_SUCCESS || pvkCreatePipelineLayout(g_dev, &plci, NULL, &g_ts.layout) != VK_SUCCESS) { g_ts.state = -1; nvlog("vk: table shadow: shader module or layout refused - shadow off"); return 0; }
    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, g_ts.mod, "main", NULL }, g_ts.layout, VK_NULL_HANDLE, 0 };
    if (pvkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &cpci, NULL, &g_ts.pipe) != VK_SUCCESS) { g_ts.state = -1; nvlog("vk: table shadow: compute pipeline refused - shadow off"); return 0; }
    g_ts.state = 1;
    return 1;
}
// One copy of the whole table (alloc entries) into the shadow buffer, waited for. Returns 0 when nothing was copied.
static int nvmtl_tabshadow_run(const char *why)
{
    if (!nvmtl_nvk_layout_ok() || !nvmtl_tabshadow_init() || g_state != 1) return 0;
    const uint8_t *table = (const uint8_t *)g_dev + NVK_L_DEV_IMAGES; uint32_t desc_size = 0, alloc = 0, mem_count = 0; void *contig = NULL; uint64_t base = 0;
    if (!nvmtl_fx_read_safe(table + NVK_L_TABLE_DESC_SIZE, &desc_size, 4) || !nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC, &alloc, 4) || !nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM_COUNT, &mem_count, 4)
        || !nvmtl_fx_read_safe(table + NVK_L_ARENA_CONTIG_VA, &contig, 8) || !contig || !nvmtl_fx_read_safe((const uint8_t *)contig + NVK_L_NVKMD_VA_ADDR, &base, 8) || !base || desc_size != NVK_L_TIC_BYTES || !alloc) return 0;
    if (alloc != g_ts.alloc_seen || mem_count != g_ts.mem_seen || base != g_ts.base_seen) {
        uint64_t newva = 0; if (mem_count) nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM + (size_t)(mem_count - 1) * NVK_L_ARENA_MEM_STRIDE + 8, &newva, 8);
        if (g_ts.alloc_seen) g_ts.growths++;
        nvlog("NVK image table %s: alloc %u (was %u), %u arena memories (was %u), base VA 0x%llx, newest memory VA 0x%llx, seq %llu - bound by nvRmApiMapMemoryDma in nvkmd_nvrm_va_bind_mem (the fork issues no TLB invalidate of its own; RM does it in the kernel)",
              g_ts.alloc_seen ? "GREW" : "seen", alloc, g_ts.alloc_seen, mem_count, g_ts.mem_seen, (unsigned long long)base, (unsigned long long)newva, (unsigned long long)g_cmd_submitted);
        g_ts.alloc_seen = alloc; g_ts.mem_seen = mem_count; g_ts.base_seen = base;
    }
    const uint32_t words = alloc * (NVK_L_TIC_BYTES / 4);
    if (g_ts.dst.buf && g_ts.words < words) { nvmtl_vk_buffer_destroy(&g_ts.dst); memset(&g_ts.dst, 0, sizeof g_ts.dst); g_ts.words = 0; }
    if (!g_ts.dst.buf) { if (nvmtl_vk_buffer_create((size_t)words * 4, 1, &g_ts.dst) || !g_ts.dst.map) { nvlog("vk: table shadow: %u-word host buffer refused", words); return 0; } g_ts.words = words; memset(g_ts.dst.map, 0, (size_t)words * 4); }
    const uint64_t dst = nvmtl_vk_buffer_address(&g_ts.dst); if (!dst) return 0;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(NULL, &c)) return 0;
    struct { uint64_t src, dst; uint32_t n; uint32_t pad; } pc = { base, dst, words, 0 };
    pvkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_ts.pipe);
    pvkCmdPushConstants(c.cb, g_ts.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &pc);
    pvkCmdDispatch(c.cb, (words + 63) / 64, 1, 1);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    // the heap SET too: the binding-0 and binding-2 element arrays, from the set's own GPU address
    int set_copied = 0;
    if (g_heapSet && nvmtl_nvk_set_gpu_addr(g_heapSet, &g_ts.set_addr)
        && nvmtl_nvk_set_binding(g_heapSet, 0, &g_ts.b0_off, &g_ts.b0_stride, &g_ts.b0_count, NULL) && nvmtl_nvk_set_binding(g_heapSet, 2, &g_ts.b2_off, &g_ts.b2_stride, &g_ts.b2_count, NULL)) {
        const uint32_t w0 = g_ts.b0_count * g_ts.b0_stride / 4, w2 = g_ts.b2_count * g_ts.b2_stride / 4, swords = w0 + w2;
        if (g_ts.set_dst.buf && g_ts.set_words < swords) { nvmtl_vk_buffer_destroy(&g_ts.set_dst); memset(&g_ts.set_dst, 0, sizeof g_ts.set_dst); g_ts.set_words = 0; }
        if (!g_ts.set_dst.buf && nvmtl_vk_buffer_create((size_t)swords * 4, 1, &g_ts.set_dst) == 0 && g_ts.set_dst.map) { g_ts.set_words = swords; memset(g_ts.set_dst.map, 0, (size_t)swords * 4); }
        const uint64_t sdst = g_ts.set_dst.buf ? nvmtl_vk_buffer_address(&g_ts.set_dst) : 0;
        if (sdst && w0 && w2) {
            g_ts.b2_words_at = w0;
            struct { uint64_t src, dst; uint32_t n; uint32_t pad; } p0 = { g_ts.set_addr + g_ts.b0_off, sdst, w0, 0 }, p2 = { g_ts.set_addr + g_ts.b2_off, sdst + (uint64_t)w0 * 4, w2, 0 };
            pvkCmdPushConstants(c.cb, g_ts.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &p0); pvkCmdDispatch(c.cb, (w0 + 63) / 64, 1, 1);
            pvkCmdPushConstants(c.cb, g_ts.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 24, &p2); pvkCmdDispatch(c.cb, (w2 + 63) / 64, 1, 1);
            pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            set_copied = 1;
        }
    }
    t_ts_inside = 1; const int r = nvmtl_vk_submit_wait(&c); t_ts_inside = 0;
    if (r) { nvlog("vk: table shadow copy (%s) failed to submit (%d)", why, r); return 0; }
    g_ts.seq = g_cmd_submitted; g_ts.runs++; if (set_copied) g_ts.set_seq = g_cmd_submitted;
    if (g_ts.runs == 1 || (g_ts.runs & 0x3F) == 0) nvlog("vk: table shadow: %llu copies so far (%s), last at seq %llu, %u entries, %llu table growths seen", (unsigned long long)g_ts.runs, why, (unsigned long long)g_ts.seq, alloc, (unsigned long long)g_ts.growths);
    return 1;
}
static void nvmtl_tabshadow_tick(void)
{
    if (!nvmtl_tabshadow_on() || t_ts_inside || g_state != 1) return;
    if ((g_cmd_submitted & 63) == 0) { nvmtl_tabshadow_run("periodic"); return; }
    if ((g_cmd_submitted & 7) == 0 && nvmtl_nvk_layout_ok()) {   // a growth between periodic copies: copy at once
        const uint8_t *table = (const uint8_t *)g_dev + NVK_L_DEV_IMAGES; uint32_t alloc = 0, mem_count = 0;
        if (nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC, &alloc, 4) && nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM_COUNT, &mem_count, 4) && g_ts.alloc_seen && (alloc != g_ts.alloc_seen || mem_count != g_ts.mem_seen)) nvmtl_tabshadow_run("growth");
    }
}
// The GPU's copy of a heap set element (binding 0 or 2), 0 when the set shadow has none
static int nvmtl_setshadow_element(uint32_t binding, uint32_t slot, uint32_t *out)
{
    if (!g_ts.set_dst.map || !g_ts.set_seq || (binding != 0 && binding != 2)) return 0;
    const uint32_t stride = binding == 2 ? g_ts.b2_stride : g_ts.b0_stride, count = binding == 2 ? g_ts.b2_count : g_ts.b0_count, at = binding == 2 ? g_ts.b2_words_at : 0;
    if (slot >= count || stride != 4) return 0;
    *out = ((const uint32_t *)g_ts.set_dst.map)[at + slot];
    return 1;
}
// The shadow's words for an index (0 when the shadow has none)
static int nvmtl_tabshadow_words(uint32_t index, uint32_t w[8])
{
    if (!g_ts.dst.map || (uint64_t)(index + 1) * 8 > g_ts.words) return 0;
    memcpy(w, (const uint32_t *)g_ts.dst.map + (size_t)index * 8, 32);
    return 1;
}
// At loss: the whole table, host copy against the GPU's shadow
static void nvmtl_tabshadow_census(FILE *f)
{
    char line[400];
    if (!nvmtl_tabshadow_on()) return;
    if (!g_ts.runs || !g_ts.dst.map) { snprintf(line, sizeof line, "fault context: table shadow: no copy was ever made (%s)", g_ts.state < 0 ? "pipeline refused" : nvmtl_nvk_layout_ok() ? "never ran" : "ICD build not measured"); nvmtl_fx_emit_both(f, line); return; }
    uint32_t differ = 0, shown = 0, compared = 0; uint32_t w[8], g[8]; uint64_t tg;
    const uint32_t n = g_ts.words / 8;
    for (uint32_t i = 0; i < n; i++) {
        if (!nvmtl_nvk_tic_read(i, w, &tg) || !nvmtl_tabshadow_words(i, g)) continue;
        compared++;
        if (memcmp(w, g, 32) == 0) continue;
        differ++;
        if (shown < 8) { nvmtl_tic th, tgp; nvmtl_tic_decode(w, &th); nvmtl_tic_decode(g, &tgp);
            snprintf(line, sizeof line, "fault context: table shadow DIFFERS at index %u: host address 0x%llx %ux%u %s / GPU-shadow address 0x%llx %ux%u %s; GPU words %08x %08x %08x %08x %08x %08x %08x %08x", i,
                     (unsigned long long)th.addr, th.width, th.height, nvmtl_tic_type_name(th.type), (unsigned long long)tgp.addr, tgp.width, tgp.height, nvmtl_tic_type_name(tgp.type), g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
            nvmtl_fx_emit_both(f, line); shown++; }
    }
    snprintf(line, sizeof line, "fault context: table shadow census: %u of %u entries DIFFER between the host's table and the GPU's copy (shadow taken at seq %llu, %llu submits before the loss; %llu copies, %llu growths)",
             differ, compared, (unsigned long long)g_ts.seq, (unsigned long long)(g_cmd_submitted - g_ts.seq), (unsigned long long)g_ts.runs, (unsigned long long)g_ts.growths);
    nvmtl_fx_emit_both(f, line);
    if (g_ts.set_seq && g_ts.set_dst.map) {   // the heap set's elements, host against the GPU's copy, bindings 0 and 2
        for (uint32_t b = 0; b <= 2; b += 2) {
            uint32_t off = 0, stride = 0, count = 0; void *map = NULL; uint32_t sdiff = 0, sshown = 0;
            if (!nvmtl_nvk_set_binding(g_heapSet, b, &off, &stride, &count, &map) || stride != 4) continue;
            uint32_t lowest = UINT32_MAX, highest = 0, band[64] = {0}, nonzero_band[64] = {0};
            for (uint32_t k = 0; k < count; k++) { uint32_t hv = 0, gv = 0; if (!nvmtl_fx_read_safe((const uint8_t *)map + off + (uint64_t)k * 4, &hv, 4) || !nvmtl_setshadow_element(b, k, &gv)) continue;
                if ((hv || gv) && (k >> 12) < 64) nonzero_band[k >> 12]++;
                if (hv == gv) continue; sdiff++; if (k < lowest) lowest = k; if (k > highest) highest = k; if ((k >> 12) < 64) band[k >> 12]++;
                if (sshown < 8) { snprintf(line, sizeof line, "fault context: heap set binding %u [%u] DIFFERS: host 0x%08x (index %u) vs GPU copy 0x%08x (index %u)", b, k, hv, hv & 0xFFFFFu, gv, gv & 0xFFFFFu); nvmtl_fx_emit_both(f, line); sshown++; } }
            snprintf(line, sizeof line, "fault context: heap set binding %u census: %u of %u elements DIFFER between the host's set and the GPU's copy (copied at seq %llu, set GPU address 0x%llx + %u, stride %u); lowest differing slot %u, highest %u", b, sdiff, count,
                     (unsigned long long)g_ts.set_seq, (unsigned long long)g_ts.set_addr, off, stride, sdiff ? lowest : 0, highest); nvmtl_fx_emit_both(f, line);
            {   int o = snprintf(line, sizeof line, "fault context: heap set binding %u per 4096-slot band (differing/non-zero):", b);
                for (uint32_t i = 0; i < 64 && (uint64_t)i * 4096 < count && o < (int)sizeof line - 24; i++) o += snprintf(line + o, sizeof line - (size_t)o, " %u:%u/%u", i, band[i], nonzero_band[i]);
                nvmtl_fx_emit_both(f, line); }
        }
    } else if (nvmtl_tabshadow_on()) { snprintf(line, sizeof line, "fault context: heap set shadow: no copy was made (set address or layout unreadable)"); nvmtl_fx_emit_both(f, line); }
}
static void nvmtl_fault_tic_line(const char *what, const uint32_t w[8], uint64_t expected, char *line, size_t cap)
{
    nvmtl_tic t; nvmtl_tic_decode(w, &t); char mem[300];
    const int lm = nvmtl_fx_lock_bounded(&g_mm_lock, 50); nvmtl_mm_describe(&g_mm, t.addr, mem, sizeof mem); if (lm) pthread_mutex_unlock(&g_mm_lock);
    snprintf(line, cap, "fault context:     NVK %s: TIC address 0x%llx %s%s (%s); %ux%ux%u %s, max mip %u, gobs/block h=%u d=%u, components 0x%x, header v%u; words %08x %08x %08x %08x %08x %08x %08x %08x",
             what, (unsigned long long)t.addr, expected ? (t.addr == expected ? "== the image's bytes" : "!= the image's bytes at 0x") : "(no expected address)", expected && t.addr != expected ? "" : "",
             mem, t.width, t.height, t.depth, nvmtl_tic_type_name(t.type), t.max_mip, t.gob_h, t.gob_d, t.components, t.version, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    if (expected && t.addr != expected) { size_t l = strlen(line); snprintf(line + l, cap - l, " [expected 0x%llx, off by %lld]", (unsigned long long)expected, (long long)(t.addr - expected)); }
}
// For one heap slot: the binding's view (its own copy + index), the table's header at that index, and the set element.
static void nvmtl_fault_nvk_slot(uint32_t slot, uint32_t binding, const void *view, uint64_t expected, FILE *f)
{
    char line[700]; uint32_t w[8], w2[8], idx = 0, elem = 0; uint64_t tg = 0;
    const size_t desc_off = binding == 2 ? NVK_L_VIEW_STORAGE_DESC : NVK_L_VIEW_SAMPLED_DESC, idx_off = binding == 2 ? NVK_L_VIEW_STORAGE_INDEX : NVK_L_VIEW_SAMPLED_INDEX;
    if (!view) return;
    if (!nvmtl_fx_read_safe((const uint8_t *)view + idx_off, &idx, 4) || !nvmtl_fx_read_safe((const uint8_t *)view + desc_off, w, 32)) { snprintf(line, sizeof line, "fault context:     NVK binding %u view %p: object unreadable", binding, view); nvmtl_fx_emit_both(f, line); return; }
    snprintf(line, sizeof line, "fault context:     NVK binding %u view %p holds descriptor index %u; its own copy of the header:", binding, view, idx); nvmtl_fx_emit_both(f, line);
    nvmtl_fault_tic_line("view copy", w, expected, line, sizeof line); nvmtl_fx_emit_both(f, line);
    if (nvmtl_nvk_tic_read(idx, w2, &tg)) {
        const int same = memcmp(w, w2, 32) == 0;
        snprintf(line, sizeof line, "fault context:     NVK device table[%u] (GPU 0x%llx): %s the view's copy", idx, (unsigned long long)tg, same ? "IDENTICAL to" : "DIFFERS from"); nvmtl_fx_emit_both(f, line);
        if (!same) { nvmtl_fault_tic_line("table", w2, expected, line, sizeof line); nvmtl_fx_emit_both(f, line); }
        uint32_t g[8];
        if (nvmtl_tabshadow_words(idx, g)) {
            const int gsame = memcmp(w2, g, 32) == 0;
            snprintf(line, sizeof line, "fault context:     GPU-side shadow of table[%u] (seq %llu, %llu submits before the loss): %s the host's entry", idx, (unsigned long long)g_ts.seq, (unsigned long long)(g_cmd_submitted - g_ts.seq), gsame ? "SAME as" : "DIFFERS from");
            nvmtl_fx_emit_both(f, line);
            if (!gsame) { nvmtl_fault_tic_line("GPU shadow", g, expected, line, sizeof line); nvmtl_fx_emit_both(f, line); }
        } else if (nvmtl_tabshadow_on()) { snprintf(line, sizeof line, "fault context:     GPU-side shadow: no copy covers index %u", idx); nvmtl_fx_emit_both(f, line); }
    } else { snprintf(line, sizeof line, "fault context:     NVK device table[%u]: unreadable (index past the table, or the arena is not mapped)", idx); nvmtl_fx_emit_both(f, line); }
    if (nvmtl_nvk_set_element(binding, slot, &elem)) {
        const uint32_t k = elem & 0xFFFFFu;
        snprintf(line, sizeof line, "fault context:     NVK heap set binding %u [%u] stores 0x%08x -> image index %u: %s", binding, slot, elem, k,
                 k == idx ? "MATCHES the view" : "STALE INDEX - the set names another header than the view holds"); nvmtl_fx_emit_both(f, line);
        uint32_t ge = 0;
        if (nvmtl_setshadow_element(binding, slot, &ge)) {
            const uint32_t gk = ge & 0xFFFFFu;
            snprintf(line, sizeof line, "fault context:     GPU-side copy of heap set binding %u [%u] (seq %llu, %llu submits before the loss): 0x%08x -> image index %u: %s", binding, slot,
                     (unsigned long long)g_ts.set_seq, (unsigned long long)(g_cmd_submitted - g_ts.set_seq), ge, gk, ge == elem ? "SAME as the host's element" : "DIFFERS from the host's element - the GPU reads another header");
            nvmtl_fx_emit_both(f, line);
            if (ge != elem && gk) { uint32_t wg[8]; uint64_t tgg = 0; if (nvmtl_nvk_tic_read(gk, wg, &tgg)) { nvmtl_fault_tic_line("the GPU set's header", wg, expected, line, sizeof line); nvmtl_fx_emit_both(f, line); } }
        } else if (nvmtl_tabshadow_on()) { snprintf(line, sizeof line, "fault context:     GPU-side copy of the heap set: none covers binding %u [%u]", binding, slot); nvmtl_fx_emit_both(f, line); }
        if (k != idx) { if (nvmtl_nvk_tic_read(k, w2, &tg)) { nvmtl_fault_tic_line("the set's header", w2, expected, line, sizeof line); nvmtl_fx_emit_both(f, line); }
                        else { snprintf(line, sizeof line, "fault context:     NVK device table[%u]: unreadable", k); nvmtl_fx_emit_both(f, line); } }
    } else { snprintf(line, sizeof line, "fault context:     NVK heap set binding %u [%u]: element unreadable", binding, slot); nvmtl_fx_emit_both(f, line); }
}
static void nvmtl_fault_slot_report(uint64_t ptr, FILE *f)
{
    int lk;
    static uint32_t seen[64]; static unsigned nseen;
    lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const nvmtl_lv_entry *e = nvmtl_lv_find(&g_lv, ptr); const nvmtl_lv_entry ec = e ? *e : (nvmtl_lv_entry){0}; if (lk) pthread_mutex_unlock(&g_lv_lock);
    if (!ec.map || ec.hi - ptr < 16) return;
    uint64_t handle = 0;   // the texture's gpuResourceID as the app stored it
    if (!nvmtl_loss_read((const uint8_t *)ec.map + (ptr - ec.lo) + 8, &handle, sizeof handle, f)) return;
    const uint32_t slot = (uint32_t)handle & 0x1FFFFu;
    for (unsigned k = 0; k < nseen; k++) if (seen[k] == slot) return;
    if (nseen < 64) seen[nseen++] = slot;
    char owner[200]; nvmtl_resid_describe_slot(slot, owner, sizeof owner);
    char line[300]; snprintf(line, sizeof line, "fault context: pointee 0x%llx +8 holds handle 0x%016llx: bit 62 (heap) %s, bit 63 (sampler) %s, bit 61 (pipeline) %s, low 32 0x%08x -> heap slot %u%s",
                             (unsigned long long)ptr, (unsigned long long)handle, handle & (1ull << 62) ? "SET" : "clear", handle & (1ull << 63) ? "set" : "clear", handle & (1ull << 61) ? "set" : "clear",
                             (uint32_t)handle, slot, handle & (1ull << 62) ? "" : " (NOT a heap token: a no-slot texture, sampler, pipeline or foreign value aliasing the slot)");
    nvmtl_fx_emit_both(f, line);
    const nvmtl_sl_dummies d = { { g_dummyImg.view, NULL, nvmtl_heap_storage_dummy(), g_dummyTexView, g_dummyTexView } };   // the heap's storage dummy (2D array when it exists)
    lk = nvmtl_loss_mutex_lock(&g_sl_lock, "g_sl_lock");
    { const int lm = nvmtl_loss_mutex_lock(&g_mm_lock, "g_mm_lock"); nvmtl_sl_report(&g_sl, &g_im, &g_vw, slot, &d, owner, &g_mm, nvmtl_fx_emit_both, f); if (lm) pthread_mutex_unlock(&g_mm_lock); }
    const void *v2 = g_sl.s && slot < g_sl.n ? g_sl.s[slot].b[2].view : NULL, *v0 = g_sl.s && slot < g_sl.n ? g_sl.s[slot].b[0].view : NULL;
    uint64_t exp2 = 0, exp0 = 0;
    {   const nvmtl_im_entry *e2 = nvmtl_im_by_view(&g_im, &g_vw, v2), *e0 = nvmtl_im_by_view(&g_im, &g_vw, v0);
        const int lm = nvmtl_fx_lock_bounded(&g_mm_lock, 50);
        if (e2) { const nvmtl_mm_entry *m = nvmtl_mm_by_mem(&g_mm, e2->mem); if (m && m->base) exp2 = m->base + e2->off; }
        if (e0) { const nvmtl_mm_entry *m = nvmtl_mm_by_mem(&g_mm, e0->mem); if (m && m->base) exp0 = m->base + e0->off; }
        if (lm) pthread_mutex_unlock(&g_mm_lock); }
    if (lk) pthread_mutex_unlock(&g_sl_lock);
    if (nvmtl_nvk_layout_ok()) {
        if (v2) nvmtl_fault_nvk_slot(slot, 2, v2, v2 == nvmtl_heap_storage_dummy() ? 0 : exp2, f);
        if (v0 && v0 != v2) nvmtl_fault_nvk_slot(slot, 0, v0, v0 == g_dummyImg.view ? 0 : exp0, f);
        {   // who held those descriptor indices before: the stale-header question
            uint32_t ti = 0, si = 0; const uint8_t *table = (const uint8_t *)g_dev + NVK_L_DEV_IMAGES; uint32_t alloc = 0, max_alloc = 0, next_desc = 0, mem_count = 0;
            if (v2) nvmtl_fx_read_safe((const uint8_t *)v2 + NVK_L_VIEW_STORAGE_INDEX, &ti, 4);
            if (v0) nvmtl_fx_read_safe((const uint8_t *)v0 + NVK_L_VIEW_SAMPLED_INDEX, &si, 4);
            nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC, &alloc, 4); nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC + 4, &max_alloc, 4); nvmtl_fx_read_safe(table + NVK_L_TABLE_ALLOC + 8, &next_desc, 4); nvmtl_fx_read_safe(table + NVK_L_ARENA_MEM_COUNT, &mem_count, 4);
            char line[400]; snprintf(line, sizeof line, "fault context:     NVK image table: alloc %u, max %u, next fresh index %u, %u arena memories; binding 2 index %u is in arena memory #%u, binding 0 index %u in #%u", alloc, max_alloc, next_desc, mem_count,
                                     ti, nvmtl_nvk_arena_mem_index((uint64_t)ti * NVK_L_TIC_BYTES), si, nvmtl_nvk_arena_mem_index((uint64_t)si * NVK_L_TIC_BYTES)); nvmtl_fx_emit_both(f, line);
            {   // what the queue last programmed as the header pool's size (SET_TEX_HEADER_POOL_C = alloc_count - 1), against the index the dispatch used
                uint32_t q_images = 0, q_samplers = 0; const uint8_t *q = (const uint8_t *)g_queue;
                const int qok = q && nvmtl_fx_read_safe(q + NVK_L_QUEUE_IMAGES_ALLOC, &q_images, 4) && nvmtl_fx_read_safe(q + NVK_L_QUEUE_SAMPLERS_ALLOC, &q_samplers, 4);
                if (qok) snprintf(line, sizeof line, "fault context:     queue's programmed header pool: %u entries (limit index %u; samplers %u); table alloc now %u -> binding 2 index %u is %s the programmed limit, binding 0 index %u is %s",
                                  q_images, q_images ? q_images - 1 : 0, q_samplers, alloc, ti, q_images && ti < q_images ? "WITHIN" : "PAST", si, q_images && si < q_images ? "within" : "PAST");
                else snprintf(line, sizeof line, "fault context:     queue state unreadable");
                nvmtl_fx_emit_both(f, line);
                // the set's bounds: its GPU address and byte size, its pool memory's size, and where binding 2's element for this slot lies
                uint64_t sa = 0, pmem_size = 0; uint32_t set_size = 0, off2 = 0, st2 = 0, cnt2 = 0; void *pool = NULL, *pmem = NULL;
                nvmtl_nvk_set_gpu_addr(g_heapSet, &sa); nvmtl_fx_read_safe((const uint8_t *)g_heapSet + NVK_L_SET_SIZE, &set_size, 4);
                if (nvmtl_fx_read_safe((const uint8_t *)g_heapSet + NVK_L_SET_POOL, &pool, 8) && pool && nvmtl_fx_read_safe((const uint8_t *)pool + NVK_L_POOL_MEM, &pmem, 8) && pmem) nvmtl_fx_read_safe((const uint8_t *)pmem + NVK_L_NVKMD_MEM_SIZE, &pmem_size, 8);
                nvmtl_nvk_set_binding(g_heapSet, 2, &off2, &st2, &cnt2, NULL);
                const uint64_t elem_at = off2 + (uint64_t)slot * st2;
                snprintf(line, sizeof line, "fault context:     heap set bounds: GPU 0x%llx, %u bytes (pool memory %llu bytes); binding 2 starts at +%u, stride %u, %u elements; slot %u's element at +%llu = GPU 0x%llx: %s the set",
                         (unsigned long long)sa, set_size, (unsigned long long)pmem_size, off2, st2, cnt2, slot, (unsigned long long)elem_at, (unsigned long long)(sa + elem_at), elem_at + st2 <= set_size ? "INSIDE" : "OUTSIDE");
                nvmtl_fx_emit_both(f, line);
                snprintf(line, sizeof line, "fault context:     TARGET SUMMARY: slot %u -> binding 2 index %u (arena memory #%u), binding 0 index %u (#%u); programmed pool %u, table alloc %u", slot, ti, nvmtl_nvk_arena_mem_index((uint64_t)ti * NVK_L_TIC_BYTES), si, nvmtl_nvk_arena_mem_index((uint64_t)si * NVK_L_TIC_BYTES), q_images, alloc);
                nvmtl_fx_emit_both(f, line);
            }
            const int ls = nvmtl_loss_mutex_lock(&g_sl_lock, "g_sl_lock");
            if (ti) nvmtl_vw_index_history(&g_vw, &g_im, ti, v2, nvmtl_fx_emit_both, f);
            if (si && si != ti) nvmtl_vw_index_history(&g_vw, &g_im, si, v0, nvmtl_fx_emit_both, f);
            if (ls) pthread_mutex_unlock(&g_sl_lock);
        }
    } else {
        if (v2 && v2 != nvmtl_heap_storage_dummy()) nvmtl_fault_tic_scan(v2, "binding 2 (storage)", f);
        if (v0 && v0 != g_dummyImg.view && v0 != v2) nvmtl_fault_tic_scan(v0, "binding 0 (sampled)", f);
    }
}
static void nvmtl_fault_file_write(nvk_cmdbuf *c)
{
    int lk;
    // one writer: a second thread whose fence fails on the same lost device must not truncate this file under the first
    static _Atomic int writers; if (atomic_fetch_add(&writers, 1)) { nvlog_every("fault context: a second device-loss dump on another thread - skipped"); return; }
    char fp[512]; const char *td = getenv("TMPDIR");
    snprintf(fp, sizeof fp, "%s/nvmtl-fault-%d.txt", td && *td ? td : "/private/tmp", (int)getpid());
    FILE *f = fopen(fp, "w");
    if (!f) { nvlog_every("fault context: could not write %s", fp); return; }
    // this command buffer's last dispatches: each binding table's buffer roots, resolved - the faulting one first
    const uint32_t nd = c->fx.n < NVMTL_FX_DISP ? c->fx.n : NVMTL_FX_DISP;
    const uint32_t last_done = nvmtl_dwit_last(c), faulting = last_done + 1;
    {   char line[400]; const nvmtl_fx_disp *fd = NULL;
        for (uint32_t j = 0; j < nd; j++) { const nvmtl_fx_disp *d = &c->fx.d[(c->fx.n - nd + j) % NVMTL_FX_DISP]; if (d->ordinal == faulting) fd = d; }
        if (!nvmtl_dwit_on() || __atomic_load_n(&g_dwit_state, __ATOMIC_ACQUIRE) <= 0)
            snprintf(line, sizeof line, "fault context: no per-dispatch witness in this process (NVMTL_DISPATCH_WITNESS) - the faulting dispatch is not singled out");
        else if (!last_done && c->fx.total)
            snprintf(line, sizeof line, "fault context: last completed dispatch of this command buffer: NONE witnessed (seq %llu, begin %u) - the faulting dispatch is therefore ordinal 1 of %u%s%s", (unsigned long long)c->fx_seq, c->begin_id, c->fx.total,
                     fd ? ": " : "", fd ? fd->name : "");
        else
            snprintf(line, sizeof line, "fault context: last completed dispatch of this command buffer: seq %llu ordinal %u of %u - the faulting dispatch is therefore ordinal %u%s%s%s", (unsigned long long)c->fx_seq, last_done, c->fx.total, faulting,
                     faulting > c->fx.total ? " (PAST THE LAST DISPATCH: the fault is after the dispatches, or in another command buffer in flight)" : "", fd ? ": " : "", fd ? fd->name : "");
        if (fd) { size_t l = strlen(line); snprintf(line + l, sizeof line - l, " spv-fnv %08x air %016llx pipe %p", fd->key, (unsigned long long)fd->air, fd->pipe); }
        nvmtl_fx_emit_both(f, line);
    }
    nvmtl_igw_report(c, f);
    for (uint32_t jj = 0; jj < nd; jj++) {
        // the faulting dispatch's record comes first, then the rest in order
        uint32_t j = jj, jf = nd;
        for (uint32_t q = 0; q < nd; q++) if (c->fx.d[(c->fx.n - nd + q) % NVMTL_FX_DISP].ordinal == faulting) jf = q;
        if (jf < nd) { if (jj == 0) j = jf; else j = jj - 1 < jf ? jj - 1 : jj; }
        const nvmtl_fx_disp *d = &c->fx.d[(c->fx.n - nd + j) % NVMTL_FX_DISP];
        for (int t = 0; t < 2; t++) {
            if (!d->tab[t]) continue;
            nvmtl_address_page *pg = c->address_pages;
            while (pg && (void *)pg->buffer.buf != d->tab[t]) pg = pg->next;
            if (!pg || !pg->buffer.map) continue;
            uint64_t tblb[NVMTL_NBUF]; const uint64_t *tbl = tblb;
            if (!nvmtl_loss_read((const uint8_t *)pg->buffer.map + d->dyn[t], tblb, sizeof tblb, f)) continue;
            const uint64_t gpu = nvmtl_vk_buffer_address(&pg->buffer) + d->dyn[t];
            char line[1600]; int o = snprintf(line, sizeof line, "dispatch %u %s spv-fnv %08x air %016llx table[%d] GPU 0x%llx:", c->fx.total - nd + j + 1, d->name, d->key, (unsigned long long)d->air, t, (unsigned long long)gpu);
            if (t == 0) { char hs[200]; uint64_t sa = 0; nvmtl_nvk_layout_ok() && nvmtl_nvk_set_gpu_addr(d->heap_set, &sa);
                          snprintf(hs, sizeof hs, "fault context: dispatch %u was encoded against heap set %p (GPU 0x%llx); the heap set now is %p: %s", c->fx.total - nd + j + 1, d->heap_set, (unsigned long long)sa, (void *)g_heapSet, d->heap_set == g_heapSet ? "SAME object" : "MISMATCH - another set");
                          nvmtl_fx_emit_both(f, hs); }
            for (unsigned i = 0; i < NVMTL_NBUF && o < (int)sizeof line - 120; i++) {
                if (!tbl[i] || tbl[i] == nvmtl_vk_buffer_address(&g_dummyBuf)) continue;
                char r[160]; nvmtl_fault_resolve(c, tbl[i], r, sizeof r);
                o += snprintf(line + o, sizeof line - (size_t)o, " b%u=%s", i, r);
                fprintf(f, "root dispatch %u b%u 0x%llx %s\n", c->fx.total - nd + j + 1, i, (unsigned long long)tbl[i], r);
                {   // the pointers the kernel reads out of this root (an argument buffer the app wrote), when the host can see it
                    lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const nvmtl_lv_entry *e = nvmtl_lv_find(&g_lv, tbl[i]); const nvmtl_lv_entry ec = e ? *e : (nvmtl_lv_entry){0}; if (lk) pthread_mutex_unlock(&g_lv_lock);
                    if (ec.map && ec.hi - tbl[i] >= 64) {
                        uint64_t qb[8]; const uint64_t *q = qb;
                        if (!nvmtl_loss_read((const uint8_t *)ec.map + (tbl[i] - ec.lo), qb, sizeof qb, f)) continue;
                        for (unsigned k = 0; k < 8; k++) {
                            if (q[k] < 0x10000) continue;   // not an address
                            char r2[160]; nvmtl_fault_resolve(c, q[k], r2, sizeof r2);
                            fprintf(f, "root dispatch %u b%u +%u 0x%llx %s\n", c->fx.total - nd + j + 1, i, k * 8, (unsigned long long)q[k], r2);
                            nvmtl_fault_slot_report(q[k], f);
                            if (strchr(r2, '=')) { o += snprintf(line + o, sizeof line - (size_t)o, " [+%u:%s]", k * 8, r2);
                                                   if (o > 440) { nvlog_every("fault context: %s", line); o = snprintf(line, sizeof line, "dispatch %u (continued):", c->fx.total - nd + j + 1); } }
                        }
                    }
                }
                if (o > 440) { nvlog_every("fault context: %s", line); o = snprintf(line, sizeof line, "dispatch %u (continued):", c->fx.total - nd + j + 1); }   // the log line holds 640
            }
            nvlog_every("fault context: %s", line);
            // who bound or copied into each root before this dispatch (same cb, and the two submits before it)
            for (uint32_t r = 0; r < d->nroot; r++)
                nvmtl_fx_writers(&g_fx, &c->fx, c->cb, c->fx_seq, d->ordinal, d->root[r].idx, d->root[r].lo, d->root[r].hi, nvmtl_fx_emit_both, f);
            // a root with no host view: its first 64 bytes as the newest copy into it left them in the copy's source
            for (unsigned i = 0; i < NVMTL_NBUF; i++) {
                if (!tbl[i] || tbl[i] == nvmtl_vk_buffer_address(&g_dummyBuf)) continue;
                lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const nvmtl_lv_entry *e = nvmtl_lv_find(&g_lv, tbl[i]); const int hasmap = e && e->map; if (lk) pthread_mutex_unlock(&g_lv_lock);
                if (hasmap) continue;
                lk = nvmtl_loss_mutex_lock(&g_fx_lock, "g_fx_lock"); const nvmtl_fx_copy *cp = nvmtl_fx_copy_covering(&g_fx, tbl[i], tbl[i] + 64); const nvmtl_fx_copy cc = cp ? *cp : (nvmtl_fx_copy){0}; if (lk) pthread_mutex_unlock(&g_fx_lock);
                if (!cc.src_map) continue;
                lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const nvmtl_lv_entry *se = nvmtl_lv_find(&g_lv, cc.src_lo); const int srclive = se && se->map; if (lk) pthread_mutex_unlock(&g_lv_lock);
                if (!srclive) { nvlog_every("fault context: root b%u 0x%llx was filled by a copy at seq %llu whose source is gone - bytes unreadable", i, (unsigned long long)tbl[i], (unsigned long long)cc.seq); continue; }
                uint64_t qb[8]; const uint64_t *q = qb;
                if (!nvmtl_loss_read((const uint8_t *)cc.src_map + (tbl[i] - cc.dst_lo), qb, sizeof qb, f)) continue;
                int o2 = snprintf(line, sizeof line, "root b%u 0x%llx bytes via the copy at seq %llu (source 0x%llx):", i, (unsigned long long)tbl[i], (unsigned long long)cc.seq, (unsigned long long)cc.src_lo);
                for (unsigned k = 0; k < 8; k++) { char r2[160]; nvmtl_fault_resolve(c, q[k], r2, sizeof r2); o2 += snprintf(line + o2, sizeof line - (size_t)o2, " +%u:%s", k * 8, q[k] < 0x10000 ? "small" : r2);
                                                   fprintf(f, "root dispatch %u b%u +%u 0x%llx %s (via copy)\n", c->fx.total - nd + j + 1, i, k * 8, (unsigned long long)q[k], r2);
                                                   if (q[k] >= 0x10000) nvmtl_fault_slot_report(q[k], f); }
                nvlog_every("fault context: %s", line);
            }
        }
    }
    nvmtl_loss_section(f, "dispatches, roots, pointees and slots");
    nvmtl_tabshadow_census(f);
    {   char line[200]; snprintf(line, sizeof line, "fault context: the plugin uses one VkQueue (%p, family %u): every command buffer, the dying one included, and NVK's SET_TEX_HEADER_POOL re-emits go through it", (void *)g_queue, g_qfam); nvmtl_fx_emit_both(f, line); }
    nvmtl_loss_section(f, "table shadow");
    {   // every image this process made: memory, bind, shape, requirement, lifetime
        lk = nvmtl_loss_mutex_lock(&g_sl_lock, "g_sl_lock"); const uint32_t nimg = nvmtl_im_dump(&g_im, f); if (lk) pthread_mutex_unlock(&g_sl_lock);
        nvlog_every("fault context: %u images written to the fault file with their memory, bind, shape, requirement and lifetime", nimg);
    }
    nvmtl_loss_section(f, "images");
    {   lk = nvmtl_loss_mutex_lock(&g_sl_lock, "g_sl_lock"); const uint32_t nv = nvmtl_vw_dump(&g_vw, f); if (lk) pthread_mutex_unlock(&g_sl_lock);
        nvlog_every("fault context: %u views written to the fault file with their descriptor indices and header addresses", nv); }
    nvmtl_loss_section(f, "views");
    {   // every device memory with its base address and lifetime: what resolves a fault address to an image's bytes
        lk = nvmtl_loss_mutex_lock(&g_mm_lock, "g_mm_lock");
        const uint32_t nmem = nvmtl_mm_dump(&g_mm, f); const uint64_t unb = g_mm.unbased, mlive = g_mm.live;
        if (lk) pthread_mutex_unlock(&g_mm_lock);
        nvlog_every("fault context: %u device memories written to the fault file (%llu alive, %llu without a base address) - tools/fault_resolve.py maps a fault address to its memory and image", nmem, (unsigned long long)mlive, (unsigned long long)unb);
    }
    nvmtl_loss_section(f, "memories");
    nvmtl_heaps_dump(f, nvmtl_fx_emit_both);   // every live app heap: its struct, VkDeviceMemory, size, use, free ranges and park (NVMTLObjects.m)
    nvmtl_loss_section(f, "heaps");
    lk = nvmtl_loss_mutex_lock(&g_lv_lock, "g_lv_lock"); const uint32_t nlive = nvmtl_lv_dump(&g_lv, f); if (lk) pthread_mutex_unlock(&g_lv_lock);
    nvmtl_loss_section(f, "live ranges");
    lk = nvmtl_loss_mutex_lock(&g_fx_lock, "g_fx_lock");
    {   const uint32_t nb = g_fx.nbuf < NVMTL_FX_BUFS ? g_fx.nbuf : NVMTL_FX_BUFS;
        for (uint32_t k = 0; k < nb; k++) { const nvmtl_fx_buf *b = &g_fx.buf[(g_fx.nbuf - 1 - k) % NVMTL_FX_BUFS];
            fprintf(f, "dead buffer 0x%llx 0x%llx %llu seq %llu%s%s%s\n", (unsigned long long)b->lo, (unsigned long long)b->hi, (unsigned long long)(b->hi - b->lo),
                    (unsigned long long)b->seq, b->where & NVMTL_FX_POOLED ? " pooled" : "", b->where & NVMTL_FX_PLACED ? " placed" : "", b->where & NVMTL_FX_PARKED ? " parked" : ""); } }
    if (lk) pthread_mutex_unlock(&g_fx_lock);
    nvmtl_loss_section(f, "dead buffers");
    const uint64_t pbytes = (uint64_t)NVMTL_TABLES_PER_PAGE * NVMTL_TABLE_BYTES;
    for (nvmtl_address_page *pg = c->address_pages; pg; pg = pg->next) { const uint64_t a = nvmtl_vk_buffer_address(&pg->buffer);
        fprintf(f, "page own 0x%llx 0x%llx %llu seq %llu\n", (unsigned long long)a, (unsigned long long)(a + pbytes), (unsigned long long)pbytes, (unsigned long long)pg->life.last_seq); }
    lk = nvmtl_loss_mutex_lock(&g_pl_lock, "g_pl_lock");
    for (nvmtl_pl_node *e = g_pl.cooling; e; e = e->cool) { nvmtl_address_page *pg = (nvmtl_address_page *)((char *)e - offsetof(nvmtl_address_page, life)); const uint64_t a = nvmtl_vk_buffer_address(&pg->buffer);
        fprintf(f, "page cooling 0x%llx 0x%llx %llu seq %llu\n", (unsigned long long)a, (unsigned long long)(a + pbytes), (unsigned long long)pbytes, (unsigned long long)e->last_seq); }
    if (lk) pthread_mutex_unlock(&g_pl_lock);
    lk = nvmtl_loss_mutex_lock(&g_keep_lock, "g_keep_lock");
    for (unsigned i = 0; i < g_keep_npage; i++) { const uint64_t a = nvmtl_vk_buffer_address(&g_keep_page[i]->buffer);
        fprintf(f, "page cached 0x%llx 0x%llx %llu seq %llu\n", (unsigned long long)a, (unsigned long long)(a + pbytes), (unsigned long long)pbytes, (unsigned long long)g_keep_page[i]->life.last_seq); }
    if (lk) pthread_mutex_unlock(&g_keep_lock);
    nvmtl_loss_section(f, "address pages");
    {   // every heap slot's health, and every image this process made, with its lifetime
        const nvmtl_sl_dummies d = { { g_dummyImg.view, NULL, nvmtl_heap_storage_dummy(), g_dummyTexView, g_dummyTexView } };   // the heap's storage dummy (2D array when it exists)
        lk = nvmtl_loss_mutex_lock(&g_sl_lock, "g_sl_lock");
        nvmtl_sl_census(&g_sl, &g_im, &g_vw, &d, nvmtl_fx_emit_both, f);
        if (lk) pthread_mutex_unlock(&g_sl_lock);
    }
    nvmtl_loss_section(f, "slot census (all 131072 slots)");
    {   // the barriers between this command buffer's last dispatches (the record covers both hazard modes)
        const uint32_t first = c->fx.total > nd ? c->fx.total - nd : 0;
        lk = nvmtl_loss_mutex_lock(&g_fx_lock, "g_fx_lock");
        for (uint32_t k = first; k <= c->fx.total; k++) nvmtl_fx_barriers_after(&g_fx, c->cb, k, nvmtl_fx_emit_both, f);
        if (lk) pthread_mutex_unlock(&g_fx_lock);
    }
    nvmtl_loss_section(f, "barriers");
    fclose(f);
    nvlog_every("fault context: %u live ranges (%llu ever, with their deaths), %u recorded buffer deaths, this command buffer's pages and dispatch roots written to %s - tools/fault_resolve.py <file> <fault address>",
                nlive, (unsigned long long)g_lv.added, g_fx.nbuf, fp);
}
static void nvmtl_fx_note_buffer_gone(nvk_buffer *b, uint32_t where)
{
    if (!nvmtl_fx_records_on()) return;
    const uint64_t a = nvmtl_vk_buffer_address(b);
    pthread_mutex_lock(&g_fx_lock); nvmtl_fx_buffer_gone(&g_fx, g_cmd_submitted, a, b->size ? b->size : b->alloc, where); pthread_mutex_unlock(&g_fx_lock);
}
static void nvmtl_pl_census_log(void)
{
    char line[256];
    pthread_mutex_lock(&g_pl_lock); nvmtl_pl_census(&g_pl, line, sizeof line); pthread_mutex_unlock(&g_pl_lock);
    nvlog_every("%s", line);
}
// Cooling pages whose last referencing submit has now completed go to the reuse cache or are destroyed.
static void nvmtl_page_cool_reap(void)
{
    nvmtl_pl_node *due; unsigned n;
    pthread_mutex_lock(&g_pl_lock); n = nvmtl_pl_reap(&g_pl, __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE), &due); pthread_mutex_unlock(&g_pl_lock);
    while (due) {
        nvmtl_pl_node *e = due; due = e->cool; e->cool = NULL;
        nvmtl_address_page *page = (nvmtl_address_page *)((char *)e - offsetof(nvmtl_address_page, life));
        if (!(e->reuse && nvmtl_keep_page_push(page))) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); }
    }
    if (n) nvmtl_pl_census_log();
}
// At device loss: every cooling page and every cached page by exact GPU range, so a fault address is matched
// against pages themselves and not against the span between the lowest and highest of them.
static void nvmtl_page_addresses_log(void)
{
    char line[400]; int o = 0; unsigned per = 0, n = 0;
    pthread_mutex_lock(&g_pl_lock);
    for (nvmtl_pl_node *e = g_pl.cooling; e; e = e->cool) {
        nvmtl_address_page *page = (nvmtl_address_page *)((char *)e - offsetof(nvmtl_address_page, life));
        const uint64_t a = nvmtl_vk_buffer_address(&page->buffer);
        nvlog_every("fault context: cooling address page GPU 0x%llx .. 0x%llx, last referenced by submit seq %llu", (unsigned long long)a,
                    (unsigned long long)(a + (uint64_t)NVMTL_TABLES_PER_PAGE * NVMTL_TABLE_BYTES), (unsigned long long)e->last_seq);
    }
    pthread_mutex_unlock(&g_pl_lock);
    pthread_mutex_lock(&g_keep_lock);
    for (unsigned i = 0; i < g_keep_npage; i++, n++) {
        const uint64_t a = nvmtl_vk_buffer_address(&g_keep_page[i]->buffer);
        if (!per) o = snprintf(line, sizeof line, "fault context: cached address pages (GPU lo, each %u KB, last seq):", (unsigned)((NVMTL_TABLES_PER_PAGE * NVMTL_TABLE_BYTES) >> 10));
        o += snprintf(line + o, sizeof line - (size_t)o, " 0x%llx/%llu", (unsigned long long)a, (unsigned long long)g_keep_page[i]->life.last_seq);
        if (++per == 8 || o >= (int)sizeof line - 40) { nvlog_every("%s", line); per = 0; }
    }
    pthread_mutex_unlock(&g_keep_lock);
    if (per) nvlog_every("%s", line);
    nvmtl_pl_census_log();
}
static int nvmtl_dt_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("NVMTL_DISPATCH_TIME"); on = e && e[0] == '1'; } return on; }
/* returns the slot whose timestamps bracket this dispatch, or -1 */
static int nvmtl_dt_begin(nvk_cmdbuf *c, const uint32_t t[3], const uint32_t l[3])
{
    if (!nvmtl_dt_on() || !g_timestamp_bits || c->dt_n >= NVMTL_DT_MAX) return -1;
    if (!c->dt_pool) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * NVMTL_DT_MAX, 0 };
        VkQueryPool qp;
        if (!c->dt && !(c->dt = calloc(NVMTL_DT_MAX, sizeof *c->dt))) return -1;
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &qp) != VK_SUCCESS) return -1;
        pvkCmdResetQueryPool(c->cb, qp, 0, 2 * NVMTL_DT_MAX); c->dt_pool = (void *)qp;
    }
    struct nvmtl_dt_rec *r = &c->dt[c->dt_n];
    snprintf(r->name, sizeof r->name, "%s", t_dt_label ? t_dt_label : "-");
    memcpy(r->t, t, sizeof r->t); memcpy(r->l, l, sizeof r->l);
    pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->dt_pool, 2 * c->dt_n);
    return (int)c->dt_n;
}
static void nvmtl_dt_end(nvk_cmdbuf *c, int slot)
{
    if (slot < 0) return;
    pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->dt_pool, 2 * (uint32_t)slot + 1);
    c->dt_n = (unsigned)slot + 1;
}
static void nvmtl_dt_collect(nvk_cmdbuf *c)
{
    if (!c->dt_pool) return;
    const unsigned n = c->dt_n;
    uint64_t *r = n ? calloc(2 * n, sizeof *r) : NULL;
    if (r && pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->dt_pool, 0, 2 * n, sizeof(uint64_t) * 2 * n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        static FILE *f; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t seq;
        pthread_mutex_lock(&mu);
        if (!f) { char fp[512]; const char *td = getenv("TMPDIR"); snprintf(fp, sizeof fp, "%s/nvmtl-disptime-%d.log", td && *td ? td : "/private/tmp", (int)getpid()); f = fopen(fp, "a"); }
        const double us = g_lim.timestampPeriod / 1000.0; const uint64_t mask = g_timestamp_bits >= 64 ? ~0ull : ((1ull << g_timestamp_bits) - 1);
        seq++;
        for (unsigned i = 0; f && i < n; i++) {
            const struct nvmtl_dt_rec *d = &c->dt[i];
            fprintf(f, "cb %llu d %u %s threads %ux%ux%u tg %ux%ux%u gpu_us %.2f gap_us %.2f\n", (unsigned long long)seq, i, d->name,
                    d->t[0], d->t[1], d->t[2], d->l[0], d->l[1], d->l[2], (double)((r[2 * i + 1] - r[2 * i]) & mask) * us,
                    i ? (double)((r[2 * i] - r[2 * i - 1]) & mask) * us : 0.0);
        }
        if (f) fflush(f);
        pthread_mutex_unlock(&mu);
    }
    free(r);
    pvkDestroyQueryPool(g_dev, (VkQueryPool)c->dt_pool, NULL); c->dt_pool = NULL; c->dt_n = 0;
    free(c->dt); c->dt = NULL;
}

int nvmtl_vk_cmd_dispatch_threads(nvk_cmdbuf *c, nvk_pipeline *p, const uint32_t threads[3], const uint32_t tgIn[3])
{
    int dispatched = 0;
    const int dt_slot = nvmtl_dt_begin(c, threads, tgIn);
    uint32_t tg[3], groups[3];
    for (int d = 0; d < 3; d++) { if (!tgIn[d] || !threads[d]) return 0; tg[d] = tgIn[d]; groups[d] = (threads[d] + tg[d] - 1) / tg[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return 0; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p),
                             p->compute_no_set1 ? g_emptySet : nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    const uint32_t scount = p->compute_no_set1 ? (g_heapSet ? 3u : 1u) : (g_heapSet ? 3u : 2u);
    const uint32_t doff = nvmtl_table_ubo() ? (p->compute_no_set1 ? 1u : 2u) : 0u;
    if (!s[0] || (scount >= 2u && !s[1])) { c->nobind = 1; return 0; }
    c->nobind = 0;
    int bound = 0;
    for (uint32_t mask = 0; mask < 8; mask++) {
        uint32_t local[3], gc[3], tbase[3] = { 0, 0, 0 }, gbase[3] = { 0, 0, 0 }; int nonempty = 1;
        for (int d = 0; d < 3; d++) {
            uint32_t full = threads[d] / tg[d], tail = threads[d] % tg[d];
            local[d] = tg[d]; gc[d] = 0;
            if (!(mask & (1u << d))) gc[d] = full;
            else if (!tail) nonempty = 0;
            else { local[d] = tail; gc[d] = 1; tbase[d] = full * tg[d]; gbase[d] = full; }
            if (!gc[d]) nonempty = 0;
        }
        if (!nonempty) continue;
        VkPipeline vp = nvmtl_compute_variant_cached(c, p, local);
        if (!vp) { c->skipped++; continue; }
        nvmtl_bind_compute_pipeline(c, vp);
        if (!bound) { nvmtl_bind_compute_sets(c, (VkPipelineLayout)p->layout, scount, s, doff, c->dyn_out); bound = 1; }
        // Metal allows any group count per axis; Vulkan caps it (NVK: 0x7fffffff x 65535 x 65535, the width of the QMD
        // grid fields). Geekbench's OpenCL Face Detection dispatched past 65535 on y and NAK's nak_fill_qmd aborted the
        // process. Split into chunks and advance thread_base/threadgroup_base, which the translated kernel adds to
        // GlobalInvocationId/WorkgroupId, so every chunk sees the positions of the whole grid.
        uint32_t cap[3];
        for (int d = 0; d < 3; d++) cap[d] = g_lim.maxComputeWorkGroupCount[d] ? g_lim.maxComputeWorkGroupCount[d] : 65535;
        if ((gc[0] > cap[0] || gc[1] > cap[1] || gc[2] > cap[2])) {
            static int said;
            if (!said++) nvlog("vk: dispatch of %ux%ux%u groups exceeds the device's %ux%ux%u — split into chunks",
                               gc[0], gc[1], gc[2], cap[0], cap[1], cap[2]);
        }
        for (uint32_t z = 0; z < gc[2]; z += cap[2])
        for (uint32_t y = 0; y < gc[1]; y += cap[1])
        for (uint32_t x = 0; x < gc[0]; x += cap[0]) {
            uint32_t off[3] = { x, y, z }, n[3];
            for (int d = 0; d < 3; d++) n[d] = gc[d] - off[d] < cap[d] ? gc[d] - off[d] : cap[d];
            uint32_t pc[12] = { threads[0], threads[1], threads[2],
                                tbase[0] + off[0] * local[0], tbase[1] + off[1] * local[1], tbase[2] + off[2] * local[2],
                                gbase[0] + off[0], gbase[1] + off[1], gbase[2] + off[2], groups[0], groups[1], groups[2] };
            pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
            nvmtl_fx_note_dispatch(c, p);
            pvkCmdDispatch(c->cb, n[0], n[1], n[2]);
            dispatched = 1;
            nvmtl_order_barrier_tracked(c, 1);

    nvmtl_dwit_mark(c, c->fx.total);
        }
    }
    nvmtl_dt_end(c, dt_slot);
    return dispatched;
}
// Indirect grid witness (diagnostic builds; NVMTL_INDIRECT_WITNESS=0/1 overrides): before every indirect compute dispatch
// the 12-byte grid it is about to read is copied ON THE GPU into a host-visible ring, so a device loss can print the grid
// the hardware actually dispatched - not what the host thinks the buffer holds. A grid the game's own kernel wrote can be
// stale or garbage; the kernel then runs workgroups far outside its target and stores through a wrong row or layer.
#define NVMTL_IGW_N 4096
typedef struct { const void *cb; uint32_t ordinal; uint64_t args_va; size_t off, size; uint32_t tg[3]; int mapped; uint32_t host[3]; } nvmtl_igw_rec;
static nvmtl_igw_rec g_igw[NVMTL_IGW_N]; static uint32_t g_igw_n; static nvk_buffer g_igw_buf; static int g_igw_state;
static pthread_mutex_t g_igw_lock = PTHREAD_MUTEX_INITIALIZER;
static int nvmtl_igw_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_INDIRECT_WITNESS");
#if defined(NVMTL_RELEASE) && NVMTL_RELEASE
        on = e && e[0] == '1';
#else
        on = !(e && e[0] == '0');
#endif
        nvlog("vk: indirect grid witness %s - every indirect dispatch's grid is copied on the GPU for the device-loss report (NVMTL_INDIRECT_WITNESS)", on ? "ON" : "off"); }
    return on;
}
static void nvmtl_igw_note(nvk_cmdbuf *c, nvk_buffer *b, size_t off, const uint32_t tg[3])
{
    if (!nvmtl_igw_on() || !b || !b->buf || off > b->size || b->size - off < 12) return;
    pthread_mutex_lock(&g_igw_lock);
    if (g_igw_state == 0) g_igw_state = nvmtl_vk_buffer_create(12 * NVMTL_IGW_N, 1, &g_igw_buf) == 0 && g_igw_buf.map ? 1 : -1;
    if (g_igw_state < 0) { pthread_mutex_unlock(&g_igw_lock); return; }
    const uint32_t slot = g_igw_n++ % NVMTL_IGW_N;
    nvmtl_igw_rec *r = &g_igw[slot];
    r->cb = c->cb; r->ordinal = c->fx.total; r->args_va = nvmtl_vk_buffer_address(b); r->off = off; r->size = b->size;
    memcpy(r->tg, tg, sizeof r->tg); r->mapped = b->map != NULL;
    if (b->map) memcpy(r->host, (const uint8_t *)b->map + off, 12); else memset(r->host, 0, sizeof r->host);
    memset((uint8_t *)g_igw_buf.map + slot * 12, 0xA5, 12);
    pthread_mutex_unlock(&g_igw_lock);
    VkBufferCopy bc = { off, (VkDeviceSize)slot * 12, 12 };
    pvkCmdCopyBuffer(c->cb, (VkBuffer)b->buf, (VkBuffer)g_igw_buf.buf, 1, &bc);
}
static void nvmtl_igw_report(const nvk_cmdbuf *c, FILE *f)
{
    if (g_igw_state <= 0) { nvmtl_fx_emit_both(f, "fault context: indirect grid witness: no indirect dispatch recorded in this process"); return; }
    uint32_t shown = 0; const uint32_t n = g_igw_n < NVMTL_IGW_N ? g_igw_n : NVMTL_IGW_N;
    for (uint32_t k = 0; k < n; k++) {
        const uint32_t slot = (g_igw_n - n + k) % NVMTL_IGW_N; const nvmtl_igw_rec *r = &g_igw[slot];
        if (r->cb != c->cb) continue;
        uint32_t gpu[3] = { 0, 0, 0 }; char line[400];
        const int ok = nvmtl_loss_read((const uint8_t *)g_igw_buf.map + slot * 12, gpu, 12, NULL);
        const int unrun = ok && gpu[0] == 0xA5A5A5A5u && gpu[1] == 0xA5A5A5A5u && gpu[2] == 0xA5A5A5A5u;
        snprintf(line, sizeof line, "fault context: indirect dispatch ordinal %u: args 0x%llx + %zu (buffer %zu B, %s): the GPU %s %u x %u x %u groups of %ux%ux%u%s%s",
                 r->ordinal, (unsigned long long)r->args_va, r->off, r->size, r->mapped ? "host-mapped" : "device-only",
                 unrun ? "had not copied it yet (copy never ran)" : ok ? "read" : "copy unreadable,", unrun ? 0 : gpu[0], unrun ? 0 : gpu[1], unrun ? 0 : gpu[2],
                 r->tg[0], r->tg[1], r->tg[2], r->mapped ? "; the host saw " : "", "");
        if (r->mapped) { size_t l = strlen(line); snprintf(line + l, sizeof line - l, "%u x %u x %u at encode", r->host[0], r->host[1], r->host[2]); }
        nvmtl_fx_emit_both(f, line); shown++;
    }
    if (!shown) nvmtl_fx_emit_both(f, "fault context: indirect grid witness: the dying command buffer had no indirect dispatch");
}
void nvmtl_vk_cmd_dispatch_indirect_tg(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off, const uint32_t tgIn[3])
{
    c->host_copy_untracked = 1;
    uint32_t tg[3], g[3] = { 0, 0, 0 };
    for (int d = 0; d < 3; d++) { if (!tgIn[d]) return; tg[d] = tgIn[d]; }
    if (!(p = nvmtl_align_guard_pick(c, p))) { c->skipped++; return; }
    VkPipeline vp = nvmtl_compute_variant_cached(c, p, tg);
    if (!vp) { c->skipped++; return; }
    VkDescriptorSet s[3] = { nvmtl_snapshot_set_c(c, 0, p),
                             p->compute_no_set1 ? g_emptySet : nvmtl_snapshot_set_c(c, 1, p), g_heapSet };
    const uint32_t scount = p->compute_no_set1 ? (g_heapSet ? 3u : 1u) : (g_heapSet ? 3u : 2u);
    const uint32_t doff = nvmtl_table_ubo() ? (p->compute_no_set1 ? 1u : 2u) : 0u;
    if (!s[0] || (scount >= 2u && !s[1])) { c->nobind = 1; return; }
    c->nobind = 0;
    (void)g;   // the grid is the GPU's to write: never read at record time (it was stale or 0, Eevee's light culling)
    nvmtl_bind_compute_pipeline(c, vp);
    nvmtl_bind_compute_sets(c, (VkPipelineLayout)p->layout, scount, s, doff, c->dyn_out);
    // 0x80000000 | threadgroup size: the shader takes threads_per_grid and threadgroups_per_grid from NumWorkgroups
    // (translator stage_input/kernel_grid.rs), the grid the GPU actually dispatched
    const uint32_t F = 0x80000000u;
    uint32_t pc[12] = { F | tg[0], F | tg[1], F | tg[2], 0, 0, 0, 0, 0, 0, F, F, F };
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, NVMTL_DISPATCH_PC_BYTES, pc);
    nvmtl_fx_note_dispatch(c, p);
    nvmtl_igw_note(c, b, off, tg);
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
    nvmtl_order_barrier(c);
    nvmtl_dwit_mark(c, c->fx.total);
}
void nvmtl_vk_cmd_dispatch(nvk_cmdbuf *c, nvk_pipeline *p, uint32_t gx, uint32_t gy, uint32_t gz)
{
    c->host_copy_untracked = 1;
    nvmtl_bind_compute_pipeline(c, (VkPipeline)p->pipe);
    VkDescriptorSet s[3] = { nvmtl_compute_has_storage_bias(p) ? nvmtl_snapshot_set_c(c, 0, p) : nvmtl_snapshot_set_t(c, 0, p->stex_hi[0], p->tbany ? p->tbm[0] : NULL),
                             p->compute_no_set1 ? g_emptySet : nvmtl_snapshot_set_t(c, 1, p->stex_hi[1], p->tbany ? p->tbm[1] : NULL), g_heapSet };
    const uint32_t scount = p->compute_no_set1 ? (g_heapSet ? 3u : 1u) : (g_heapSet ? 3u : 2u);
    const uint32_t doff = nvmtl_table_ubo() ? (p->compute_no_set1 ? 1u : 2u) : 0u;
    if (!s[0] || (scount >= 2u && !s[1])) { c->nobind = 1; return; }
    c->nobind = 0;
    nvmtl_bind_compute_sets(c, (VkPipelineLayout)p->layout, scount, s, doff, c->dyn_out);
    // This path reads WorkgroupId raw (no base push constants), so it cannot be chunked. Past the device's group
    // count NAK aborts the whole app inside nak_fill_qmd; refuse the one dispatch loudly instead.
    if ((g_lim.maxComputeWorkGroupCount[1] && gy > g_lim.maxComputeWorkGroupCount[1]) ||
        (g_lim.maxComputeWorkGroupCount[2] && gz > g_lim.maxComputeWorkGroupCount[2]) ||
        (g_lim.maxComputeWorkGroupCount[0] && gx > g_lim.maxComputeWorkGroupCount[0])) {
        nvlog("vk: raw dispatch of %ux%ux%u groups exceeds the device limit — SKIPPED", gx, gy, gz);
        c->skipped++; return;
    }
    nvmtl_fx_note_dispatch(c, p);
    pvkCmdDispatch(c->cb, gx, gy, gz);
    nvmtl_order_barrier(c);
    nvmtl_dwit_mark(c, c->fx.total);
}

int nvmtl_vk_queue_create(nvk_queue *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out);
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g_qfam };
    VKCK(nvmtl_opaque_CreateCommandPool(g_dev, &cpci, NULL, &out->pool), "vkCreateCommandPool");
    return 0;
}

static long double nvmtl_tick_delta(uint64_t value, uint64_t anchor, unsigned bits)
{
    uint64_t d = value - anchor;
    if (bits < 64) d &= (1ull << bits) - 1;
    if (d & (1ull << (bits - 1))) {
        uint64_t magnitude = bits == 64 ? (~d + 1) : ((1ull << bits) - d);
        return -(long double)magnitude;
    }
    return (long double)d;
}
void nvmtl_vk_clock_refresh(void)
{
    if (g_state != 1 || !pvkGetCalibratedTimestampsEXT || !g_timestamp_bits) return;
    pthread_mutex_lock(&g_gpu_clock_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (g_gpu_clock.valid && now >= g_gpu_clock.uptime_ns &&
        now - g_gpu_clock.uptime_ns < 1000000000ull) {
        pthread_mutex_unlock(&g_gpu_clock_lock); return;
    }
    nvmtl_gpu_clock best = {0}, previous = {0};
    unsigned advancing = 0;
    VkCalibratedTimestampInfoEXT info = { VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT, NULL, VK_TIME_DOMAIN_DEVICE_EXT };
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t tick = 0, deviation = UINT64_MAX;
        uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        VkResult rc = pvkGetCalibratedTimestampsEXT(g_dev, 1, &info, &tick, &deviation);
        uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (rc != VK_SUCCESS || after < before || after - before > 2000000ull || deviation > 1000000ull) break;
        uint64_t error = (after - before + 1) / 2 + deviation;
        if (error > 1000000ull) break;
        nvmtl_gpu_clock sample = { tick, before + (after-before)/2, error,
                                  g_timestamp_bits, g_lim.timestampPeriod, 1 };
        if (previous.valid) {
            long double elapsed = nvmtl_tick_delta(tick, previous.gpu_tick, g_timestamp_bits) * sample.period_ns;
            long double host = (long double)sample.uptime_ns - previous.uptime_ns;
            long double tolerance = (long double)error + previous.uncertainty_ns + 2000;
            if (elapsed <= 0 || fabsl(elapsed - host) > tolerance) break;
            ++advancing;
        }
        previous = sample;
        if (!best.valid || error < best.uncertainty_ns) best = sample;
    }
    g_gpu_clock = advancing == 2 ? best : (nvmtl_gpu_clock){0};
    pthread_mutex_unlock(&g_gpu_clock_lock);
}
static nvmtl_gpu_clock nvmtl_clock_snapshot(void)
{
    pthread_mutex_lock(&g_gpu_clock_lock);
    nvmtl_gpu_clock clock = g_gpu_clock;
    pthread_mutex_unlock(&g_gpu_clock_lock);
    return clock;
}
int nvmtl_vk_interval_seconds(const nvmtl_gpu_interval *t, double *start, double *end)
{
    if (start) *start = 0;
    if (end) *end = 0;
    if (!t || !t->valid || !t->clock.valid || !t->clock.valid_bits || t->clock.valid_bits > 64) return -1;
    long double a = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->start_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double b = (long double)t->clock.uptime_ns +
        nvmtl_tick_delta(t->end_tick, t->clock.gpu_tick, t->clock.valid_bits) * t->clock.period_ns;
    long double error = t->clock.uncertainty_ns;
    if (!isfinite(a) || !isfinite(b) || a <= 0 || b < a) return -1;
    const long double lo = (long double)t->host_before_ns - error, hi = (long double)t->host_after_ns + error, dur = b - a;
    if (a < lo || b > hi) {
        if (dur > hi - lo) return -1;
        if (b > hi) { b = hi; a = b - dur; }
        if (a < lo) { a = lo; b = a + dur; }
    }
    if (start) *start = (double)(a / 1e9L);
    if (end) *end = (double)(b / 1e9L);
    return 0;
}
#define NVMTL_TSPOOL_MAX 256
static VkQueryPool g_tspool[NVMTL_TSPOOL_MAX]; static unsigned g_ntspool; static pthread_mutex_t g_tspool_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned nvmtl_tspool_cap(void) {
    static int cap = -1;
    if (cap < 0) { const char *e = getenv("NVMTL_TSPOOL_KEEP"); int v = e ? atoi(e) : NVMTL_TSPOOL_MAX;
        cap = v < 0 ? 0 : v > NVMTL_TSPOOL_MAX ? NVMTL_TSPOOL_MAX : v;
        nvlog("vk: timing query pools recycled (keep <= %d, NVMTL_TSPOOL_KEEP=%s) - one mapped allocation per pool, not per command buffer", cap, e ? e : "unset"); }
    return (unsigned)cap;
}
// hostQueryReset: a pool is reset on the CPU when created and when recycled, instead of a vkCmdResetQueryPool recorded
// into every command buffer (a GPU-side reset NVK executes before the first timestamp).
static int nvmtl_tspool_host_reset(void) { return g_host_query_reset && pvkResetQueryPool; }
static VkQueryPool nvmtl_tspool_pop(void) {
    VkQueryPool q = VK_NULL_HANDLE;
    if (!nvmtl_tspool_cap()) return q;
    pthread_mutex_lock(&g_tspool_lock); if (g_ntspool) q = g_tspool[--g_ntspool]; pthread_mutex_unlock(&g_tspool_lock);
    return q;
}
static void nvmtl_tspool_push(VkQueryPool q) {
    int kept = 0;
    // Retirement follows completion (or a recording that never reached the GPU), so no command still uses the queries.
    // Reset before the pool is visible to another recording's pop.
    if (nvmtl_tspool_host_reset() && nvmtl_tspool_cap()) pvkResetQueryPool(g_dev, q, 0, 2);
    pthread_mutex_lock(&g_tspool_lock);
    if (g_ntspool < nvmtl_tspool_cap()) { g_tspool[g_ntspool++] = q; kept = 1; }
    pthread_mutex_unlock(&g_tspool_lock);
    if (!kept) pvkDestroyQueryPool(g_dev, q, NULL);
}
// Every caller of nvmtl_vk_cmd_begin sees only -1, and the queue's nil for WindowServer used to carry no cause. The
// reason is logged here with the Vulkan result where there is one. One call site per cause: nvlog throttles by format.
static int nvmtl_cmd_refused(nvmtl_refusal why, int vkresult)
{
    switch (why) {
    case NVMTL_REFUSE_BACKEND_DOWN: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_BACKEND_DOWN, getprogname()); break;
    case NVMTL_REFUSE_POOL:  nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_POOL " (VkResult %d)", getprogname(), vkresult); break;
    case NVMTL_REFUSE_ALLOC: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_ALLOC " (VkResult %d)", getprogname(), vkresult); break;
    case NVMTL_REFUSE_BEGIN: nvlog("vk: command buffer refused in %s: " NVMTL_REFUSE_TEXT_BEGIN " (VkResult %d)", getprogname(), vkresult); break;
    default: break;
    }
    return -1;
}
int nvmtl_vk_cmd_begin(nvk_queue *q, nvk_cmdbuf *out)
{
    (void)q;
    if (nvmtl_vk_init()) return nvmtl_cmd_refused(NVMTL_REFUSE_BACKEND_DOWN, 0);
    const uint64_t b0 = nvmtl_perf_now();
    memset(out, 0, sizeof *out);
    VkCommandPool pool = nvmtl_keep_pool_pop();
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
        VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, g_qfam };
    VkResult result = pool != VK_NULL_HANDLE ? VK_SUCCESS : pvkCreateCommandPool(g_dev, &cpci, NULL, &pool);
    if (result != VK_SUCCESS) { nvlog("vk: recording pool creation -> %d", result); return nvmtl_cmd_refused(NVMTL_REFUSE_POOL, result); }
    out->pool = pool;
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
        VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    result = nvmtl_opaque_AllocateCommandBuffers(g_dev, &ai, &out->cb);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return nvmtl_cmd_refused(NVMTL_REFUSE_ALLOC, result); }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    result = pvkBeginCommandBuffer(out->cb, &bi);
    if (result != VK_SUCCESS) { pvkDestroyCommandPool(g_dev, pool, NULL); memset(out, 0, sizeof *out); return nvmtl_cmd_refused(NVMTL_REFUSE_BEGIN, result); }
    if (pvkGetCalibratedTimestampsEXT && g_timestamp_bits) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0 };
        VkQueryPool timing = nvmtl_tspool_pop();
        int fresh = 0;
        if (timing == VK_NULL_HANDLE && pvkCreateQueryPool(g_dev, &qi, NULL, &timing) == VK_SUCCESS) fresh = 1;
        if (timing != VK_NULL_HANDLE) {
            out->timing_pool = timing;
            // a recycled pool was reset on the host when it went back to the free list
            if (!nvmtl_tspool_host_reset()) pvkCmdResetQueryPool(out->cb, timing, 0, 2);
            else if (fresh) pvkResetQueryPool(g_dev, timing, 0, 2);
            pvkCmdWriteTimestamp(out->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timing, 0);
        }
    }
    out->begin_id = (uint32_t)nvmtl_life_begin();
    t_fx_cb = out->cb; t_fx_ord = 0;
    nvmtl_perf_note(NVP_BEGIN, b0, 0);
    return 0;
}

static pthread_mutex_t g_rpv_lock = PTHREAD_MUTEX_INITIALIZER;
static void *nvmtl_rp_variant(nvk_pipeline *p, uint32_t load, uint32_t was)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    {
        static uint32_t seenmrt, seenany;
        if (ncol >= 2 && !(__atomic_fetch_or(&seenmrt, 1u << ncol, __ATOMIC_RELAXED) & (1u << ncol)))
            nvlog("vk: apps2 MRT PASS: %u colour slots (load 0x%x of 0x%x possible, depth %d, stencil %u, samples %u, resolve 0x%x)",
                  ncol, load, keep, p->has_depth, p->has_stencil, p->samples, rmask);
        if (!__atomic_fetch_or(&seenany, 1u, __ATOMIC_RELAXED))
            nvlog("vk: apps2 pass-shape instrument LIVE (first pass: %u colour slot(s), depth %d) — a run with no "
                  "'MRT PASS' line above therefore MEASURED that every render pass in this process had one colour slot",
                  ncol, p->has_depth);
    }
    if (!load) return p->rp;
    pthread_mutex_lock(&g_rpv_lock);
    int legacy = load < 4u; void *rp = legacy ? p->rpv[load] : NULL;
    for (uint32_t i = 0; !legacy && i < p->nrpx; i++) if (p->rpxk[i] == load) { rp = p->rpx[i]; break; }
    if (!rp && !legacy && p->nrpx >= p->crpx && p->crpx < NVMTL_RPX_MAX) {
        uint32_t cap = p->crpx ? p->crpx * 2u : NVMTL_RPX_GROW;
        if (cap > NVMTL_RPX_MAX) cap = NVMTL_RPX_MAX;
        void **gx = (void **)realloc(p->rpx, cap * sizeof *gx);
        if (gx) { p->rpx = gx; uint32_t *gk = (uint32_t *)realloc(p->rpxk, cap * sizeof *gk); if (gk) { p->rpxk = gk; p->crpx = cap; } }
    }
    if (!rp && !legacy && p->nrpx >= p->crpx)
        nvlog("vk: apps2 load variant 0x%x on pipeline %p: rpx holds %u of a DERIVED ceiling of %u and did not grow — "
              "THIS PASS CLEARS INSTEAD OF LOADING and the attachment's previous contents are LOST",
              load, (void *)p, p->crpx, NVMTL_RPX_MAX);
    else if (!rp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass(p, load, &made);
        if (r == VK_SUCCESS && legacy) { rp = p->rpv[load] = (void *)made; nvlog("vk: G11 load-action render pass variant %u made (%u colour slot(s), colour %s, depth %s)", load, ncol, (load & 1u) ? "LOAD" : "clear", (load & 2u) ? "LOAD" : "clear"); }
        else if (r == VK_SUCCESS) { rp = (void *)made; p->rpxk[p->nrpx] = load; p->rpx[p->nrpx++] = rp;
            nvlog("vk: apps2 load variant 0x%x made (%u colour slot(s), stencil %s)", load, ncol, (load & NVMTL_LOAD_STENCIL) ? "LOAD" : "clear"); }
        else if (legacy) nvlog("vk: G11 vkCreateRenderPass(variant %u) -> %d — this pass CLEARS instead of loading", load, r);
        else nvlog("vk: apps2 vkCreateRenderPass(variant 0x%x) -> %d — this pass CLEARS instead of loading", load, r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (rp && (load & 1u) && was != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && was != VK_IMAGE_LAYOUT_UNDEFINED) {
        static int said; if (!said++) nvlog("vk: G11 a Load pass began on an image resting in layout %u (declared TRANSFER_SRC)", was);
    }
    return rp;
}

int nvmtl_vk_cmd_begin_render_ex(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load)
{ return nvmtl_vk_cmd_begin_render_ms(c, img, p, clear, load, NULL); }
static void nvmtl_clear_colour(VkClearColorValue *cv, uint32_t fmt, const float c[4])
{
    int kind = 0; double lo = 0, hi[4] = { 0, 0, 0, 0 }, m = 0;
    switch (fmt) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_B8G8R8A8_UINT: kind = 1; m = 255; break;
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16B16A16_UINT: kind = 1; m = 65535; break;
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32B32A32_UINT: kind = 1; m = 4294967295.0; break;
        case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_A2R10G10B10_UINT_PACK32: kind = 1; m = -1; break;
        case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_SINT: kind = 2; m = 127; break;
        case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_SINT: kind = 2; m = 32767; break;
        case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_SINT: kind = 2; m = 2147483647.0; break;
        default: memcpy(cv->float32, c, 4 * sizeof(float)); return;
    }
    for (int i = 0; i < 4; i++) hi[i] = m < 0 ? (i == 3 ? 3 : 1023) : m;
    for (int i = 0; i < 4; i++) {
        double v = c[i];
        if (kind == 1) { lo = 0; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->uint32[i] = (uint32_t)v; }
        else { lo = -hi[i] - 1; v = v < lo ? lo : v > hi[i] ? hi[i] : v; cv->int32[i] = (int32_t)v; }
    }
}

static void nvmtl_private_depth_layout(nvk_cmdbuf *, nvk_image *, VkImageLayout);
// NVK renders a linear attachment through an internal tiled shadow when a
// pass also has tiled attachments (or its linear pitch is not 128-byte aligned).
// Input-attachment descriptors still name the linear image: [[color(n)]] then
// reads the previous frame, rather than the clears/draws in that shadow. Use an
// explicit optimal image for those feedback passes, for both render and input
// views, and copy back on the GPU before publishing the original surface.
// This is independent of process, pixel format and IOSurface cache identity.
typedef struct nvmtl_render_shadow {
    struct nvmtl_render_shadow *next, *active_next;
    nvk_image image;
    nvk_image *target;
} nvmtl_render_shadow;

// The linear colour attachments of a pass that NVK draws through its tiled shadow.
static uint32_t nvmtl_pass_shadowed_attachments(const nvk_pass *ps)
{
    int mixed = ps->dsview != NULL;
    uint32_t linear = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        const nvk_image *image = ps->col[i];
        if (!image) continue;
        if (image->linear) { linear |= 1u << i; if (image->linear > 1) mixed = 1; }
        else mixed = 1;
    }
    return mixed ? linear : 0;
}
// A sampled view names the linear image, and the shadow only reaches that image when the pass ends, so a draw that
// samples its own attachment reads the pass's starting contents. A render-target barrier has to end the pass.
int nvmtl_vk_pass_render_shadowed(const nvk_pass *ps) { return nvmtl_pass_shadowed_attachments(ps) != 0; }
uint32_t nvmtl_vk_pass_shadowed_mask(const nvk_pass *ps) { return nvmtl_pass_shadowed_attachments(ps); }

static int nvmtl_vk_cmd_begin_pass_body(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p);
static int nvmtl_fetch_shadow_always(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_FETCH_SHADOW_ALWAYS");
        on = e && e[0] == '1';
        if (on) nvlog("vk: every mixed linear pass draws through an explicit shadow, with or without framebuffer fetch (NVMTL_FETCH_SHADOW_ALWAYS=1)");
    }
    return on;
}
int nvmtl_vk_pass_needs_fetch_shadow(const nvk_pass *ps, const nvk_pipeline *p)
{
    if (!nvmtl_fbfetch_on() || !nvmtl_pass_shadowed_attachments(ps)) return 0;
    return nvmtl_fetch_shadow_always() || p->fetch_mask != 0;
}
int nvmtl_vk_cmd_begin_pass(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    const uint32_t linear = nvmtl_pass_shadowed_attachments(ps);
    if (!nvmtl_vk_pass_needs_fetch_shadow(ps, p))
        return nvmtl_vk_cmd_begin_pass_body(c, ps, p);
    if (c->in_rp || c->active_render_shadows) return -1;
    nvk_pass optimal = *ps;
    nvmtl_render_shadow *active = NULL;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!(linear & (1u << i))) continue;
        nvk_image *image = ps->col[i];
        // Buffer image aliases are single-level, single-layer 2D images.
        if (image->mips != 1 || image->layers != 1 || image->samples > 1 || ps->layers > 1)
            return -1;
        nvmtl_render_shadow *shadow = calloc(1, sizeof *shadow);
        if (!shadow) return -1;
        if (nvmtl_vk_image_create_typed(image->w, image->h, image->fmt, image->bpp,
                                      image->alias_a8, 1, 0, 2, 1, &shadow->image)) {
            free(shadow); return -1;
        }
        shadow->target = image;
        shadow->next = c->render_shadows; c->render_shadows = shadow;
        shadow->active_next = active; active = shadow;
        // DontCare is represented as Load by our Metal pass model as well.
        if ((ps->load & NVMTL_LOAD_COLOUR(i)) &&
            nvmtl_vk_cmd_copy_image(c, image, 0, 0, &shadow->image, 0, 0, image->w, image->h)) return -1;
        optimal.col[i] = &shadow->image;
        if (nvmtl_vk_cmd_attachment_view_n(c, &shadow->image, 0, 0, 0, 1,
                ps->colfmt[i], image->alias_a8, &optimal.colview[i], &optimal.colw[i], &optimal.colh[i])) return -1;
    }
    const int result = nvmtl_vk_cmd_begin_pass_body(c, &optimal, p);
    if (!result) c->active_render_shadows = active;
    return result;
}

static int nvmtl_vk_cmd_begin_pass_body(nvk_cmdbuf *c, const nvk_pass *ps, nvk_pipeline *p)
{
    if (!p->rp || !ps->w || !ps->h) { nvlog("begin_render: apps2 no render pass or a %ux%u pass — pass REFUSED", ps->w, ps->h); return -1; }
    nvmtl_sample_pattern pattern = ps->sample_pattern;
    if (!pattern.count && nvmtl_sample_default(p->samples > 1 ? p->samples : 1, &pattern)) return -1;
    if (!nvmtl_sample_pattern_valid(&pattern) || pattern.count != (p->samples > 1 ? p->samples : 1)) {
        nvlog("sample positions: count/pattern incompatible with render pipeline"); return -1;
    }
    if (nvmtl_sample_pattern_quantize(&pattern, &pattern)) return -1;
    if (ps->sample_pattern.count && !g_sample_locations) {
        /* No programmable-position backend: the pass draws at the standard positions. A pass asking for exactly those
           (what getDefaultSamplePositions returns) is plain MSAA. Any other pattern is drawn at the standard positions
           too, said once, instead of refusing the pass: refusing it left Chess's 4x MSAA passes black. */
        nvmtl_sample_pattern std;
        int same = !nvmtl_sample_default(pattern.count, &std) && !nvmtl_sample_pattern_quantize(&std, &std) &&
                   !memcmp(std.position, pattern.position, pattern.count * sizeof pattern.position[0]);
        static int said;
        if (!same && said++ < 4) nvlog("sample positions: backend unavailable; custom %u-sample pattern drawn at the standard positions", pattern.count);
    }
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        nvk_image *img = ps->col[i], *resolve = ps->res[i];
        if (!img || !ps->colview[i]) { nvlog("begin_render: apps2 the pipeline draws colour attachment %u and the pass has no texture there — pass REFUSED", i); return -1; }
        if (p->samples > 1) {
            if (img->samples != p->samples) { nvlog("begin_render: pipeline has %u samples but the colour target has %u — pass REFUSED", p->samples, img->samples); return -1; }
            if ((rmask & (1u << i)) && resolve && (resolve->samples > 1 || ps->resw[i] != ps->colw[i] || ps->resh[i] != ps->colh[i])) { nvlog("begin_render: resolve texture must be 1-sample and the same size — pass REFUSED"); return -1; }
        } else if (img->samples > 1) { nvlog("begin_render: a 1-sample pipeline on a %u-sample target — pass REFUSED", img->samples); return -1; }
        // The render pass is built in the pipeline's format and the attachment view is in the texture's: Vulkan's render
        // pass begin asserts they are equal, and that assert aborted the app (1.13 crash report, iOS Simulator). WAS a
        // census line only. The pass is refused instead, like the sample-count mismatches above.
        if ((ps->colfmt[i] ? ps->colfmt[i] : img->fmt) != cf[i]) { static int said; if (said++ < 4) nvlog("begin_render: colour %u: the pipeline's format %u draws into a format-%u attachment - pass REFUSED", i, cf[i], ps->colfmt[i] ? ps->colfmt[i] : img->fmt); return -1; }
    }
    if (p->has_depth && !ps->dsview) { nvlog("begin_render: pipeline has a depth attachment but the encoder has no depth texture — pass REFUSED"); return -1; }
    // Hazard model (NVMTL_HAZARD): decide this pass's barrier before its transitions, so a transition of an image no
    // earlier encoder touched needs no wait (nvmtl_hz_clean_src).
    hz_state *hzs = NULL; int hz_nodep = 0;
    if (nvmtl_hz_mode() > 0 && !c->in_rp && (hzs = hz_get(c->cb, 1))) {
        const int elig = nvmtl_hz_dyn_ready() && p->samples <= 1 && ps->layers <= 1 && !p->view_mask && !p->fetch_mask && !c->hz_force_full && pattern.count <= 1;
        hz_nodep = hz_pass_decide(c, hzs, ps, p, ncol, cf, elig);
    }
    if (p->has_depth && ps->ds) {
        uint32_t ds_s = ps->ds->samples > 1 ? ps->ds->samples : 1u, p_s = p->samples > 1 ? p->samples : 1u;
        if (ds_s != p_s) { nvlog("begin_render: apps2 pipeline has %u samples but the depth target has %u — pass REFUSED", p_s, ds_s); return -1; }
        if (ps->ds->fmt != p->dfmt) { static int said; if (said++ < 4) nvlog("begin_render: apps2 depth: the pipeline's format %u on a format-%u texture (census)", p->dfmt, ps->ds->fmt); }
    }
    nvk_pass full;
    {
        uint32_t add = 0;
        const uint32_t nl = ps->layers > 1 ? ps->layers : 1u;
        for (uint32_t i = 0; i < ncol; i++) {
            nvk_image *img = ps->col[i];
            if (!cf[i] || !img || (ps->load & NVMTL_LOAD_COLOUR(i)) || (ps->colw[i] <= ps->w && ps->colh[i] <= ps->h)) continue;
            if (c->in_rp || img->mtl_type == 7 || (ps->colfmt[i] && ps->colfmt[i] != img->fmt)) {
                static int said; if (said++ < 4) nvlog("begin_render: fullclear colour %u (%ux%u) is larger than the %ux%u render area but is a %s — only the area is cleared",
                    i, ps->colw[i], ps->colh[i], ps->w, ps->h, c->in_rp ? "pass in progress" : img->mtl_type == 7 ? "3D slice" : "format view");
                continue;
            }
            VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, ps->col_level[i], 1, ps->col_layer[i], nl };
            VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
            VkClearColorValue cv; nvmtl_clear_colour(&cv, img->fmt, ps->clear[i]);
            pvkCmdClearColorImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &r);
            VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
            pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
            img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            add |= NVMTL_LOAD_COLOUR(i);
        }
        if (p->has_depth && ps->ds && !c->in_rp) {
            nvk_image *d = ps->ds;
            const uint32_t dw = (d->w >> ps->ds_level) ? (d->w >> ps->ds_level) : 1u, dh = (d->h >> ps->ds_level) ? (d->h >> ps->ds_level) : 1u;
            const int dl = (ps->load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (ps->load & NVMTL_LOAD_STENCIL) != 0 : dl;
            VkImageAspectFlags all = nvmtl_copy_aspect(d), clr = 0;
            if (d->fmt == VK_FORMAT_D16_UNORM_S8_UINT || d->fmt == VK_FORMAT_D24_UNORM_S8_UINT || d->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
                all |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (!dl && (all & VK_IMAGE_ASPECT_DEPTH_BIT)) clr |= VK_IMAGE_ASPECT_DEPTH_BIT;
            if (p->has_stencil && !sl && (all & VK_IMAGE_ASPECT_STENCIL_BIT)) clr |= VK_IMAGE_ASPECT_STENCIL_BIT;
            if (clr && (dw > ps->w || dh > ps->h)) {
                VkImageSubresourceRange r = { all, ps->ds_level, 1, ps->ds_layer, nl };
                VkImageMemoryBarrier b0 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    clr == all ? VK_IMAGE_LAYOUT_UNDEFINED : (VkImageLayout)d->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b0);
                VkClearDepthStencilValue dv = { ps->clear_depth, ps->clear_stencil };
                VkImageSubresourceRange rc = r; rc.aspectMask = clr;
                pvkCmdClearDepthStencilImage(c->cb, (VkImage)d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rc);
                VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)d->img, r };
                pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
                d->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                add |= ((clr & VK_IMAGE_ASPECT_DEPTH_BIT) ? NVMTL_LOAD_DEPTH : 0u) | ((clr & VK_IMAGE_ASPECT_STENCIL_BIT) ? NVMTL_LOAD_STENCIL : 0u);
                if (!p->has_stencil) add |= NVMTL_LOAD_STENCIL;
            }
        }
        if (add) {
            static int said; if (said++ < 8) nvlog("begin_render: fullclear %ux%u render area — Clear attachments 0x%x are larger and were cleared WHOLE, as Apple and AMD do",
                                                   ps->w, ps->h, add);
            full = *ps; full.load |= add; ps = &full;
        }
    }
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        nvk_image *img = ps->col[i];
        if (!img || (i < ncol && cf[i]) || (ps->load & NVMTL_LOAD_COLOUR(i))) continue;
        if (ps->colview[i] == img->view && img->samples <= 1) { if (nvmtl_vk_cmd_clear_image(c, img, ps->clear[i])) nvlog("begin_render: apps2 colour %u clear FAILED", i); }
        else { static int said; if (said++ < 4) nvlog("begin_render: apps2 colour %u is not drawn by this pipeline and is a level/slice/multisample view — its Clear is NOT applied", i); }
    }
    if (p->has_depth && ps->ds && ps->ds->samples > 1 && g_sample_locations &&
        (ps->load & (NVMTL_LOAD_DEPTH | NVMTL_LOAD_STENCIL)))
        nvmtl_private_depth_layout(c, ps->ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkImageView views[2 * NVMTL_NCOL + 2]; uint32_t nviews = 0, was = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; int first = 1;
    uint32_t prm = 0;
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) if (cf[i] && (rmask & (1u << i)) && ps->res[i] && ps->resview[i]) prm |= 1u << i;
    const int dres = p->samples > 1 && p->has_depth && ps->dres && ps->dresview && (ps->dresmode || ps->sresmode);
    void *rpShape = NULL;
    if (p->samples > 1 && (prm != (rmask & ((1u << ncol) - 1u)) || dres)) {
        rpShape = nvmtl_rp_shape_variant(p, ps->load, prm, dres ? ps->dresmode : 0, dres ? ps->sresmode : 0);
        if (!rpShape) { nvlog("begin_render: par1 no resolve-shape render pass — pass REFUSED"); return -1; }
        static int said; if (said++ < 8) nvlog("begin_render: par1 %u-sample pass resolves colour 0x%x of 0x%x%s", p->samples, prm, rmask, dres ? " + depth/stencil" : "");
    }
    for (uint32_t i = 0; i < ncol; i++) {
        if (!cf[i]) continue;
        if (first) { was = ps->col[i]->layout; first = 0; }
        ps->col[i]->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        views[nviews++] = (VkImageView)ps->colview[i];
    }
    if (p->has_depth) { views[nviews++] = (VkImageView)ps->dsview; if (ps->ds) ps->ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    for (uint32_t i = 0; p->samples > 1 && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        views[nviews++] = (VkImageView)ps->resview[i]; ps->res[i]->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    if (dres) { views[nviews++] = (VkImageView)ps->dresview; if (ps->dres) ps->dres->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; }
    const char *mvwhy = NULL; const uint32_t fblayers = nvmtl_mv_framebuffer_layers(p->view_mask, ps->layers, &mvwhy);
    if (!fblayers) { nvlog("begin_render: vertex amplification: %s (%u layer(s), views 0x%x) - pass REFUSED", mvwhy, ps->layers, p->view_mask); return -1; }
    const int use_dynr = hzs && hz_nodep && nvmtl_hz_mode() == 1;
    VkRenderPassBeginInfo rbi;
    memset(&rbi, 0, sizeof rbi);
    VkClearValue cv[2 * NVMTL_NCOL + 1]; uint32_t ncv = 0; memset(cv, 0, sizeof cv);
    VkSampleLocationEXT vkpos[8];
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, vkpos);
    VkAttachmentSampleLocationsEXT attachment = { 0, locations };
    VkSubpassSampleLocationsEXT subpass = { 0, locations };
    VkRenderPassSampleLocationsBeginInfoEXT location_begin = {
        VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT, NULL, 0, NULL, 0, NULL };
    c->sample_pattern = pattern;
    c->sample_pos_valid = 0;
    if (!use_dynr) {
        const VkRenderPass fb_rp = rpShape ? (VkRenderPass)rpShape : p->rp;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (nvmtl_fb_cache_on()) {
            nvmtl_fb_key fbk; memset(&fbk, 0, sizeof fbk);
            fbk.rp = fb_rp; fbk.w = ps->w; fbk.h = ps->h; fbk.layers = fblayers; fbk.nviews = nviews;
            memcpy(fbk.views, views, (size_t)nviews * sizeof(VkImageView));
            fb = nvmtl_fb_cache_get(&fbk);
            if (!fb) { nvlog("vk: vkCreateFramebuffer (cached) failed"); return -1; }
            c->fb = fb;
        } else {
            VkFramebufferCreateInfo fci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, fb_rp,
                nviews, views, ps->w, ps->h, fblayers };
            VKCK(pvkCreateFramebuffer(g_dev, &fci, NULL, &fb), "vkCreateFramebuffer");
            c->fb = fb;
            if (c->nfb == c->capfb) {
                unsigned cap = c->capfb ? c->capfb * 2 : 16;
                void **grown = (void **)realloc(c->fbs, cap * sizeof *grown);
                if (grown) { c->fbs = grown; c->capfb = cap; }
            }
            if (c->nfb < c->capfb) c->fbs[c->nfb++] = fb;
            else {
                pvkDestroyFramebuffer(g_dev, fb, NULL); c->fb = NULL;
                nvlog("vk: framebuffer retention allocation failed; pass refused");
                return -1;
            }
        }
        for (uint32_t i = 0; i < ncol; i++) if (cf[i]) { nvmtl_clear_colour(&cv[ncv].color, cf[i], ps->clear[i]); ncv++; }
        if (p->has_depth) { cv[ncv].depthStencil.depth = ps->clear_depth; cv[ncv].depthStencil.stencil = ps->clear_stencil; ncv++; }
        void *rpUse = rpShape ? rpShape : nvmtl_rp_variant(p, ps->load, was);
        if (!rpUse) rpUse = p->rp;
        rbi = (VkRenderPassBeginInfo){ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, (VkRenderPass)rpUse, c->fb,
            { { 0, 0 }, { ps->w, ps->h } }, ncv, cv };
        if (p->has_depth) {
            attachment.attachmentIndex = ncv - 1;
            location_begin.attachmentInitialSampleLocationsCount = 1u;
            location_begin.pAttachmentInitialSampleLocations = &attachment;
            location_begin.postSubpassSampleLocationsCount = 1u;
            location_begin.pPostSubpassSampleLocations = &subpass;
        }
        if (g_sample_locations && pattern.count > 1) rbi.pNext = &location_begin;
    } else {
        c->fb = NULL;
    }
    if (g_sample_locations && pattern.count > 1) pvkCmdSetSampleLocationsEXT(c->cb, &locations);
    { extern int nvmtl_pt_armed(void);
      if (nvmtl_pt_armed() && c->pt_n < 128 && g_timestamp_bits) {
          if (!c->pt_pool) { VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 256, 0 };
              VkQueryPool qp; if (pvkCreateQueryPool(g_dev, &qi, NULL, &qp) == VK_SUCCESS) { pvkCmdResetQueryPool(c->cb, qp, 0, 256); c->pt_pool = (void *)qp; } }
          if (c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n);
              c->pt_w[c->pt_n] = ps->w; c->pt_h[c->pt_n] = ps->h; c->pt_f[c->pt_n] = ncol ? cf[0] : (p->has_depth ? 1000u + p->dfmt : 0u); c->pt_open = 1;
              memset(c->pt_fs[c->pt_n], 0, sizeof c->pt_fs[c->pt_n]); }
      } }
    if (hzs) hz_pass_enter(c, hzs, hz_nodep);
    atomic_fetch_add(&g_bars[NVMTL_BARS_PASS], 1);
    if (use_dynr) nvmtl_hz_begin_rendering(c, ps, p, ncol, cf);
    else pvkCmdBeginRenderPass(c->cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    c->in_rp = 1;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) c->fetchview[i] = (i < ncol && cf[i]) ? ps->colview[i] : NULL;
    if (p->pipe) nvmtl_vk_cmd_bind_pipeline(c, p);
    nvmtl_vk_cmd_set_viewport(c, 0, 0, (float)ps->w, (float)ps->h, 0, 1);
    nvmtl_vk_cmd_set_scissor(c, 0, 0, ps->w, ps->h);
    return 0;
}
int nvmtl_vk_cmd_begin_render_ms(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4], uint32_t load, nvk_image *resolve)
{
    nvk_pass ps; memset(&ps, 0, sizeof ps);
    ps.col[0] = img; ps.colview[0] = img->view; ps.colw[0] = img->w; ps.colh[0] = img->h;
    if (resolve) { ps.res[0] = resolve; ps.resview[0] = resolve->view; ps.resw[0] = resolve->w; ps.resh[0] = resolve->h; }
    memcpy(ps.clear[0], clear, 4 * sizeof(float));
    ps.dsview = c->depth_view; ps.clear_depth = 1.0f;
    ps.load = load | ((load & NVMTL_LOAD_DEPTH) ? NVMTL_LOAD_STENCIL : 0u);
    ps.w = img->w; ps.h = img->h;
    return nvmtl_vk_cmd_begin_pass(c, &ps, p);
}

int nvmtl_vk_cmd_retire_view(nvk_cmdbuf *c, void *view)
{
    if (c->nrv == c->caprv) {
        unsigned cap = c->caprv ? c->caprv * 2 : 8;
        void **grown = (void **)realloc(c->rvs, cap * sizeof *grown);
        if (grown) { c->rvs = grown; c->caprv = cap; }
    }
    if (c->nrv < c->caprv) { c->rvs[c->nrv++] = view; return 0; }
    nvlog("vk: apps2 attachment-view list realloc FAILED — view %p destroyed now and its pass REFUSED", view);
    pvkDestroyImageView(g_dev, (VkImageView)view, NULL);
    return -1;
}
static int nvmtl_fmt_stencil(uint32_t f);
static int nvmtl_att_view_get(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t fmt, int a8,
                              uint32_t level, uint32_t slice, uint32_t nlayers, uint32_t vt, void **out)
{
    const int cache = nvmtl_att_view_cache_on() && level <= UINT16_MAX && slice <= UINT16_MAX && nlayers <= UINT16_MAX;
    nvmtl_attv_key k;
    uint32_t base = 0;
    if (cache) {
        memset(&k, 0, sizeof k);
        k.img = (VkImage)img->img; k.fmt = fmt;
        k.level = (uint16_t)level; k.slice = (uint16_t)slice; k.nlayers = (uint16_t)nlayers;
        k.a8 = (uint8_t)a8; k.depth = (uint8_t)(depth != 0); k.vt = (uint8_t)vt;
        base = (nvmtl_attv_hash(&k) & (NVMTL_ATTV_SETS - 1u)) * NVMTL_ATTV_WAYS;
        pthread_mutex_lock(&g_attv_lock);
        for (uint32_t w = 0; w < NVMTL_ATTV_WAYS; w++) {
            nvmtl_attv_ent *e = &g_attv_cache[base + w];
            if (e->used && nvmtl_attv_key_eq(&e->key, &k)) {
                *out = (void *)e->view;
                pthread_mutex_unlock(&g_attv_lock);
                return 0;
            }
        }
        pthread_mutex_unlock(&g_attv_lock);
    }
    void *v = NULL;
    if (depth) {
        VkImageAspectFlags asp = img->fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT
                               : (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (nvmtl_fmt_stencil(img->fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
        VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
            nlayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, (VkFormat)fmt, { 0 }, { asp, level, 1, slice, nlayers } };
        VkImageView vv = VK_NULL_HANDLE;
        VkResult r = pvkCreateImageView(g_dev, &vci, NULL, &vv);
        if (r != VK_SUCCESS) { nvlog("encoder: par1 depth attachment view level %u slices [%u,%u) -> %d — pass REFUSED", level, slice, slice + nlayers, r); return -1; }
        v = (void *)vv;
    } else {
        if (nvmtl_vk_image_view_create_range(img, fmt, a8, level, 1, slice, nlayers, vt, &v)) return -1;
    }
    if (cache) {
        pthread_mutex_lock(&g_attv_lock);
        int free_slot = -1;
        for (uint32_t w = 0; w < NVMTL_ATTV_WAYS; w++) {
            nvmtl_attv_ent *e = &g_attv_cache[base + w];
            if (e->used && nvmtl_attv_key_eq(&e->key, &k)) {
                void *existing = (void *)e->view;
                pthread_mutex_unlock(&g_attv_lock);
                nvmtl_vk_image_view_destroy(v);
                *out = existing;
                return 0;
            }
            if (!e->used && free_slot < 0) free_slot = (int)w;
        }
        if (free_slot >= 0) {
            nvmtl_attv_ent *e = &g_attv_cache[base + (uint32_t)free_slot];
            e->key = k; e->view = (VkImageView)v; e->used = 1;
            atomic_fetch_add_explicit(&g_attv_live, 1u, memory_order_release);
            pthread_mutex_unlock(&g_attv_lock);
            *out = v;
            return 0;
        }
        pthread_mutex_unlock(&g_attv_lock);
    }
    if (nvmtl_vk_cmd_retire_view(c, v)) return -1;
    *out = v;
    return 0;
}
int nvmtl_vk_cmd_attachment_view(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, void **out, uint32_t *w, uint32_t *h)
{
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: apps2 attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    if ((depth || !img->alias_a8) && ((mips <= 1 && layers <= 1) || ((depth || img->mtl_type == 7) && !level && !slice))) {
        if (!img->view) { nvlog("encoder: apps2 attachment image has no view — pass REFUSED"); return -1; }
        if (mips > 1 || layers > 1 || img->mtl_type == 7) { static int said; if (said++ < 4) nvlog("encoder: apps2 a %s attachment at level 0 slice 0 of a %u-level %u-slice image uses the image's own view (as before)", depth ? "depth/stencil" : "3D", mips, layers); }
        *out = img->view; return 0;
    }
    if (depth) { nvlog("encoder: apps2 a depth/stencil attachment at level %u slice %u is not carried — pass REFUSED", level, slice); return -1; }
    if (img->mtl_type == 7 && !(img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u needs 2D_ARRAY_COMPATIBLE, which this image did not get — pass REFUSED", level, slice);
        return -1; }
    if (img->mtl_type == 7 && mips > 1) {
        nvlog("encoder: apps2 a 3D attachment at level %u slice %u of a %u-level volume is not carried (a mip's depth is not `layers`) — pass REFUSED", level, slice, mips);
        return -1; }
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    return nvmtl_att_view_get(c, img, 0, img->fmt, 0, level, slice, 1, vt, out);
}
int nvmtl_vk_cmd_attachment_view_fmt(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t vkfmt, int a8,
                                     void **out, uint32_t *w, uint32_t *h)
{
    if (depth || !vkfmt || vkfmt == img->fmt) return nvmtl_vk_cmd_attachment_view(c, img, depth, level, slice, out, w, h);
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice >= layers) { nvlog("encoder: gl3 format-view attachment level %u slice %u is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, mips, layers); return -1; }
    if (img->mtl_type == 7) { nvlog("encoder: gl3 a format view of a 3D attachment is not carried — pass REFUSED"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    uint32_t vt = img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u;
    if (nvmtl_att_view_get(c, img, 0, vkfmt, a8 == 1 ? 0 : a8, level, slice, 1, vt, out)) return -1;
    static int said; if (said++ < 4) nvlog("encoder: gl3 colour attachment in its VIEW's format %u over a format-%u image", vkfmt, img->fmt);
    return 0;
}
void nvmtl_vk_pipeline_sig(const nvk_pipeline *p, nvk_rtsig *out)
{
    uint32_t rmask; memset(out, 0, sizeof *out);
    out->ncol = nvmtl_rt_shape(p, out->cfmts, &rmask);
    while (out->ncol && !out->cfmts[out->ncol - 1]) out->ncol--;
    out->has_depth = p->has_depth ? 1u : 0u; out->dfmt = p->has_depth ? p->dfmt : 0u; out->samples = p->samples > 1 ? p->samples : 1u; out->view_mask = p->view_mask;
}
int nvmtl_vk_pipeline_compatible(const nvk_rtsig *sig, const nvk_pipeline *p)
{ nvk_rtsig s; nvmtl_vk_pipeline_sig(p, &s); return !memcmp(&s, sig, sizeof s); }

static int nvmtl_fmt_stencil(uint32_t f) { return f >= VK_FORMAT_S8_UINT && f <= VK_FORMAT_D32_SFLOAT_S8_UINT; }
int nvmtl_vk_cmd_attachment_view_n(nvk_cmdbuf *c, nvk_image *img, int depth, uint32_t level, uint32_t slice, uint32_t nlayers,
                                   uint32_t vkfmt, int a8, void **out, uint32_t *w, uint32_t *h)
{
    if (nlayers <= 1 && !(depth && (level || slice || img->layers > 1 || img->mips > 1)))
        return nvmtl_vk_cmd_attachment_view_fmt(c, img, depth, level, slice, vkfmt, a8, out, w, h);
    if (!nlayers) nlayers = 1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    *out = NULL;
    if (level >= mips || slice + nlayers > layers) {
        nvlog("encoder: par1 attachment level %u slices [%u,%u) is outside the image (%u level(s), %u slice(s)) — pass REFUSED", level, slice, slice + nlayers, mips, layers);
        return -1; }
    // A layered colour attachment over a 3D texture's depth planes (Metal renderTargetArrayLength > 1 on a 3D texture; Blender
    // Eevee's volume passes) is a 2D-array view of the 3D image's level 0, which Vulkan allows for an image created
    // 2D_ARRAY_COMPATIBLE (all our 3D colour images, nvmtl_vk_image_create). Other levels have fewer planes than `layers`.
    const int vol_layers = img->mtl_type == 7 && !depth && !level && (img->vkflags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT);
    if (img->mtl_type == 7 && !vol_layers) { nvlog("encoder: par1 a %s 3D attachment is not carried — pass REFUSED", depth ? "depth" : level ? "non-zero-level layered" : "layered (not 2D_ARRAY_COMPATIBLE)"); return -1; }
    *w = img->w >> level ? img->w >> level : 1u; *h = img->h >> level ? img->h >> level : 1u;
    if (depth)
        return nvmtl_att_view_get(c, img, 1, img->fmt, 0, level, slice, nlayers, nlayers > 1 ? 3u : 2u, out);
    uint32_t vt = nlayers > 1 ? (img->mtl_type <= 1 ? 1u : 3u) : (img->mtl_type <= 1 ? 0u : img->mtl_type == 4 ? 4u : 2u);
    return nvmtl_att_view_get(c, img, 0, vkfmt ? vkfmt : img->fmt, a8 == 1 ? 0 : a8, level, slice, nlayers, vt, out);
}
static VkResolveModeFlagBits nvmtl_resolve_mode(uint32_t mtlp1, int stencil)
{
    if (!mtlp1) return VK_RESOLVE_MODE_NONE;
    uint32_t f = mtlp1 - 1;
    VkResolveModeFlagBits m = stencil ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : f == 1 ? VK_RESOLVE_MODE_MIN_BIT : f == 2 ? VK_RESOLVE_MODE_MAX_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    if (stencil && f == 1) { static int said; if (!said++) nvlog("encoder: par1 MTLMultisampleStencilResolveFilterDepthResolvedSample has no Vulkan mode — stencil resolves sample 0"); }
    uint32_t have = stencil ? g_dsr_stencil_modes : g_dsr_depth_modes;
    if (!(have & m)) { static int said; if (said++ < 4) nvlog("encoder: par1 %s resolve mode 0x%x is not offered by this device (0x%x) — sample 0", stencil ? "stencil" : "depth", m, have); m = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
    return m;
}
static VkResult nvmtl_make_render_pass_shape(const nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode, VkRenderPass *out)
{
    if (!pvkCreateRenderPass2) return VK_ERROR_FEATURE_NOT_PRESENT;
    VkSampleCountFlagBits sc = (VkSampleCountFlagBits)(p->samples > 1 ? p->samples : 1);
    int ms = p->samples > 1, anyres = 0;
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask);
    VkAttachmentDescription2 atts[2 * NVMTL_NCOL + 2]; uint32_t n = 0;
    VkAttachmentReference2 cref[NVMTL_NCOL], rref[NVMTL_NCOL];
    VkAttachmentReference2 dref = { VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0 };
    VkAttachmentReference2 drref = dref;
    for (uint32_t i = 0; i < ncol; i++) {
        cref[i] = rref[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0 };
        if (!cf[i]) continue;
        int ld = (load & NVMTL_LOAD_COLOUR(i)) != 0;
        cref[i].attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], sc,
            ld ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            ld ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    if (p->has_depth) {
        int dl = (load & NVMTL_LOAD_DEPTH) != 0, sl = p->has_stencil ? (load & NVMTL_LOAD_STENCIL) != 0 : dl;
        dref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)(p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT), sc,
            dl ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
            sl ? VK_ATTACHMENT_LOAD_OP_LOAD : p->has_stencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            (sl || p->has_stencil) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            (dl || sl) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    for (uint32_t i = 0; ms && i < ncol; i++) {
        if (!cf[i] || !(prm & (1u << i))) continue;
        rref[i].attachment = n; anyres = 1;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)cf[i], VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL };
    }
    VkResolveModeFlagBits dm = VK_RESOLVE_MODE_NONE, sm = VK_RESOLVE_MODE_NONE;
    const uint32_t df = p->dfmt ? p->dfmt : VK_FORMAT_D32_SFLOAT;
    if (ms && p->has_depth && (dmode || smode)) {
        dm = df == VK_FORMAT_S8_UINT ? VK_RESOLVE_MODE_NONE : nvmtl_resolve_mode(dmode, 0);
        sm = p->has_stencil ? nvmtl_resolve_mode(smode, 1) : VK_RESOLVE_MODE_NONE;
        if (dm && sm && dm != sm && !g_dsr_indep) dm = sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        if (p->has_stencil && df != VK_FORMAT_S8_UINT && (!dm || !sm) && !g_dsr_indep_none) { if (!dm) dm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; if (!sm) sm = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; }
        drref.attachment = n;
        atts[n++] = (VkAttachmentDescription2){ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2, NULL, 0, (VkFormat)df, VK_SAMPLE_COUNT_1_BIT,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, dm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_ATTACHMENT_LOAD_OP_DONT_CARE, sm ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    VkSubpassDescriptionDepthStencilResolve dsr = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE, NULL, dm, sm, &drref };
    VkAttachmentReference2 iref2[NVMTL_NCOL];
    const int fetch = nvmtl_fbfetch_on() && ncol;
    for (uint32_t i = 0; fetch && i < ncol; i++) {
        if (cref[i].attachment != VK_ATTACHMENT_UNUSED) cref[i].layout = VK_IMAGE_LAYOUT_GENERAL;
        iref2[i] = (VkAttachmentReference2){ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, NULL, cref[i].attachment, VK_IMAGE_LAYOUT_GENERAL,
                                             cref[i].attachment != VK_ATTACHMENT_UNUSED ? VK_IMAGE_ASPECT_COLOR_BIT : 0 };
    }
    VkSubpassDescription2 sp = { VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, drref.attachment != VK_ATTACHMENT_UNUSED ? (const void *)&dsr : NULL, 0,
        VK_PIPELINE_BIND_POINT_GRAPHICS, p->view_mask, fetch ? ncol : 0, fetch ? iref2 : NULL, ncol, ncol ? cref : NULL, anyres ? rref : NULL, p->has_depth ? &dref : NULL, 0, NULL };
    const VkSubpassDependency2 deps2[3] = {
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0, 0 },
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0, 0 },
        { VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2, NULL, 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT | (p->view_mask ? VK_DEPENDENCY_VIEW_LOCAL_BIT : 0u), 0 } };
    VkRenderPassCreateInfo2 rci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, NULL, 0, n, atts, 1, &sp, fetch ? 3u : 2u, deps2, p->view_mask ? 1u : 0u, p->view_mask ? &p->view_mask : NULL };
    return pvkCreateRenderPass2(g_dev, &rci, NULL, out);
}
typedef struct { uint64_t identity; uint32_t load, prm, dmode, smode, vmask; void *rp; } nvmtl_shape_rp;
static uint64_t g_shape_identity;
static nvmtl_shape_rp *g_srp; static uint32_t g_nsrp, g_csrp;
#define NVMTL_SRP_MAX 65536
static void *nvmtl_rp_shape_variant(nvk_pipeline *p, uint32_t load, uint32_t prm, uint32_t dmode, uint32_t smode)
{
    uint32_t cf[NVMTL_NCOL], rmask, ncol = nvmtl_rt_shape(p, cf, &rmask), keep = 0;
    for (uint32_t i = 0; i < ncol; i++) if (cf[i]) keep |= NVMTL_LOAD_COLOUR(i);
    if (p->has_depth) keep |= NVMTL_LOAD_DEPTH | (p->has_stencil ? NVMTL_LOAD_STENCIL : 0u);
    load &= keep;
    void *rp = NULL;
    pthread_mutex_lock(&g_rpv_lock);
    if (!p->shape_identity) {
        if (g_shape_identity == UINT64_MAX) { pthread_mutex_unlock(&g_rpv_lock); return NULL; }
        p->shape_identity = ++g_shape_identity;
    }
    for (uint32_t i = 0; i < g_nsrp; i++)
        if (g_srp[i].identity == p->shape_identity && g_srp[i].vmask == p->view_mask && g_srp[i].load == load && g_srp[i].prm == prm && g_srp[i].dmode == dmode && g_srp[i].smode == smode) { rp = g_srp[i].rp; break; }
    if (!rp && g_nsrp == g_csrp && g_csrp < NVMTL_SRP_MAX) {
        uint32_t cap = g_csrp ? g_csrp * 2u : 16u;
        nvmtl_shape_rp *gx = (nvmtl_shape_rp *)realloc(g_srp, cap * sizeof *gx);
        if (gx) { g_srp = gx; g_csrp = cap; }
    }
    if (!rp && g_nsrp < g_csrp) {
        VkRenderPass made = VK_NULL_HANDLE;
        VkResult r = nvmtl_make_render_pass_shape(p, load, prm, dmode, smode, &made);
        if (r == VK_SUCCESS) {
            g_srp[g_nsrp++] = (nvmtl_shape_rp){ p->shape_identity, load, prm, dmode, smode, p->view_mask, (void *)made }; rp = (void *)made;
            nvlog("vk: par1 resolve-shape render pass made (%u colour slot(s), %u samples, resolves colour 0x%x of 0x%x, depth filter %d, stencil filter %d, load 0x%x)",
                  ncol, p->samples, prm, rmask, (int)dmode - 1, (int)smode - 1, load);
        } else nvlog("vk: par1 resolve-shape vkCreateRenderPass2 -> %d (%s)", r, pvkCreateRenderPass2 ? "the device refused it" : "vkCreateRenderPass2 not loaded");
    } else if (!rp) nvlog("vk: par1 resolve-shape list full (%u) — this pass is REFUSED", g_nsrp);
    pthread_mutex_unlock(&g_rpv_lock);
    return rp;
}
int nvmtl_vk_image_view_create_range_swz(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, uint32_t baseLayer,
                                         uint32_t layerCount, uint32_t mtl_view_type, const uint8_t mtl_swz[4], void **out_view)
{
    void *v = NULL;
    if (nvmtl_vk_image_view_create_range(img, vkfmt, a8, baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, &v)) return -1;
    pvkDestroyImageView(g_dev, (VkImageView)v, NULL);
    static const VkComponentSwizzle a8map[6] = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ZERO,
                                                 VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
    static const VkComponentSwizzle argbmap[6] = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_G,
                                                   VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_R };   // a8 == 2: ARGB8
    VkComponentSwizzle m[4];
    for (int i = 0; i < 4; i++) {
        uint8_t s = mtl_swz[i] <= 5 ? mtl_swz[i] : (uint8_t)(2 + i);
        m[i] = a8 == 1 ? a8map[s] : a8 == 2 ? argbmap[s] : (VkComponentSwizzle)(s + 1);
    }
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    VkImageViewType vt = mtl_view_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_view_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : (mtl_view_type == 3 || mtl_view_type == 8) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                       : mtl_view_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_view_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_view_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    if (mtl_view_type == 7) layerCount = 1;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, { m[0], m[1], m[2], m[3] },
        { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(swizzle)");
    if (vg < 0) return -1;
    if (vg > 0) {
        uci.usage &= ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT; vci.pNext = &uci; }
    else { uci = (VkImageViewUsageCreateInfo){ VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, NULL,
               (VkImageUsageFlags)(img->usage ? img->usage : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) & ~(VkImageUsageFlags)VK_IMAGE_USAGE_STORAGE_BIT };
           if (uci.usage) vci.pNext = &uci; }
    VkImageView vv = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &vv), "vkCreateImageView(swizzle)");
    *out_view = vv;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_vw_add_ex(&g_vw, vv, vci.image, vci.viewType + 1, vci.subresourceRange.baseArrayLayer, vci.subresourceRange.layerCount, vci.subresourceRange.baseMipLevel, vci.subresourceRange.levelCount); nvmtl_vw_tic_note(vv); pthread_mutex_unlock(&g_sl_lock);
    }
    return 0;
}
int nvmtl_vk_pass_kind(const nvk_pass *ps)
{
    int legacy = ps->col[0] && ps->colview[0] == ps->col[0]->view && !ps->res[0] && !ps->ds && !ps->dsview;
    int allLoad = 1, anyRes = 0, any = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        if (i) legacy = 0;
        any = 1;
        if (!(ps->load & NVMTL_LOAD_COLOUR(i))) allLoad = 0;
        if (ps->res[i]) anyRes = 1;
    }
    if (ps->ds) {
        any = 1;
        if (!(ps->load & NVMTL_LOAD_DEPTH) || (nvmtl_fmt_stencil(ps->ds->fmt) && !(ps->load & NVMTL_LOAD_STENCIL))) allLoad = 0;
    }
    if (ps->dres || ps->layers > 1) { legacy = 0; anyRes |= ps->dres != NULL; }
    if (legacy) return 0;
    if (!any || (allLoad && !anyRes)) return 1;
    return 2;
}
#define NVMTL_NSHAPE 32
static struct { nvk_rtsig k; uint32_t rmask; nvk_pipeline p; } g_shapes[NVMTL_NSHAPE]; static uint32_t g_nshapes;
int nvmtl_vk_cmd_empty_pass(nvk_cmdbuf *c, const nvk_pass *ps)
{
    nvk_rtsig k; memset(&k, 0, sizeof k); uint32_t rmask = 0, samples = 0;
    for (uint32_t i = 0; i < NVMTL_NCOL; i++) {
        if (!ps->col[i]) continue;
        uint32_t s = ps->col[i]->samples > 1 ? ps->col[i]->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        uint32_t vf = ps->colfmt[i] ? ps->colfmt[i] : ps->col[i]->fmt;
        samples = s; k.cfmts[i] = vf; k.ncol = i + 1;
        if (ps->res[i]) { uint32_t rf = ps->resfmt[i] ? ps->resfmt[i] : ps->res[i]->fmt;
            if (s > 1 && rf != vf) { nvlog("encoder: emptyfmt a pass with no draws resolves format %u into format %u — REFUSED (Vulkan and Metal both require one format)", vf, rf); return -1; }
            rmask |= 1u << i; }
    }
    if (ps->ds) {
        uint32_t s = ps->ds->samples > 1 ? ps->ds->samples : 1u;
        if (samples && s != samples) { nvlog("encoder: apps2 a pass with no draws mixes %u- and %u-sample attachments — REFUSED", samples, s); return -1; }
        samples = s; k.has_depth = 1; k.dfmt = ps->ds->fmt;
    }
    k.samples = samples ? samples : 1u;
    if (k.samples == 1) rmask = 0;
    pthread_mutex_lock(&g_rpv_lock);
    nvk_pipeline *p = NULL;
    for (uint32_t i = 0; i < g_nshapes; i++) if (!memcmp(&g_shapes[i].k, &k, sizeof k) && g_shapes[i].rmask == rmask) { p = &g_shapes[i].p; break; }
    if (!p && g_nshapes < NVMTL_NSHAPE) {
        nvk_pipeline *q = &g_shapes[g_nshapes].p; memset(q, 0, sizeof *q);
        q->ncol = k.ncol; memcpy(q->cfmts, k.cfmts, sizeof q->cfmts); q->cfmt = k.cfmts[0];
        q->has_depth = (int)k.has_depth; q->dfmt = k.dfmt; q->has_stencil = (uint32_t)nvmtl_fmt_stencil(k.dfmt); q->samples = k.samples; q->rmask = rmask;
        VkRenderPass made = VK_NULL_HANDLE; VkResult r = nvmtl_make_render_pass(q, 0, &made);
        if (r == VK_SUCCESS) { q->rp = (void *)made; g_shapes[g_nshapes].k = k; g_shapes[g_nshapes].rmask = rmask; g_nshapes++; p = q; }
        else nvlog("encoder: apps2 empty-pass vkCreateRenderPass -> %d", r);
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (!p) { static int said; if (!said++) nvlog("encoder: apps2 no empty pass for this shape (%u kept) — its clears and resolves are NOT applied", g_nshapes); return -1; }
    if (nvmtl_vk_cmd_begin_pass(c, ps, p)) return -1;
    nvmtl_vk_cmd_end_render(c);
    return 0;
}
int nvmtl_vk_cmd_begin_render(nvk_cmdbuf *c, nvk_image *img, nvk_pipeline *p, const float clear[4])
{ return nvmtl_vk_cmd_begin_render_ex(c, img, p, clear, 0); }
#define NVMTL_DYN_VIEWPORT (1u << 0)
#define NVMTL_DYN_SCISSOR  (1u << 1)
#define NVMTL_DYN_TOPOLOGY (1u << 2)
#define NVMTL_DYN_CULL    (1u << 3)
#define NVMTL_DYN_BLEND   (1u << 4)
void nvmtl_vk_cmd_set_viewport(nvk_cmdbuf *c, float x, float y, float w, float h, float zn, float zf)
{
    /* Vulkan requires minDepth/maxDepth in [0,1] and NVK asserts it (nvk_emit_viewport "0.0 <= zmin && zmin <= 1.0");
       Apple GPUs take any value. 1.10 crash reports (10-11, RTX 4060): mediaanalysisd's Live Text draw aborted there on
       every run. The !(>=) form also sends NaN to Metal's defaults, 0 and 1. */
    if (!(zn >= 0.0f)) zn = 0.0f; else if (zn > 1.0f) zn = 1.0f;
    if (!(zf >= 0.0f)) zf = isnan(zf) ? 1.0f : 0.0f; else if (zf > 1.0f) zf = 1.0f;
    VkViewport vp = { x, y + h, w, -h, zn, zf };
    if ((c->dyn_valid & NVMTL_DYN_VIEWPORT) && !memcmp(&c->dyn_viewport, &vp, sizeof vp)) return;
    pvkCmdSetViewport(c->cb, 0, 1, &vp);
    c->dyn_viewport = vp; c->dyn_valid |= NVMTL_DYN_VIEWPORT;
}
static void nvmtl_vk_zero_dummies(void)
{
    static int done;
    if (done) return;
    done = 1;
    nvk_image *imgs[6] = { &g_dummyImg, g_dummyStex.view ? &g_dummyStex : NULL, g_dummyStexArray.view ? &g_dummyStexArray : NULL,
                           g_dummyStex3D.view ? &g_dummyStex3D : NULL, g_dummyStexCube.view ? &g_dummyStexCube : NULL, g_dummyStexCubeArray.view ? &g_dummyStexCubeArray : NULL };
    VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, g_qfam };
    if (pvkCreateCommandPool(g_dev, &cpci, NULL, &pool) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateCommandPool failed; an unbound texture still samples uninitialised memory"); return; }
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    if (pvkAllocateCommandBuffers(g_dev, &cbai, &cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkAllocateCommandBuffers failed; an unbound texture still samples uninitialised memory"); return; }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkBeginCommandBuffer failed; an unbound texture still samples uninitialised memory"); return; }
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkClearColorValue zero; memset(&zero, 0, sizeof zero);
    for (int k = 0; k < 6; k++) {
        if (!imgs[k] || !imgs[k]->img) continue;
        VkImageLayout fin = (imgs[k] == &g_dummyImg) ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
        VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, imgs[k]->layers > 1 ? imgs[k]->layers : 1 };
        VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
        pvkCmdClearColorImage(cb, (VkImage)imgs[k]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        VkImageMemoryBarrier toFin = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, fin,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)imgs[k]->img, range };
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &toFin);
        imgs[k]->layout = (uint32_t)fin;
    }
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkEndCommandBuffer failed; an unbound texture still samples uninitialised memory"); return; }
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (pvkCreateFence(g_dev, &fci, NULL, &fence) != VK_SUCCESS) { nvlog("vk: dummy zero-fill SKIPPED — vkCreateFence failed; an unbound texture still samples uninitialised memory"); return; }
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    VkResult sr = pvkQueueSubmit(g_queue, 1, &si, fence);
    if (sr != VK_SUCCESS) { nvlog("vk: dummy zero-fill FAILED — vkQueueSubmit -> %d; an unbound texture still samples uninitialised memory", sr); pvkDestroyFence(g_dev, fence, NULL); return; }
    VkResult wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, 2000000000ull);
    nvmtl_fence_put(fence);
    if (wr != VK_SUCCESS) { nvlog("vk: dummy zero-fill did not complete — vkWaitForFences -> %d; an unbound texture may still sample uninitialised memory", wr); return; }
    nvlog("vk: dummy images ZEROED and transitioned (sampled -> SHADER_READ_ONLY_OPTIMAL%s) — a declared-but-unbound texture now reads opaque black, not uninitialised VRAM",
          g_dummyStex.view ? ", storage -> GENERAL" : "; no storage dummy");
}

int nvmtl_vk_cmd_clear_image(nvk_cmdbuf *c, nvk_image *img, const float clear[4])
{
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &toDst);
    VkClearColorValue cv; nvmtl_clear_colour(&cv, img->fmt, clear);
    hz_state *hzs = nvmtl_hz_mode() > 0 && !c->in_rp ? hz_get(c->cb, 1) : NULL;
    if (hzs) hzs->arm_any = 1;
    pvkCmdClearColorImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
    if (hzs) { hz_ent e = hz_key_image(img, 1); e.src = HZS_CLEAR; hz_append(hzs, &e); hz_close_region(hzs); hzs->debt = 1; HZC(HZC_CLEAR); }
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &toSrc);
    img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    return 0;
}

/*
 * Stencil export ([[stencil]] fragment output) on hardware without it. NVIDIA GPUs cannot export stencil from a fragment
 * shader (NVIDIA's own drivers expose neither GL_ARB_ nor VK_EXT_shader_stencil_export), but Metal guarantees it and
 * apps rely on it: Blender's Metal backend hard-codes it, and Eevee classifies its G-buffer with it, so every lit
 * surface rendered black (#152). The translator turns the export into "discard unless (value & bit)", the bit pushed at
 * offset 160; a draw is then replayed the way Blender itself does where export is missing: once with reference 0 (which
 * clears the write-masked bits, and writes colour and depth as the draw would), then once per write-mask bit, with only
 * that bit writable, that bit as the reference, and depth writes off.
 */
#define NVMTL_SEMU_DRAW(c, DRAW) do { \
    if ((c)->skip_group) break; \
    if (!(c)->semu_layout) { if (g_cbuf_stats) nvmtl_uniform_cbuf_stats_draw(c); DRAW; break; } \
    uint32_t z_ = 0; const uint32_t m_ = (c)->st_wmask[0] | (c)->st_wmask[1]; \
    pvkCmdPushConstants((c)->cb, (VkPipelineLayout)(c)->semu_layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4, &z_); \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0); \
    if (g_cbuf_stats) nvmtl_uniform_cbuf_stats_draw(c); DRAW; \
    if (m_) { pvkCmdSetDepthWriteEnable((c)->cb, VK_FALSE); \
        for (uint32_t b_ = 1; b_ <= 0x80u; b_ <<= 1) { if (!(m_ & b_)) continue; \
            pvkCmdPushConstants((c)->cb, (VkPipelineLayout)(c)->semu_layout, VK_SHADER_STAGE_FRAGMENT_BIT, NVMTL_STENCIL_EMU_OFFSET, 4, &b_); \
            pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_wmask[0] & b_); \
            pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_wmask[1] & b_); \
            pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_AND_BACK, b_); \
            if (g_cbuf_stats) nvmtl_uniform_cbuf_stats_draw(c); DRAW; } \
        pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_wmask[0]); \
        pvkCmdSetStencilWriteMask((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_wmask[1]); \
        pvkCmdSetDepthWriteEnable((c)->cb, (c)->depth_write ? VK_TRUE : VK_FALSE); } \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_FRONT_BIT, (c)->st_ref[0]); \
    pvkCmdSetStencilReference((c)->cb, VK_STENCIL_FACE_BACK_BIT, (c)->st_ref[1]); \
} while (0)
/*
 * Metal orders [[color(n)]] reads per pixel between the primitives of one draw: a fragment reads what every earlier
 * triangle of the same draw wrote there. An input attachment read here is not ordered within a draw, and NVK has neither
 * rasterization-order attachment access nor fragment shader interlock. Core Animation draws a text cell's background, its
 * glyph and the cursor in one draw, so a later triangle could read the pixel before the erase landed and put the old
 * cursor's edge back (a one-pixel line left in Terminal). Small triangle-list draws whose pipeline reads the attachments
 * are drawn one triangle (and instance) at a time behind the same by-region barrier used between draws. Draws over
 * NVMTL_FETCH_SPLIT_MAX triangles (default 256; a game's full-screen blend) stay whole: splitting them would cost far more
 * than the ordering is worth there. NVMTL_FETCH_UNORDERED=1 draws every one whole.
 */
static int nvmtl_fetch_split(nvk_cmdbuf *c, uint32_t count, uint32_t instances)
{
    static int unordered = -1, maxTris = -1;
    if (unordered < 0) { const char *e = getenv("NVMTL_FETCH_UNORDERED"); unordered = e && e[0] == '1'; }
    if (maxTris < 0) { const char *e = getenv("NVMTL_FETCH_SPLIT_MAX"); maxTris = e ? atoi(e) : 256; if (maxTris < 0) maxTris = 0; }
    if (!c->fetch_draw || unordered) return 0;
    if (c->topo != 3) {
        static int said; if (said++ < 2) nvlog("vk: framebuffer fetch draw of MTLPrimitiveType %u is drawn whole - "
                                               "overlapping primitives in it can read stale colour", c->topo);
        return 0;
    }
    const uint64_t tris = (uint64_t)(count / 3) * instances;
    if (tris > (uint64_t)maxTris) {
        static int said2; if (said2++ < 2) nvlog("vk: framebuffer fetch draw of %llu triangles drawn whole (split limit %d)",
                                                 (unsigned long long)tris, maxTris);
        return 0;
    }
    return count > 3 || instances > 1;
}
int nvmtl_vk_cmd_draw(nvk_cmdbuf *c, uint32_t first, uint32_t count, uint32_t instances, uint32_t baseInstance)
{
    if (c->nobind || !count) return 0;
    const uint32_t n = instances ? instances : 1;
    if (nvmtl_fetch_split(c, count, n)) {
        for (uint32_t k = 0; k < n; k++) for (uint32_t i = 0; i + 3 <= count; i += 3) {
            if (k || i) nvmtl_fetch_barrier(c);
            NVMTL_SEMU_DRAW(c, pvkCmdDraw(c->cb, 3, 1, first + i, baseInstance + k));
        }
        return 1;
    }
    NVMTL_SEMU_DRAW(c, pvkCmdDraw(c->cb, count, n, first, baseInstance));
    return 1;
}
void nvmtl_vk_cmd_set_scissor(nvk_cmdbuf *c, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
    VkRect2D r = { { x, y }, { w, h } };
    if ((c->dyn_valid & NVMTL_DYN_SCISSOR) && !memcmp(&c->dyn_scissor, &r, sizeof r)) return;
    pvkCmdSetScissor(c->cb, 0, 1, &r);
    c->dyn_scissor = r; c->dyn_valid |= NVMTL_DYN_SCISSOR;
}
void nvmtl_vk_cmd_bind_pipeline(nvk_cmdbuf *c, nvk_pipeline *p) {
    p = nvmtl_uniform_cbuf_pick(c, p);
    if (p->pipe && c->graphics_pipeline == p->pipe) return;
    pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, (VkPipeline)p->pipe);
    c->graphics_pipeline = p->pipe;
    c->dyn_vb_stride_valid = 0;   /* static-stride pipelines replace the dynamic strides; buffers and offsets stay */
    if (!p->has_depth) c->dyn_valid &= ~(NVMTL_DYN_DEPTH | NVMTL_DYN_STENCIL | NVMTL_DYN_DEPTH_BOUNDS);
    else if (!p->has_stencil) c->dyn_valid &= ~NVMTL_DYN_STENCIL;
    if (p->db_dyn) {
        pvkCmdSetDepthBoundsTestEnable(c->cb, c->db_on ? VK_TRUE : VK_FALSE);
        pvkCmdSetDepthBounds(c->cb, c->db_on ? c->db_lo : 0.0f, c->db_on ? c->db_hi : 1.0f);
        c->dyn_db_on = c->db_on ? 1u : 0u; c->dyn_db_lo = c->db_on ? c->db_lo : 0.0f; c->dyn_db_hi = c->db_on ? c->db_hi : 1.0f;
        c->dyn_valid |= NVMTL_DYN_DEPTH_BOUNDS;
    } else {
        c->dyn_valid &= ~NVMTL_DYN_DEPTH_BOUNDS;
    }
}
int nvmtl_vk_cmd_set_topology(nvk_cmdbuf *c, unsigned mtlType) {
    static const VkPrimitiveTopology map[5] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    if (c->nobind) return 0;
    if (mtlType > 4) { static int said; if (said++ < 4) nvlog("G14 draw: unknown MTLPrimitiveType %u — NOT drawn", mtlType); return -1; }
    if (mtlType < 3 && !g_topo_any) { static int said2; if (said2++ < 4) nvlog("G14 draw: point/line primitives need "
        "dynamicPrimitiveTopologyUnrestricted, which this device does not report — NOT drawn (was: rasterised as triangles)"); return -1; }
    c->topo = mtlType;
    const uint32_t restart = (mtlType == 2 || mtlType == 4) && !c->restart_off ? VK_TRUE : VK_FALSE;
    if ((c->dyn_valid & NVMTL_DYN_TOPOLOGY) && c->dyn_topology == map[mtlType] && c->dyn_restart == restart) return 0;
    pvkCmdSetPrimitiveTopology(c->cb, map[mtlType]);
    pvkCmdSetPrimitiveRestartEnable(c->cb, restart);
    c->dyn_topology = map[mtlType]; c->dyn_restart = restart; c->dyn_valid |= NVMTL_DYN_TOPOLOGY;
    if (mtlType != 3) { static int told[5]; if (!told[mtlType]++) nvlog("G14 first draw of MTLPrimitiveType %u in this process", mtlType); }
    return 0;
}
int nvmtl_vk_cmd_vertex_inputs(nvk_cmdbuf *c, const nvk_pipeline *p, const uint32_t *vstride, uint32_t vset)
{
    if (c->nobind || !p || !p->vin_mask) return 0;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t i = 0; i < NVMTL_NVIN; i++) if (p->vin_mask & (1u << i)) {
        nvmtl_slot *sl = t ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h) { static int said; if (said++ < 8) nvlog("G16 draw: the pipeline fetches vertex "
            "attributes from buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        VkBuffer b = (VkBuffer)sl->h; VkDeviceSize off = sl->off;
        const uint32_t bit = 1u << i;
        const int same = (c->dyn_vb_valid & bit) && c->dyn_vb[i] == (void *)b && c->dyn_vb_off[i] == off;
        if (!p->vin_dyn) {
            if (same) continue;
            pvkCmdBindVertexBuffers(c->cb, i, 1, &b, &off);
            c->dyn_vb[i] = (void *)b; c->dyn_vb_off[i] = off; c->dyn_vb_valid |= bit; c->dyn_vb_stride_valid &= ~bit;
            continue;
        }
        VkDeviceSize st = p->vin_stride[i];
        if (p->vin_dyn & (1u << i)) {
            if (!vstride || !(vset & (1u << i))) { static int said; if (said++ < 8) nvlog("apps-dyn draw: buffer index %u has a dynamic stride "
                "(MTLBufferLayoutStrideDynamic) and no attributeStride was set there — NOT drawn", i); return -1; }
            st = vstride[i];
            if (st > g_lim.maxVertexInputBindingStride) { static int said; if (said++ < 8) nvlog("apps-dyn draw: attributeStride %llu at "
                "buffer index %u is past maxVertexInputBindingStride %u — NOT drawn", (unsigned long long)st, i, g_lim.maxVertexInputBindingStride); return -1; }
        }
        if (same && (c->dyn_vb_stride_valid & bit) && c->dyn_vb_stride[i] == st) continue;
        pvkCmdBindVertexBuffers2(c->cb, i, 1, &b, &off, NULL, &st);
        c->dyn_vb[i] = (void *)b; c->dyn_vb_off[i] = off; c->dyn_vb_stride[i] = st;
        c->dyn_vb_valid |= bit; c->dyn_vb_stride_valid |= bit;
    }
    return 0;
}
void nvmtl_vk_cmd_set_cull(nvk_cmdbuf *c, int mode)
{
    int m = mode & 3;
    const uint32_t cull = m == 1 ? VK_CULL_MODE_FRONT_BIT : m == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    const uint32_t front = (mode & 4) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if ((c->dyn_valid & NVMTL_DYN_CULL) && c->dyn_cull == cull && c->dyn_front == front) return;
    pvkCmdSetCullMode(c->cb, cull);
    pvkCmdSetFrontFace(c->cb, front);
    c->dyn_cull = cull; c->dyn_front = front; c->dyn_valid |= NVMTL_DYN_CULL;
}
// An index offset at or past the end of the index buffer: Vulkan's whole-size bind then underflows to a range over
// 4 GB and NVK's assert aborted the app (1.13 crash report, a video app drawing through OpenGL). Metal treats such a draw
// as invalid; it is skipped here and logged once.
static int nvmtl_index_range_ok(const nvk_buffer *idx, size_t offset)
{
    if (idx && idx->buf && offset < idx->size && idx->size - offset <= 0xffffffffull) return 1;
    static int told; if (!told++) nvlog("draw: index offset %zu outside its %llu-byte buffer - draw skipped", offset,
                                        (unsigned long long)(idx ? idx->size : 0));
    return 0;
}
// The index binding is command-buffer state, kept across pipelines and render passes; Metal passes it with every draw.
static void nvmtl_bind_index(nvk_cmdbuf *c, const nvk_buffer *idx, size_t offset, int is32)
{
    const uint32_t type = is32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (c->dyn_ib == idx->buf && c->dyn_ib_off == offset && c->dyn_ib_type == type) return;
    pvkCmdBindIndexBuffer(c->cb, (VkBuffer)idx->buf, offset, (VkIndexType)type);
    c->dyn_ib = idx->buf; c->dyn_ib_off = offset; c->dyn_ib_type = type;
}
int nvmtl_vk_cmd_draw_indexed(nvk_cmdbuf *c, nvk_buffer *idx, size_t offset, uint32_t count, int is32,
                               uint32_t instances, int32_t baseVertex, uint32_t baseInstance)
{
    if (!count || !nvmtl_index_range_ok(idx, offset)) return 0;
    nvmtl_bind_index(c, idx, offset, is32);
    if (c->nobind) return 0;
    const uint32_t n = instances ? instances : 1;
    if (nvmtl_fetch_split(c, count, n)) {
        for (uint32_t k = 0; k < n; k++) for (uint32_t i = 0; i + 3 <= count; i += 3) {
            if (k || i) nvmtl_fetch_barrier(c);
            NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexed(c->cb, 3, 1, i, baseVertex, baseInstance + k));
        }
        return 1;
    }
    NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexed(c->cb, count, n, 0, baseVertex, baseInstance));
    return 1;
}

void nvmtl_vk_cmd_set_blend_color(nvk_cmdbuf *c, const float rgba[4])
{
    if ((c->dyn_valid & NVMTL_DYN_BLEND) && !memcmp(c->dyn_blend, rgba, 4 * sizeof *rgba)) return;
    pvkCmdSetBlendConstants(c->cb, rgba);
    memcpy(c->dyn_blend, rgba, 4 * sizeof *rgba); c->dyn_valid |= NVMTL_DYN_BLEND;
}
void nvmtl_vk_cmd_set_stencil_ref(nvk_cmdbuf *c, uint32_t front, uint32_t back)
{
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_STENCIL_REF)
        && c->dyn_st_ref[0] == front && c->dyn_st_ref[1] == back) return;
    c->st_ref[0] = front; c->st_ref[1] = back;
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_FRONT_BIT, front);
    pvkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_BACK_BIT, back);
    c->dyn_st_ref[0] = front; c->dyn_st_ref[1] = back;
    c->dyn_valid |= NVMTL_DYN_STENCIL_REF;
}
void nvmtl_vk_cmd_set_stencil(nvk_cmdbuf *c, int enable, const uint32_t *f, const uint32_t *b)
{
    const uint32_t en = enable ? 1u : 0u;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_STENCIL) && c->dyn_st_en == en
        && !memcmp(c->dyn_st_f, f, sizeof c->dyn_st_f) && !memcmp(c->dyn_st_b, b, sizeof c->dyn_st_b)) return;
    const uint32_t *o[2] = { f, b }; const VkStencilFaceFlags face[2] = { VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT };
    pvkCmdSetStencilTestEnable(c->cb, en ? VK_TRUE : VK_FALSE);
    for (int i = 0; i < 2; i++) {
        pvkCmdSetStencilOp(c->cb, face[i], (VkStencilOp)o[i][1], (VkStencilOp)o[i][3], (VkStencilOp)o[i][2], (VkCompareOp)o[i][0]);
        pvkCmdSetStencilCompareMask(c->cb, face[i], o[i][4]);
        pvkCmdSetStencilWriteMask(c->cb, face[i], o[i][5]);
        c->st_wmask[i] = en ? o[i][5] : 0;
    }
    c->dyn_st_en = en;
    memcpy(c->dyn_st_f, f, sizeof c->dyn_st_f);
    memcpy(c->dyn_st_b, b, sizeof c->dyn_st_b);
    c->dyn_valid |= NVMTL_DYN_STENCIL;
}
// Returns -1 when the device has no depthBounds feature and the test was asked for; the caller says so once.
// Vulkan needs the range inside [0, 1] without VK_EXT_depth_range_unrestricted; a stored depth is in that range
// anyway, so clamping keeps the test's answer.
int nvmtl_vk_cmd_set_depth_bounds(nvk_cmdbuf *c, int on, float lo, float hi)
{
    if (!g_depth_bounds) return on ? -1 : 0;
    lo = !(lo > 0.0f) ? 0.0f : lo > 1.0f ? 1.0f : lo;
    hi = !(hi < 1.0f) ? 1.0f : hi < 0.0f ? 0.0f : hi;
    const uint32_t don = on ? 1u : 0u;
    const float dlo = don ? lo : 0.0f, dhi = don ? hi : 1.0f;
    c->db_on = on ? 1 : 0; c->db_lo = lo; c->db_hi = hi;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_DEPTH_BOUNDS) && c->dyn_db_on == don
        && !memcmp(&c->dyn_db_lo, &dlo, sizeof dlo) && !memcmp(&c->dyn_db_hi, &dhi, sizeof dhi)) return 0;
    pvkCmdSetDepthBoundsTestEnable(c->cb, don ? VK_TRUE : VK_FALSE);
    pvkCmdSetDepthBounds(c->cb, dlo, dhi);
    c->dyn_db_on = don; c->dyn_db_lo = dlo; c->dyn_db_hi = dhi;
    c->dyn_valid |= NVMTL_DYN_DEPTH_BOUNDS;
    return 0;
}
void nvmtl_vk_cmd_set_depth_bias(nvk_cmdbuf *c, float constant, float slope, float clamp)
{
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_DEPTH_BIAS)
        && !memcmp(&c->dyn_bias_const, &constant, sizeof constant)
        && !memcmp(&c->dyn_bias_slope, &slope, sizeof slope)
        && !memcmp(&c->dyn_bias_clamp, &clamp, sizeof clamp)) return;
    pvkCmdSetDepthBiasEnable(c->cb, constant != 0.0f || slope != 0.0f);
    pvkCmdSetDepthBias(c->cb, constant, clamp, slope);
    c->dyn_bias_const = constant; c->dyn_bias_slope = slope; c->dyn_bias_clamp = clamp;
    c->dyn_valid |= NVMTL_DYN_DEPTH_BIAS;
}
void nvmtl_vk_cmd_set_line_width(nvk_cmdbuf *c, float w)
{
    if (!g_wide) return;
    float px = !(w >= 1.0f) ? 1.0f : w > 64.0f ? 64.0f : (float)(int)(w + 0.5f);
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_LINE_WIDTH)
        && !memcmp(&c->dyn_line_width, &px, sizeof px)) return;
    pvkCmdSetLineWidth(c->cb, px);
    c->dyn_line_width = px;
    c->dyn_valid |= NVMTL_DYN_LINE_WIDTH;
}

int nvmtl_vk_fill_buffer(nvk_queue *q, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_fill_buffer(&c, b, offset, size, value)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c);
static void nvmtl_counter_retire(nvk_cmdbuf *c);
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset);
static int g_pt_left; static uint64_t g_pt_seq;
void nvmtl_vk_pt_note(nvk_cmdbuf *c, uint32_t fs)
{
    if (!c || !c->pt_open || !c->pt_pool || c->pt_n >= 128 || !fs) return;
    for (unsigned k = 0; k < 4; k++) { if (c->pt_fs[c->pt_n][k] == fs) return; if (!c->pt_fs[c->pt_n][k]) { c->pt_fs[c->pt_n][k] = fs; return; } }
}
int nvmtl_pt_armed(void)
{
    static uint64_t next; uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (g_pt_left <= 0 && now >= next) { next = now + 250000000ull;
        if (access(NVMTL_DEVTMP("/tmp/nvmtl-passtime-request"), F_OK) == 0) { unlink(NVMTL_DEVTMP("/tmp/nvmtl-passtime-request")); g_pt_left = 400; nvlog("passtime: ARMED for 400 passes"); } }
    return g_pt_left > 0;
}
void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c) {
    const int was_dyn = c->hz_dyn;
    if (was_dyn) { pvkCmdEndRendering(c->cb); c->hz_dyn = 0; } else pvkCmdEndRenderPass(c->cb);
    nvmtl_order_barrier_tracked(c, was_dyn);
    nvmtl_dwit_mark(c, 0x8000u | (c->fx.total & 0x7FFFu));   // a render pass end: marked, not counted as a dispatch
    c->in_rp = 0; nvmtl_hz_pass_exit(c);
    nvmtl_render_shadow *shadow = c->active_render_shadows;
    c->active_render_shadows = NULL;
    for (; shadow; shadow = shadow->active_next) {
        nvk_image *image = shadow->target;
        if (nvmtl_vk_cmd_copy_image(c, &shadow->image, 0, 0, image, 0, 0, image->w, image->h))
            nvlog("feedback attachment: GPU copy back FAILED (%ux%u)", image->w, image->h);
    }
    if (c->pt_open && c->pt_pool) { pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->pt_pool, 2 * c->pt_n + 1); c->pt_n++; c->pt_open = 0; g_pt_left--; }
    (void)nvmtl_counter_flush(c); }

static void nvmtl_cmd_retire(nvk_cmdbuf *c)
{
    nvmtl_fcopy_release(c);
    nvmtl_counter_retire(c);
    nvmtl_vk_cmd_retire_occlusion(c);
    if (c->timing_pool) {
        nvmtl_tspool_push((VkQueryPool)c->timing_pool);
        c->timing_pool = NULL;
    }
    for (unsigned i = 0; i < c->nfb; i++) pvkDestroyFramebuffer(g_dev, (VkFramebuffer)c->fbs[i], NULL);
    free(c->fbs); c->fbs = NULL; c->nfb = c->capfb = 0; c->fb = NULL;
    for (unsigned i = 0; i < c->nrv; i++) { nvmtl_fb_cache_drop_view(c->rvs[i]); pvkDestroyImageView(g_dev, (VkImageView)c->rvs[i], NULL); }
    free(c->rvs); c->rvs = NULL; c->nrv = c->caprv = 0;
    if (c->ndcache || c->nsets) {
        pthread_mutex_lock(&g_desc_lock);
        if (c->ndcache) nvmtl_dcache_release_locked(c);
        if (c->nsets) nvmtl_sets_put_locked(c->sets, c->nsets);
        pthread_mutex_unlock(&g_desc_lock);
    }
    free(c->sets); c->sets = NULL; c->nsets = c->capsets = 0; c->nobind = 0; c->skipped = 0;
    nvmtl_render_shadow *shadow = c->render_shadows;
    while (shadow) {
        nvmtl_render_shadow *next = shadow->next;
        nvmtl_vk_image_destroy(&shadow->image); free(shadow); shadow = next;
    }
    c->render_shadows = c->active_render_shadows = NULL;
    c->fetch_last_set = NULL;   // freed with the sets above
    nvmtl_bindtable_free((nvmtl_bindtable *)c->table); c->table = NULL;
    nvmtl_address_page *page = c->address_pages;
    const int keep = nvmtl_keep_verdict(c->wseq);
    // A page is reused or destroyed only once the queue has completed the highest submit that referenced it
    // (nvmtl_page_life.h). On the ordinary path that is this command buffer's own submit, already completed by the
    // fence wait above, so the page goes straight on; a page a later submit still reads cools until that completes.
    const uint64_t finished = __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE);
    uint64_t released = 0;
    while (page) { nvmtl_address_page *next = page->next; page->next = NULL;
        if (keep < 0) { page = next; continue; }   // a lost witness leaks the page, as before
        pthread_mutex_lock(&g_pl_lock); const int now = nvmtl_pl_release(&g_pl, &page->life, finished, keep > 0); released = g_pl.retired; pthread_mutex_unlock(&g_pl_lock);
        if (now && !(keep > 0 && nvmtl_keep_page_push(page))) { nvmtl_vk_buffer_destroy(&page->buffer); free(page); }
        page = next; }
    if (released && (released & 0xFFF) == 0) nvmtl_pl_census_log();
    c->address_pages = NULL; c->address_count = 0;
    if (c->cb && c->pool) {
        VkCommandBuffer cb = (VkCommandBuffer)c->cb;
        pvkFreeCommandBuffers(g_dev, (VkCommandPool)c->pool, 1, &cb);
        if (keep == 0 && nvmtl_keep_on()) { pthread_mutex_lock(&g_keep_lock); g_keep_pool_unproven++; pthread_mutex_unlock(&g_keep_lock); }
        if (keep >= 0 && !(keep > 0 && nvmtl_keep_pool_push((VkCommandPool)c->pool))) pvkDestroyCommandPool(g_dev, (VkCommandPool)c->pool, NULL);
        c->cb = NULL; c->pool = NULL;
    }
}

int nvmtl_vk_cmd_abandon(nvk_cmdbuf *c)
{
    if (g_state != 1 || !c || !c->cb) return 0;
    nvmtl_life_abandon();
    nvmtl_hz_forget((VkCommandBuffer)c->cb);
    nvmtl_cmd_retire(c);
    return 0;
}

static pthread_mutex_t nvmtl_submit_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
void (*nvmtl_pre_submit_hook)(void);
void (*nvmtl_pre_release_hook)(void *);
typedef struct { nvk_cmdbuf cb; unsigned begun, n, fills, copies, nhold; unsigned long long bytes; void *hold[4]; } nvmtl_prologue;
static __thread nvmtl_prologue *g_pre_cur;
static _Atomic unsigned long long g_pre_subs, g_pre_copies, g_pre_fills, g_pre_bytes, g_pre_fail;
static int nvmtl_prologue_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_PRESUBMIT_PROLOGUE"); on = !(e && e[0] == '0');
        nvlog("vk: pre-submit prologue %s (NVMTL_PRESUBMIT_PROLOGUE=%s)", on ? "ON - managed uploads and zero fills ride the submit they serve"
              : "OFF - every managed upload is its own submit, as before b78", e ? e : "unset");
    }
    return on;
}
int nvmtl_vk_pre_open(void)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || p->nhold >= sizeof p->hold / sizeof p->hold[0]) return 0;
    if (!p->begun) {
        if (nvmtl_vk_cmd_begin(NULL, &p->cb)) { g_pre_fail++; nvlog("vk: pre-submit prologue begin FAILED - this flush submits on its own"); return 0; }
        p->begun = 1;
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    return 1;
}
int nvmtl_vk_pre_copy(nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !src || !dst) return -1;
    if (!size) return 0;
    if (srcOff > src->size || size > src->size - srcOff || dstOff > dst->size || size > dst->size - dstOff) return -1;
    if (p->fills && !p->copies) {
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT };
        pvkCmdPipelineBarrier(p->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(p->cb.cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    p->n++; p->copies++; p->bytes += size;
    return 0;
}
int nvmtl_vk_pre_fill(nvk_buffer *b, size_t offset, size_t size, uint32_t word)
{
    nvmtl_prologue *p = g_pre_cur;
    if (!p || !p->begun || !b) return -1;
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    pvkCmdFillBuffer(p->cb.cb, (VkBuffer)b->buf, offset, size, word);
    p->n++; p->fills++; p->bytes += size;
    return 0;
}
void nvmtl_vk_pre_hold(void *retained)
{
    nvmtl_prologue *p = g_pre_cur;
    if (p && retained && p->nhold < sizeof p->hold / sizeof p->hold[0]) p->hold[p->nhold++] = retained;
}
static void nvmtl_pre_drop(nvmtl_prologue *p)
{
    for (unsigned i = 0; i < p->nhold; i++) if (p->hold[i] && nvmtl_pre_release_hook) nvmtl_pre_release_hook(p->hold[i]);
    p->nhold = 0;
}
struct nvmtl_inflight {
    nvk_cmdbuf *c; VkFence fence; nvmtl_prologue pre; uint64_t pt[8]; uint64_t accounting_submitted;
    VkResult queue_submit_result; int queue_submit_attempted;
    uint64_t compositor_cb_token, compositor_part, compositor_submit_accepted_mach;
};
nvmtl_inflight *nvmtl_vk_inflight_new(void) { return calloc(1, sizeof(nvmtl_inflight)); }
void nvmtl_vk_inflight_free(nvmtl_inflight *f) { free(f); }
typedef struct {
    int active, emitted;
    nvmtl_surface_upload_trace tag;
    nvmtl_p010_fence_route route;
    nvmtl_fence_wait_measure wait;
} nvmtl_p010_fence_context;
static __thread nvmtl_p010_fence_context g_p010_fence_trace;
static nvmtl_trace_gate_state g_nvmtl_kernel_trace_gate;
static int nvmtl_kernel_trace_sysctl_query(void *context, int *enabled)
{
    (void)context;
    int value = 0;
    size_t size = sizeof value;
    if (sysctlbyname("debug.nvaccel_nmframe_trace", &value, &size, NULL, 0) ||
        size != sizeof value) return 0;
    *enabled = value != 0;
    return 1;
}

int nvmtl_shared_kernel_trace_enabled(void)
{
    return nvmtl_trace_gate_poll(&g_nvmtl_kernel_trace_gate,
        clock_gettime_nsec_np(CLOCK_UPTIME_RAW_APPROX), nvmtl_kernel_trace_sysctl_query, NULL);
}

int nvmtl_p010_fence_trace_on(void)
{
    static _Atomic int mode = -1;
    int value = atomic_load_explicit(&mode, memory_order_relaxed);
    if (value < 0) {
        const int parsed = nvmtl_trace_gate_parse(getenv("NVMTL_P010_FENCE_TRACE"));
        int expected = -1;
        atomic_compare_exchange_strong_explicit(&mode, &expected, parsed,
                                                memory_order_relaxed, memory_order_relaxed);
        value = atomic_load_explicit(&mode, memory_order_relaxed);
    }
    if (value == NVMTL_TRACE_GATE_KERNEL)
        return nvmtl_trace_gate_mode_enabled((nvmtl_trace_gate_mode)value,
                                             nvmtl_shared_kernel_trace_enabled());
    return nvmtl_trace_gate_mode_enabled((nvmtl_trace_gate_mode)value, 0);
}
static int nvmtl_p010_fence_context_make(nvmtl_p010_fence_context *out,
                                        const nvmtl_surface_upload_trace *tag,
                                        nvmtl_p010_fence_route route)
{
    if (!out || !tag || tag->format != NVMTL_SURFACE_UPLOAD_P010 ||
        (tag->plane != NVMTL_SURFACE_UPLOAD_Y && tag->plane != NVMTL_SURFACE_UPLOAD_UV &&
         tag->plane != NVMTL_SURFACE_UPLOAD_PAIR) ||
        !nvmtl_p010_fence_trace_on()) return 0;
    memset(out, 0, sizeof *out);
    out->active = 1; out->tag = *tag; out->route = route;
    return 1;
}
static void nvmtl_p010_fence_emit(nvmtl_p010_fence_context *trace,
                                  nvmtl_p010_fence_result result, int vk_result, int rc)
{
    if (!trace || !trace->active) return;
    trace->emitted = 1;
    const nvmtl_p010_fence_event event = {
        .t = mach_absolute_time(), .pid = (int32_t)getpid(), .sid = trace->tag.sid, .seed = trace->tag.seed,
        .plane = trace->tag.plane, .wait_ns = trace->wait.wait_ns, .calls = trace->wait.calls,
        .result = result, .route = trace->route, .vk_result = vk_result, .rc = rc,
    };
    char line[512];
    if (nvmtl_p010_fence_format_event(line, sizeof line, &event) > 0)
        os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT, "%{public}s", line);
}
void nvmtl_vk_gsub_nvk_stats(uint64_t *out, unsigned n)
{
    static void (*fn)(uint64_t *, unsigned); static int looked;
    if (!looked) { fn = g_lib ? (void (*)(uint64_t *, unsigned))dlsym(g_lib, "nvkmd_nvrm_gsub_stats") : NULL; looked = 1; }
    for (unsigned i = 0; i < n; i++) out[i] = 0;
    if (fn) fn(out, n); else if (n) out[0] = ~0ull;
}
static struct { const char *who; uint64_t n; uint64_t ns; } g_subwho[24];
static unsigned g_subwho_n;
static void nvmtl_subwho_note(const char *who, uint64_t ns)
{
    if (!who) who = "?";
    unsigned i = 0;
    for (; i < g_subwho_n; i++) if (g_subwho[i].who == who) break;
    if (i == g_subwho_n) {
        if (g_subwho_n >= 24) return;
        g_subwho[g_subwho_n].who = who; g_subwho[g_subwho_n].n = 0; g_subwho[g_subwho_n].ns = 0;
        i = g_subwho_n++;
    }
    g_subwho[i].n++; g_subwho[i].ns += ns;
    uint64_t total = 0;
    for (unsigned k = 0; k < g_subwho_n; k++) total += g_subwho[k].n;
    if ((total & 0xfff) == 0) {
        char line[1200]; size_t off = 0;
        for (unsigned k = 0; k < g_subwho_n && off < sizeof line - 90; k++) {
            int w = snprintf(line + off, sizeof line - off, "%s%s=%llu", off ? ", " : "",
                             g_subwho[k].who, (unsigned long long)g_subwho[k].n);
            if (w > 0) off += (size_t)w;
        }
        nvlog("vk: submit census over %llu submissions - %s", (unsigned long long)total, line);
    }
}
static int nvmtl_vk_submit_finish_traced(nvmtl_inflight *f, nvmtl_p010_fence_context *trace);
static int nvmtl_vk_submit_wait_context_at(nvk_cmdbuf *c, const char *who, nvmtl_p010_fence_context *trace)
{
    nvmtl_inflight f;
    const int r = nvmtl_vk_submit_begin_at(c, &f, who);
    if (r) {
        if (trace) nvmtl_p010_fence_emit(trace,
            f.queue_submit_attempted ? NVMTL_P010_FENCE_SUBMIT_ERROR : NVMTL_P010_FENCE_NOT_SUBMITTED,
            f.queue_submit_attempted ? (int)f.queue_submit_result : 0, r);
        return r;
    }
    return nvmtl_vk_submit_finish_traced(&f, trace);
}
int nvmtl_vk_submit_wait_traced_at(nvk_cmdbuf *c, const char *who,
                                   const nvmtl_surface_upload_trace *tag, nvmtl_p010_fence_route route)
{
    nvmtl_p010_fence_context trace;
    return nvmtl_p010_fence_context_make(&trace, tag, route)
        ? nvmtl_vk_submit_wait_context_at(c, who, &trace)
        : nvmtl_vk_submit_wait_context_at(c, who, NULL);
}
int nvmtl_vk_submit_wait_at(nvk_cmdbuf *c, const char *who)
{
    return nvmtl_vk_submit_wait_context_at(c, who, NULL);
}
static int nvmtl_vk_upload_submit_wait_at(nvk_cmdbuf *c, const char *who, nvmtl_p010_fence_context *trace)
{
    return nvmtl_vk_submit_wait_context_at(c, who, trace);
}
static int nvmtl_vk_submit_begin_context_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who,
                                            uint64_t cb_token, uint64_t part);
int nvmtl_vk_submit_begin_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who)
{
    return nvmtl_vk_submit_begin_context_at(c, f, who, 0, 0);
}
int nvmtl_vk_submit_begin_observed_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who,
                                      uint64_t cb_token, uint64_t part)
{
    return nvmtl_vk_submit_begin_context_at(c, f, who, cb_token, part);
}
static int nvmtl_vk_submit_begin_context_at(nvk_cmdbuf *c, nvmtl_inflight *f, const char *who,
                                            uint64_t cb_token, uint64_t part)
{
    nvmtl_subwho_note(who, 0);
    g_last_submit_who = who;
    memset(f, 0, sizeof *f); f->c = c;
    f->compositor_cb_token = cb_token;
    f->compositor_part = part;
    uint64_t *const pt = f->pt;
    if (c && c->dead) return -3;   // made after the loss: nothing was recorded, nothing is in flight
    if (g_state != 1 || !c || !c->cb) return -2;
    if (c->counter_error || nvmtl_counter_flush(c)) { nvmtl_cmd_retire(c); return -1; }
    VkCommandBuffer counter_reset = VK_NULL_HANDLE;
    if (nvmtl_counter_reset_finish(c, &counter_reset)) { nvmtl_cmd_retire(c); return -1; }
    c->timing.clock = nvmtl_clock_snapshot();
    c->timing.host_before_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (c->timing_pool && !c->in_rp)
        pvkCmdWriteTimestamp(c->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, (VkQueryPool)c->timing_pool, 1);
    else c->timing.clock.valid = 0;
    pt[0] = nvmtl_perf_now();
    const int pro = nvmtl_prologue_on();
    if (!pro && nvmtl_pre_submit_hook) { const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0; }
    const uint64_t sA = nvmtl_perf_now();
    const uint32_t wseq = nvmtl_keep_on() ? nvmtl_wit_record(c) : 0;
    VkResult result = pvkEndCommandBuffer(c->cb);
    const uint64_t sB = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_cmd_retire(c); return -1; }
    VkFence fence = VK_NULL_HANDLE;
    result = nvmtl_fence_take(&fence);
    const uint64_t sC = nvmtl_perf_now();
    if (result != VK_SUCCESS) { nvmtl_cmd_retire(c); return -1; }
    nvmtl_prologue *const pre = &f->pre;
    pthread_mutex_lock(&nvmtl_submit_mutex);
    if (pro && nvmtl_pre_submit_hook) {
        nvmtl_prologue *const up = g_pre_cur; g_pre_cur = pre;
        const int k0 = g_perf_kind; g_perf_kind |= 1; nvmtl_pre_submit_hook(); g_perf_kind = k0;
        g_pre_cur = up;
    }
    const uint64_t sD = nvmtl_perf_now();
    VkCommandBuffer cbs[3]; uint32_t ncb = 0;
    if (counter_reset) cbs[ncb++] = counter_reset;
    if (pre->begun) {
        VkResult pr = VK_SUCCESS;
        if (pre->n) {
            VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
            pvkCmdPipelineBarrier(pre->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            pr = pvkEndCommandBuffer(pre->cb.cb);
        }
        if (pre->n && pr == VK_SUCCESS) cbs[ncb++] = pre->cb.cb;
        else {
            if (pre->n) { g_pre_fail++; nvlog("vk: pre-submit prologue End -> %d - %u uploads/fills (%llu bytes) LOST, the GPU keeps the old bytes", pr, pre->n, pre->bytes); }
            nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre); pre->begun = 0;
        }
    }
    cbs[ncb++] = c->cb;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, ncb, cbs, 0, NULL };
    c->wseq = wseq;
    nvmtl_wit_control(wseq);
    const uint64_t sE = nvmtl_perf_now();
    if (pt[0]) { pt[1] = pt[0] + (sA - pt[0]) + (sD - sC); pt[2] = pt[1] + (sB - sA) + (sE - sD); pt[3] = pt[2] + (sC - sB); }
    if (atomic_load_explicit(&g_accounting_on, memory_order_relaxed))
        f->accounting_submitted = mach_absolute_time();
    if (g_state == 1) {
        f->queue_submit_attempted = 1;
        result = pvkQueueSubmit(g_queue, 1, &si, fence);
    } else result = VK_ERROR_DEVICE_LOST;
    if (result == VK_SUCCESS && f->compositor_cb_token)
        f->compositor_submit_accepted_mach = mach_absolute_time();
    f->queue_submit_result = result;
    if (result != VK_SUCCESS) {
        g_state = -1;
        nvmtl_asyncplanes_wake_waiters();
    }
    /* Keep the software sequence in the same order as actual queue submissions.
       A later submit must never acquire an earlier lifetime sequence. */
    c->fx_seq = nvmtl_life_submit();
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    pt[4] = nvmtl_perf_now();
    for (nvmtl_address_page *pg = c->address_pages; pg; pg = pg->next) nvmtl_pl_stamp(&pg->life, c->fx_seq);
    if (pre->begun) for (nvmtl_address_page *pg = pre->cb.address_pages; pg; pg = pg->next) nvmtl_pl_stamp(&pg->life, c->fx_seq);
    if (nvmtl_fx_records_on()) { pthread_mutex_lock(&g_fx_lock); nvmtl_fx_submit(&g_fx, c->fx_seq, c->cb, &c->fx); pthread_mutex_unlock(&g_fx_lock); }
    if (result != VK_SUCCESS) {
        nvlog("vk: queue submit -> %d; disabling backend and retaining uncertain in-flight resources", result);
        nvmtl_vk_note_loss("submit", (int)result, 0);
        nvmtl_fx_dump("queue submit failed");
        return f->queue_submit_attempted ? -4 : -2;
    }
    f->fence = fence;
    return 0;
}
static int nvmtl_vk_submit_finish_traced(nvmtl_inflight *f, nvmtl_p010_fence_context *trace)
{
    nvk_cmdbuf *const c = f->c; const VkFence fence = f->fence; uint64_t *const pt = f->pt;
    nvmtl_prologue *const pre = &f->pre;
    const long budget_ms = nvmtl_gpu_wait_budget_ms();
    const uint64_t w0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    VkResult wr; long waited_ms = 0, said_ms = 0; int timeout_giveup = 0;
    uint64_t wait_begin_mach = 0, wait_end_mach = 0, wait_api_ticks = 0;
    uint32_t wait_calls = 0;
    // A fence that is late is a GPU that is busy, not a GPU that is gone. Giving up at the budget used to disable the
    // backend for the rest of the process; in WindowServer every later command buffer was then refused and CoreDisplay
    // aborted the session, which is what three Macs on macOS 26 reported as a crash. The wait now runs on past the
    // budget, in calls twice as long as the budget: the Vulkan driver's own no-progress detector is armed per call
    // with a five-second threshold, checked after the call's own deadline, so it turns a stalled channel into
    // VK_ERROR_DEVICE_LOST only when a single call outlasts that threshold. A fence that neither signals nor errors
    // for ten budgets (50 s in WindowServer, ten minutes elsewhere) is given up as lost, so a stall nothing reports still ends.
    const long give_up_ms = budget_ms * 10;
    for (;;) {
        const long slice_ms = budget_ms < 250 ? 500 : budget_ms * 2;
        const uint64_t trace_before = trace ? clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) : 0;
        const uint64_t call_begin_mach = f->compositor_cb_token ? mach_absolute_time() : 0;
        wr = pvkWaitForFences(g_dev, 1, &fence, VK_TRUE, (uint64_t)slice_ms * 1000 * 1000);
        const uint64_t call_end_mach = f->compositor_cb_token ? mach_absolute_time() : 0;
        if (trace) nvmtl_fence_wait_measure_add(&trace->wait, trace_before, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
        if (f->compositor_cb_token) {
            if (!wait_calls) wait_begin_mach = call_begin_mach;
            wait_end_mach = call_end_mach;
            wait_api_ticks += call_end_mach - call_begin_mach;
            if (wait_calls != UINT32_MAX) wait_calls++;
        }
        waited_ms = (long)((clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0) / 1000000ull);
        if (wr != VK_TIMEOUT) break;
        if (g_state != 1) break;
        if (waited_ms >= give_up_ms) {
            nvlog("vk: fence still pending after %ld ms in %s with no error from the device; giving it up as lost", waited_ms, getprogname());
            timeout_giveup = 1;
            break;
        }
        if (waited_ms >= budget_ms && waited_ms - said_ms >= budget_ms) {
            said_ms = waited_ms;
            nvlog("vk: fence still pending after %ld ms (budget %ld ms) in %s - waiting on, the device has not reported a loss", waited_ms, budget_ms, getprogname());
        }
    }
    pt[5] = nvmtl_perf_now();
    atomic_fetch_add(&g_submit_wait_ns, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - w0);
    atomic_fetch_add(&g_submit_waits, 1);
    if (wait_calls)
        nvmtl_compositor_wait_trace_gpu(f->compositor_cb_token, f->compositor_part, c->fx_seq,
            f->compositor_submit_accepted_mach, wait_begin_mach, wait_end_mach,
            wait_api_ticks, wait_calls, wait_calls - 1, (int32_t)wr);
    if (waited_ms > g_slow_submit_ms) {
        g_slow_submit_ms = waited_ms;
        if (waited_ms >= 1000)
            nvlog("vk: slowest submit so far %ld ms (budget %ld ms) - this is the wait the old 5 s watchdog called a dead device", waited_ms, budget_ms);
    }
    if (wr != VK_SUCCESS || g_state != 1) {
        if (trace) nvmtl_p010_fence_emit(trace, timeout_giveup ? NVMTL_P010_FENCE_TIMEOUT_GIVEUP : NVMTL_P010_FENCE_WAIT_ERROR, (int)wr, -2);
        g_state = -1;
        nvmtl_asyncplanes_wake_waiters();
        nvmtl_vk_note_loss("fence", (int)wr, waited_ms);
        nvlog("vk: fence wait -> %d after %ld ms (budget %ld ms); the device is lost, disabling backend without retiring in-flight resources", wr, waited_ms, budget_ms);
        nvmtl_fx_dump("fence wait failed: the device is lost");
        {   // the binding-table pages this command buffer's draws and dispatches read, and the cached pages, by GPU address
            unsigned n = 0;
            for (nvmtl_address_page *pg = c->address_pages; pg; pg = pg->next, n++) {
                const uint64_t a = nvmtl_vk_buffer_address(&pg->buffer);
                nvlog_every("fault context: this command buffer's address page %u: GPU 0x%llx .. 0x%llx (%u tables)", n,
                            (unsigned long long)a, (unsigned long long)(a + (uint64_t)NVMTL_TABLES_PER_PAGE * NVMTL_TABLE_BYTES), NVMTL_TABLES_PER_PAGE);
            }
            pthread_mutex_lock(&g_keep_lock);
            uint64_t lo = ~0ull, hi = 0;
            for (unsigned i = 0; i < g_keep_npage; i++) { const uint64_t a = nvmtl_vk_buffer_address(&g_keep_page[i]->buffer); if (a < lo) lo = a; if (a > hi) hi = a; }
            const unsigned npg = g_keep_npage, npool = g_keep_npool;
            pthread_mutex_unlock(&g_keep_lock);
            nvlog_every("fault context: %u address pages cached for reuse (GPU 0x%llx .. 0x%llx), %u command pools cached", npg, (unsigned long long)(npg ? lo : 0), (unsigned long long)(npg ? hi : 0), npool);
            nvmtl_page_addresses_log();
            nvmtl_fault_file_write(c);
        }
        return -2;
    }
    if (trace) nvmtl_p010_fence_emit(trace, NVMTL_P010_FENCE_SUCCESS, (int)wr, 0);
    // Every submit up to this one has completed (one in-order queue): dead images whose last possible reader was
    // among them can go now (NVMTL_IMAGE_GRACE).
    if (c->fx_seq) { pthread_mutex_lock(&g_grace_lock); if (c->fx_seq > g_cmd_finished_seq) __atomic_store_n(&g_cmd_finished_seq, c->fx_seq, __ATOMIC_RELEASE); pthread_mutex_unlock(&g_grace_lock);
                     nvmtl_image_grace_reap(); nvmtl_fb_retire_reap(); nvmtl_page_cool_reap(); nvmtl_buffer_grace_reap(); nvmtl_slot_drop_reap();
                     nvmtl_tabshadow_tick(); }
    if (c->wseq && c->wseq != NVMTL_WSEQ_BLIND) {
        // The fence has already signalled, so the GPU is finished with this command buffer; the witness only certifies
        // its pool and address pages for reuse. A missing one used to switch the backend off for the whole process, and
        // every later command buffer came back nil: a terminal printing fast froze for good with its CoreAnimation commit
        // waiting forever (issue 322). Now that command buffer's pool and pages are leaked, never reused, and work goes on.
        if (nvmtl_keep_verdict(c->wseq) < 0) {
            const unsigned long long n = __atomic_add_fetch(&g_wit_lost, 1, __ATOMIC_RELAXED);
            if (n == 1 || (n & 0xFF) == 0)
                nvlog("vk: completion witness %u missing after its fence signalled (slot holds %u; %llu so far in %s) - "
                      "its pool and pages are leaked, the backend stays on", c->wseq, nvmtl_wit_read(c->wseq), n, getprogname());
            c->wseq = NVMTL_WSEQ_LOST;
            if (n == NVMTL_WIT_LOST_MAX && !__atomic_exchange_n(&g_keep_retired, 1, __ATOMIC_ACQ_REL))
                nvlog("vk: %d completion witnesses missing in %s - pool reuse is off for this process; pools are destroyed after their fences",
                      NVMTL_WIT_LOST_MAX, getprogname());
        } else c->wseq = 0;
    }
    c->timing.host_after_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (c->timing_pool && c->timing.clock.valid) {
        uint64_t pair[4] = {0};
        VkResult qr = pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->timing_pool, 0, 2,
            sizeof pair, pair, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (qr == VK_SUCCESS && pair[1] && pair[3]) {
            c->timing.start_tick = pair[0]; c->timing.end_tick = pair[2]; c->timing.valid = 1;
            double a, b;
            if (nvmtl_vk_interval_seconds(&c->timing, &a, &b)) c->timing.valid = 0;
        }
    }
    if (c->timing.valid && f->accounting_submitted) {
        nvmtl_gpu_accounting_complete(&c->timing, f->accounting_submitted);
        f->accounting_submitted = 0;
    }
    nvmtl_dt_collect(c);
    if (c->pt_pool && c->pt_n) {
        uint64_t r[256] = {0}; const unsigned n = c->pt_n;
        if (pvkGetQueryPoolResults(g_dev, (VkQueryPool)c->pt_pool, 0, 2 * n, sizeof(uint64_t) * 2 * n, r, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            static FILE *pf; if (!pf) { char fp[512]; const char *td = getenv("TMPDIR"); snprintf(fp, sizeof fp, "%s/nvmtl-passtime-%d.log", td && *td ? td : "/tmp", (int)getpid()); pf = fopen(fp, "a"); }
            const double us = g_lim.timestampPeriod / 1000.0; const uint64_t mask = g_timestamp_bits >= 64 ? ~0ull : ((1ull << g_timestamp_bits) - 1);
            const uint64_t seq = ++g_pt_seq;
            for (unsigned i = 0; pf && i < n; i++) {
                const double gpu = (double)((r[2 * i + 1] - r[2 * i]) & mask) * us;
                const double gap = i ? (double)((r[2 * i] - r[2 * i - 1]) & mask) * us : 0.0;
                fprintf(pf, "cb %llu pass %u %ux%u fmt %u gpu_us %.1f gap_us %.1f fs %08x %08x %08x %08x\n", (unsigned long long)seq, i, c->pt_w[i], c->pt_h[i], c->pt_f[i], gpu, gap,
                        c->pt_fs[i][0], c->pt_fs[i][1], c->pt_fs[i][2], c->pt_fs[i][3]);
            }
            if (pf) fflush(pf);
        }
        pvkDestroyQueryPool(g_dev, (VkQueryPool)c->pt_pool, NULL); c->pt_pool = NULL; c->pt_n = 0;
    }
    nvmtl_fence_put(fence);
    if (c->nsets > g_peak_sets) { g_peak_sets = c->nsets; nvlog("vk: commit high-water: %u descriptor sets = %u draws in one command buffer (%u pools open)", c->nsets, c->nsets / 2, g_ndescPools); }
    if (c->nfb > g_peak_fbs) g_peak_fbs = c->nfb;
    if (c->skipped) nvlog("vk: commit with %u draws/dispatches SKIPPED (no descriptor set could be allocated)", c->skipped);
    const unsigned perf_sets = c->nsets;
    pt[6] = nvmtl_perf_now();
    if (pre->begun) {
        pre->cb.wseq = c->wseq; nvmtl_cmd_retire(&pre->cb); nvmtl_pre_drop(pre);
        const unsigned long long k = g_pre_subs++; g_pre_copies += pre->copies; g_pre_fills += pre->fills; g_pre_bytes += pre->bytes;
        if (!k || ((k + 1) & 0xFFF) == 0)
            nvlog("vk: pre-submit prologue census: %llu submits carried %llu managed uploads + %llu zero fills (%llu KB) - each WAS its own submit; %llu prologues failed",
                  k + 1, (unsigned long long)g_pre_copies, (unsigned long long)g_pre_fills, (unsigned long long)(g_pre_bytes >> 10), (unsigned long long)g_pre_fail);
    }
    nvmtl_cmd_retire(c);
    pt[7] = nvmtl_perf_now();
    nvmtl_perf_submit(perf_sets, pt);
    return 0;
}
int nvmtl_vk_submit_finish(nvmtl_inflight *f) { return nvmtl_vk_submit_finish_traced(f, NULL); }

static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b);
static __thread int t_grace_reaping;   /* set while the grace reap destroys: the death was recorded at the app's free */
void nvmtl_vk_buffer_destroy(nvk_buffer *b)
{
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b ? b->size : 0;
    if (b && b->buf && g_state == 1 && !b->bind_lost && nvmtl_buffer_grace_on()) {
        nvmtl_bgrace *g = calloc(1, sizeof *g);
        if (g) {
            nvmtl_fx_note_buffer_gone(b, (b->pool ? NVMTL_FX_POOLED : 0) | (b->placed ? NVMTL_FX_PLACED : 0));
            nvmtl_live_relabel(b, NVMTL_LV_DYING);
            g->b = *b; memset(b, 0, sizeof *b);
            nvmtl_pl_stamp(&g->life, g_cmd_submitted);
            pthread_mutex_lock(&g_bg_lock); nvmtl_pl_made(&g_bg);
            const int now = nvmtl_pl_release(&g_bg, &g->life, __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE), 0);
            pthread_mutex_unlock(&g_bg_lock);
            if (now) { t_grace_reaping = 1; nvmtl_vk_buffer_destroy_body(&g->b); t_grace_reaping = 0; free(g); }
            nvmtl_perf_note(NVP_BUFDEL, t0, n);
            return;
        }
    }
    nvmtl_vk_buffer_destroy_body(b);
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}
int nvmtl_vk_buffer_destroy_host_import_now(nvk_buffer *b)
{
    // A direct P010 upload can retire the imported host allocation as soon as its transfer fence signals.
    if (g_state != 1 || !b || !b->buf || !b->imported) return -1;
    nvmtl_vk_buffer_destroy_body(b);
    return b->buf ? -1 : 0;
}
// Graced buffers whose last possible reader has completed are destroyed now (called where the completed sequence advances).
static void nvmtl_buffer_grace_reap(void)
{
    nvmtl_pl_node *due; unsigned n;
    pthread_mutex_lock(&g_bg_lock); n = nvmtl_pl_reap(&g_bg, __atomic_load_n(&g_cmd_finished_seq, __ATOMIC_ACQUIRE), &due); pthread_mutex_unlock(&g_bg_lock);
    t_grace_reaping = 1;
    while (due) { nvmtl_pl_node *e = due; due = e->cool; nvmtl_bgrace *g = (nvmtl_bgrace *)((char *)e - offsetof(nvmtl_bgrace, life)); nvmtl_vk_buffer_destroy_body(&g->b); free(g); }
    t_grace_reaping = 0;
    if (n && (g_bg.reaped & 0xFFF) < n) nvlog("vk: buffer grace: %llu freed buffers destroyed after their submits completed so far, %llu held now",
                                            (unsigned long long)g_bg.reaped, (unsigned long long)g_bg.ncool);
}
static void nvmtl_vk_buffer_destroy_body(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    // Noted BEFORE the unmap below clears b->map: only a private buffer was ever charged to the
    // in-flight budget (`if (!host_visible) nvmtl_vk_budget_charge`), and BAR1 buffers are not charged.
    const int was_charged = b->map == NULL && !b->bar1;
    g_buf_gone++;
    if (!t_grace_reaping) nvmtl_fx_note_buffer_gone(b, (b->pool ? NVMTL_FX_POOLED : 0) | (b->placed ? NVMTL_FX_PLACED : 0));
    nvmtl_live_remove(b);
    pvkDestroyBuffer(g_dev, (VkBuffer)b->buf, NULL);
    if (b->pool) pool_buffer_release(b);
    if (!b->placed && !b->imported && b->mem && b->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)b->mem); b->map = NULL; }
    if (b->bar1) g_bar1_bytes -= b->alloc;
    if (b->bind_lost) {
        // Marked by the res3 failure path: which of the two allocations the hardware holds is unknown,
        // so NEITHER is returned. Destroying the VkBuffer above has already released the GPU address,
        // which is the part that must happen; the memory stays allocated and stays counted.
        static unsigned said;
        if (said++ < 8) nvlog("residency (res3): freeing a buffer whose backing was INDETERMINATE - both allocations stay held (%llu MB in %llu buffers)",
                              (unsigned long long)(g_bind_lost_bytes >> 20), (unsigned long long)g_bind_lost);
        memset(b, 0, sizeof *b);
        return;
    }
    if (!b->placed && b->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL); g_alloc_bytes -= b->alloc;
                                if (was_charged) nvmtl_vk_budget_discharge(b->alloc); }
    memset(b, 0, sizeof *b);
}

void nvmtl_vk_buffer_retire(nvk_buffer *b)
{
    if (g_state != 1 || !b || !b->buf) return;
    if (!bpark_on() || b->pool || b->placed || b->imported || b->moff || !b->mem || !b->alloc || b->alloc > NVMTL_BUFPARK_MAX1) {
        nvmtl_vk_buffer_destroy(b); return; }
    const uint64_t t0 = nvmtl_perf_now();
    const size_t n = b->size;
    nvk_buffer ev[NVMTL_BUFPARK_N + 1]; unsigned nev = 0;
    pthread_mutex_lock(&g_bpark_lock);
    const uint64_t pnow = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    while (g_bpark_n && (g_bpark_n >= NVMTL_BUFPARK_N || g_bpark_bytes + b->alloc > NVMTL_BUFPARK_BYTES
                         || pnow - g_bpark[0].parked_ns > NVMTL_BUFPARK_AGE_NS)) {
        ev[nev++] = g_bpark[0]; g_bpark_bytes -= g_bpark[0].alloc;
        memmove(&g_bpark[0], &g_bpark[1], (g_bpark_n - 1) * sizeof g_bpark[0]); g_bpark_n--; }
    nvmtl_live_relabel(b, NVMTL_LV_PARKED);
    b->parked_ns = pnow; g_bpark[g_bpark_n++] = *b; g_bpark_bytes += b->alloc;
    pthread_mutex_unlock(&g_bpark_lock);
    g_buf_gone++;
    memset(b, 0, sizeof *b);
    for (unsigned k = 0; k < nev; k++) bpark_free(&ev[k]);
    if (nev) atomic_fetch_add(&g_bpark_evicted, nev);
    atomic_fetch_add(&g_bpark_parked, 1); bpark_census("park");
    nvmtl_perf_note(NVP_BUFDEL, t0, n);
}

void nvmtl_vk_image_destroy(nvk_image *i)
{
    if (g_state != 1 || !i || !i->img) return;
    nvmtl_vk_image_upload_barrier(i);
    nvmtl_att_views_drop((VkImage)i->img);
    if (i->view) nvmtl_fb_cache_drop_view(i->view);
    g_img_gone++;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_im_died(&g_im, i->img, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock);
    }
    pthread_mutex_lock(&g_fx_lock);
    nvmtl_fx_image_gone(&g_fx, g_cmd_submitted, i->view, i->w, i->h, i->fmt, i->storage, (i->pool ? NVMTL_FX_POOLED : 0) | (i->placed ? NVMTL_FX_PLACED : 0), t_fx_dying);
    pthread_mutex_unlock(&g_fx_lock);
    t_fx_dying = NULL;
    if (nvmtl_image_grace_on()) {
        nvmtl_grace_img *e = calloc(1, sizeof *e);
        if (e) {
            e->img = *i; memset(i, 0, sizeof *i);
            pthread_mutex_lock(&g_grace_lock);
            e->seq = nvmtl_grace_seq_locked();   // the last submit that can still read it (in flight or begun)
            if (g_grace_tail) g_grace_tail->next = e; else g_grace_head = e;
            g_grace_tail = e; g_grace_n++;
            pthread_mutex_unlock(&g_grace_lock);
            return;
        }
    }
    nvmtl_vk_image_destroy_now(i);
}
static void nvmtl_vk_image_destroy_now(nvk_image *i)
{
    if (!i || g_state != 1) return;
    if (!i->img) { if (i->view) { nvmtl_vw_note_died(i->view); pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL); i->view = NULL; } return; }   // a view held by the grace (texel entries: nvmtl_image_grace_reap)
    nvmtl_vk_image_upload_barrier(i);   // an async upload must finish before we free this image's memory (#96)
    if (g_state != 1) return;           // a failed fence leaves uncertain uploads pinned; leak the image backing safely
    if (i->sparse) { free(i->sparse); i->sparse = NULL; }
    if (i->view) { nvmtl_vw_note_died(i->view); pvkDestroyImageView(g_dev, (VkImageView)i->view, NULL); }
    nvmtl_dlss_views_drop((VkImage)i->img);   // DLSS's own views of this image go with it
    pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    if (i->pool) { if (i->sysmem) g_sys_bytes -= i->alloc; else g_vram_bytes -= i->alloc; image_pool_release(i); }
    if (!i->placed && i->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); g_alloc_bytes -= i->alloc; if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; nvmtl_vk_budget_discharge(i->alloc); }    }
    memset(i, 0, sizeof *i);
}

static uint64_t g_res1_off, g_res1_on, g_res1_refused, g_res1_off_b, g_res1_on_b;
void nvmtl_vk_res1_stats(uint64_t out[6]) { out[0] = g_res1_off; out[1] = g_res1_on; out[2] = g_res1_refused;
    out[3] = g_res1_off_b >> 20; out[4] = g_res1_on_b >> 20; out[5] = g_res1_calls; }
int nvmtl_vk_image_reback(nvk_image *i, int to_sysmem, int a8)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vfl || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    nvmtl_vk_image_upload_barrier(i);   // migrating the image recreates its memory: drain a pending upload first
    if (g_state != 1) return -1;
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, i->mips ? i->mips : 1, t == 7 ? 1 : i->layers, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); g_res1_refused++; return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); if (!to_sysmem) g_res1_refused++; return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewType viewType = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, viewType,
        (VkFormat)i->fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, i->mips ? i->mips : 1, 0, t == 7 ? 1 : i->layers } };
    if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); pvkDestroyImage(g_dev, img, NULL); return -1; }
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_im_died(&g_im, i->img, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock);   // re-backed: the old image dies, the new one is recorded below
    }
    nvmtl_att_views_drop((VkImage)i->img);
    if (i->view) nvmtl_vk_image_view_destroy(i->view);   // through the grace: a submit in flight may still hold this view's descriptor index
    pvkDestroyImage(g_dev, (VkImage)i->img, NULL);
    if (i->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)i->mem, NULL); g_alloc_bytes -= i->alloc; if (i->sysmem) { g_sys_bytes -= i->alloc; g_sys_align -= (i->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= i->alloc; g_img_align -= (i->alloc + 65535ull) & ~65535ull; }    }
    uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
    g_alloc_bytes += mr.size;
    if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res1_off++; g_res1_off_b += i->alloc; }
    else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res1_on++; g_res1_on_b += mr.size; }
    i->alias_a8 = (uint8_t)a8; i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock);
        nvmtl_im_add(&g_im, img, mem, 0, mr.size, view, i->w, i->h, i->fmt, i->storage, 0, 0, g_cmd_submitted); nvmtl_vw_add(&g_vw, view, img); nvmtl_vw_tic_note(view);
        pthread_mutex_unlock(&g_sl_lock);
    }
    return 0;
}

static uint64_t g_res2_off, g_res2_on, g_res2_off_b, g_res2_on_b, g_res2_fail;
void nvmtl_vk_res2_stats(uint64_t out[5]) { out[0] = g_res2_off; out[1] = g_res2_on; out[2] = g_res2_off_b >> 20; out[3] = g_res2_on_b >> 20; out[4] = g_res2_fail; }
int nvmtl_vk_vram_room(uint64_t want) { g_budget_stale = 1; return !nvmtl_vk_vram_wall0(want, NULL, NULL, NULL, NULL); }
uint64_t nvmtl_vk_vram_free_now(void) { uint64_t f = 0; g_budget_stale = 1; (void)nvmtl_vk_vram_wall0(0, &f, NULL, NULL, NULL); return f; }
// Whether the budget behind every figure above is RM's own (VK_EXT_memory_budget) or our estimate. The
// estimated model counts IMAGES only, so a caller that sizes work from it should size it smaller.
int nvmtl_vk_vram_measured(void) { uint64_t b = 0, u = 0; return nvmtl_vk_vram_budget(&b, &u); }
// The res2 pager uses this as its eviction TARGET, so it must be the figure the gate actually gates
// on - the raw 1024 MB made it chase ~620 MB it never needed and never reach its target.
uint64_t nvmtl_vk_vram_headroom(void)
{
    uint64_t bud = 0, used = 0;
    const int measured = nvmtl_vk_vram_budget(&bud, &used);
    return nvmtl_vk_headroom_eff(bud, measured);
}
void nvmtl_vk_bindless_rewrite(uint32_t slot, void *view)
{
    if (!g_heapSet || !slot || slot >= NVMTL_BINDLESS_SLOTS || !view) return;
    pthread_mutex_lock(&g_heap_lock); nvmtl_heap_write_locked(slot, view); pthread_mutex_unlock(&g_heap_lock);
}
void nvmtl_vk_image_parked(nvk_image *i) { if (nvmtl_fx_records_on() && i && i->img) { pthread_mutex_lock(&g_sl_lock); nvmtl_im_parked(&g_im, i->img, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock); } }
void nvmtl_vk_image_recycled(nvk_image *i) { if (nvmtl_fx_records_on() && i && i->img) { pthread_mutex_lock(&g_sl_lock); nvmtl_im_recycled(&g_im, i->img); pthread_mutex_unlock(&g_sl_lock); } }
void nvmtl_vk_image_free_backing(nvk_image *o)
{
    if (g_state != 1 || !o || !o->img) return;
    nvmtl_vk_image_upload_barrier(o);
    if (g_state != 1) return;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_im_died(&g_im, o->img, g_cmd_submitted); pthread_mutex_unlock(&g_sl_lock);
    }
    nvmtl_att_views_drop((VkImage)o->img);
    if (o->view) { nvmtl_fb_cache_drop_view(o->view); nvmtl_vw_note_died(o->view); pvkDestroyImageView(g_dev, (VkImageView)o->view, NULL); }
    pvkDestroyImage(g_dev, (VkImage)o->img, NULL);
    if (o->mem) { pvkFreeMemory(g_dev, (VkDeviceMemory)o->mem, NULL); g_alloc_bytes -= o->alloc; if (o->sysmem) { g_sys_bytes -= o->alloc; g_sys_align -= (o->alloc + 65535ull) & ~65535ull; } else { g_vram_bytes -= o->alloc; g_img_align -= (o->alloc + 65535ull) & ~65535ull; nvmtl_vk_budget_discharge(o->alloc); }    }
    memset(o, 0, sizeof *o);
}
static __thread nvk_cmdbuf t_mig_cb; static __thread nvk_cmdbuf *t_mig_batch; static __thread unsigned t_mig_n;
int nvmtl_vk_mig_batch_begin(void)
{
    if (t_mig_batch) return 0;
    if (nvmtl_vk_cmd_begin(NULL, &t_mig_cb)) return -1;
    t_mig_batch = &t_mig_cb; t_mig_n = 0; return 0;
}
int nvmtl_vk_mig_batch_end(void)
{
    nvk_cmdbuf *c = t_mig_batch; if (!c) return 0;
    t_mig_batch = NULL;
    if (!t_mig_n) { nvmtl_vk_cmd_abandon(c); return 0; }
    const unsigned n = t_mig_n; t_mig_n = 0;
    const int r = nvmtl_vk_submit_wait(c);
    if (r) nvlog("residency (res2): evict-batch of %u copies FAILED to complete (%d) - those textures now read undefined contents", n, r);
    return r;
}
int nvmtl_vk_image_migrate(nvk_image *i, int to_sysmem, int a8, nvk_image *old_out)
{
    if (g_state != 1 || !i || !i->img || i->placed || !i->usage || i->vfl || i->samples > 1 || i->mtl_type == 4 || i->mtl_type > 7
        || (i->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) return -1;
    nvmtl_vk_image_upload_barrier(i);
    if (!to_sysmem == !i->sysmem) return 1;
    const uint32_t t = i->mtl_type, mips = i->mips ? i->mips : 1, nl = t == 7 ? 1 : (i->layers ? i->layers : 1);
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (VkImageCreateFlags)i->vkflags,
        t == 7 ? VK_IMAGE_TYPE_3D : t < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, (VkFormat)i->fmt,
        { i->w, i->h, t == 7 ? i->layers : 1 }, mips, nl, VK_SAMPLE_COUNT_1_BIT,
        VK_IMAGE_TILING_OPTIMAL, (VkImageUsageFlags)i->usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &img) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, img, &mr);
    int mt = -1;
    if (to_sysmem) {
        for (uint32_t k = 0; k < g_memp.memoryTypeCount; k++)
            if ((mr.memoryTypeBits & (1u << k)) && !(g_memp.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = (int)k; break; }
    } else {
        if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) { pvkDestroyImage(g_dev, img, NULL); return 1; }
        mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt < 0) { pvkDestroyImage(g_dev, img, NULL); return -1; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)mt };
    if (pvkAllocateMemory(g_dev, &mai, NULL, &mem) != VK_SUCCESS) { pvkDestroyImage(g_dev, img, NULL); return to_sysmem ? -1 : 1; }
    if (pvkBindImageMemory(g_dev, img, mem, 0) != VK_SUCCESS) goto fail;
    { VkComponentMapping swz = nvmtl_a8_mapping(a8);
      VkImageViewType vt = t == 0 ? VK_IMAGE_VIEW_TYPE_1D : t == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : t == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                         : t == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : t == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : t == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
      VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, vt, (VkFormat)i->fmt, swz,
                                    { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl } };
      if (pvkCreateImageView(g_dev, &vci, NULL, &view) != VK_SUCCESS) goto fail; }
    const VkImageLayout was = (VkImageLayout)i->layout;
    if (was != VK_IMAGE_LAYOUT_UNDEFINED) {
        nvk_cmdbuf c0, *cp = t_mig_batch; if (!cp) { if (nvmtl_vk_cmd_begin(NULL, &c0)) goto fail; cp = &c0; }
        const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, nl };
        VkImageMemoryBarrier b[2] = {
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
              was, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)i->img, rr },
            { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr } };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, b);
        VkImageCopy reg[16]; const uint32_t nm = mips > 16 ? 16 : mips;
        for (uint32_t m = 0; m < nm; m++) {
            const uint32_t w = i->w >> m ? i->w >> m : 1, h = i->h >> m ? i->h >> m : 1, d = t == 7 ? (i->layers >> m ? i->layers >> m : 1) : 1;
            reg[m] = (VkImageCopy){ { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, nl }, { 0, 0, 0 }, { w, h, d } };
        }
        pvkCmdCopyImage(cp->cb, (VkImage)i->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nm, reg);
        VkImageMemoryBarrier a = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, was,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rr };
        pvkCmdPipelineBarrier(cp->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &a);
        if (cp == &c0) { if (nvmtl_vk_submit_wait(&c0)) goto fail; }
        else t_mig_n++;
    }
    *old_out = *i;
    { uint64_t aligned = (mr.size + 65535ull) & ~65535ull;
      g_alloc_bytes += mr.size;
      if (to_sysmem) { g_sys_bytes += mr.size; g_sys_align += aligned; g_res2_off++; g_res2_off_b += i->alloc; }
      else { g_vram_bytes += mr.size; g_img_align += aligned; nvmtl_vk_budget_charge(mr.size); g_res2_on++; g_res2_on_b += mr.size; } }
    i->alias_a8 = (uint8_t)a8; i->img = img; i->mem = mem; i->view = view; i->alloc = mr.size; i->sysmem = to_sysmem ? 1 : 0; i->layout = (uint32_t)was;
    return 0;
fail:
    if (view) pvkDestroyImageView(g_dev, view, NULL);
    pvkDestroyImage(g_dev, img, NULL);
    pvkFreeMemory(g_dev, mem, NULL);
    g_res2_fail++;
    return -1;
}

int nvmtl_vk_buffer_migrate(nvk_buffer *b, int to_sysmem)
{
    if (g_state != 1 || !b || !b->sparse || !b->buf || !b->mem) return -1;
    // A buffer whose backing is already indeterminate is never migrated again. Its page tables may
    // name either allocation, so a second migrate cannot know what it is replacing - and `lost_mem`
    // is ONE field, so setting it twice would drop the first handle entirely: unfreeable, and
    // counted twice in g_bind_lost_bytes because b->alloc is added each time.
    if (b->bind_lost) return -1;
    if (!to_sysmem == !b->sysmem) return 1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, (VkBuffer)b->buf, &mr);
    int mt;
    if (to_sysmem) mt = nvmtl_vk_sysmem_type(mr.memoryTypeBits);
    else { if (nvmtl_vk_vram_wall0(mr.size, NULL, NULL, NULL, NULL)) return 1; mt = memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); }
    if (mt < 0) return -1;
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, mr.size, (uint32_t)mt };
    VkDeviceMemory nm = VK_NULL_HANDLE;
    if (pvkAllocateMemory(g_dev, &mai, NULL, &nm) != VK_SUCCESS) return to_sysmem ? -1 : 1;
    VkBufferCreateInfo tci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, mr.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer tmp = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &tci, NULL, &tmp) != VK_SUCCESS) { pvkFreeMemory(g_dev, nm, NULL); return -1; }
    if (pvkBindBufferMemory(g_dev, tmp, nm, 0) != VK_SUCCESS) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
    { nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(NULL, &c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; }
      VkMemoryBarrier pre = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
      VkBufferCopy bc = { 0, 0, b->size < mr.size ? b->size : mr.size };
      pvkCmdCopyBuffer(c.cb, (VkBuffer)b->buf, tmp, 1, &bc);
      VkMemoryBarrier post = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
      pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &post, 0, NULL, 0, NULL);
      if (nvmtl_vk_submit_wait(&c)) { pvkDestroyBuffer(g_dev, tmp, NULL); pvkFreeMemory(g_dev, nm, NULL); return -1; } }
    pvkDestroyBuffer(g_dev, tmp, NULL);
    // The migrate unbinds the range and binds the new memory in ONE VkBindSparseInfo, and that batch
    // is NOT atomic on this backend: nvkmd_nvrm_bind_ctx_bind walks the binds in order and returns on
    // the FIRST failure, leaving the earlier ones applied. So an error here can mean the unbind went
    // through and the bind did not, which leaves the range with no page table entry at all - the GPU
    // reports that as an MMU FAULT_PTE at an ordinary-looking address, not as an allocation failure.
    // An error from vkQueueBindSparse therefore does not mean "nothing happened" on this driver, and
    // NVK also marks the queue lost on it, so it cannot be repaired from here (see below).
    int rebound = nvmtl_vk_sparse_bind((VkBuffer)b->buf, 1, nm, mr.size);
    if (rebound == NVMTL_SPARSE_NOT_SUBMITTED) {
        // The batch never reached the queue, so the range still holds b->mem and the buffer is whole:
        // only the migration failed.
        pvkFreeMemory(g_dev, nm, NULL);
        return -1;
    }
    if (rebound != NVMTL_SPARSE_OK) {
        // Backing INDETERMINATE: the batch was submitted and did not succeed, so the page tables may
        // name `nm`, may name b->mem, or - because the binds are applied in order and the unbind comes
        // first - may name nothing at all. Keep BOTH allocations and mark the buffer: a deliberate,
        // counted leak beats freeing memory the GPU may still reach through a live address. The destroy
        // path reads the mark and the migrate refuses the buffer after this.
        //
        // There is deliberately NO repair attempt. A failed bind makes nvk_queue_submit call
        // vk_queue_set_lost on this queue, and res3 binds on g_queue - the same queue every command
        // buffer uses - so a restore would be submitted onto a queue that now returns DEVICE_LOST for
        // everything. It could not succeed, and nothing else can be submitted either. Repairing this
        // properly means making the bind batch atomic in NVK (roll back the ops already applied, and
        // return the error WITHOUT marking the queue lost, since nothing was left half-done).
        b->bind_lost = 1; b->lost_mem = nm;
        g_bind_lost++; g_bind_lost_bytes += mr.size + b->alloc;
        nvlog("residency (res3): a %llu MB buffer's rebind did not complete after submission - its backing is "
              "INDETERMINATE (the line above says whether the queue was lost), so both allocations are kept on purpose "
              "(%llu buffers, %llu MB held this way) rather than free memory the page tables may still name",
              (unsigned long long)(mr.size >> 20), (unsigned long long)g_bind_lost,
              (unsigned long long)(g_bind_lost_bytes >> 20));
        return -1;
    }
    pvkFreeMemory(g_dev, (VkDeviceMemory)b->mem, NULL);
    g_alloc_bytes -= b->alloc; g_alloc_bytes += mr.size;
    if (to_sysmem) { g_res3_off++; g_res3_off_b += b->alloc; }
    else { nvmtl_vk_budget_charge(mr.size); g_res3_on++; g_res3_on_b += mr.size; }
    b->mem = nm; b->alloc = mr.size; b->sysmem = to_sysmem ? 1 : 0; b->mtype1 = mt + 1;
    return 0;
}

void nvmtl_vk_queue_destroy(nvk_queue *q)
{
    if (g_state != 1 || !q) return;
    nvmtl_vk_buffer_destroy(&q->stage);
    if (q->pool) pvkDestroyCommandPool(g_dev, (VkCommandPool)q->pool, NULL);
    memset(q, 0, sizeof *q);
}

size_t nvmtl_vk_allocated_bytes(void) { return g_alloc_bytes; }

/* One reusable staging buffer per thread for surface uploads, instead of a new one per upload (community patch #96).
 * The upload itself stays synchronous: #96 also deferred the fence wait to overlap uploads, but
 * nvmtl_vk_image_destroy() frees an image and its memory at once, so an app that uploads a surface and frees it
 * (IOSurface-backed textures do) would leave the GPU copying into freed memory. A thread keeps at most
 * NVMTL_UPSTAGE_KEEP bytes between uploads (a 4K BGRA frame); a larger one-off upload frees its buffer afterwards. */
#define NVMTL_UPSTAGE_KEEP (32u << 20)
typedef struct { nvk_buffer buf; nvk_cmdbuf cb; } nvmtl_upstage;
static pthread_key_t g_upstage_key; static pthread_once_t g_upstage_once = PTHREAD_ONCE_INIT;
static void nvmtl_upstage_free(void *p)
{
    nvmtl_upstage *st = p;
    if (!st) return;
    if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
    free(st);
}
static void nvmtl_upstage_key_make(void)
{
    if (pthread_key_create(&g_upstage_key, nvmtl_upstage_free)) nvlog("stage: pthread_key_create FAILED");
}
static nvmtl_upstage *nvmtl_upstage_get(size_t size)
{
    pthread_once(&g_upstage_once, nvmtl_upstage_key_make);
    nvmtl_upstage *st = pthread_getspecific(g_upstage_key);
    if (!st) {
        st = calloc(1, sizeof *st);
        if (!st) return NULL;
        if (pthread_setspecific(g_upstage_key, st)) { free(st); return NULL; }
    }
    if (!st->buf.buf || st->buf.size < size) {
        if (st->buf.buf) nvmtl_vk_buffer_destroy(&st->buf);
        memset(&st->buf, 0, sizeof st->buf);
        if (nvmtl_vk_buffer_create(size, 1, &st->buf)) { memset(&st->buf, 0, sizeof st->buf); return NULL; }
    }
    return st;
}

// Streaming loads avoid serial PCIe reads from write-combining IOSurface pages.
// Ordinary memory, unaligned sources, short rows, and other CPUs retain memcpy.
#if defined(__x86_64__)
#include <immintrin.h>
__attribute__((target("sse4.1")))
static void nvmtl_copy_surface_stream(void *dst, const void *src, size_t n)
{
    const __m128i *s = (const __m128i *)src;
    char *d = (char *)dst;
    const size_t blocks = n / 64;
    _mm_mfence();
    for (size_t i = 0; i < blocks; i++, s += 4, d += 64) {
        const __m128i a = _mm_stream_load_si128((__m128i *)s);
        const __m128i b = _mm_stream_load_si128((__m128i *)s + 1);
        const __m128i c = _mm_stream_load_si128((__m128i *)s + 2);
        const __m128i e = _mm_stream_load_si128((__m128i *)s + 3);
        _mm_storeu_si128((__m128i *)d, a);
        _mm_storeu_si128((__m128i *)(d + 16), b);
        _mm_storeu_si128((__m128i *)(d + 32), c);
        _mm_storeu_si128((__m128i *)(d + 48), e);
    }
    _mm_mfence();
    memcpy(d, s, n - blocks * 64);
}
#endif
static void nvmtl_copy_from_surface(void *dst, const void *src, size_t n)
{
#if defined(__x86_64__)
    if (n >= 4096 && !((uintptr_t)src & 15) && __builtin_cpu_supports("sse4.1")) {
        nvmtl_copy_surface_stream(dst, src, n); return;
    }
#endif
    memcpy(dst, src, n);
}

// Surface-in from the IOSurface's own pages. nvmtl_vk_image_write reads every byte of the surface with the CPU, and
// WindowServer lets go of a client's surface after each frame, so for a large window most of that copy is page faults:
// a full-screen 4K Safari window took ~20 ms per upload against ~7 ms for a 3200x1800 one. Importing the locked pages as
// host memory (VK_EXT_external_memory_host) lets the copy engine read them, and the CPU never touches them (~8 ms at 4K).
// The caller holds the surface lock across the call; a cached import pins its pages until dropped.
// Non-zero when the pages cannot be imported (block-compressed format, base or length not a multiple of the import
// alignment, no host import on this device); the caller then uses nvmtl_vk_image_write.
// Imported surface pages for the host copies below. With a cache (the texture's own), the import is made once and
// reused while the surface keeps the same pages: importing pins the pages and maps them on the GPU, two RM calls each
// way, which cost more than the copy itself when it was redone for every frame (a 1080p window, every present).
// A kept import also keeps the surface's pages wired, so the bytes kept per process are capped (NVMTL_HOST_PAGES_MB,
// default 256, 0 = never keep); past the cap a copy imports and releases its pages as before.
static _Atomic uint64_t g_host_pages_kept;
static uint64_t g_host_pages_cap;
static void nvmtl_host_pages_cap_init(void)
{
    const char *value = getenv("NVMTL_HOST_PAGES_MB");
    if (!value || !*value) { g_host_pages_cap = 256ull << 20; return; }
    char *end;
    const long long mb = strtoll(value, &end, 10);
    if (end != value && !*end && mb > 0 && (uint64_t)mb <= (UINT64_MAX >> 20))
        g_host_pages_cap = (uint64_t)mb << 20;
}
static uint64_t nvmtl_host_pages_cap(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, nvmtl_host_pages_cap_init);
    return g_host_pages_cap;
}
static bool nvmtl_host_pages_reserve(size_t bytes)
{
    const uint64_t cap = nvmtl_host_pages_cap();
    if (bytes > cap) return false;
    uint64_t kept = atomic_load_explicit(&g_host_pages_kept, memory_order_relaxed);
    do {
        if (kept > cap - bytes) return false;
    } while (!atomic_compare_exchange_weak_explicit(&g_host_pages_kept, &kept, kept + bytes,
                                                     memory_order_relaxed, memory_order_relaxed));
    return true;
}
void nvmtl_vk_host_pages_drop(nvk_buffer *cache)
{
    if (!cache) return;
    if (cache->buf) {
        const uint64_t bytes = cache->size;
        nvmtl_vk_buffer_destroy(cache);
        atomic_fetch_sub_explicit(&g_host_pages_kept, bytes, memory_order_relaxed);
    }
    memset(cache, 0, sizeof *cache);
}
static nvk_buffer *nvmtl_host_pages(nvk_buffer *cache, void *base, size_t bytes, nvk_buffer *tmp)
{
    if (cache && cache->buf && cache->map == base && cache->size == bytes) return cache;
    if (cache && cache->buf) nvmtl_vk_host_pages_drop(cache);   // the surface's pages moved or it was resized
    nvk_buffer *b = cache && nvmtl_host_pages_reserve(bytes) ? cache : tmp;
    if (nvmtl_vk_buffer_import_host(base, bytes, b)) {
        if (b == cache) atomic_fetch_sub_explicit(&g_host_pages_kept, bytes, memory_order_relaxed);
        memset(b, 0, sizeof *b); return NULL;
    }
    return b;
}
static void nvmtl_host_pages_done(nvk_buffer *cache, nvk_buffer *hb) { if (hb && hb != cache) nvmtl_vk_buffer_destroy(hb); }
// NV12 planes can start inside a page. The caller verifies that rounding the
// plane down stays inside its IOSurface mapping. Upload and readback import the
// same whole-page span, never rounded past the supplied allocation end.
static int nvmtl_host_page_span(void **base, size_t *bytes, size_t bpp, size_t row,
                                uint32_t w, uint32_t h, size_t *offset)
{
    if (!*base || !g_host_align || (g_host_align & (g_host_align - 1)) || !bpp || !w || !h ||
        !row || row % bpp || row / bpp > UINT32_MAX || w > SIZE_MAX / bpp) return -1;
    const size_t pixels = (size_t)w * bpp;
    if (row < pixels || (size_t)(h - 1) > (SIZE_MAX - pixels) / row) return -1;
    const size_t need = (size_t)(h - 1) * row + pixels;
    const uintptr_t b = (uintptr_t)*base;
    const size_t at = b & (g_host_align - 1);
    if (need > *bytes || at % bpp || *bytes > SIZE_MAX - at || *bytes > UINTPTR_MAX - b) return -1;
    const size_t span = (*bytes + at) & ~(g_host_align - 1);
    if (span < at || need > span - at) return -1;
    *base = (void *)(b - at); *bytes = span; *offset = at;
    return 0;
}
// NVMTL_SURFIN_ORDERED (on by default, =0 off): the surface-in copy is ordered after earlier GPU reads of the image. Its
// layout transition started from top-of-pipe with no source access, so a composite still sampling the previous frame
// was not waited for (write-after-read: a possible torn frame).
static int nvmtl_surfin_ordered_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SURFIN_ORDERED"); on = !(e && e[0] == '0'); nvlog("ordered surface-in %s (NVMTL_SURFIN_ORDERED=%s)", on ? "on" : "off", e ? e : "unset"); }
    return on;
}
// A buffer-to-image copy into a multisample image is not valid Vulkan, and the copy engine raises an error for it that
// the GPU firmware may not recover from. Metal has no such upload either, so the request is refused and named.
static int nvmtl_copy_into_multisample(const char *who, const nvk_image *img)
{
    if (!img || img->samples <= 1) return 0;
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 8) nvlog("%s: %ux%u image has %u samples - a buffer is not copied into a multisample image, refused", who, img->w, img->h, img->samples);
    return 1;
}
static void nvmtl_record_host_upload(nvk_cmdbuf *cmd, nvk_image *img, const nvk_buffer *host,
                                     size_t offset, uint32_t row_length)
{
    const int ordered = nvmtl_surfin_ordered_on();
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        ordered ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(cmd->cb, ordered ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
    VkBufferImageCopy bic = { (VkDeviceSize)offset, row_length, 0, { nvmtl_copy_aspect(img), 0, 0, 1 },
        { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyBufferToImage(cmd->cb, (VkBuffer)host->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier toRead = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(cmd->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          0, 0, NULL, 0, NULL, 1, &toRead);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

int nvmtl_vk_image_write_host(nvk_queue *q, nvk_image *img, void *base, size_t row_bytes, size_t bytes, nvk_buffer *cache)
{
    if (nvmtl_copy_into_multisample("image_write_host", img)) return -1;
    const size_t bpp = img->bpp ? img->bpp : 4;
    size_t at;
    if (img->bw > 1 || img->bh > 1 || nvmtl_host_page_span(&base, &bytes, bpp, row_bytes, img->w, img->h, &at)) return -1;
    nvk_buffer tmp, *hp = nvmtl_host_pages(cache, base, bytes, &tmp);
    if (!hp) return -1;
    nvk_cmdbuf c;
    if (nvmtl_vk_cmd_begin(q, &c)) { nvmtl_host_pages_done(cache, hp); return -1; }
    nvmtl_record_host_upload(&c, img, hp, at, (uint32_t)(row_bytes / bpp));
    const int rc = nvmtl_vk_upload_submit_wait_at(&c, "surface upload (imported pages)",
        g_p010_fence_trace.active ? &g_p010_fence_trace : NULL);
    nvmtl_host_pages_done(cache, hp);
    return rc;
}
int nvmtl_vk_image_write_host_traced(nvk_queue *q, nvk_image *img, void *base, size_t row_bytes, size_t bytes,
                                     nvk_buffer *cache, const nvmtl_surface_upload_trace *tag)
{
    nvmtl_p010_fence_context prior = g_p010_fence_trace, trace;
    if (!nvmtl_p010_fence_context_make(&trace, tag, NVMTL_P010_FENCE_ROUTE_HOST))
        return nvmtl_vk_image_write_host(q, img, base, row_bytes, bytes, cache);
    g_p010_fence_trace = trace;
    const int rc = nvmtl_vk_image_write_host(q, img, base, row_bytes, bytes, cache);
    if (!g_p010_fence_trace.emitted)
        nvmtl_p010_fence_emit(&g_p010_fence_trace, NVMTL_P010_FENCE_NOT_SUBMITTED, 0, rc);
    g_p010_fence_trace = prior;
    return rc;
}

static int nvmtl_vk_image_write_host_pair_impl(nvk_queue *q, const nvmtl_host_plane planes[2], void *base, size_t bytes,
                                               nvk_buffer *cache, nvmtl_p010_fence_context *trace)
{
    if (!base || !g_host_align || (g_host_align & (g_host_align - 1)) ||
        ((uintptr_t)base & (g_host_align - 1)) || bytes > UINTPTR_MAX - (uintptr_t)base) return -1;
    const size_t component_bytes = planes[0].image ? planes[0].image->bpp : 0;
    if (component_bytes != 1 && component_bytes != 2) return -1;
    size_t offsets[2];
    for (unsigned i = 0; i < 2; ++i) {
        const nvmtl_host_plane *plane = &planes[i];
        const uintptr_t address = (uintptr_t)plane->plane;
        if (address < (uintptr_t)base || address - (uintptr_t)base >= bytes) return -1;
        const size_t offset = address - (uintptr_t)base;
        nvk_image *image = plane->image;
        if (!image || image->bpp != component_bytes * (i + 1) || image->samples > 1 || image->bw > 1 || image->bh > 1 ||
            image->mips != 1 || image->layers != 1 || (offset & 3)) return -1;
        size_t span = bytes - offset, relative;
        void *start = plane->plane;
        if (nvmtl_host_page_span(&start, &span, image->bpp, plane->row_bytes, image->w, image->h, &relative))
            return -1;
        offsets[i] = offset;
    }
    bytes &= ~(g_host_align - 1);
    nvk_buffer tmp, *host = nvmtl_host_pages(cache, base, bytes, &tmp);
    if (!host) return -1;
    nvk_cmdbuf cmd;
    int rc = nvmtl_vk_cmd_begin(q, &cmd);
    if (!rc) {
        for (unsigned i = 0; i < 2; ++i) {
            nvk_image *image = planes[i].image;
            nvmtl_record_host_upload(&cmd, image, host, offsets[i], (uint32_t)(planes[i].row_bytes / image->bpp));
        }
        rc = trace
            ? nvmtl_vk_submit_wait_context_at(&cmd, "NV12/P010 upload (imported pages)", trace)
            : nvmtl_vk_submit_wait_at(&cmd, "NV12/P010 upload (imported pages)");
    }
    nvmtl_host_pages_done(cache, host);
    return rc;
}
int nvmtl_vk_image_write_host_pair(nvk_queue *q, const nvmtl_host_plane planes[2], void *base, size_t bytes,
                                  nvk_buffer *cache)
{
    return nvmtl_vk_image_write_host_pair_impl(q, planes, base, bytes, cache, NULL);
}
int nvmtl_vk_image_write_host_pair_traced(nvk_queue *q, const nvmtl_host_plane planes[2], void *base, size_t bytes,
                                          nvk_buffer *cache, const nvmtl_surface_upload_trace *tag)
{
    nvmtl_p010_fence_context trace;
    if (!nvmtl_p010_fence_context_make(&trace, tag, NVMTL_P010_FENCE_ROUTE_HOST))
        return nvmtl_vk_image_write_host_pair_impl(q, planes, base, bytes, cache, NULL);
    const int rc = nvmtl_vk_image_write_host_pair_impl(q, planes, base, bytes, cache, &trace);
    if (!trace.emitted) nvmtl_p010_fence_emit(&trace, NVMTL_P010_FENCE_NOT_SUBMITTED, 0, rc);
    return rc;
}
// Synchronous pooled-staging batch upload for uncached small/medium IOSurfaces:
// packs eligible items into the thread-local nvmtl_upstage buffer and submits
// one synchronous copy batch, avoiding per-surface RM host-page pin/VA/GMMU
// import and teardown while keeping completion strictly before IOSurfaceUnlock
// and nvmtl_vram_tag_set. NVMTL_SURFIN_STAGE_BATCH=0 restores host-import only.
#define NVMTL_SURFIN_STAGE_ITEM_MAX  (8u << 20)
#define NVMTL_SURFIN_STAGE_BATCH_MAX (24u << 20)
static pthread_once_t g_surfin_stage_batch_once = PTHREAD_ONCE_INIT;
static int g_surfin_stage_batch_enabled;
static void nvmtl_surfin_stage_batch_init(void)
{
    const char *e = getenv("NVMTL_SURFIN_STAGE_BATCH");
    g_surfin_stage_batch_enabled = !(e && e[0] == '0');
    nvlog("vk: staged surface-in batch %s (NVMTL_SURFIN_STAGE_BATCH=%s)",
          g_surfin_stage_batch_enabled ? "ON" : "OFF", e ? e : "unset");
}
static int nvmtl_surfin_stage_batch_on(void)
{
    pthread_once(&g_surfin_stage_batch_once, nvmtl_surfin_stage_batch_init);
    return g_surfin_stage_batch_enabled;
}
static int nvmtl_surfin_item_stageable(const nvmtl_host_upload_item *it, size_t *tight_out, size_t *pack_out, size_t *align_out)
{
    nvk_image *img = it->img;
    if (!img || !img->img || !it->base || img->samples > 1 || img->bw > 1 || img->bh > 1) return 0;
    // Already-cached host-page imports incur no RM setup; keep them on the zero-copy host path.
    if (it->cache && it->cache->buf) return 0;
    const size_t bpp = img->bpp ? img->bpp : 4;
    if (!img->w || !img->h || img->w > SIZE_MAX / bpp) return 0;
    const size_t tight = (size_t)img->w * bpp;
    if (it->row_bytes < tight || img->h > SIZE_MAX / tight) return 0;
    if ((size_t)(img->h - 1) > (SIZE_MAX - tight) / it->row_bytes) return 0;
    const size_t src_span = (size_t)(img->h - 1) * it->row_bytes + tight;
    if (src_span > it->bytes) return 0;
    const size_t pack = tight * (size_t)img->h;
    if (!pack || pack > NVMTL_SURFIN_STAGE_ITEM_MAX) return 0;
    size_t align = 16;
    if (bpp > 16) align = (bpp + 15u) & ~(size_t)15u;
    while (align % bpp) align += 16;
    *tight_out = tight;
    *pack_out = pack;
    *align_out = align;
    return 1;
}
// Returns: 0 on success, 1 if staging buffer allocation failed (caller may fall back to host path), -1 on submit error.
static int nvmtl_surfin_run_staged(nvk_queue *q, const nvmtl_host_upload_item *items,
                                   const unsigned *idxs, const size_t *offs, const size_t *tights,
                                   unsigned n, size_t total_stage, int *per_rc)
{
    nvmtl_upstage *sl = nvmtl_upstage_get(total_stage);
    if (!sl || !sl->buf.map) return 1;
    for (unsigned j = 0; j < n; j++) {
        const unsigned k = idxs[j];
        nvk_image *img = items[k].img;
        nvmtl_vk_image_upload_barrier(img);
        uint8_t *dst = (uint8_t *)sl->buf.map + offs[j];
        const uint8_t *src = (const uint8_t *)items[k].base;
        const size_t tight = tights[j];
        if (items[k].row_bytes == tight) nvmtl_copy_from_surface(dst, src, tight * (size_t)img->h);
        else for (uint32_t y = 0; y < img->h; y++)
            nvmtl_copy_from_surface(dst + (size_t)y * tight, src + (size_t)y * items[k].row_bytes, tight);
    }
    int rc = -1;
    if (!nvmtl_vk_cmd_begin(q, &sl->cb)) {
        VkImageMemoryBarrier toDst[64], toRead[64];
        const int ordered = nvmtl_surfin_ordered_on();
        for (unsigned j = 0; j < n; j++) {
            const unsigned k = idxs[j];
            nvk_image *img = items[k].img;
            VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
            toDst[j] = (VkImageMemoryBarrier){
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
                ordered ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range
            };
            toRead[j] = (VkImageMemoryBarrier){
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range
            };
        }
        pvkCmdPipelineBarrier(sl->cb.cb, ordered ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, n, toDst);
        for (unsigned j = 0; j < n; j++) {
            const unsigned k = idxs[j];
            nvk_image *img = items[k].img;
            VkBufferImageCopy bic = { (VkDeviceSize)offs[j], 0, 0,
                                      { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
            pvkCmdCopyBufferToImage(sl->cb.cb, (VkBuffer)sl->buf.buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        }
        pvkCmdPipelineBarrier(sl->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              0, 0, NULL, 0, NULL, n, toRead);
        rc = nvmtl_vk_submit_wait_at(&sl->cb, "surface upload batch (staged)");
    }
    if (sl->buf.size > NVMTL_UPSTAGE_KEEP) { nvmtl_vk_buffer_destroy(&sl->buf); memset(&sl->buf, 0, sizeof sl->buf); }
    for (unsigned j = 0; j < n; j++)
        if (per_rc) per_rc[idxs[j]] = rc;
    return rc ? -1 : 0;
}
static int nvmtl_surfin_run_host(nvk_queue *q, const nvmtl_host_upload_item *items,
                                 const unsigned *idxs, unsigned n, int *per_rc, unsigned *submitted_out)
{
    nvk_buffer tmps[64];
    nvk_buffer *hps[64];
    size_t ats[64];
    unsigned valid[64];
    unsigned nvalid = 0;
    for (unsigned j = 0; j < n; j++) {
        const unsigned k = idxs[j];
        hps[j] = NULL; ats[j] = 0;
        nvk_image *img = items[k].img;
        if (!img || !img->img || nvmtl_copy_into_multisample("image_write_host_batch", img)) continue;
        const size_t bpp = img->bpp ? img->bpp : 4;
        void *base = items[k].base;
        size_t bytes = items[k].bytes;
        size_t at = 0;
        if (img->bw > 1 || img->bh > 1 || nvmtl_host_page_span(&base, &bytes, bpp, items[k].row_bytes, img->w, img->h, &at)) continue;
        nvmtl_vk_image_upload_barrier(img);
        nvk_buffer *hp = nvmtl_host_pages(items[k].cache, base, bytes, &tmps[j]);
        if (!hp) continue;
        hps[j] = hp; ats[j] = at;
        valid[nvalid++] = j;
        if (per_rc) per_rc[k] = 0;
    }
    if (!nvalid) return 0;
    if (submitted_out) *submitted_out += nvalid;
    nvk_cmdbuf c;
    if (nvmtl_vk_cmd_begin(q, &c)) {
        for (unsigned m = 0; m < nvalid; m++) {
            const unsigned j = valid[m], k = idxs[j];
            nvmtl_host_pages_done(items[k].cache, hps[j]);
            if (per_rc) per_rc[k] = -1;
        }
        return -1;
    }
    VkImageMemoryBarrier toDst[64], toRead[64];
    const int ordered = nvmtl_surfin_ordered_on();
    for (unsigned m = 0; m < nvalid; m++) {
        const unsigned j = valid[m], k = idxs[j];
        nvk_image *img = items[k].img;
        VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
        toDst[m] = (VkImageMemoryBarrier){
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            ordered ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range
        };
        toRead[m] = (VkImageMemoryBarrier){
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range
        };
    }
    pvkCmdPipelineBarrier(c.cb, ordered ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, nvalid, toDst);
    for (unsigned m = 0; m < nvalid; m++) {
        const unsigned j = valid[m], k = idxs[j];
        nvk_image *img = items[k].img;
        const size_t bpp = img->bpp ? img->bpp : 4;
        VkBufferImageCopy bic = { (VkDeviceSize)ats[j], (uint32_t)(items[k].row_bytes / bpp), 0,
                                  { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
        pvkCmdCopyBufferToImage(c.cb, (VkBuffer)hps[j]->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    }
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 0, NULL, 0, NULL, nvalid, toRead);
    const int rc = nvmtl_vk_submit_wait_at(&c, "surface upload batch (imported pages)");
    for (unsigned m = 0; m < nvalid; m++) {
        const unsigned j = valid[m], k = idxs[j];
        nvmtl_host_pages_done(items[k].cache, hps[j]);
        if (rc && per_rc) per_rc[k] = rc;
    }
    return rc;
}
int nvmtl_vk_image_write_host_batch(nvk_queue *q, const nvmtl_host_upload_item *items, unsigned count, int *per_rc)
{
    if (!items || !count || count > 64u) return -1;
    uint8_t dup_target[64];
    memset(dup_target, 0, sizeof dup_target);
    for (unsigned k = 0; k < count; k++) if (per_rc) per_rc[k] = -1;

    // Detect duplicate underlying VkImage handles across the entire batch before grouping.
    // Any repeated VkImage targets are serialized in input order so cross-group batching
    // can never reorder two uploads to the same VkImage (even across distinct nvk_image*).
    for (unsigned a = 0; a < count; a++) {
        if (!items[a].img || !items[a].img->img) continue;
        const void *vk_img = items[a].img->img;
        for (unsigned b = a + 1; b < count; b++) {
            if (items[b].img && items[b].img->img == vk_img) {
                dup_target[a] = 1;
                dup_target[b] = 1;
            }
        }
    }

    unsigned s_idx[64], h_idx[64];
    size_t s_offs[64], s_tights[64];
    unsigned nstaged = 0, nhost = 0;
    size_t total_stage = 0;
    const int stage_on = nvmtl_surfin_stage_batch_on();

    for (unsigned k = 0; k < count; k++) {
        if (dup_target[k]) continue;
        size_t tight = 0, pack = 0, align = 0;
        if (stage_on && nvmtl_surfin_item_stageable(&items[k], &tight, &pack, &align)) {
            const size_t rem = total_stage % align;
            const size_t pad = rem ? (align - rem) : 0;
            if (pad <= NVMTL_SURFIN_STAGE_BATCH_MAX - total_stage &&
                pack <= NVMTL_SURFIN_STAGE_BATCH_MAX - (total_stage + pad)) {
                s_idx[nstaged] = k;
                s_offs[nstaged] = total_stage + pad;
                s_tights[nstaged] = tight;
                total_stage += pad + pack;
                nstaged++;
                continue;
            }
        }
        h_idx[nhost++] = k;
    }

    int overall_rc = 0;
    unsigned submitted = 0;
    if (nstaged) {
        const int sr = nvmtl_surfin_run_staged(q, items, s_idx, s_offs, s_tights, nstaged, total_stage, per_rc);
        if (sr == 1) {
            for (unsigned j = 0; j < nstaged; j++) h_idx[nhost++] = s_idx[j];
        } else {
            submitted += nstaged;
            if (sr) overall_rc = sr;
        }
    }
    if (nhost) {
        const int hr = nvmtl_surfin_run_host(q, items, h_idx, nhost, per_rc, &submitted);
        if (hr && !overall_rc) overall_rc = hr;
    }
    // Serialize any duplicate VkImage targets strictly in input order.
    for (unsigned k = 0; k < count; k++) {
        if (!dup_target[k]) continue;
        size_t tight = 0, pack = 0, align = 0;
        if (stage_on && nvmtl_surfin_item_stageable(&items[k], &tight, &pack, &align)) {
            const size_t off0 = 0;
            const int sr = nvmtl_surfin_run_staged(q, items, &k, &off0, &tight, 1, pack, per_rc);
            if (sr != 1) {
                submitted += 1;
                if (sr && !overall_rc) overall_rc = sr;
                continue;
            }
        }
        const int hr = nvmtl_surfin_run_host(q, items, &k, 1, per_rc, &submitted);
        if (hr && !overall_rc) overall_rc = hr;
    }
    return submitted ? overall_rc : -1;
}

// A CPU-written IOSurface is uploaded at bind time (nvmtlSurfaceIn). Waiting for that copy put one GPU round trip
// into every bind of a changed surface: Chromium with CPU raster binds a fresh tile surface per draw and its GPU
// process spent its scroll frames in these waits. The copy now takes the async region
// path: it has its own staging buffer, queue order and its SHADER_READ barrier put it before the draw that samples
// the image, and the handle is finished before a readback, destroy or re-upload. Apps only: WindowServer's surfaces
// keep the synchronous upload. NVMTL_ASYNC_SURFACE_UPLOAD=0 turns it off.
static __thread int g_up_force_async;   // set by nvmtl_vk_image_write for one surface upload
static int nvmtl_async_surface_upload(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_ASYNC_SURFACE_UPLOAD"), *me = getprogname();
        on = e ? e[0] == '1' : !(me && !strcmp(me, "WindowServer"));
        nvlog("vk: async surface upload %s (NVMTL_ASYNC_SURFACE_UPLOAD=%s)", on ? "ON" : "OFF", e ? e : "unset");
    }
    return on;
}
int nvmtl_vk_image_write(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes)
{
    if (nvmtl_copy_into_multisample("image_write", img)) return -1;
    if (nvmtl_async_surface_upload() && img->bw <= 1 && img->bh <= 1 && (img->layers ? img->layers : 1) == 1) {
        g_up_force_async = 1;
        const int rc = nvmtl_vk_image_write_region_level_layer(q, img, src, row_bytes, 0, 0, img->w, img->h, 0, 0);
        g_up_force_async = 0;
        return rc;
    }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(img->w, img->bw), rows = nvmtl_blocks(img->h, img->bh);
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t tight = (size_t)cols * bpp;
    nvmtl_upstage *sl = nvmtl_upstage_get(tight * (size_t)rows);
    if (!sl) return -1;
    uint8_t *dst = (uint8_t *)sl->buf.map;
    if (row_bytes == tight) nvmtl_copy_from_surface(dst, src, tight * (size_t)rows);   /* a 4K surface is 2160 rows of 15 KB: one pass, not 2160 calls */
    else for (uint32_t y = 0; y < rows; y++)
        nvmtl_copy_from_surface(dst + (size_t)y * tight, (const uint8_t *)src + (size_t)y * row_bytes, tight);
    nvk_cmdbuf *const c = &sl->cb;
    if (nvmtl_vk_cmd_begin(q, c)) return -1;
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toDst = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, nvmtl_surfin_ordered_on() ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, nvmtl_surfin_ordered_on() ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toDst);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)sl->buf.buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    VkImageMemoryBarrier toRead = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &toRead);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const int rc = nvmtl_vk_upload_submit_wait_at(c, "surface upload",
        g_p010_fence_trace.active ? &g_p010_fence_trace : NULL);
    if (sl->buf.size > NVMTL_UPSTAGE_KEEP) { nvmtl_vk_buffer_destroy(&sl->buf); memset(&sl->buf, 0, sizeof sl->buf); }
    return rc;
}
int nvmtl_vk_image_write_traced(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                const nvmtl_surface_upload_trace *tag)
{
    nvmtl_p010_fence_context prior = g_p010_fence_trace, trace;
    if (!nvmtl_p010_fence_context_make(&trace, tag, NVMTL_P010_FENCE_ROUTE_STAGING_SYNC))
        return nvmtl_vk_image_write(q, img, src, row_bytes);
    g_p010_fence_trace = trace;
    const int rc = nvmtl_vk_image_write(q, img, src, row_bytes);
    if (!g_p010_fence_trace.emitted)
        nvmtl_p010_fence_emit(&g_p010_fence_trace, NVMTL_P010_FENCE_NOT_SUBMITTED, 0, rc);
    g_p010_fence_trace = prior;
    return rc;
}

int nvmtl_vk_copy_buffer_batch(nvk_queue *q, const nvmtl_copy_op *ops, unsigned count)
{
    if (!count) return 0;
    const uint64_t t0 = nvmtl_perf_now();
    size_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        const nvmtl_copy_op *o = &ops[i];
        if (!o->size) continue;
        if (!o->src || !o->dst || !o->src->buf || !o->dst->buf) return -1;
        if (o->src_off > o->src->size || o->size > o->src->size - o->src_off ||
            o->dst_off > o->dst->size || o->size > o->dst->size - o->dst_off) return -1;
        total += o->size;
    }
    if (!total) return 0;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    nvmtl_vk_cmd_barrier(&c);
    for (unsigned i = 0; i < count; i++) {
        const nvmtl_copy_op *o = &ops[i];
        if (!o->size) continue;
        VkBufferCopy bc = { o->src_off, o->dst_off, o->size };
        pvkCmdCopyBuffer(c.cb, (VkBuffer)o->src->buf, (VkBuffer)o->dst->buf, 1, &bc);
        if (nvmtl_fx_records_on()) {
            const uint64_t da = nvmtl_vk_buffer_address(o->dst), sa = nvmtl_vk_buffer_address(o->src);
            pthread_mutex_lock(&g_fx_lock);
            nvmtl_fx_copy_note(&g_fx, da ? da + o->dst_off : 0, o->size, sa ? sa + o->src_off : 0,
                               o->src->map ? (const uint8_t *)o->src->map + o->src_off : NULL,
                               g_cmd_submitted, c.cb, c.fx.total);
            pthread_mutex_unlock(&g_fx_lock);
        }
    }
    nvmtl_vk_cmd_barrier(&c);
    const int k0 = g_perf_kind; g_perf_kind |= 2;
    const int r = nvmtl_vk_submit_wait(&c);
    g_perf_kind = k0;
    nvmtl_perf_note(NVP_COPY, t0, total);
    return r;
}

int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer(&c, src, srcOff, dst, dstOff, size)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    const int k0 = g_perf_kind; g_perf_kind |= 2;
    const int r = nvmtl_vk_submit_wait(&c);
    g_perf_kind = k0;
    nvmtl_perf_note(NVP_COPY, t0, size);
    return r;
}

int nvmtl_vk_image_read(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes)
{
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    if (g_state != 1 || !img || !img->img) return -1;
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(img->w, img->bw), rows = nvmtl_blocks(img->h, img->bh);
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_read: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    // SurfaceOut also reads images last used as sampled/storage images or blit
    // destinations. A completed fence does not change their image layout or
    // provide the transfer-read dependency. Transition the copied subresource.
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        (VkImageLayout)img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &toSrc);
    img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage.buf, 1, &bic);
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t y = 0; y < rows; y++) memcpy((uint8_t *)dst + y * row_bytes, src + (size_t)y * cols * bpp, (size_t)cols * bpp);
    return 0;
}
// The readback counterpart of nvmtl_vk_image_write_host: the GPU copies the image straight into the surface's own
// pages (imported as a buffer), so a surface without family VRAM (a 256 MB BAR1 that is full refuses whole windows)
// costs one copy on the GPU instead of a copy into the staging buffer plus a CPU memcpy of every row.
int nvmtl_vk_image_read_host(nvk_queue *q, nvk_image *img, void *base, size_t row_bytes, size_t bytes, nvk_buffer *cache)
{
    if (g_state != 1 || !img || !img->img) return -1;
    const size_t bpp = img->bpp ? img->bpp : 4;
    size_t at;
    if (img->bw > 1 || img->bh > 1 || nvmtl_host_page_span(&base, &bytes, bpp, row_bytes, img->w, img->h, &at)) return -1;
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    if (g_state != 1 || !img || !img->img) return -1;
    nvk_buffer tmp, *hp = nvmtl_host_pages(cache, base, bytes, &tmp);
    if (!hp) return -1;
    nvk_buffer hb = *hp;
    nvk_cmdbuf c;
    if (nvmtl_vk_cmd_begin(q, &c)) { nvmtl_host_pages_done(cache, hp); return -1; }
    VkImageSubresourceRange range = { nvmtl_barrier_aspect(img), 0, 1, 0, 1 };
    VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        (VkImageLayout)img->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, range };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &toSrc);
    img->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkBufferImageCopy bic = { (VkDeviceSize)at, (uint32_t)(row_bytes / bpp), 0, { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hb.buf, 1, &bic);
    // the CPU reads these pages after the fence: make the transfer writes visible to host reads
    VkMemoryBarrier toHost = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, NULL, 0, NULL);
    const int rc = nvmtl_vk_submit_wait_at(&c, "surface readback (imported pages)");
    nvmtl_host_pages_done(cache, hp);
    return rc;
}

static int nvmtl_copy_has_image(const char *what, const nvk_image *img)
{
    if (img && img->img) return 1;
    static _Atomic unsigned said;   // the first few name the texture; a per-frame copy must not flood the log
    if (atomic_fetch_add(&said, 1) >= 16) return 0;
    if (!img) { nvlog("%s: no texture - not copied", what); return 0; }
    nvlog("%s: texture %ux%u fmt %u type %u layers %u mips %u usage 0x%x placed %d sysmem %u has no VkImage - not copied",
          what, img->w, img->h, img->fmt, img->mtl_type, img->layers, img->mips, img->usage, img->placed, img->sysmem);
    return 0;
}

static void img_to(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to,
                   VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS)
{
    if ((VkImageLayout)img->layout == to) return;
    VkImageSubresourceRange r = { nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, img->layers ? img->layers : 1 };
    const VkAccessFlags asked = srcA;
    srcA = nvmtl_hz_clean_src(c, img, srcA);   // hazard model: no wait on an image nothing earlier in this buffer touched
    if (asked && !srcA) {
        atomic_fetch_add(&g_bars[NVMTL_BARS_TRANSITION_NOWAIT], 1);
        if (nvmtl_layout_general_on() && nvmtl_hz_mode() == 1 && img->layout != VK_IMAGE_LAYOUT_UNDEFINED && img->layout != VK_IMAGE_LAYOUT_PREINITIALIZED) {
            atomic_fetch_add(&g_bars[NVMTL_BARS_TRANSITION_SKIPPED], 1); img->layout = to; return;
        }
    }
    atomic_fetch_add(&g_bars[NVMTL_BARS_TRANSITION], 1);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, srcA, dstA,
        (VkImageLayout)img->layout, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, r };
    nvmtl_sample_pattern pattern = c->sample_pattern;
    VkSampleLocationEXT positions[8]; VkSampleLocationsInfoEXT locations;
    if (g_sample_locations && img->samples > 1 && (r.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        if (pattern.count != img->samples) nvmtl_sample_default(img->samples, &pattern);
        locations = nvmtl_sample_info(&pattern, positions);

        b.pNext = &locations;
    }
    pvkCmdPipelineBarrier(c->cb, srcS, dstS, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}

static void nvmtl_private_depth_layout(nvk_cmdbuf *c, nvk_image *img, VkImageLayout to)
{
    VkSampleLocationEXT positions[8]; nvmtl_sample_pattern pattern;
    if (nvmtl_sample_default(img->samples ? img->samples : 1, &pattern)) return;
    VkSampleLocationsInfoEXT locations = nvmtl_sample_info(&pattern, positions);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, &locations,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        (VkImage)img->img, {nvmtl_barrier_aspect(img), 0, img->mips ? img->mips : 1, 0, img->layers ? img->layers : 1} };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    img->layout = to;
}
int nvmtl_vk_cmd_prepare_sampled_image(nvk_cmdbuf *c, nvk_image *img, int storage)
{
    if (!c || !img || c->in_rp) return -1;
    const VkImageLayout to = storage ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (g_sample_locations && img->samples > 1 && (nvmtl_barrier_aspect(img) & VK_IMAGE_ASPECT_DEPTH_BIT))
        nvmtl_private_depth_layout(c, img, to);
    else img_to(c, img, to, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT | (storage ? VK_ACCESS_SHADER_WRITE_BIT : 0),
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    return 0;
}

// Asynchronous texture upload (NVMTL_ASYNC_TEX_UPLOAD, default ON for non-IOSurface textures; 0 disables, 1 forces all).
// replaceRegion otherwise submits a copy and drains the GPU before returning, so an app that uploads textures while the GPU
// is busy stalls once per upload. With async on, a region upload gets a pooled staging buffer and its own command buffer,
// submits without waiting, and keeps its handle on the image (nvk_image.up_token). The handle is finished before anything
// overwrites, reads back, migrates or frees that image's memory -- see plugin/nvmtl_tex_upload.h for the invariants.
static int nvmtl_async_tex_upload_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("NVMTL_ASYNC_TEX_UPLOAD");
        mode = !e || !*e ? 2 : e[0] == '0' ? 0 : 1;
        nvlog("vk: async texture upload %s (NVMTL_ASYNC_TEX_UPLOAD=%s)",
              mode == 2 ? "ON for non-IOSurface (default)" : mode == 1 ? "ON (all)" : "OFF", e ? e : "unset");
    }
    return mode;
}
static int nvmtl_async_stage_pool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_ASYNC_STAGE_POOL"); on = !(e && e[0] == '0'); }
    return on;
}
#define NVMTL_ASYNC_STAGE_CAP 16
#define NVMTL_ASYNC_STAGE_MAX_ONE (16u << 20)
#define NVMTL_ASYNC_STAGE_MAX_TOTAL (32u << 20)
#define NVMTL_ASYNC_INFLIGHT_CAP 32
static pthread_mutex_t g_async_stage_lock = PTHREAD_MUTEX_INITIALIZER;
static nvk_buffer g_async_stage_pool[NVMTL_ASYNC_STAGE_CAP];
static unsigned g_async_stage_n;
static size_t g_async_stage_bytes;
typedef struct nvmtl_asyncup {
    nvmtl_inflight infl;
    nvk_buffer stage;
    nvk_cmdbuf cb;
    nvk_image *owner;
    struct nvmtl_asyncup *prev, *next;
    int listed;
    nvmtl_p010_fence_context p010_trace;
} nvmtl_asyncup;
static pthread_mutex_t g_asyncup_mutex = PTHREAD_MUTEX_INITIALIZER;
static nvmtl_asyncup *g_asyncup_head, *g_asyncup_tail;
static unsigned g_asyncup_n;
static void nvmtl_asyncup_stage_put(nvk_buffer *b)
{
    if (!b || !b->buf) return;
    if (nvmtl_async_stage_pool_on() && g_state == 1 && b->size <= NVMTL_ASYNC_STAGE_MAX_ONE) {
        pthread_mutex_lock(&g_async_stage_lock);
        if (g_async_stage_n < NVMTL_ASYNC_STAGE_CAP && g_async_stage_bytes + b->size <= NVMTL_ASYNC_STAGE_MAX_TOTAL) {
            g_async_stage_pool[g_async_stage_n++] = *b;
            g_async_stage_bytes += b->size;
            memset(b, 0, sizeof *b);
            pthread_mutex_unlock(&g_async_stage_lock);
            return;
        }
        pthread_mutex_unlock(&g_async_stage_lock);
    }
    nvmtl_vk_buffer_destroy(b);
}
static void nvmtl_asyncup_unlink_locked(nvmtl_asyncup *au)
{
    if (!au || !au->listed) return;
    if (au->prev) au->prev->next = au->next; else g_asyncup_head = au->next;
    if (au->next) au->next->prev = au->prev; else g_asyncup_tail = au->prev;
    au->prev = au->next = NULL;
    au->listed = 0;
    if (g_asyncup_n) __atomic_sub_fetch(&g_asyncup_n, 1, __ATOMIC_RELEASE);
}
static uint64_t nvmtl_asyncup_take(nvk_image *img)
{
    if (!img) return 0;
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    const uint64_t token = nvmtl_up_before_consume(&s);
    img->up_token = 0;
    if (token) {
        nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
        au->owner = NULL;
        nvmtl_asyncup_unlink_locked(au);
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
    return token;
}
static void nvmtl_asyncup_store(nvk_image *img, uint64_t token)
{
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state s = { img->up_token };
    nvmtl_up_set(&s, token);
    img->up_token = s.infl;
    nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
    if (au) {
        au->owner = img;
        au->prev = g_asyncup_tail;
        au->next = NULL;
        if (g_asyncup_tail) g_asyncup_tail->next = au; else g_asyncup_head = au;
        g_asyncup_tail = au;
        au->listed = 1;
        __atomic_add_fetch(&g_asyncup_n, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
}
static void nvmtl_asyncup_finish(uint64_t token)
{
    if (!token) return;
    nvmtl_asyncup *au = (nvmtl_asyncup *)(uintptr_t)token;
    const int rc = nvmtl_vk_submit_finish_traced(&au->infl, au->p010_trace.active ? &au->p010_trace : NULL);
    if (!rc) nvmtl_asyncup_stage_put(&au->stage);
    else nvmtl_vk_buffer_destroy(&au->stage);
    free(au);
}
static void nvmtl_asyncup_reap_done(void)
{
    if (g_state != 1 || !pvkGetFenceStatus) return;
    nvmtl_asyncup *ready = NULL;
    pthread_mutex_lock(&g_asyncup_mutex);
    for (nvmtl_asyncup *au = g_asyncup_head; au; ) {
        nvmtl_asyncup *next = au->next;
        if (au->infl.fence && pvkGetFenceStatus(g_dev, au->infl.fence) == VK_SUCCESS) {
            if (au->owner && au->owner->up_token == (uint64_t)(uintptr_t)au) au->owner->up_token = 0;
            au->owner = NULL;
            nvmtl_asyncup_unlink_locked(au);
            au->next = ready;
            ready = au;
        }
        au = next;
    }
    pthread_mutex_unlock(&g_asyncup_mutex);
    while (ready) {
        nvmtl_asyncup *au = ready;
        ready = au->next;
        au->next = NULL;
        nvmtl_asyncup_finish((uint64_t)(uintptr_t)au);
    }
}
static int nvmtl_asyncup_stage_take(size_t bytes, nvk_buffer *out)
{
    memset(out, 0, sizeof *out);
    nvmtl_asyncup_reap_done();
    if (nvmtl_async_stage_pool_on()) {
        const size_t max_fit = bytes > (128u << 10) ? bytes * 2 : (256u << 10);
        pthread_mutex_lock(&g_async_stage_lock);
        int best = -1;
        for (unsigned i = 0; i < g_async_stage_n; i++) {
            const size_t sz = g_async_stage_pool[i].size;
            if (sz >= bytes && sz <= max_fit && (best < 0 || sz < g_async_stage_pool[best].size)) best = (int)i;
        }
        if (best >= 0) {
            *out = g_async_stage_pool[best];
            g_async_stage_bytes -= out->size;
            g_async_stage_pool[best] = g_async_stage_pool[--g_async_stage_n];
            pthread_mutex_unlock(&g_async_stage_lock);
            return 0;
        }
        pthread_mutex_unlock(&g_async_stage_lock);
    }
    size_t alloc_sz = bytes;
    if (nvmtl_async_stage_pool_on() && alloc_sz <= NVMTL_ASYNC_STAGE_MAX_ONE) {
        const size_t min_sz = 64u << 10;
        if (alloc_sz < min_sz) alloc_sz = min_sz;
        else if (alloc_sz <= (1u << 20)) {
            size_t p2 = min_sz;
            while (p2 < alloc_sz) p2 <<= 1;
            alloc_sz = p2;
        } else {
            alloc_sz = (alloc_sz + (64u << 10) - 1u) & ~((size_t)(64u << 10) - 1u);
        }
    }
    return nvmtl_vk_buffer_create(alloc_sz, 1, out);
}
// WindowServer P010 planes need the same queue-order dependency as asynchronous texture uploads, but the CPU-written
// IOSurface cannot stay locked until a fence completes. Copy a compact snapshot into owned, coherent staging while the
// caller's IOSurface read lock is held, submit both planes together, then retire the staging on a background waiter.
// The small cache retains exact-size VkBuffer objects after their fences complete; larger stages also benefit from the
// existing exact-size buffer park. Both caches are bounded, as is the total in-flight staging budget.
#define NVMTL_ASYNC_PLANES_MAX_COUNT 8u
#define NVMTL_ASYNC_PLANES_MAX_BYTES (128ull << 20)
#define NVMTL_ASYNC_PLANES_DIRECT_MAX_COUNT 2u
#define NVMTL_ASYNC_PLANES_DIRECT_MAX_BYTES (128ull << 20)
#define NVMTL_ASYNC_PLANES_CACHE_BYTES (64ull << 20)
#define NVMTL_ASYNC_PLANES_CACHE_COUNT 8u
typedef struct nvmtl_asyncplanes nvmtl_asyncplanes;
typedef struct nvmtl_asyncplanes_stage {
    nvk_buffer buffer;
    struct nvmtl_asyncplanes_stage *next;
} nvmtl_asyncplanes_stage;
struct nvmtl_asyncplanes {
    nvmtl_inflight infl;
    nvk_buffer stage;
    nvk_cmdbuf cb;
    VkImage dst[2];
    size_t reserved_bytes;
    unsigned planes;
    unsigned direct;
    VkBuffer source;
    VkDeviceSize offsets[2];
    uint32_t row_lengths[2];        // texels per row; 0 means tightly packed
    size_t spans[2];                // bytes touched in each source range
    void *lease_context;
    void (*lease_release)(void *);
    nvmtl_p010_fence_context p010_trace;
    nvmtl_asyncplanes *all_next;    // also pins each VkImage until the upload is retired
};
static pthread_mutex_t g_asyncplanes_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_asyncplanes_cond = PTHREAD_COND_INITIALIZER;
static nvmtl_asyncplanes *g_asyncplanes_all;
static nvmtl_asyncplanes_stage *g_asyncplanes_stage_cache;
static uint64_t g_asyncplanes_snapshot_bytes, g_asyncplanes_direct_bytes, g_asyncplanes_cache_bytes;
static unsigned g_asyncplanes_snapshot_count, g_asyncplanes_direct_count, g_asyncplanes_cache_count;
static _Atomic unsigned g_asyncplanes_global_count;
static pthread_once_t g_asyncplanes_queue_once = PTHREAD_ONCE_INIT;
static dispatch_queue_t g_asyncplanes_queue;

static void nvmtl_asyncplanes_wake_waiters(void)
{
    pthread_mutex_lock(&g_asyncplanes_mutex);
    pthread_cond_broadcast(&g_asyncplanes_cond);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
}

static int nvmtl_asyncplanes_has_image_locked(VkImage img)
{
    for (nvmtl_asyncplanes *au = g_asyncplanes_all; au; au = au->all_next)
        if (au->dst[0] == img || (au->planes > 1 && au->dst[1] == img)) return 1;
    return 0;
}

static int nvmtl_asyncplanes_pending_image(VkImage img)
{
    if (!img || !atomic_load_explicit(&g_asyncplanes_global_count, memory_order_acquire)) return 0;
    pthread_mutex_lock(&g_asyncplanes_mutex);
    const int pending = nvmtl_asyncplanes_has_image_locked(img);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
    return pending;
}

static void nvmtl_asyncplanes_budget_release_locked(const nvmtl_asyncplanes *au)
{
    // Every reservation is released exactly once: either when an unsubmitted token is discarded or when its
    // completed token leaves the registry.
    if (au->direct) {
        g_asyncplanes_direct_count--;
        g_asyncplanes_direct_bytes -= au->reserved_bytes;
    } else {
        g_asyncplanes_snapshot_count--;
        g_asyncplanes_snapshot_bytes -= au->reserved_bytes;
    }
}

static void nvmtl_asyncplanes_remove_locked(nvmtl_asyncplanes *au)
{
    nvmtl_asyncplanes **at = &g_asyncplanes_all;
    while (*at && *at != au) at = &(*at)->all_next;
    if (*at) {
        *at = au->all_next;
        nvmtl_asyncplanes_budget_release_locked(au);
        atomic_fetch_sub_explicit(&g_asyncplanes_global_count, 1, memory_order_release);
    }
    au->all_next = NULL;
    pthread_cond_broadcast(&g_asyncplanes_cond);
}

static void nvmtl_asyncplanes_stage_retire(nvk_buffer *stage)
{
    if (!stage || !stage->buf) return;
    nvmtl_asyncplanes_stage *node = malloc(sizeof *node);
    if (node) {
        pthread_mutex_lock(&g_asyncplanes_mutex);
        if (g_asyncplanes_cache_count < NVMTL_ASYNC_PLANES_CACHE_COUNT &&
            stage->size <= NVMTL_ASYNC_PLANES_CACHE_BYTES - g_asyncplanes_cache_bytes) {
            node->buffer = *stage;
            node->next = g_asyncplanes_stage_cache;
            g_asyncplanes_stage_cache = node;
            g_asyncplanes_cache_bytes += stage->size;
            g_asyncplanes_cache_count++;
            memset(stage, 0, sizeof *stage);
            pthread_mutex_unlock(&g_asyncplanes_mutex);
            return;
        }
        pthread_mutex_unlock(&g_asyncplanes_mutex);
        free(node);
    }
    nvmtl_vk_buffer_retire(stage);
}

static void nvmtl_asyncplanes_queue_init(void)
{
    g_asyncplanes_queue = dispatch_queue_create("nvmtl.p010-upload-retirement", DISPATCH_QUEUE_SERIAL);
}

static void nvmtl_asyncplanes_finish(void *context)
{
    nvmtl_asyncplanes *au = context;
    // This fence wait is off the compositor thread. The serial queue follows the VkQueue's own order, so resources
    // retire FIFO and a completed fence also covers every earlier upload.
    const int rc = nvmtl_vk_submit_finish_traced(&au->infl,
        au->p010_trace.active ? &au->p010_trace : NULL);
    if (rc || g_state != 1) {
        // Queue/fence ownership is uncertain. Keep this token, staging, and image pins forever; the image-destroy,
        // readback, and migration guards below re-check backend state before releasing backing memory.
        pthread_mutex_lock(&g_asyncplanes_mutex);
        pthread_cond_broadcast(&g_asyncplanes_cond);
        pthread_mutex_unlock(&g_asyncplanes_mutex);
        return;
    }

    // The fence is complete, so this exact-size coherent stage can be reused. Image grace saw the token during
    // submit_finish and deferred its destination; after dropping the token, run grace once more.
    nvmtl_asyncplanes_stage_retire(&au->stage);
    pthread_mutex_lock(&g_asyncplanes_mutex);
    nvmtl_asyncplanes_remove_locked(au);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
    // The lease release can tear down ObjC objects and must run after registry unpinning and outside every backend lock.
    if (au->lease_release) au->lease_release(au->lease_context);
    free(au);
    nvmtl_image_grace_reap();
}

static int nvmtl_asyncplanes_reserve(nvmtl_asyncplanes *au, size_t bytes, int direct)
{
    pthread_mutex_lock(&g_asyncplanes_mutex);
    const unsigned count = direct ? g_asyncplanes_direct_count : g_asyncplanes_snapshot_count;
    const uint64_t used = direct ? g_asyncplanes_direct_bytes : g_asyncplanes_snapshot_bytes;
    const unsigned max_count = direct ? NVMTL_ASYNC_PLANES_DIRECT_MAX_COUNT : NVMTL_ASYNC_PLANES_MAX_COUNT;
    const uint64_t max_bytes = direct ? NVMTL_ASYNC_PLANES_DIRECT_MAX_BYTES : NVMTL_ASYNC_PLANES_MAX_BYTES;
    if (count >= max_count || bytes > max_bytes - used) {
        pthread_mutex_unlock(&g_asyncplanes_mutex);
        return -1;
    }
    if (direct) { g_asyncplanes_direct_count++; g_asyncplanes_direct_bytes += bytes; }
    else { g_asyncplanes_snapshot_count++; g_asyncplanes_snapshot_bytes += bytes; }
    au->reserved_bytes = bytes;
    au->direct = direct != 0;
    pthread_mutex_unlock(&g_asyncplanes_mutex);
    return 0;
}

static void nvmtl_asyncplanes_release_reservation(nvmtl_asyncplanes *au)
{
    pthread_mutex_lock(&g_asyncplanes_mutex);
    nvmtl_asyncplanes_budget_release_locked(au);
    pthread_cond_broadcast(&g_asyncplanes_cond);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
}

static void nvmtl_asyncplanes_stage_get(size_t bytes, nvk_buffer *out)
{
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_asyncplanes_mutex);
    nvmtl_asyncplanes_stage **at = &g_asyncplanes_stage_cache;
    while (*at && (*at)->buffer.size != bytes) at = &(*at)->next;
    if (*at) {
        nvmtl_asyncplanes_stage *node = *at;
        *at = node->next;
        *out = node->buffer;
        g_asyncplanes_cache_bytes -= node->buffer.size;
        if (g_asyncplanes_cache_count) g_asyncplanes_cache_count--;
        free(node);
    }
    pthread_mutex_unlock(&g_asyncplanes_mutex);
    if (!out->buf) (void)nvmtl_vk_buffer_create(bytes, 1, out);
}

static void nvmtl_asyncplanes_track(nvmtl_asyncplanes *au)
{
    pthread_mutex_lock(&g_asyncplanes_mutex);
    au->all_next = g_asyncplanes_all;
    g_asyncplanes_all = au;
    atomic_fetch_add_explicit(&g_asyncplanes_global_count, 1, memory_order_release);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
}

static void nvmtl_asyncplanes_untrack(nvmtl_asyncplanes *au)
{
    pthread_mutex_lock(&g_asyncplanes_mutex);
    nvmtl_asyncplanes_remove_locked(au);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
}

static void nvmtl_asyncplanes_release_lease(nvmtl_asyncplanes *au)
{
    void (*release)(void *) = au->lease_release;
    void *context = au->lease_context;
    au->lease_release = NULL;
    au->lease_context = NULL;
    if (release) release(context);
}

static void nvmtl_asyncplanes_discard(nvmtl_asyncplanes *au, int tracked)
{
    if (tracked) nvmtl_asyncplanes_untrack(au);
    else nvmtl_asyncplanes_release_reservation(au);
    if (g_state == 1) nvmtl_asyncplanes_stage_retire(&au->stage);
    nvmtl_asyncplanes_release_lease(au);
    free(au);
    if (tracked) nvmtl_image_grace_reap();
}

static int nvmtl_asyncplanes_trace_refusal(nvmtl_p010_fence_context *trace, int status)
{
    if (trace && trace->active)
        nvmtl_p010_fence_emit(trace, NVMTL_P010_FENCE_NOT_SUBMITTED, 0, status);
    return status;
}

static int nvmtl_asyncplanes_lease_refusal(nvmtl_p010_fence_context *trace,
                                           nvmtl_p010_source_lease *lease, int status)
{
    if (lease && lease->release) {
        void (*release)(void *) = lease->release;
        void *context = lease->context;
        lease->release = NULL;
        lease->context = NULL;
        release(context);
    }
    return nvmtl_asyncplanes_trace_refusal(trace, status);
}

static int nvmtl_asyncplanes_submit(nvk_queue *q, nvmtl_asyncplanes *au, nvk_image *const images[2])
{
    if (nvmtl_vk_cmd_begin(q, &au->cb)) {
        const int status = g_state == 1 ? NVMTL_SURFACE_UPLOAD_FALLBACK : NVMTL_SURFACE_UPLOAD_FAILED;
        nvmtl_asyncplanes_trace_refusal(&au->p010_trace, status);
        nvmtl_asyncplanes_discard(au, 0);
        return status;
    }

    VkBufferMemoryBarrier host_writes[2];
    memset(host_writes, 0, sizeof host_writes);
    for (uint32_t p = 0; p < au->planes; p++) {
        host_writes[p] = (VkBufferMemoryBarrier){ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, NULL,
            VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, au->source, au->offsets[p], au->spans[p] };
    }
    pvkCmdPipelineBarrier((VkCommandBuffer)au->cb.cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, au->planes, host_writes, 0, NULL);

    VkImageMemoryBarrier to_dst[2];
    memset(to_dst, 0, sizeof to_dst);
    for (uint32_t p = 0; p < au->planes; p++) {
        nvk_image *img = images[p];
        to_dst[p] = (VkImageMemoryBarrier){ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, au->dst[p],
            { nvmtl_barrier_aspect(img), 0, 1, 0, 1 } };
    }
    pvkCmdPipelineBarrier((VkCommandBuffer)au->cb.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, au->planes, to_dst);

    VkBufferImageCopy copies[2];
    VkImageMemoryBarrier to_read[2];
    memset(copies, 0, sizeof copies);
    memset(to_read, 0, sizeof to_read);
    for (uint32_t p = 0; p < au->planes; p++) {
        nvk_image *img = images[p];
        copies[p] = (VkBufferImageCopy){ au->offsets[p], au->row_lengths[p], 0,
            { nvmtl_copy_aspect(img), 0, 0, 1 }, { 0, 0, 0 }, { img->w, img->h, 1 } };
        to_read[p] = (VkImageMemoryBarrier){ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, au->dst[p],
            { nvmtl_barrier_aspect(img), 0, 1, 0, 1 } };
    }
    for (uint32_t p = 0; p < au->planes; p++)
        pvkCmdCopyBufferToImage((VkCommandBuffer)au->cb.cb, au->source, au->dst[p],
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copies[p]);
    pvkCmdPipelineBarrier((VkCommandBuffer)au->cb.cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, au->planes, to_read);

    // Register before submit so image-grace cannot drop either destination between QueueSubmit and retirement.
    nvmtl_asyncplanes_track(au);
    // Keep queue order and layout publication atomic with other submitters. The submit mutex is recursive and is also
    // taken by submit_begin_at; the outer hold spans its return through CPU-side layout publication.
    pthread_mutex_lock(&nvmtl_submit_mutex);
    const int submit_rc = nvmtl_vk_submit_begin_at(&au->cb, &au->infl, au->direct ? "P010 imported upload async" : "P010 surface upload async");
    if (submit_rc == 0) {
        for (uint32_t p = 0; p < au->planes; p++) images[p]->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pthread_mutex_unlock(&nvmtl_submit_mutex);
        if (au->p010_trace.active) {
            nvmtl_p010_fence_context deferred = au->p010_trace;
            nvmtl_p010_fence_emit(&deferred, NVMTL_P010_FENCE_DEFERRED, VK_SUCCESS, 0);
        }
        // The process-lifetime serial queue is initialized before recording. dispatch_async_f has no recoverable
        // enqueue refusal, so after QueueSubmit the completion token always reaches its waiter.
        dispatch_async_f(g_asyncplanes_queue, au, nvmtl_asyncplanes_finish);
        return NVMTL_SURFACE_UPLOAD_QUEUED;
    }
    pthread_mutex_unlock(&nvmtl_submit_mutex);
    if (!au->infl.queue_submit_attempted) {
        // -1/-2/-3 are known pre-QueueSubmit refusals (recording/counter failure, backend precondition, or dead CB).
        // FAILED is still terminal if the backend fell while preparing, but the borrowed source is no longer needed.
        const int status = g_state == 1 ? NVMTL_SURFACE_UPLOAD_FALLBACK : NVMTL_SURFACE_UPLOAD_FAILED;
        nvmtl_asyncplanes_trace_refusal(&au->p010_trace, submit_rc ? submit_rc : status);
        if (submit_rc == -3 && g_state == 1) nvmtl_vk_cmd_abandon(&au->cb);
        nvmtl_asyncplanes_discard(au, 1);
        return status;
    }
    if (au->p010_trace.active)
        nvmtl_p010_fence_emit(&au->p010_trace, NVMTL_P010_FENCE_SUBMIT_ERROR,
                              (int)au->infl.queue_submit_result, submit_rc);
    // QueueSubmit/device failure has uncertain ownership. Keep the tracked token, source lease, and staging.
    pthread_mutex_lock(&g_asyncplanes_mutex);
    pthread_cond_broadcast(&g_asyncplanes_cond);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
    return NVMTL_SURFACE_UPLOAD_FAILED;
}

// Async host-plane upload return contract is declared in nvmtl_vk.h. A FALLBACK means every refusal happened before
// QueueSubmit and the caller may use the synchronous uploader. FAILED means device/queue state is no longer safe to
// retry. The source spans are snapshotted before return, so the IOSurface may be unlocked immediately afterward.
int nvmtl_vk_image_write_host_planes_async(nvk_queue *q, nvk_image *const images[2],
                                           const void *const bases[2], const size_t row_bytes[2],
                                           const size_t available_bytes[2], uint32_t plane_count)
{
    return nvmtl_vk_image_write_host_planes_async_traced(q, images, bases, row_bytes,
                                                          available_bytes, plane_count, NULL);
}

int nvmtl_vk_image_write_host_planes_async_traced(nvk_queue *q, nvk_image *const images[2],
                                                  const void *const bases[2], const size_t row_bytes[2],
                                                  const size_t available_bytes[2], uint32_t plane_count,
                                                  const nvmtl_surface_upload_trace *tag)
{
    nvmtl_p010_fence_context trace = {0};
    (void)nvmtl_p010_fence_context_make(&trace, tag, NVMTL_P010_FENCE_ROUTE_SNAPSHOT_ASYNC);
    if (g_state != 1) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FAILED);
    if (!images || !bases || !row_bytes || !available_bytes || plane_count < 1 || plane_count > 2)
        return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);

    VkDeviceSize offsets[2] = {0, 0};
    size_t tight[2] = {0, 0}, plane_bytes[2] = {0, 0}, stage_bytes = 0;
    for (uint32_t p = 0; p < plane_count; p++) {
        nvk_image *img = images[p];
        if (!img || !img->img || !bases[p] || !img->w || !img->h || !row_bytes[p] || !available_bytes[p] ||
            (img->bpp != 2 && img->bpp != 4) || img->bw > 1 || img->bh > 1 || img->samples > 1 ||
            (img->layers && img->layers != 1) || (img->mips && img->mips != 1) ||
            !(img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        if (p && images[p] == images[0]) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        if ((size_t)img->w > SIZE_MAX / img->bpp) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        tight[p] = (size_t)img->w * img->bpp;
        if (row_bytes[p] < tight[p] || (size_t)img->h > SIZE_MAX / tight[p]) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        plane_bytes[p] = tight[p] * (size_t)img->h;
        if ((size_t)(img->h - 1) > (SIZE_MAX - tight[p]) / row_bytes[p] ||
            (size_t)(img->h - 1) * row_bytes[p] + tight[p] > available_bytes[p]) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        if (p) {
            if (stage_bytes > SIZE_MAX - 31) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
            stage_bytes = (stage_bytes + 31u) & ~(size_t)31u;  // AVX2 destination alignment; Vulkan's 4-byte rule is weaker.
        }
        offsets[p] = (VkDeviceSize)stage_bytes;
        if (stage_bytes > SIZE_MAX - plane_bytes[p]) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
        stage_bytes += plane_bytes[p];
    }
    if (!stage_bytes || stage_bytes > NVMTL_ASYNC_PLANES_MAX_BYTES)
        return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
    pthread_once(&g_asyncplanes_queue_once, nvmtl_asyncplanes_queue_init);
    if (!g_asyncplanes_queue) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);

    nvmtl_asyncplanes *au = calloc(1, sizeof *au);
    if (!au) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
    if (nvmtl_asyncplanes_reserve(au, stage_bytes, 0)) {
        free(au);
        return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
    }

    au->planes = plane_count;
    au->p010_trace = trace;
    au->source = VK_NULL_HANDLE;
    for (uint32_t p = 0; p < plane_count; p++) {
        au->dst[p] = (VkImage)images[p]->img;
        au->offsets[p] = offsets[p];
        au->row_lengths[p] = 0;
        au->spans[p] = plane_bytes[p];
    }
    nvmtl_asyncplanes_stage_get(stage_bytes, &au->stage);
    if (!au->stage.buf || !au->stage.map || au->stage.size < stage_bytes) {
        if (au->stage.buf) nvmtl_vk_buffer_destroy(&au->stage);
        nvmtl_asyncplanes_release_reservation(au);
        free(au);
        return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
    }

    for (uint32_t p = 0; p < plane_count; p++)
        nvmtl_p010_copy_plane((uint8_t *)au->stage.map + offsets[p], bases[p], row_bytes[p], tight[p], images[p]->h);
    au->source = (VkBuffer)au->stage.buf;
    return nvmtl_asyncplanes_submit(q, au, images);
}

int nvmtl_vk_image_copy_p010_source_planes_async(nvk_queue *q, nvk_image *const images[2],
                                                  uint32_t plane_count, nvmtl_p010_source_lease lease)
{
    return nvmtl_vk_image_copy_p010_source_planes_async_traced(q, images, plane_count, lease, NULL);
}

int nvmtl_vk_image_copy_p010_source_planes_async_traced(nvk_queue *q, nvk_image *const images[2],
                                                         uint32_t plane_count, nvmtl_p010_source_lease lease,
                                                         const nvmtl_surface_upload_trace *tag)
{
    nvmtl_p010_fence_context trace = {0};
    (void)nvmtl_p010_fence_context_make(&trace, tag, NVMTL_P010_FENCE_ROUTE_POOL_ASYNC);
    // A non-NULL release callback transfers one retained source lease to this API, including on safe refusal.
    if (!lease.release) return nvmtl_asyncplanes_trace_refusal(&trace, NVMTL_SURFACE_UPLOAD_FALLBACK);
    if (g_state != 1) return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FAILED);
    if (!images || plane_count < 1 || plane_count > 2 || !lease.buffer || !lease.buffer->buf ||
        !lease.buffer->map || !lease.buffer->imported || !lease.buffer->size)
        return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);

    uint32_t row_lengths[2] = {0, 0};
    size_t spans[2] = {0, 0};
    for (uint32_t p = 0; p < plane_count; p++) {
        nvk_image *img = images[p];
        if (!img || !img->img || !img->w || !img->h || (img->bpp != 2 && img->bpp != 4) ||
            img->bw > 1 || img->bh > 1 || img->samples > 1 ||
            (img->layers && img->layers != 1) || (img->mips && img->mips != 1) ||
            !(img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || (p && images[p] == images[0]) ||
            !lease.row_bytes[p] || lease.row_bytes[p] % img->bpp || (lease.offsets[p] & 3u) ||
            (size_t)img->w > SIZE_MAX / img->bpp)
            return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
        const size_t tight = (size_t)img->w * img->bpp;
        const size_t row_texels = lease.row_bytes[p] / img->bpp;
        if (row_texels < img->w || row_texels > UINT32_MAX ||
            (size_t)(img->h - 1) > (SIZE_MAX - tight) / lease.row_bytes[p])
            return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
        spans[p] = (size_t)(img->h - 1) * lease.row_bytes[p] + tight;
        if (lease.offsets[p] > lease.buffer->size || spans[p] > lease.buffer->size - lease.offsets[p])
            return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
        row_lengths[p] = row_texels == img->w ? 0u : (uint32_t)row_texels;
    }
    if (lease.buffer->size > NVMTL_ASYNC_PLANES_DIRECT_MAX_BYTES)
        return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
    pthread_once(&g_asyncplanes_queue_once, nvmtl_asyncplanes_queue_init);
    if (!g_asyncplanes_queue)
        return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);

    nvmtl_asyncplanes *au = calloc(1, sizeof *au);
    if (!au) return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
    if (nvmtl_asyncplanes_reserve(au, lease.buffer->size, 1)) {
        free(au);
        return nvmtl_asyncplanes_lease_refusal(&trace, &lease, NVMTL_SURFACE_UPLOAD_FALLBACK);
    }
    au->planes = plane_count;
    au->p010_trace = trace;
    au->source = (VkBuffer)lease.buffer->buf;
    au->lease_context = lease.context;
    au->lease_release = lease.release;
    for (uint32_t p = 0; p < plane_count; p++) {
        au->dst[p] = (VkImage)images[p]->img;
        au->offsets[p] = lease.offsets[p];
        au->row_lengths[p] = row_lengths[p];
        au->spans[p] = spans[p];
    }
    return nvmtl_asyncplanes_submit(q, au, images);
}

static void nvmtl_asyncplanes_wait_image(VkImage img)
{
    if (!img || !atomic_load_explicit(&g_asyncplanes_global_count, memory_order_acquire)) return;
    pthread_mutex_lock(&g_asyncplanes_mutex);
    while (g_state == 1 && nvmtl_asyncplanes_has_image_locked(img))
        pthread_cond_wait(&g_asyncplanes_cond, &g_asyncplanes_mutex);
    pthread_mutex_unlock(&g_asyncplanes_mutex);
}

// Public guard for CPU-side access or teardown: finish legacy async uploads, then wait for the background-owned P010
// token associated with this VkImage. Queue-ordered sampling does not wait here.
void nvmtl_vk_image_upload_barrier(nvk_image *img)
{
    if (!img) return;
    nvmtl_asyncup_finish(nvmtl_asyncup_take(img));
    nvmtl_asyncplanes_wait_image((VkImage)img->img);
}

void nvmtl_vk_image_upload_reap(void)
{
    if (__atomic_load_n(&g_asyncup_n, __ATOMIC_ACQUIRE)) nvmtl_asyncup_reap_done();
}

int nvmtl_vk_image_write_region_level(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_write_region_level_layer(q, img, src, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_write_region_level_layer(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                      uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    if (nvmtl_copy_into_multisample("image_write_region", img)) return -1;
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_write_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x > lw || w > lw - x || y > lh || h > lh - y) { nvlog("image_write_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_write_region: origin (%u,%u) is not block-aligned (%ux%u blocks)", x, y, img->bw, img->bh); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_write_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    const size_t tight = (size_t)cols * bpp;
    const size_t bytes = tight * rows;
    const int amode = nvmtl_async_tex_upload_mode();
    const int want_async = g_up_force_async || amode == 1 || (amode == 2 && !img->is_surface);
    pthread_mutex_lock(&g_asyncup_mutex);
    nvmtl_up_state upst = { img->up_token };
    uint64_t finish_first = 0;
    const nvmtl_up_submit mode = nvmtl_up_before_upload(&upst, want_async, &finish_first);
    pthread_mutex_unlock(&g_asyncup_mutex);
    nvmtl_asyncup *au = NULL;
    nvk_buffer *stageb, stage_sync;
    nvk_cmdbuf local_cb, *c;
    if (finish_first) nvmtl_asyncup_finish(nvmtl_asyncup_take(img));
    if (mode == NVMTL_UP_SUBMIT_ASYNC) {
        nvmtl_asyncup_reap_done();
        pthread_mutex_lock(&g_asyncup_mutex);
        const int room = g_asyncup_n < NVMTL_ASYNC_INFLIGHT_CAP;
        pthread_mutex_unlock(&g_asyncup_mutex);
        if (room) {
            au = (nvmtl_asyncup *)calloc(1, sizeof *au);
            if (!au || nvmtl_asyncup_stage_take(bytes, &au->stage)) { free(au); au = NULL; }
        }
        if (au && g_p010_fence_trace.active) g_p010_fence_trace.route = NVMTL_P010_FENCE_ROUTE_STAGING_ASYNC;
    }
    if (au) { stageb = &au->stage; c = &au->cb; }
    else {
        if (nvmtl_vk_stage(q, bytes, &stage_sync)) return -1;
        stageb = &stage_sync; c = &local_cb;
    }
    uint8_t *dst = (uint8_t *)stageb->map;
    if (row_bytes == tight) memcpy(dst, src, bytes);
    else for (uint32_t r = 0; r < rows; r++) memcpy(dst + (size_t)r * tight, (const uint8_t *)src + (size_t)r * row_bytes, tight);
    if (nvmtl_vk_cmd_begin(q, c)) {
        if (au && g_p010_fence_trace.active)
            nvmtl_p010_fence_emit(&g_p010_fence_trace, NVMTL_P010_FENCE_NOT_SUBMITTED, 0, -1);
        if (au) { nvmtl_asyncup_stage_put(&au->stage); free(au); }
        return -1;
    }
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)stageb->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    if (au) {
        // submit without waiting; queue order + the SHADER_READ barrier above order the copy before any later
        // draw that samples this image, and the handle is finished before a readback, destroy or re-upload.
        if (g_p010_fence_trace.active) {
            au->p010_trace = g_p010_fence_trace;
            au->p010_trace.route = NVMTL_P010_FENCE_ROUTE_STAGING_ASYNC;
            au->p010_trace.emitted = 0;
            memset(&au->p010_trace.wait, 0, sizeof au->p010_trace.wait);
        }
        const int submit_rc = nvmtl_vk_submit_begin_at(c, &au->infl, "tex upload async");
        if (submit_rc) {
            if (au->p010_trace.active) {
                nvmtl_p010_fence_emit(&au->p010_trace,
                    au->infl.queue_submit_attempted ? NVMTL_P010_FENCE_SUBMIT_ERROR : NVMTL_P010_FENCE_NOT_SUBMITTED,
                    au->infl.queue_submit_attempted ? (int)au->infl.queue_submit_result : 0, submit_rc);
                g_p010_fence_trace.emitted = 1;
            }
            nvmtl_vk_buffer_destroy(&au->stage); free(au); return -1;
        }
        if (au->p010_trace.active) {
            nvmtl_p010_fence_context deferred = au->p010_trace;
            nvmtl_p010_fence_emit(&deferred, NVMTL_P010_FENCE_DEFERRED, VK_SUCCESS, 0);
            g_p010_fence_trace.emitted = 1;
        }
        nvmtl_asyncup_store(img, (uint64_t)(uintptr_t)au);
        return 0;
    }
    return nvmtl_vk_upload_submit_wait_at(c, __func__,
        g_p010_fence_trace.active ? &g_p010_fence_trace : NULL);
}

int nvmtl_vk_image_read_region_level(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level)
{ return nvmtl_vk_image_read_region_level_layer(q, img, dst, row_bytes, x, y, w, h, level, 0); }
int nvmtl_vk_image_read_region_level_layer(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                                     uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{
    nvmtl_vk_image_upload_barrier(img);   // a readback must observe a pending async upload: finish it first
    if (g_state != 1 || !img || !img->img) return -1;
    if (layer >= (img->layers ? img->layers : 1)) { nvlog("image_read_region: layer %u — this image has %u", layer, img->layers ? img->layers : 1); return -1; }
    { const uint32_t lw = img->w >> level ? img->w >> level : 1, lh = img->h >> level ? img->h >> level : 1;
      if (!w || !h || x > lw || w > lw - x || y > lh || h > lh - y) { nvlog("image_read_region: %ux%u at (%u,%u) is outside %ux%u (level %u)", w, h, x, y, lw, lh, level); return -1; } }
    const size_t bpp = img->bpp ? img->bpp : 4;
    const uint32_t cols = nvmtl_blocks(w, img->bw), rows = nvmtl_blocks(h, img->bh);
    if (img->bw > 1 && ((x % img->bw) || (y % img->bh))) { nvlog("image_read_region: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (row_bytes < (size_t)cols * bpp) { nvlog("image_read_region: bytesPerRow %zu < %u blocks * %zu B", row_bytes, cols, bpp); return -1; }
    nvk_buffer stage;
    if (nvmtl_vk_stage(q, (size_t)cols * rows * bpp, &stage)) return -1;
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    img_to(&c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { 0, 0, 0, { nvmtl_copy_aspect(img), level, img->mtl_type == 7 ? 0u : layer, 1 }, { (int32_t)x, (int32_t)y, img->mtl_type == 7 ? (int32_t)layer : 0 }, { w, h, 1 } };
    pvkCmdCopyImageToBuffer(c.cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)stage.buf, 1, &bic);
    if (nvmtl_vk_submit_wait(&c)) return -1;
    const uint8_t *src = (const uint8_t *)stage.map;
    for (uint32_t r = 0; r < rows; r++) memcpy((uint8_t *)dst + (size_t)r * row_bytes, src + (size_t)r * cols * bpp, (size_t)cols * bpp);
    return 0;
}

int nvmtl_vk_copy_image(nvk_queue *q, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image(&c, src, sx, sy, dst, dx, dy, w, h)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_buffer_to_image(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    return nvmtl_vk_copy_buffer_to_image_layer(q, b, off, row_bytes, img, x, y, w, h, 0);
}
int nvmtl_vk_copy_buffer_to_image_layer(nvk_queue *q, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_buffer_to_image_layer(&c, b, off, row_bytes, img, x, y, w, h, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_copy_image_to_buffer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes)
{
    return nvmtl_vk_copy_image_to_buffer_layer(q, img, x, y, w, h, b, off, row_bytes, 0);
}
int nvmtl_vk_copy_image_to_buffer_layer(nvk_queue *q, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_copy_image_to_buffer_layer(&c, img, x, y, w, h, b, off, row_bytes, layer)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_cmd_draw_indirect(nvk_cmdbuf *c, nvk_buffer *b, size_t off)
{ if (c->nobind) return 0; NVMTL_SEMU_DRAW(c, pvkCmdDrawIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0)); return 1; }
int nvmtl_vk_cmd_draw_patches(nvk_cmdbuf *c, const nvk_pipeline *p, uint64_t fac, uint32_t istride, float scale, uint64_t cpx, uint64_t pix,
                              uint32_t start, uint32_t count, uint32_t instances, uint32_t baseInstance, nvk_buffer *ind, size_t indoff)
{
    if (c->nobind) return 0;
    if (!p || !p->tess || !fac) return -1;
    struct { uint64_t fac, cpx, pix; uint32_t istride; float scale; uint64_t vb[NVMTL_TESS_NVB]; } pc;
    _Static_assert(sizeof pc == NVMTL_TESS_PC_BYTES, "the TESC's push-constant block is 96 bytes, offsets 0/8/16/24/28/32");
    memset(&pc, 0, sizeof pc); pc.fac = fac; pc.cpx = cpx; pc.pix = pix; pc.istride = istride; pc.scale = scale;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    for (uint32_t k = 0; k < p->tess_nvb && k < NVMTL_TESS_NVB; k++) {
        uint32_t i = p->tess_vb[k]; nvmtl_slot *sl = t && i < NVMTL_NVIN ? &t->s[0][i] : NULL;
        if (!sl || sl->kind != NVMTL_SLOT_BUF || !sl->h || !sl->address) { static int said; if (said++ < 8) nvlog("tess draw: the pipeline pulls "
            "control points from vertex buffer index %u and nothing is bound there — NOT drawn", i); return -1; }
        pc.vb[k] = sl->address + sl->off;
        if (pc.vb[k] & 3) { static int said2; if (said2++ < 8) nvlog("tess draw: vertex buffer index %u is bound at an offset that is not "
            "4-byte aligned — NOT drawn (the TESC loads whole words)", i); return -1; }
    }
    pvkCmdPushConstants(c->cb, (VkPipelineLayout)p->layout, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, sizeof pc, &pc);
    if (!(c->dyn_valid & NVMTL_DYN_TOPOLOGY) || c->dyn_topology != VK_PRIMITIVE_TOPOLOGY_PATCH_LIST || c->dyn_restart != VK_FALSE) {
        pvkCmdSetPrimitiveTopology(c->cb, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
        pvkCmdSetPrimitiveRestartEnable(c->cb, VK_FALSE);
        c->dyn_topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST; c->dyn_restart = VK_FALSE; c->dyn_valid |= NVMTL_DYN_TOPOLOGY;
    }
    if (ind) pvkCmdDrawIndirect(c->cb, (VkBuffer)ind->buf, indoff, 1, 0);
    else pvkCmdDraw(c->cb, count, instances ? instances : 1, start, baseInstance);
    { static int told; if (!told++) nvlog("tess: first patch draw in this process (%s)", ind ? "indirect" : "direct"); }
    return 1;
}
int nvmtl_vk_cmd_draw_indexed_indirect(nvk_cmdbuf *c, nvk_buffer *idx, size_t idxOff, int is32, nvk_buffer *b, size_t off)
{
    if (!nvmtl_index_range_ok(idx, idxOff)) return 0;
    nvmtl_bind_index(c, idx, idxOff, is32);
    if (c->nobind) return 0;
    NVMTL_SEMU_DRAW(c, pvkCmdDrawIndexedIndirect(c->cb, (VkBuffer)b->buf, off, 1, 0));
    return 1;
}
void nvmtl_vk_cmd_dispatch_indirect(nvk_cmdbuf *c, nvk_pipeline *p, nvk_buffer *b, size_t off)
{
    c->host_copy_untracked = 1;
    nvmtl_bind_compute_pipeline(c, (VkPipeline)p->pipe);
    if (c->nobind) return;
    nvmtl_fx_note_dispatch(c, p);
    pvkCmdDispatchIndirect(c->cb, (VkBuffer)b->buf, off);
    nvmtl_order_barrier(c);
    nvmtl_dwit_mark(c, c->fx.total);
}

void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c)
{
    atomic_fetch_add(&g_bars[t_bar_site], 1); t_bar_site = NVMTL_BARS_LAYER;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
    nvmtl_hz_full_barrier(c);
}
void nvmtl_vk_cmd_barrier_c2c(nvk_cmdbuf *c)
{
    atomic_fetch_add(&g_bars[NVMTL_BARS_C2C], 1);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 1, &mb, 0, NULL, 0, NULL);
}

int nvmtl_vk_rt_available(void) { return nvmtl_vk_init() ? 0 : g_rt; }
int nvmtl_vk_barycentrics_available(void) { return nvmtl_vk_init() ? 0 : g_bary; }

// The build-time curve description NVK reads from the pNext chain of a box geometry (nvk/curves/nvk_curve.h, same layout).
#define NVMTL_VK_STRUCTURE_TYPE_NVK_CURVE_GEOMETRY ((VkStructureType)1000999101)
typedef struct { VkStructureType sType; const void *pNext; VkDeviceAddress controlPoints, radii, indices;
                 uint32_t controlPointStride, radiusStride, flags, segmentCount; } nvmtl_vk_curve_desc;
static _Thread_local nvmtl_vk_curve_desc g_curve_desc[NVMTL_MAX_GEOMS];

static uint32_t nvmtl_fill_geometries(const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, int instance,
                                      VkAccelerationStructureGeometryKHR *out, uint32_t *counts)
{
    if (instance) {
        out[0] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL, VK_GEOMETRY_TYPE_INSTANCES_KHR };
        out[0].geometry.instances = (VkAccelerationStructureGeometryInstancesDataKHR){
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, NULL, VK_FALSE, { .deviceAddress = instances_addr } };
        counts[0] = instance_count;
        return 1;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = (VkAccelerationStructureGeometryKHR){ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR, NULL,
                                                        g[i].is_boxes ? VK_GEOMETRY_TYPE_AABBS_KHR : VK_GEOMETRY_TYPE_TRIANGLES_KHR };
        if (g[i].is_curve) {
            g_curve_desc[i] = (nvmtl_vk_curve_desc){ NVMTL_VK_STRUCTURE_TYPE_NVK_CURVE_GEOMETRY, NULL, g[i].cp_addr, g[i].radius_addr,
                g[i].curve_indices, g[i].cp_stride, g[i].radius_stride, g[i].curve_flags, g[i].count };
            out[i].geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, &g_curve_desc[i], { .deviceAddress = 0 }, 24 };
        } else if (g[i].is_boxes)
            out[i].geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR, NULL, { .deviceAddress = g[i].boxes }, g[i].box_stride };
        else
            out[i].geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, NULL, (VkFormat)g[i].vertex_format,
                { .deviceAddress = g[i].vertices }, g[i].stride, g[i].max_vertex, (VkIndexType)g[i].index_type,
                { .deviceAddress = g[i].indices }, { .deviceAddress = 0 } };
        out[i].flags = g[i].opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
        counts[i] = g[i].count;
    }
    return n;
}

int nvmtl_vk_accel_sizes(const nvmtl_geom *g, uint32_t n, int instance, uint32_t instance_count, size_t *as_size, size_t *scratch_size)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    if (n > NVMTL_MAX_GEOMS) { nvlog("vk: %u geometries in one acceleration structure — more than %d carried", n, NVMTL_MAX_GEOMS); return -1; }
    // One per thread: the game encodes acceleration-structure builds from nine threads at once,
    // and shared these let two builds in flight overwrite each other's geometry.
    static _Thread_local VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static _Thread_local uint32_t counts[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, 0, instance_count, instance, geoms, counts);
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, VK_NULL_HANDLE, ng, geoms, NULL, { .deviceAddress = 0 } };
    VkAccelerationStructureBuildSizesInfoKHR sz = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    pvkGetAccelerationStructureBuildSizesKHR(g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, counts, &sz);
    *as_size = sz.accelerationStructureSize; *scratch_size = sz.buildScratchSize;
    return 0;
}

int nvmtl_vk_accel_create(nvk_buffer *backing, size_t size, int instance, nvk_accel *out)
{
    if (nvmtl_vk_init() || !g_rt) return -1;
    memset(out, 0, sizeof *out);
    VkAccelerationStructureCreateInfoKHR ci = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, NULL, 0, (VkBuffer)backing->buf, 0, size,
        instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, 0 };
    VkAccelerationStructureKHR as;
    VKCK(pvkCreateAccelerationStructureKHR(g_dev, &ci, NULL, &as), "vkCreateAccelerationStructureKHR");
    VkAccelerationStructureDeviceAddressInfoKHR ai = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, NULL, as };
    out->as = as; out->addr = pvkGetAccelerationStructureDeviceAddressKHR(g_dev, &ai); out->size = size; out->instance = instance;
    return 0;
}

void nvmtl_vk_accel_destroy(nvk_accel *a)
{
    if (a->as && pvkDestroyAccelerationStructureKHR) pvkDestroyAccelerationStructureKHR(g_dev, (VkAccelerationStructureKHR)a->as, NULL);
    a->as = NULL;
}

int nvmtl_vk_cmd_build_accel(nvk_cmdbuf *c, nvk_accel *dst, const nvmtl_geom *g, uint32_t n, uint64_t instances_addr, uint32_t instance_count, uint64_t scratch_addr)
{
    if (!g_rt || !dst->as) return -1;
    if (n > NVMTL_MAX_GEOMS) return -1;
    // One per thread: the game encodes acceleration-structure builds from nine threads at once,
    // and shared these let two builds in flight overwrite each other's geometry.
    static _Thread_local VkAccelerationStructureGeometryKHR geoms[NVMTL_MAX_GEOMS]; static _Thread_local uint32_t counts[NVMTL_MAX_GEOMS];
    static _Thread_local VkAccelerationStructureBuildRangeInfoKHR ranges[NVMTL_MAX_GEOMS];
    uint32_t ng = nvmtl_fill_geometries(g, n, instances_addr, instance_count, dst->instance, geoms, counts);
    for (uint32_t i = 0; i < ng; i++) ranges[i] = (VkAccelerationStructureBuildRangeInfoKHR){ counts[i], 0, 0, 0 };
    VkAccelerationStructureBuildGeometryInfoKHR bi = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR, NULL,
        dst->instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        VK_NULL_HANDLE, (VkAccelerationStructureKHR)dst->as, ng, geoms, NULL, { .deviceAddress = scratch_addr } };
    const VkAccelerationStructureBuildRangeInfoKHR *rp = ranges;
    pvkCmdBuildAccelerationStructuresKHR((VkCommandBuffer)c->cb, 1, &bi, &rp);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_accel(nvk_cmdbuf *c, nvk_accel *src, nvk_accel *dst)
{
    if (!g_rt || !src->as || !dst->as || !pvkCmdCopyAccelerationStructureKHR) return -1;
    VkCopyAccelerationStructureInfoKHR ci = { VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, NULL,
        (VkAccelerationStructureKHR)src->as, (VkAccelerationStructureKHR)dst->as, VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR };
    pvkCmdCopyAccelerationStructureKHR((VkCommandBuffer)c->cb, &ci);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

// Copy bytes out of a buffer that has no CPU mapping, through a host-visible staging buffer.
// Acceleration-structure instance descriptors may live in a Private buffer, and converting them
// from the Metal layout to the Vulkan one has to read them. The queue is flushed first, so every
// write already submitted has landed; descriptors produced by work still being encoded into the
// caller's own command buffer are not visible here, and a build that depends on those needs the
// conversion to happen on the GPU instead.
int nvmtl_vk_buffer_readback(nvk_buffer *b, size_t off, size_t len, void *dst)
{
    if (nvmtl_vk_init() || !b || !b->buf || !dst || !len) return -1;
    if (off > b->size || len > b->size - off) return -1;
    nvk_buffer tmp;
    if (nvmtl_vk_buffer_create(len, 1, &tmp) || !tmp.map) { nvmtl_vk_buffer_destroy(&tmp); return -1; }
    nvk_cmdbuf c;
    if (nvmtl_vk_cmd_begin(NULL, &c)) { nvmtl_vk_buffer_destroy(&tmp); return -1; }
    VkMemoryBarrier pre = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, NULL, 0, NULL);
    VkBufferCopy bc = { off, 0, len };
    pvkCmdCopyBuffer(c.cb, (VkBuffer)b->buf, (VkBuffer)tmp.buf, 1, &bc);
    VkMemoryBarrier post = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT };
    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &post, 0, NULL, 0, NULL);
    if (nvmtl_vk_submit_wait(&c)) { nvmtl_vk_buffer_destroy(&tmp); return -1; }
    memcpy(dst, tmp.map, len);
    nvmtl_vk_buffer_destroy(&tmp);
    return 0;
}

int nvmtl_vk_convert_instances(const void *mtl, uint32_t stride, uint32_t count, const uint64_t *as_addrs, uint32_t n_as, void *out,
                               uint32_t mtl_type, uint32_t *uid_out, const uint32_t *as_ift, uint32_t matrix_layout)
{
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *src = (const uint8_t *)mtl + (size_t)i * stride;
        const float *m = (const float *)src; const uint32_t *w = (const uint32_t *)(src + 48);
        VkAccelerationStructureInstanceKHR *d = (VkAccelerationStructureInstanceKHR *)out + i;
        memset(d, 0, sizeof *d);
        for (int r = 0; r < 3; r++) for (int col = 0; col < 4; col++)
            d->transform.matrix[r][col] = m[matrix_layout == 1 ? r * 4 + col : col * 3 + r];
        uint32_t options = w[0], mask = w[1], ift = w[2], as_index = w[3];
        uint32_t user = mtl_type == 1 ? w[4] : mtl_type == 3 ? w[3] : 0;
        if (uid_out) uid_out[i] = user;
        d->instanceCustomIndex = user & 0xFFFFFF;
        d->mask = mask & 0xFF;
        const uint32_t add = (mtl_type != 3 && as_ift && as_index < n_as) ? as_ift[as_index] : 0;
        uint64_t slot = (uint64_t)ift + (add & 0x7FFFFFu);
        if (slot > 0x7FFFFFu) { static unsigned said; if (said++ < 4)
            nvlog("vk: instance %u intersection function table slot %llu is past 0x7FFFFF - the table reads slot %u", i, (unsigned long long)slot, ift & 0x7FFFFFu);
            slot = ift & 0x7FFFFFu; }
        d->instanceShaderBindingTableRecordOffset = (uint32_t)slot | (add & 0x800000u);
        d->flags = options & 0xF;
        if (mtl_type == 3) {
            uint64_t ref; memcpy(&ref, src + 64, 8);
            d->accelerationStructureReference = ref;
            if (!ref) nvlog("vk: indirect instance %u names a nil structure - it is inactive", i);
        } else if (as_index < n_as) d->accelerationStructureReference = as_addrs[as_index];
        else { d->accelerationStructureReference = 0; nvlog("vk: instance %u names structure %u of %u — dropped", i, as_index, n_as); }
    }
    return 0;
}

#include "nvmtl_convert_instances_spv.h"
static pthread_mutex_t g_convinst_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_convinst_pipeline;
static VkPipelineLayout g_convinst_layout;

static int nvmtl_convinst_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_convinst_lock);
    if (g_convinst_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                   sizeof nvmtl_convert_instances_spv, nvmtl_convert_instances_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) {
        nvlog("instance conversion kernel: vkCreateShaderModule FAILED - the conversion stays on the CPU");
        goto done;
    }
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof(nvmtl_convinst_args) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                          stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (pvkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipeline) == VK_SUCCESS) {
            g_convinst_layout = layout; g_convinst_pipeline = pipeline; rc = 0;
        } else {
            nvlog("instance conversion kernel: vkCreateComputePipelines FAILED - the conversion stays on the CPU");
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_convinst_lock);
    return rc;
}

// Converting the Metal instance descriptors on the CPU can only ever see what has already been
// submitted. An Indirect descriptor names its structure with an id written INTO that buffer by the
// GPU, and a game may also transform the instances with its own kernel in the command buffer this
// build belongs to, so a host read returns whatever was there before that work ran - for Cyberpunk,
// zeros, which make a top-level structure full of null children. Running the same conversion as a
// dispatch in front of the build reads the descriptors at the point in the stream where they are
// actually valid. nvmtl_vk_convert_instances stays as the fallback for a layout the kernel's
// word-addressing cannot reach; the two are held to the same values by the equivalence check in the
// RT rig, which compares every output byte for all three descriptor types.
enum { NVMTL_CONVINST_WITNESS = 512 };
static nvk_buffer g_convinst_witness;
static uint32_t g_convinst_witness_count;

int nvmtl_vk_cmd_convert_witness(nvk_cmdbuf *c, nvk_buffer *converted, uint32_t count)
{
    if (!c || !converted) return -1;
    if (!g_convinst_witness.buf && nvmtl_vk_buffer_create(NVMTL_CONVINST_WITNESS, 1, &g_convinst_witness))
        return -1;
    size_t bytes = (size_t)count * 64;
    if (bytes > NVMTL_CONVINST_WITNESS) bytes = NVMTL_CONVINST_WITNESS;
    if (nvmtl_vk_cmd_copy_buffer(c, converted, 0, &g_convinst_witness, 0, bytes)) return -1;
    g_convinst_witness_count = (uint32_t)(bytes / 64);
    return 0;
}

// Whatever the last completed conversion left behind. A read that races a conversion still in
// flight shows the one before it, which is what is wanted: a value the GPU has actually written.
uint32_t nvmtl_vk_convert_witness_read(void *dst, uint32_t max_instances)
{
    if (!g_convinst_witness.map || !g_convinst_witness_count) return 0;
    uint32_t n = g_convinst_witness_count < max_instances ? g_convinst_witness_count : max_instances;
    memcpy(dst, g_convinst_witness.map, (size_t)n * 64);
    return n;
}

unsigned long long nvmtl_rt_count[NVMTL_RT_COUNTERS];
static pthread_mutex_t g_rt_count_lock = PTHREAD_MUTEX_INITIALIZER;

void nvmtl_rt_count_bump(int which)
{
    nvmtl_rt_count_add(which, 1);
}
// One lock per BUILD, not per instance. Counting 827,432 instances a run one bump at a time put nine
// encoding threads through a single mutex on the hot path - instrumentation heavy enough to change the
// thread interleaving it was measuring.
void nvmtl_rt_count_add(int which, unsigned long long n)
{
    if (which < 0 || which >= NVMTL_RT_COUNTERS || !n) return;
    pthread_mutex_lock(&g_rt_count_lock);
    nvmtl_rt_count[which] += n;
    pthread_mutex_unlock(&g_rt_count_lock);
}

void nvmtl_rt_census(void)
{
    static const char *name[NVMTL_RT_COUNTERS] = {
        "as_vram", "as_sysmem", "as_FAILED", "build_prim", "build_inst",
        "nil_struct", "nil_scratch", "conv_gpu", "conv_host", "instances", "fmt_uncarried",
        "as_SHORT", "scratch_SHORT", "scratch_ours", "as_dead", "size_unknown"
    };
    // A name table shorter than the enum prints "(null)=N" and hides which counter moved.
    _Static_assert(sizeof name / sizeof *name == NVMTL_RT_COUNTERS, "census name table is out of step with the counters");
    // Snapshot under the lock, print outside it. Holding the counter lock across a fopen and 16
    // fprintfs stopped all nine encoding threads' counter updates for the length of a file write.
    unsigned long long snap[NVMTL_RT_COUNTERS];
    pthread_mutex_lock(&g_rt_count_lock);
    for (int i = 0; i < NVMTL_RT_COUNTERS; i++) snap[i] = nvmtl_rt_count[i];
    pthread_mutex_unlock(&g_rt_count_lock);
    FILE *lg = nvmtl_log_begin();
    if (!lg) return;
    fprintf(lg, "pid %d NVMTL: RTCENSUS", getpid());
    for (int i = 0; i < NVMTL_RT_COUNTERS; i++) fprintf(lg, " %s=%llu", name[i], snap[i]);
    // The live allocator totals belong beside the counters: this line is the only RT report that
    // is not behind the log dedupe, and a structure count that only rises is a leak while one
    // that churns is not.
    uint64_t bm = 0, bg = 0, im = 0, ig = 0; size_t held = 0;
    nvmtl_vk_counts(&bm, &bg, &im, &ig, &held);
    // bind_lost is a DELIBERATE leak (res3 could not determine a buffer's backing), so it belongs on
    // the one line that is not behind the log dedupe. A leak the census cannot see is worse than a leak.
    fprintf(lg, " | bufs_live=%llu(made %llu) imgs_live=%llu held=%lluMB bind_lost=%llu(%lluMB)\n",
            (unsigned long long)(bm - bg), (unsigned long long)bm,
            (unsigned long long)(im - ig), (unsigned long long)(held >> 20),
            (unsigned long long)g_bind_lost, (unsigned long long)(g_bind_lost_bytes >> 20));
    nvmtl_log_end(lg);
}

int nvmtl_vk_cmd_convert_instances(nvk_cmdbuf *c, const nvmtl_convinst_args *args)
{
    if (!c || c->in_rp || !args || !args->count) return -1;
    if (!args->src || !args->dst || !args->uid || !args->astab) return -1;
    // The kernel indexes words, so a descriptor array that is not 4-byte aligned in both its
    // address and its stride has to go back to the CPU.
    if ((args->src & 3) || (args->stride & 3)) {
        nvlog("instance conversion kernel: address 0x%llx stride %u is not 4-byte aligned - the conversion stays on the CPU",
              (unsigned long long)args->src, args->stride);
        return -1;
    }
    if (nvmtl_convinst_init()) return -1;
    nvmtl_vk_cmd_barrier(c);
    // The app can resume compute work in this recording after the internal
    // conversion kernel. Keep its cached binding in sync with Vulkan's state.
    nvmtl_bind_compute_pipeline(c, g_convinst_pipeline);
    pvkCmdPushConstants(c->cb, g_convinst_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *args, args);
    pvkCmdDispatch(c->cb, (args->count + 63u) / 64u, 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_image_write_region(nvk_queue *q, nvk_image *img, const void *src, size_t row_bytes,
                                uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_write_region_level(q, img, src, row_bytes, x, y, w, h, 0); }
int nvmtl_vk_image_read_region(nvk_queue *q, nvk_image *img, void *dst, size_t row_bytes,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{ return nvmtl_vk_image_read_region_level(q, img, dst, row_bytes, x, y, w, h, 0); }

int nvmtl_vk_image_gen_mipmaps(nvk_queue *q, nvk_image *img)
{
    nvk_cmdbuf c; if (nvmtl_vk_cmd_begin(q, &c)) return -1;
    if (nvmtl_vk_cmd_image_gen_mipmaps(&c, img)) { nvmtl_vk_cmd_abandon(&c); return -1; }
    return nvmtl_vk_submit_wait(&c);
}

int nvmtl_vk_image_view_create(nvk_image *img, int bgra, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    return nvmtl_vk_image_view_create_ex(img, bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM, 0, baseLevel, levelCount, out_view);
}
static VkImageViewType nvmtl_vk_view_type_of(const nvk_image *img) {
    switch (img->mtl_type) { case 0: return VK_IMAGE_VIEW_TYPE_1D; case 1: return VK_IMAGE_VIEW_TYPE_1D_ARRAY; case 3: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        case 5: return VK_IMAGE_VIEW_TYPE_CUBE; case 6: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; case 7: return VK_IMAGE_VIEW_TYPE_3D; default: return VK_IMAGE_VIEW_TYPE_2D; }
}
static uint32_t nvmtl_vk_view_layers_of(const nvk_image *img) { return img->mtl_type == 7 ? 1u : (img->layers ? img->layers : 1u); }
int nvmtl_vk_image_view_create_ex(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) {
        nvlog("image_view_create: levels [%u,%u) is outside the %u level(s) this texture has", baseLevel, baseLevel + levelCount, img->mips);
        return -1;
    }
    VkFormat fmt = (VkFormat)vkfmt;
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(view)");
    *out_view = v;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_vw_add_ex(&g_vw, v, vci.image, vci.viewType + 1, vci.subresourceRange.baseArrayLayer, vci.subresourceRange.layerCount, vci.subresourceRange.baseMipLevel, vci.subresourceRange.levelCount); nvmtl_vw_tic_note(v); pthread_mutex_unlock(&g_sl_lock);
    }
    return 0;
}
int nvmtl_vk_image_view_create_aspect(nvk_image *img, uint32_t vkfmt, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount, void **out_view)
{
    if (nvmtl_vk_init()) return -1;
    if (!levelCount) levelCount = (img->mips ? img->mips : 1) - baseLevel;
    if (baseLevel + levelCount > (img->mips ? img->mips : 1)) { nvlog("image_view_create(aspect): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, img->mips); return -1; }
    if (img->fmt != vkfmt) { nvlog("image_view_create(aspect): view format %u is not the image's format %u", vkfmt, img->fmt); return -1; }
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img,
        nvmtl_vk_view_type_of(img), (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, baseLevel, levelCount, 0, nvmtl_vk_view_layers_of(img) } };
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(aspect view)");
    *out_view = v;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_vw_add_ex(&g_vw, v, vci.image, vci.viewType + 1, vci.subresourceRange.baseArrayLayer, vci.subresourceRange.layerCount, vci.subresourceRange.baseMipLevel, vci.subresourceRange.levelCount); nvmtl_vw_tic_note(v); pthread_mutex_unlock(&g_sl_lock);
    }
    return 0;
}
// A view's descriptor index (NVK keeps image views as indices into its device-wide descriptor table, and a heap slot's
// element stores that index) returns to NVK's free list the moment the view is destroyed and is handed to the next
// view created; a submit still in flight that read the slot before it was rewritten then stores through whatever that
// index describes now. With the image grace on, a view is destroyed only after the submits in flight at its death
// complete, exactly like an image; off, at once as before.
void nvmtl_vk_image_view_destroy(void *view)
{
    if (!view || g_state != 1) return;
    nvmtl_fb_cache_drop_view(view);
    if (nvmtl_image_grace_on()) {
        nvmtl_grace_img *e = calloc(1, sizeof *e);
        if (e) {
            e->img.view = view;   // img NULL: a view-only entry, nvmtl_vk_image_destroy_now destroys the view alone
            pthread_mutex_lock(&g_grace_lock);
            e->seq = nvmtl_grace_seq_locked();
            if (g_grace_tail) g_grace_tail->next = e; else g_grace_head = e;
            g_grace_tail = e; g_grace_n++;
            pthread_mutex_unlock(&g_grace_lock);
            return;
        }
    }
    pvkDestroyImageView(g_dev, (VkImageView)view, NULL);
}
int nvmtl_vk_texel_on(void) { return g_mutable && pvkCreateBufferView != NULL; }
int nvmtl_vk_texel_view_create(nvk_buffer *b, size_t offset, size_t range, uint32_t vkfmt, int storage, void **alias, void **view, int *storage_ok)
{
    *alias = *view = NULL; if (storage_ok) *storage_ok = 0;
    if (!nvmtl_vk_texel_on()) { nvlog("texel buffer: not carried on this device (mutable descriptors %d, vkCreateBufferView %s)", g_mutable, pvkCreateBufferView ? "yes" : "NO"); return -1; }
    if (!b || !b->buf || !b->mem) { nvlog("texel buffer: the buffer has no memory of its own (pooled/imported) — not carried"); return -1; }
    if (!range || offset + range > b->size) { nvlog("texel buffer: [%zu,+%zu) is outside the %zu-byte buffer", offset, range, b->size); return -1; }
    static PFN_vkGetPhysicalDeviceFormatProperties gfp; if (!gfp) gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties fp = { 0 }; if (gfp) gfp(g_pdev, (VkFormat)vkfmt, &fp);
    if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) { nvlog("texel buffer: VkFormat %u is not a uniform texel format on this device", vkfmt); return -1; }
    const int st = storage && (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
    if (storage && !st) { static int said; if (said++ < 4) nvlog("texel buffer: VkFormat %u is not a STORAGE texel format — the texture reads, its writes are refused", vkfmt); }
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, range,
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | (st ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0), VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer ab = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &ab), "vkCreateBuffer(texel alias)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, ab, &mr);
    const VkDeviceSize at = (VkDeviceSize)b->moff + offset;
    if (mr.alignment && at % mr.alignment) {
        nvlog("texel buffer: offset %llu is not a multiple of the texel alignment %llu — refused", (unsigned long long)at, (unsigned long long)mr.alignment);
        pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkResult r = pvkBindBufferMemory(g_dev, ab, (VkDeviceMemory)b->mem, at);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkBindBufferMemory(alias) -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    VkBufferViewCreateInfo vci = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, ab, (VkFormat)vkfmt, 0, range };
    VkBufferView v = VK_NULL_HANDLE;
    r = pvkCreateBufferView(g_dev, &vci, NULL, &v);
    if (r != VK_SUCCESS) { nvlog("texel buffer: vkCreateBufferView -> %d", r); pvkDestroyBuffer(g_dev, ab, NULL); return -1; }
    *alias = ab; *view = v; if (storage_ok) *storage_ok = st;
    return 0;
}
// A texel buffer view's descriptor index (heap bindings 3 and 4) has the same lifetime rule as an image view's: with the
// image grace on it is destroyed only after the submits in flight at its death complete.
void nvmtl_vk_texel_view_destroy(void *alias, void *view)
{
    if (!view && !alias) return;
    if (g_state == 1 && nvmtl_image_grace_on()) {
        nvmtl_grace_img *e = calloc(1, sizeof *e);
        if (e) {
            e->bufview = view; e->alias = alias;
            pthread_mutex_lock(&g_grace_lock);
            e->seq = nvmtl_grace_seq_locked();
            if (g_grace_tail) g_grace_tail->next = e; else g_grace_head = e;
            g_grace_tail = e; g_grace_n++;
            pthread_mutex_unlock(&g_grace_lock);
            return;
        }
    }
    nvmtl_vk_texel_view_destroy_now(alias, view);
}
static void nvmtl_vk_texel_view_destroy_now(void *alias, void *view)
{
    if (view && pvkDestroyBufferView) pvkDestroyBufferView(g_dev, (VkBufferView)view, NULL);
    if (alias) pvkDestroyBuffer(g_dev, (VkBuffer)alias, NULL);
}
int nvmtl_vk_bind_texel_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view, int storage)
{
    if (index >= NVMTL_NTEX) { nvlog("bind texel view: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    int rc = nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEXBUF, view, 0);
    if (index < NVMTL_NSTEX) nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, storage && view ? NVMTL_SLOT_TEXBUF : NVMTL_SLOT_NONE, storage ? view : NULL, 0);
    return rc;
}
static int nvmtl_spirv_texel_mask(const void *p, size_t n, uint64_t out[4])
{
    memset(out, 0, 4 * sizeof *out);
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    if (!p || n % 4 || nw < 5 || nw > UINT32_MAX || w[0] != 0x07230203u || !w[3] || w[3] > (1u << 22)) {
        nvlog("vk: descriptor scan REFUSED - invalid SPIR-V header"); return 0;
    }
    const uint32_t bound = w[3];
    struct descriptor_id { uint32_t offset, set; };
    struct descriptor_id *ids = calloc(bound, sizeof *ids);
    if (!ids) { nvlog("vk: descriptor scan REFUSED - out of memory"); return 0; }
    int ok = 0;
    // Record types/variables and sets first: decorations usually precede the definitions they name.
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || wc > nw - i) goto malformed;
        if ((op >= 19 && op <= 38) || op == 43 || op == 59 || op == 5341) {
            uint32_t at = (op == 43 || op == 59) ? 2 : 1;
            if (wc <= at || !w[i + at] || w[i + at] >= bound) goto malformed;
            ids[w[i + at]].offset = (uint32_t)i;
        }
        if (op == 71 && wc == 4 && w[i + 2] == 34) {
            if (!w[i + 1] || w[i + 1] >= bound) goto malformed;
            ids[w[i + 1]].set = w[i + 3];
        }
        i += wc;
    }
    for (size_t i = 5; i < nw; i += w[i] >> 16) {
        if ((w[i] & 0xffffu) != 71 || (w[i] >> 16) != 4 || w[i + 2] != 33) continue;
        uint32_t var = w[i + 1], binding = w[i + 3];
        if (!var || var >= bound) goto malformed;
        // Set 2 is the separately sized bindless heap; its working sampled-image arrays stay intact.
        if (ids[var].set > 1) continue;
        uint32_t v = ids[var].offset;
        if (!v || (w[v] & 0xffffu) != 59 || (w[v] >> 16) < 4) goto malformed;
        if (w[v + 3] != 0 && w[v + 3] != 2 && w[v + 3] != 12) continue;
        uint32_t type = w[v + 1];
        if (!type || type >= bound) goto malformed;
        uint32_t ptr = ids[type].offset;
        if (!ptr || (w[ptr] & 0xffffu) != 32 || (w[ptr] >> 16) != 4) goto malformed;
        type = w[ptr + 3];
        uint32_t t = 0, depth = 0;
        for (;;) {
            if (!type || type >= bound || !(t = ids[type].offset) || ++depth > 32) goto malformed;
            uint32_t op = w[t] & 0xffffu, wc = w[t] >> 16;
            if (op != 28 && op != 29) break;
            // Stage layouts have one descriptor per binding, not one descriptor per array element.
            // An array of one fits; larger, runtime and specialized arrays need a different layout.
            uint32_t c = op == 28 && wc == 4 && w[t + 3] < bound ? ids[w[t + 3]].offset : 0;
            uint32_t ct = c && (w[c] >> 16) == 4 && w[c + 1] < bound ? ids[w[c + 1]].offset : 0;
            if (!c || (w[c] & 0xffffu) != 43 || !ct || (w[ct] & 0xffffu) != 21 ||
                (w[ct] >> 16) != 4 || w[ct + 2] != 32 || w[c + 3] != 1) {
                nvlog("vk: pipeline REFUSED - descriptor array at set %u binding %u needs an array layout; stage bindings carry one descriptor",
                      ids[var].set, binding); goto done;
            }
            type = w[t + 2];
        }
        if ((w[t] & 0xffffu) == 25 && (w[t] >> 16) >= 4 && w[t + 3] == 5) {
            if (binding >= NVMTL_NBUF && binding < NVMTL_NBUF + NVMTL_NTEX) {
                uint32_t k = binding - NVMTL_NBUF; out[k >> 6] |= 1ull << (k & 63);
            } else if (binding >= NVMTL_STEX_BINDING_NUMBER && binding < NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX) {
                uint32_t k = binding - NVMTL_STEX_BINDING_NUMBER; out[2 + (k >> 6)] |= 1ull << (k & 63);
            }
        }
    }
    ok = 1;
    goto done;
malformed:
    nvlog("vk: descriptor scan REFUSED - malformed SPIR-V declarations");
done:
    if (!ok) memset(out, 0, 4 * sizeof *out);
    free(ids);
    return ok;
}

int nvmtl_vk_bind_texture_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
    if (index >= NVMTL_NTEX) { nvlog("bind texture view: index %u is outside [0,%d)", index, NVMTL_NTEX); return -1; }
    const nvmtl_slot *was = (c->table && set < 2) ? &((nvmtl_bindtable *)c->table)->s[set][NVMTL_NBUF + index] : NULL;
    const int same = was && was->kind == NVMTL_SLOT_TEX && was->h == view;
    int r = nvmtl_bind_slot(c, set, NVMTL_NBUF + index, NVMTL_SLOT_TEX, view, 0);
    if (!r && !same && c->table && set < 2) { extern uint32_t nvmtl_bl_slot(void *); ((nvmtl_bindtable *)c->table)->s[set][NVMTL_NBUF + index].size = view ? nvmtl_bl_slot(view) : 0; }
    return r;
}
int nvmtl_vk_bind_storage_view(nvk_cmdbuf *c, uint32_t set, uint32_t index, void *view)
{
    if (index >= NVMTL_NSTEX) return -1;
    nvmtl_fx_bind_storage(&c->fx, index, view);
    return nvmtl_bind_slot(c, set, NVMTL_STEX_BASE + index, view ? NVMTL_SLOT_TEX : NVMTL_SLOT_NONE, view, 0);
}

int nvmtl_vk_have_polygon_mode(void) { return g_dyn3; }
int nvmtl_vk_have_provoking_last(void) { return g_provoking; }
void nvmtl_vk_cmd_set_provoking_last(nvk_cmdbuf *c, int last)
{
    if (!g_provoking) return;
    const uint32_t v = last ? 1u : 0u;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_PROVOKING) && c->dyn_provoking_last == v) return;
    pvkCmdSetProvokingVertexModeEXT(c->cb, v ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
    c->dyn_provoking_last = v;
    c->dyn_valid |= NVMTL_DYN_PROVOKING;
}
int nvmtl_vk_cmd_set_polygon_mode(nvk_cmdbuf *c, int line)
{
    if (!g_dyn3 || !pvkCmdSetPolygonModeEXT) return -1;
    const uint32_t v = line ? 1u : 0u;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_POLY_MODE) && c->dyn_poly_line == v) return 0;
    pvkCmdSetPolygonModeEXT(c->cb, v ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    c->dyn_poly_line = v;
    c->dyn_valid |= NVMTL_DYN_POLY_MODE;
    return 0;
}

#include "nvmtl_visibility_sum_spv.h"
static pthread_mutex_t g_visibility_sum_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_visibility_sum_pipeline;
static VkPipelineLayout g_visibility_sum_layout;

static int nvmtl_visibility_sum_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_visibility_sum_lock);
    if (g_visibility_sum_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                   sizeof nvmtl_visibility_sum_spv, nvmtl_visibility_sum_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 24 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                                 VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                          stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_visibility_sum_layout = layout; g_visibility_sum_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_visibility_sum_lock);
    return rc;
}

int nvmtl_vk_cmd_sum_occlusion(nvk_cmdbuf *c, nvk_buffer *src, size_t first, uint32_t count, nvk_buffer *dst, size_t offset)
{
    if (!c || c->in_rp || !src || !dst || !count || first > src->size / 8 ||
        count > src->size / 8 - first || (offset & 7) || offset > dst->size || dst->size - offset < 8 ||
        nvmtl_visibility_sum_init()) return -1;
    struct { uint64_t src, dst; uint32_t count, pad; } args = {
        nvmtl_vk_buffer_address(src) + first * 8,
        nvmtl_vk_buffer_address(dst) + offset, count, 0
    };
    if (!args.src || !args.dst) return -1;
    nvmtl_vk_cmd_barrier(c);
    nvmtl_bind_compute_pipeline(c, g_visibility_sum_pipeline);
    pvkCmdPushConstants(c->cb, g_visibility_sum_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof args, &args);
    pvkCmdDispatch(c->cb, 1, 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

// Zeroes the leading `zero` words of every indirect-argument record of `args` (stride NVMTL_ICB_RECORD_WORDS) that lies
// outside the {location, length} range the GPU wrote at `range` (nvmtl_icb_range.h). Outside a render pass.
static pthread_mutex_t g_icb_mask_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_icb_mask_pipeline;
static VkPipelineLayout g_icb_mask_layout;
static int nvmtl_icb_mask_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_icb_mask_lock);
    if (g_icb_mask_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_icb_mask_spv, nvmtl_icb_mask_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 28 };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_icb_mask_layout = layout; g_icb_mask_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_icb_mask_lock);
    return rc;
}
int nvmtl_vk_cmd_icb_mask(nvk_cmdbuf *c, nvk_buffer *args, nvk_buffer *range, size_t range_off, uint32_t slots, uint32_t zero)
{
    if (!c || c->in_rp || !args || !range || !slots || (range_off & 3) || range_off > range->size || range->size - range_off < 8 ||
        args->size < (size_t)slots * NVMTL_ICB_RECORD_BYTES || nvmtl_icb_mask_init()) return -1;
    nvmtl_icb_mask_args a = { nvmtl_vk_buffer_address(args), nvmtl_vk_buffer_address(range) + range_off, slots, NVMTL_ICB_RECORD_WORDS, zero, 0 };
    if (!a.records || !a.range) return -1;
    nvmtl_vk_cmd_barrier(c);   // the GPU wrote the range in an earlier pass; the CPU wrote the records before submission
    nvmtl_bind_compute_pipeline(c, g_icb_mask_pipeline);
    pvkCmdPushConstants(c->cb, g_icb_mask_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 28, &a);
    pvkCmdDispatch(c->cb, nvmtl_icb_mask_groups(slots), 1, 1);
    nvmtl_vk_cmd_barrier(c);   // the indirect draws and dispatches read the records next
    return 0;
}

// Gathers the GPU-written ICB records (nvmtl_icb_record.h) into 5-word indirect arguments for one candidate pipeline.
static pthread_mutex_t g_icb_gather_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_icb_gather_pipeline;
static VkPipelineLayout g_icb_gather_layout;
static int nvmtl_icb_gather_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_icb_gather_lock);
    if (g_icb_gather_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_icb_gather_spv, nvmtl_icb_gather_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(nvmtl_icb_gather_args) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_icb_gather_layout = layout; g_icb_gather_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_icb_gather_lock);
    return rc;
}
// range: either {loc, len} from the caller (range == NULL) or the two words at range+range_off. Outside a render pass.
int nvmtl_vk_cmd_icb_gather(nvk_cmdbuf *c, nvk_buffer *records, nvk_buffer *out, size_t out_off, uint32_t slots, uint32_t compute, uint64_t pso, uint32_t ptype,
                            uint32_t loc, uint32_t len, const uint32_t *tg, uint32_t indexed, uint32_t cap, nvk_buffer *range, size_t range_off)
{
    if (!c || c->in_rp || !records || !out || !slots || slots > NVMTL_ICB_MAX_SLOTS || records->size < (size_t)slots * NVMTL_ICB_REC_BYTES ||
        (out_off & 3) || out_off > out->size || out->size - out_off < (size_t)slots * NVMTL_ICB_RECORD_BYTES || (range && ((range_off & 3) || range_off > range->size || range->size - range_off < 8)) || nvmtl_icb_gather_init()) return -1;
    nvmtl_icb_gather_args a = { nvmtl_vk_buffer_address(records), range ? nvmtl_vk_buffer_address(range) + range_off : 0, nvmtl_vk_buffer_address(out) + out_off,
        slots, compute, (uint32_t)pso, (uint32_t)(pso >> 32), range ? NVMTL_ICB_GATHER_RANGE_FROM_BUFFER : loc, range ? NVMTL_ICB_GATHER_RANGE_FROM_BUFFER : len, ptype, tg ? 1u : 0u, { tg ? tg[0] : 0u, tg ? tg[1] : 0u, tg ? tg[2] : 0u }, indexed, cap };
    if (!a.rec || !a.out || (range && !a.rng)) return -1;
    nvmtl_vk_cmd_barrier(c);   // the kernel that encoded the records ran in an earlier pass
    nvmtl_bind_compute_pipeline(c, g_icb_gather_pipeline);
    pvkCmdPushConstants(c->cb, g_icb_gather_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof a, &a);
    pvkCmdDispatch(c->cb, nvmtl_icb_mask_groups(slots), 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

// Copies the indices of the armed indexed commands of a GPU-written ICB into `dst` (cap 32-bit indices per slot).
static pthread_mutex_t g_icb_index_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_icb_index_pipeline;
static VkPipelineLayout g_icb_index_layout;
static int nvmtl_icb_index_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_icb_index_lock);
    if (g_icb_index_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_icb_index_spv, nvmtl_icb_index_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(nvmtl_icb_index_args) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_icb_index_layout = layout; g_icb_index_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_icb_index_lock);
    return rc;
}
int nvmtl_vk_cmd_icb_index_copy(nvk_cmdbuf *c, nvk_buffer *records, nvk_buffer *dst, uint32_t slots, uint32_t cap, uint32_t loc, uint32_t len, nvk_buffer *range, size_t range_off)
{
    uint64_t need;
    if (!c || c->in_rp || !records || !dst || !slots || !cap || slots > NVMTL_ICB_MAX_SLOTS || records->size < (size_t)slots * NVMTL_ICB_REC_BYTES ||
        __builtin_mul_overflow((uint64_t)slots, (uint64_t)cap, &need) || need > 0xFFFFFFFFull || dst->size < need * 4u ||
        (range && ((range_off & 3) || range_off > range->size || range->size - range_off < 8)) || nvmtl_icb_index_init()) return -1;
    nvmtl_icb_index_args a = { nvmtl_vk_buffer_address(records), range ? nvmtl_vk_buffer_address(range) + range_off : 0, nvmtl_vk_buffer_address(dst),
        slots, cap, range ? NVMTL_ICB_GATHER_RANGE_FROM_BUFFER : loc, range ? NVMTL_ICB_GATHER_RANGE_FROM_BUFFER : len };
    if (!a.rec || !a.dst || (range && !a.rng)) return -1;
    const uint64_t groups = (need + 63u) / 64u;
    const uint32_t gx = groups > 65535u ? 65535u : (uint32_t)groups, gy = (uint32_t)((groups + gx - 1u) / gx);
    if (gy > 65535u) return -1;
    nvmtl_vk_cmd_barrier(c);
    nvmtl_bind_compute_pipeline(c, g_icb_index_pipeline);
    pvkCmdPushConstants(c->cb, g_icb_index_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof a, &a);
    pvkCmdDispatch(c->cb, gx, gy, 1);
    nvmtl_vk_cmd_barrier(c);   // the indexed draws read the scratch indices as an index buffer next
    return 0;
}

// Per-command buffers of a GPU-encoded ICB (nvmtl_icb_record.h): the ordinary table snapshot is taken once per slot and stage, before
// the render pass resumes, and a compute pass overwrites the entries the slot's command recorded.
static pthread_mutex_t g_icb_patch_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_icb_patch_pipeline;
static VkPipelineLayout g_icb_patch_layout;
static int nvmtl_icb_patch_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_icb_patch_lock);
    if (g_icb_patch_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_icb_patch_spv, nvmtl_icb_patch_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(nvmtl_icb_patch_args) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_icb_patch_layout = layout; g_icb_patch_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_icb_patch_lock);
    return rc;
}
void nvmtl_vk_cmd_icb_tables_free(nvk_cmdbuf *c)
{
    if (!c) return;
    for (int w = 0; w < 2; w++) { free(c->icb_tabs[w]); c->icb_tabs[w] = NULL; }
    c->icb_ntabs = 0; c->icb_slot = 0;
}
void nvmtl_vk_cmd_icb_use(nvk_cmdbuf *c, uint32_t slot)
{
    if (!c) return;
    c->icb_slot = slot <= c->icb_ntabs ? slot : 0;
    nvmtl_bindtable *t = (nvmtl_bindtable *)c->table;
    if (t) { t->dirty[0] = 1; t->dirty[1] = 1; }   // the next draw must take its set again, with this slot's table
}
int nvmtl_vk_cmd_icb_tables(nvk_cmdbuf *c, nvk_buffer *records, nvk_buffer *dsts, uint32_t slots)
{
    if (!c || c->in_rp || !records || !dsts || !slots || slots > NVMTL_ICB_MAX_PATCH_SLOTS || records->size < (size_t)slots * NVMTL_ICB_REC_BYTES ||
        dsts->size < (size_t)slots * 16u || !dsts->map || nvmtl_icb_patch_init()) return -1;
    nvmtl_vk_cmd_icb_tables_free(c);
    uint64_t *list = (uint64_t *)dsts->map;
    for (int w = 0; w < 2; w++) {
        c->icb_tabs[w] = calloc((size_t)slots * 2u, sizeof(uint64_t));
        if (!c->icb_tabs[w]) { nvmtl_vk_cmd_icb_tables_free(c); return -1; }
        for (uint32_t i = 0; i < slots; i++) {
            VkDescriptorBufferInfo bi;
            c->icb_ntabs = 0;   // the snapshots here are the ordinary ones
            if (nvmtl_address_snapshot(c, (uint32_t)w, &bi)) { nvmtl_vk_cmd_icb_tables_free(c); return -1; }
            const nvmtl_address_page *page = (const nvmtl_address_page *)c->address_pages;
            const unsigned slot = (c->address_count - 1u) % NVMTL_TABLES_PER_PAGE;
            c->icb_tabs[w][2u * i] = (uint64_t)(uintptr_t)bi.buffer; c->icb_tabs[w][2u * i + 1u] = (uint64_t)bi.offset;
            list[(size_t)w * slots + i] = nvmtl_vk_buffer_address((nvk_buffer *)&page->buffer) + (uint64_t)slot * NVMTL_TABLE_BYTES;
        }
    }
    nvmtl_vk_cmd_barrier(c);   // the records were written by an earlier pass
    for (int w = 0; w < 2; w++) {
        nvmtl_icb_patch_args a = { nvmtl_vk_buffer_address(records), nvmtl_vk_buffer_address(dsts) + (uint64_t)w * slots * 8u, slots, (uint32_t)w };
        if (!a.rec || !a.dsts) { nvmtl_vk_cmd_icb_tables_free(c); return -1; }
        nvmtl_bind_compute_pipeline(c, g_icb_patch_pipeline);
        pvkCmdPushConstants(c->cb, g_icb_patch_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof a, &a);
        pvkCmdDispatch(c->cb, nvmtl_icb_patch_groups(slots), 1, 1);
        nvmtl_vk_cmd_barrier(c);   // each stage's patch before the next, and before the draws read the tables
    }
    c->icb_ntabs = slots;
    return 0;
}

// Decodes packed 4:2:2 rows of `src` (at src_off) into RGBA8 in `dst`, outside a render pass (nvmtl_y422_convert.h).
static pthread_mutex_t g_y422_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline g_y422_pipeline;
static VkPipelineLayout g_y422_layout;
static int nvmtl_y422_init(void)
{
    int rc = -1;
    pthread_mutex_lock(&g_y422_lock);
    if (g_y422_pipeline) { rc = 0; goto done; }
    VkShaderModule mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof nvmtl_y422_convert_spv, nvmtl_y422_convert_spv };
    if (pvkCreateShaderModule(g_dev, &sm, NULL, &mod) != VK_SUCCESS) goto done;
    VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(nvmtl_y422_convert_args) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &push };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (pvkCreatePipelineLayout(g_dev, &li, NULL, &layout) == VK_SUCCESS) {
        VkPipelineShaderStageCreateInfo stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL };
        VkComputePipelineCreateInfo pi = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, stage, layout, VK_NULL_HANDLE, -1 };
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (nvmtl_create_compute_pipeline(g_dev, VK_NULL_HANDLE, &pi, NULL, &pipeline, 0) == VK_SUCCESS) {
            g_y422_layout = layout; g_y422_pipeline = pipeline; rc = 0;
        } else {
            if (pipeline) pvkDestroyPipeline(g_dev, pipeline, NULL);
            pvkDestroyPipelineLayout(g_dev, layout, NULL);
        }
    }
    pvkDestroyShaderModule(g_dev, mod, NULL);
done:
    pthread_mutex_unlock(&g_y422_lock);
    return rc;
}
int nvmtl_vk_cmd_y422_convert(nvk_cmdbuf *c, nvk_buffer *src, size_t src_off, size_t pitch, nvk_buffer *dst, uint32_t w, uint32_t h, uint32_t mtl_format)
{
    if (!c || c->in_rp || !src || !dst || nvmtl_y422_convert_check(w, h, pitch, src_off, src->size, dst->size) || nvmtl_y422_init()) return -1;
    nvmtl_y422_convert_args a = { nvmtl_vk_buffer_address(src) + src_off, nvmtl_vk_buffer_address(dst), w, h, (uint32_t)(pitch / 4u), mtl_format };
    if (!a.src || !a.dst) return -1;
    nvmtl_vk_cmd_barrier(c);
    nvmtl_bind_compute_pipeline(c, g_y422_pipeline);
    pvkCmdPushConstants(c->cb, g_y422_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof a, &a);
    pvkCmdDispatch(c->cb, nvmtl_y422_convert_groups(w, h), 1, 1);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

enum { NVMTL_OCCLUSION_PAGE = 128 };
typedef struct nvmtl_occlusion_page {
    struct nvmtl_occlusion_page *next;
    VkQueryPool pool;
    uint32_t base;
} nvmtl_occlusion_page;

static nvmtl_occlusion_page *nvmtl_occlusion_find(nvk_cmdbuf *c, uint32_t query)
{
    for (nvmtl_occlusion_page *p = c->occlusion_pages; p; p = p->next)
        if (query >= p->base && query - p->base < NVMTL_OCCLUSION_PAGE) return p;
    return NULL;
}

int nvmtl_vk_cmd_alloc_occlusion(nvk_cmdbuf *c, uint32_t *query)
{
    if (!c || !c->cb || !query || !g_host_query_reset || !g_occlusion_precise ||
        !pvkResetQueryPool || c->occlusion_count == UINT32_MAX) {
        nvlog("visibility: precise host-reset queries unavailable"); return -1;
    }
    const uint32_t idx = c->occlusion_count;
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p) {
        p = calloc(1, sizeof *p);
        if (!p) return -1;
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                                    VK_QUERY_TYPE_OCCLUSION, NVMTL_OCCLUSION_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return -1; }
        pvkResetQueryPool(g_dev, p->pool, 0, NVMTL_OCCLUSION_PAGE);
        p->base = idx; p->next = c->occlusion_pages; c->occlusion_pages = p;
    }
    *query = idx; c->occlusion_count++;
    return 0;
}

void nvmtl_vk_cmd_retire_occlusion(nvk_cmdbuf *c)
{
    nvmtl_occlusion_page *p = c->occlusion_pages;
    while (p) {
        nvmtl_occlusion_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    c->occlusion_pages = NULL; c->occlusion_count = 0;
}

int nvmtl_vk_cmd_begin_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (!p || !c->in_rp) return -1;
    pvkCmdBeginQuery(c->cb, p->pool, idx - p->base, VK_QUERY_CONTROL_PRECISE_BIT);
    return 0;
}

void nvmtl_vk_cmd_end_occlusion(nvk_cmdbuf *c, uint32_t idx)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, idx);
    if (p && c->in_rp) pvkCmdEndQuery(c->cb, p->pool, idx - p->base);
}

int nvmtl_vk_cmd_copy_occlusion(nvk_cmdbuf *c, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    nvmtl_occlusion_page *p = nvmtl_occlusion_find(c, first);
    if (!p || !count || c->in_rp || first - p->base + count > NVMTL_OCCLUSION_PAGE ||
        !dst || !dst->buf || off > dst->size || (size_t)count * 8 > dst->size - off) return -1;
    pvkCmdCopyQueryPoolResults(c->cb, p->pool, first - p->base, count, (VkBuffer)dst->buf, off, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    return 0;
}

int nvmtl_vk_cmd_set_depth_clip(nvk_cmdbuf *c, int clip)
{
    if (!g_clip || !pvkCmdSetDepthClipEnableEXT) return -1;
    const uint32_t v = clip ? 1u : 0u;
    if (nvmtl_vk_state_cache_on() && (c->dyn_valid & NVMTL_DYN_DEPTH_CLIP) && c->dyn_depth_clip == v) return 0;
    pvkCmdSetDepthClipEnableEXT(c->cb, v ? VK_TRUE : VK_FALSE);
    c->dyn_depth_clip = v;
    c->dyn_valid |= NVMTL_DYN_DEPTH_CLIP;
    return 0;
}

#define NVMTL_COUNTER_PAGE 64u
typedef struct nvmtl_counter_state { uint32_t count; nvk_buffer values; } nvmtl_counter_state;
typedef struct nvmtl_counter_page { struct nvmtl_counter_page *next; VkQueryPool pool; uint32_t used; } nvmtl_counter_page;
typedef struct { nvmtl_counter_state *state; VkQueryPool pool; uint32_t query, index; } nvmtl_counter_write;
typedef struct {
    nvk_cmdbuf reset;
    nvmtl_counter_page *pages;
    nvmtl_counter_write *pending;
    size_t count, capacity;
    unsigned reset_ended;
} nvmtl_counter_recording;

static int nvmtl_counter_fail(nvk_cmdbuf *c) { if (c) c->counter_error = 1; return -1; }
static void nvmtl_counter_memory_barrier(nvk_cmdbuf *c)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}
static int nvmtl_counter_flush(nvk_cmdbuf *c)
{
    if (!c || c->counter_error) return -1;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r || !r->count) return 0;
    if (c->in_rp) return nvmtl_counter_fail(c);
    for (size_t i = 0; i < r->count; ++i) {
        nvmtl_counter_write *w = &r->pending[i];
        nvmtl_counter_memory_barrier(c);
        pvkCmdCopyQueryPoolResults(c->cb, w->pool, w->query, 1,
            (VkBuffer)w->state->values.buf, (VkDeviceSize)w->index * 8, 8,
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    r->count = 0;
    nvmtl_counter_memory_barrier(c);
    return 0;
}
static int nvmtl_counter_reset_finish(nvk_cmdbuf *c, VkCommandBuffer *reset)
{
    *reset = VK_NULL_HANDLE;
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return 0;
    if (r->reset_ended || !r->reset.cb || r->reset.in_rp) return nvmtl_counter_fail(c);
    if (pvkEndCommandBuffer(r->reset.cb) != VK_SUCCESS) return nvmtl_counter_fail(c);
    r->reset_ended = 1; *reset = (VkCommandBuffer)r->reset.cb;
    return 0;
}
static void nvmtl_counter_retire(nvk_cmdbuf *c)
{
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) return;
    r->reset.wseq = c->wseq;
    nvmtl_cmd_retire(&r->reset);
    for (nvmtl_counter_page *p = r->pages; p;) {
        nvmtl_counter_page *next = p->next;
        pvkDestroyQueryPool(g_dev, p->pool, NULL); free(p); p = next;
    }
    free(r->pending); free(r); c->counter_recording = NULL;
}
void *nvmtl_vk_ts_pool_create(uint32_t count)
{
    if (!count || (size_t)count > SIZE_MAX / 8 || nvmtl_vk_init() || !g_timestamp_bits || !pvkCreateQueryPool || !pvkCmdWriteTimestamp || !pvkCmdResetQueryPool || !pvkCmdCopyQueryPoolResults) return NULL;
    nvmtl_counter_state *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->count = count;
    if (nvmtl_vk_buffer_create((size_t)count * 8, 1, &s->values) || !s->values.map) {
        nvmtl_vk_buffer_destroy(&s->values); free(s); return NULL;
    }
    memset(s->values.map, 0, (size_t)count * 8);
    return s;
}
void nvmtl_vk_ts_pool_destroy(void *pool)
{
    nvmtl_counter_state *s = pool;
    if (!s) return;
    if (g_dev && g_state == 1) nvmtl_vk_buffer_destroy(&s->values);
    free(s);
}
int nvmtl_vk_cmd_ts_write(nvk_cmdbuf *c, void *pool, uint32_t idx, int barrier)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || idx >= s->count || c->counter_error) return nvmtl_counter_fail(c);
    nvmtl_counter_recording *r = c->counter_recording;
    if (!r) {
        r = calloc(1, sizeof *r);
        if (!r) return nvmtl_counter_fail(c);
        c->counter_recording = r;
        if (nvmtl_vk_cmd_begin(NULL, &r->reset)) return nvmtl_counter_fail(c);
    }
    if (r->reset_ended) return nvmtl_counter_fail(c);
    if (r->count == r->capacity) {
        size_t cap = r->capacity ? r->capacity * 2 : 16;
        if (cap < r->capacity || cap > SIZE_MAX / sizeof *r->pending) return nvmtl_counter_fail(c);
        void *q = realloc(r->pending, cap * sizeof *r->pending);
        if (!q) return nvmtl_counter_fail(c);
        r->pending = q; r->capacity = cap;
    }
    nvmtl_counter_page *p = r->pages;
    if (!p || p->used == NVMTL_COUNTER_PAGE) {
        p = calloc(1, sizeof *p);
        if (!p) return nvmtl_counter_fail(c);
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
            VK_QUERY_TYPE_TIMESTAMP, NVMTL_COUNTER_PAGE, 0 };
        if (pvkCreateQueryPool(g_dev, &qi, NULL, &p->pool) != VK_SUCCESS) { free(p); return nvmtl_counter_fail(c); }
        p->next = r->pages; r->pages = p;
        pvkCmdResetQueryPool(r->reset.cb, p->pool, 0, NVMTL_COUNTER_PAGE);
    }
    uint32_t query = p->used++;
    pvkCmdWriteTimestamp(c->cb, barrier ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        p->pool, query);
    r->pending[r->count++] = (nvmtl_counter_write){s, p->pool, query, idx};
    return c->in_rp ? 0 : nvmtl_counter_flush(c);
}
int nvmtl_vk_cmd_ts_resolve(nvk_cmdbuf *c, void *pool, uint32_t first, uint32_t count, nvk_buffer *dst, size_t off)
{
    nvmtl_counter_state *s = pool;
    if (!c || !c->cb || !s || !count || first > s->count || count > s->count-first ||
        !dst || !dst->buf || (off & 7) || off > dst->size || (size_t)count*8 > dst->size-off || c->in_rp)
        return nvmtl_counter_fail(c);
    if (nvmtl_counter_flush(c)) return -1;
    nvmtl_counter_memory_barrier(c);
    if (nvmtl_vk_cmd_copy_buffer(c, &s->values, (size_t)first*8, dst, off, (size_t)count*8)) return nvmtl_counter_fail(c);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
int nvmtl_vk_ts_read(void *pool, uint32_t first, uint32_t count, uint64_t *out)
{
    nvmtl_counter_state *s = pool;
    if (!s || !out || !count || first > s->count || count > s->count-first || !s->values.map || g_state != 1) return -1;
    memcpy(out, (const char *)s->values.map + (size_t)first*8, (size_t)count*8);
    return 0;
}
static pthread_mutex_t g_cal_lock = PTHREAD_MUTEX_INITIALIZER;
static VkQueryPool g_cal_pool;
static int64_t g_cal_off;
static uint64_t g_cal_at;
int nvmtl_vk_gpu_timestamp(uint64_t *cpu_ns, uint64_t *gpu)
{
    pthread_mutex_lock(&g_cal_lock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!g_cal_at || now - g_cal_at > 1000000000ull) {
        if (!g_cal_pool && !nvmtl_vk_init() && g_timestamp_bits && pvkCreateQueryPool) {
            VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0,
                VK_QUERY_TYPE_TIMESTAMP, 1, 0 };
            VkQueryPool pool = VK_NULL_HANDLE;
            if (pvkCreateQueryPool(g_dev, &qi, NULL, &pool) == VK_SUCCESS) g_cal_pool = pool;
        }
        uint64_t best = UINT64_MAX; int64_t off = 0;
        for (int k = 0; g_cal_pool && k < 3; k++) {
            nvk_cmdbuf cb; if (nvmtl_vk_cmd_begin(NULL, &cb)) break;
            pvkCmdResetQueryPool(cb.cb, g_cal_pool, 0, 1);
            pvkCmdWriteTimestamp(cb.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_cal_pool, 0);
            const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            const int rc = nvmtl_vk_submit_wait(&cb);
            const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (rc) break;
            uint64_t result[2] = {0};
            VkResult qr = pvkGetQueryPoolResults(g_dev, g_cal_pool, 0, 1,
                sizeof result, result, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            const uint64_t g = result[0];
            if (qr != VK_SUCCESS || !result[1] || !g) break;
            if (t1 - t0 < best) { best = t1 - t0; off = (int64_t)(g - (t0 + (t1 - t0) / 2)); }
        }
        if (best != UINT64_MAX) {
            if (!g_cal_at || llabs(off - g_cal_off) > 1000000)
                nvlog("counters: GPU clock %s - gpu - cpu = %lld ns, bracket %llu ns (tightest of 3)",
                      g_cal_at ? "RE-CALIBRATED, offset moved" : "calibrated", (long long)off, (unsigned long long)best);
            g_cal_off = off; g_cal_at = now;
        }
    }
    const int ok = g_cal_at != 0;
    now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (cpu_ns) *cpu_ns = now;
    if (gpu) *gpu = ok ? (uint64_t)((int64_t)now + g_cal_off) : 0;
    pthread_mutex_unlock(&g_cal_lock);
    return ok ? 0 : -1;
}

uint64_t nvmtl_vk_buffer_address(nvk_buffer *b)
{
    if (!b || !b->buf || !pvkGetBufferDeviceAddress) return 0;
    VkBufferDeviceAddressInfo i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, (VkBuffer)b->buf };
    return pvkGetBufferDeviceAddress(g_dev, &i);
}

// A blit encoder whose previous command ended with the full ALL_COMMANDS barrier asks the next transfer helper to skip
// its identical leading one (nvmtl_vk_cmd_skip_lead); the flag is cleared whether or not the helper records anything.
// The helper reports, through nvmtl_vk_cmd_xfer_tail, whether its own trailing full barrier is now the last command.
void nvmtl_vk_cmd_skip_lead(nvk_cmdbuf *c, int on) { c->skip_lead = on ? 1u : 0u; c->xfer_tail = 0; }
int nvmtl_vk_cmd_xfer_tail(nvk_cmdbuf *c) { const int t = (int)c->xfer_tail; c->skip_lead = 0; c->xfer_tail = 0; return t; }
static void nvmtl_xfer_lead(nvk_cmdbuf *c) { if (c->skip_lead) { c->skip_lead = 0; __atomic_fetch_add(&g_lead_skipped, 1, __ATOMIC_RELAXED); } else nvmtl_vk_cmd_barrier(c); }
static void nvmtl_xfer_end(nvk_cmdbuf *c) { nvmtl_vk_cmd_barrier(c); c->xfer_tail = 1; }
int nvmtl_vk_cmd_fill_buffer(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, size_t size, uint8_t value)
{
    if (!size) return 0;
    if ((offset | size) & 3 || offset > b->size || size > b->size - offset) return -1;
    nvmtl_xfer_lead(c);
    uint32_t word = value; word |= word << 8; word |= word << 16;
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, size, word);
    nvmtl_xfer_end(c);
    return 0;
}

int nvmtl_vk_cmd_write_word(nvk_cmdbuf *c, nvk_buffer *b, size_t offset, uint32_t word)
{
    if ((offset & 3) || offset > b->size || b->size - offset < 4) return -1;
    nvmtl_vk_cmd_barrier(c);
    pvkCmdFillBuffer(c->cb, (VkBuffer)b->buf, offset, 4, word);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}

int nvmtl_vk_cmd_copy_buffer(nvk_cmdbuf *c, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size)
{
    if (!size) return 0;
    if (srcOff > src->size || size > src->size-srcOff || dstOff > dst->size || size > dst->size-dstOff) return -1;
    nvmtl_xfer_lead(c);
    VkBufferCopy bc = { srcOff, dstOff, size };
    pvkCmdCopyBuffer(c->cb, (VkBuffer)src->buf, (VkBuffer)dst->buf, 1, &bc);
    nvmtl_xfer_end(c);
    if (nvmtl_fx_records_on()) {   // diagnostic copy history; never part of transfer ordering
        const uint64_t da = nvmtl_vk_buffer_address(dst), sa = nvmtl_vk_buffer_address(src);
        pthread_mutex_lock(&g_fx_lock);
        nvmtl_fx_copy_note(&g_fx, da ? da + dstOff : 0, size, sa ? sa + srcOff : 0, src->map ? (const uint8_t *)src->map + srcOff : NULL, g_cmd_submitted, c->cb, c->fx.total);
        pthread_mutex_unlock(&g_fx_lock);
    }
    return 0;
}

int nvmtl_vk_cmd_copy_image(nvk_cmdbuf *c, nvk_image *src, uint32_t sx, uint32_t sy,
                        nvk_image *dst, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    return nvmtl_vk_cmd_copy_image_sub(c, src, 0, 0, sx, sy, dst, 0, 0, dx, dy, w, h);
}

static inline uint32_t nvmtl_lvl(uint32_t d, uint32_t l) { d >>= l; return d ? d : 1; }
int nvmtl_vk_cmd_copy_buffer_to_image_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t layer)
{ return nvmtl_vk_cmd_copy_buffer_to_image_level_layer(c, b, off, row_bytes, img, x, y, w, h, 0, layer); }
int nvmtl_vk_cmd_copy_buffer_to_image_level_layer(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t level, uint32_t layer)
{ return nvmtl_vk_cmd_copy_buffer_to_image_3d(c, b, off, row_bytes, 0, img, x, y, w, h, 1, level, layer); }
// depth > 1 (3D images only): one region over planes layer..layer+depth-1, each image_bytes apart (0 = rows * row_bytes)
int nvmtl_vk_cmd_copy_buffer_to_image_3d(nvk_cmdbuf *c, nvk_buffer *b, size_t off, uint32_t row_bytes, size_t image_bytes,
                                  nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t depth, uint32_t level, uint32_t layer)
{
    // A texture with no VkImage reached here from RealityKit's texture setup (Logic Pro, Dolby Atmos mixer): the layout
    // barrier below handed NVK a null image and the app crashed in nvk_CmdPipelineBarrier2 (read at 0x520). Refuse the
    // copy and name the texture, so the path that left it without an image can be found from the log.
    if (!nvmtl_copy_has_image("copy_buffer_to_image", img)) return -1;
    if (nvmtl_copy_into_multisample("copy_buffer_to_image", img)) return -1;
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_buffer_to_image: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (!w || !h || row_bytes < tight || row_bytes % bpp || off > b->size) return -1;
    if (!depth) depth = 1;
    const int vol = img->mtl_type == 7;
    const uint32_t layers = vol ? nvmtl_lvl(img->layers ? img->layers : 1, level) : (img->layers ? img->layers : 1);
    if (layer >= layers || (vol && depth > layers - layer)) return -1;
    if (!image_bytes) image_bytes = (size_t)rows * row_bytes;
    if (depth > 1 && (!vol || layer > nvmtl_lvl(img->layers ? img->layers : 1, level)
                      || depth > nvmtl_lvl(img->layers ? img->layers : 1, level) - layer
                      || image_bytes % row_bytes || image_bytes / row_bytes < rows || image_bytes / row_bytes * bh > UINT32_MAX)) return -1;
    const uint64_t plane_span = (uint64_t)(rows - 1) * row_bytes + tight;
    if (depth > 1 && image_bytes > (UINT64_MAX - plane_span) / (depth - 1)) return -1;
    const uint64_t span = (uint64_t)(depth - 1) * image_bytes + plane_span;
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || span > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_buffer_to_image: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_xfer_lead(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, depth > 1 ? (uint32_t)(image_bytes / row_bytes * bh) : 0u,
                              { nvmtl_copy_aspect(img), level, vol ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, vol ? (int32_t)layer : 0 }, { w, h, depth } };
    pvkCmdCopyBufferToImage(c->cb, (VkBuffer)b->buf, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    img_to(c, img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_xfer_end(c);
    return 0;
}

int nvmtl_vk_cmd_copy_image_to_buffer_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t layer)
{ return nvmtl_vk_cmd_copy_image_to_buffer_level_layer(c, img, x, y, w, h, b, off, row_bytes, 0, layer); }
int nvmtl_vk_cmd_copy_image_to_buffer_level_layer(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, uint32_t level, uint32_t layer)
{ return nvmtl_vk_cmd_copy_image_to_buffer_3d(c, img, x, y, w, h, 1, b, off, row_bytes, 0, level, layer); }
int nvmtl_vk_cmd_copy_image_to_buffer_3d(nvk_cmdbuf *c, nvk_image *img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t depth,
                                  nvk_buffer *b, size_t off, uint32_t row_bytes, size_t image_bytes, uint32_t level, uint32_t layer)
{
    if (!nvmtl_copy_has_image("copy_image_to_buffer", img)) return -1;
    if (level >= (img->mips ? img->mips : 1)) { nvlog("copy_image_to_buffer: level %u — this image has %u", level, img->mips ? img->mips : 1); return -1; }
    const uint32_t lw = nvmtl_lvl(img->w, level), lh = nvmtl_lvl(img->h, level);
    const uint32_t bpp = g_copy_bpp_override ? g_copy_bpp_override : (img->bpp ? img->bpp : 4);
    const uint32_t bw = img->bw ? img->bw : 1, bh = img->bh ? img->bh : 1;
    const uint32_t cols = nvmtl_blocks(w, bw), rows = nvmtl_blocks(h, bh);
    const uint64_t tight = (uint64_t)cols * bpp;
    if (!row_bytes) { if (tight > UINT32_MAX) return -1; row_bytes = (uint32_t)tight; }
    if (bw > 1 && ((x % bw) || (y % bh))) { nvlog("copy: origin (%u,%u) is not block-aligned", x, y); return -1; }
    if (!w || !h || row_bytes < tight || row_bytes % bpp || off > b->size) return -1;
    if (!depth) depth = 1;
    const int vol = img->mtl_type == 7;
    const uint32_t layers = vol ? nvmtl_lvl(img->layers ? img->layers : 1, level) : (img->layers ? img->layers : 1);
    if (layer >= layers || (vol && depth > layers - layer)) return -1;
    if (!image_bytes) image_bytes = (size_t)rows * row_bytes;
    if (depth > 1 && (!vol || layer > nvmtl_lvl(img->layers ? img->layers : 1, level)
                      || depth > nvmtl_lvl(img->layers ? img->layers : 1, level) - layer
                      || image_bytes % row_bytes || image_bytes / row_bytes < rows || image_bytes / row_bytes * bh > UINT32_MAX)) return -1;
    const uint64_t plane_span = (uint64_t)(rows - 1) * row_bytes + tight;
    if (depth > 1 && image_bytes > (UINT64_MAX - plane_span) / (depth - 1)) return -1;
    const uint64_t span = (uint64_t)(depth - 1) * image_bytes + plane_span;
    if (layer >= (img->layers ? img->layers : 1) || !w || !h || x > lw || w > lw-x || y > lh || h > lh-y
        || row_bytes < tight || row_bytes % bpp || off > b->size || span > b->size-off) return -1;
    if (!w || !h || x + w > lw || y + h > lh) { nvlog("copy_image_to_buffer: out of bounds (level %u is %ux%u)", level, lw, lh); return -1; }
    nvmtl_xfer_lead(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = { off, row_bytes / bpp * bw, depth > 1 ? (uint32_t)(image_bytes / row_bytes * bh) : 0u,
                              { nvmtl_copy_aspect(img), level, vol ? 0u : layer, 1 },
                              { (int32_t)x, (int32_t)y, vol ? (int32_t)layer : 0 }, { w, h, depth } };
    pvkCmdCopyImageToBuffer(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkBuffer)b->buf, 1, &bic);
    nvmtl_xfer_end(c);
    return 0;
}

int nvmtl_vk_cmd_image_gen_mipmaps(nvk_cmdbuf *c, nvk_image *img)
{
    if (!img->mips || img->mips < 2) { nvlog("generateMipmaps: texture has %u level(s); nothing to generate", img->mips); return 0; }
    nvmtl_xfer_lead(c);
    img_to(c, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    // every slice of an array and every face of a cube gets its levels; a 3D texture (its depth in layers) halves in
    // depth too
    const int vol = img->mtl_type == 7;
    const uint32_t layers = vol || !img->layers ? 1 : img->layers;
    int32_t mw = (int32_t)img->w, mh = (int32_t)img->h, md = vol && img->layers ? (int32_t)img->layers : 1;
    for (uint32_t i = 1; i < img->mips; i++) {
        VkImageSubresourceRange src = { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, 0, layers };
        VkImageMemoryBarrier toSrc = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img, src };
        pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1, nh = mh > 1 ? mh / 2 : 1, nd = md > 1 ? md / 2 : 1;
        VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, layers }, { { 0, 0, 0 }, { mw, mh, md } },
                          { VK_IMAGE_ASPECT_COLOR_BIT, i,     0, layers }, { { 0, 0, 0 }, { nw, nh, nd } } };
        pvkCmdBlitImage(c->cb, (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        (VkImage)img->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        mw = nw; mh = nh; md = nd;
    }
    VkImageMemoryBarrier fin[2] = {
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, 0, img->mips - 1, 0, layers } },
        { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, (VkImage)img->img,
          { VK_IMAGE_ASPECT_COLOR_BIT, img->mips - 1, 1, 0, layers } },
    };
    pvkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 2, fin);
    img->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    nvmtl_xfer_end(c);
    return 0;
}

#define NVMTL_BUFFER_USAGE (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | \
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | \
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | NVMTL_RT_BUFFER_USAGE)
static uint32_t heap_memtype_bits(void)
{
    static uint32_t bits; static int done;
    if (done) return bits;
    bits = ~0u;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); bits &= mr.memoryTypeBits; pvkDestroyBuffer(g_dev, b, NULL); }
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, { 64, 64, 1 }, 1, 1,
        VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    ici.format = VK_FORMAT_D32_SFLOAT_S8_UINT; ici.usage = NVMTL_DEPTH_USAGE; im = VK_NULL_HANDLE;
    if (nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im) == VK_SUCCESS) { VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); bits &= mr.memoryTypeBits; pvkDestroyImage(g_dev, im, NULL); }
    done = 1;
    nvlog("vk: placement-heap memory types: 0x%x", bits);
    return bits;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out);
int nvmtl_vk_heap_create(size_t size, int host_visible, nvk_heap *out)
{
    const uint64_t t0 = nvmtl_perf_now();
    nvk_heap pending = {0};
    const int r = nvmtl_vk_heap_create_body(size, host_visible, &pending);
    if (r) memset(out, 0, sizeof *out);
    else *out = pending;
    nvmtl_perf_note(NVP_HEAP, t0, size);
    return r;
}
// A fresh MTLHeap reads as zero on Apple's stack (the kernel scrubs pages at allocation; a re-placement inside a live
// heap is NOT zeroed, and aliasing relies on that), so an argument-buffer item the app never wrote holds NULL pointers
// its kernels null-check. A fresh VkDeviceMemory holds whatever VRAM held - this process's earlier allocations - and
// such an item then carries a stale pointer into memory that is no longer mapped: a page-table fault in the kernel that
// dereferences it. Every heap is therefore cleared once, on creation, before anything is placed in it: a host memset
// when it is mapped, else a transient buffer over the whole memory and one vkCmdFillBuffer, waited for, so the first
// placement's use is ordered after it. NVMTL_HEAP_ZERO=0 switches it off.
static int nvmtl_heap_zero_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_HEAP_ZERO"); on = !(e && e[0] == '0');
        nvlog("vk: heaps are cleared to zero on creation, as a fresh MTLHeap reads (NVMTL_HEAP_ZERO=%d)", on); }
    return on;
}
static uint64_t g_heap_zero_n, g_heap_zero_bytes, g_heap_zero_ns, g_heap_zero_failed;
int nvmtl_vk_heap_zero(nvk_heap *h, const char *what)
{
    if (!nvmtl_heap_zero_on() || g_state != 1 || !h || !h->mem || !h->size) return 0;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); const char *how = "host memset";
    if (h->map) memset(h->map, 0, h->size);
    else {
        how = "GPU fill";
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, h->size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkBuffer buf = VK_NULL_HANDLE; VkMemoryRequirements mr = {0}; int ok = 0;
        if (pvkCreateBuffer(g_dev, &bci, NULL, &buf) == VK_SUCCESS) {
            pvkGetBufferMemoryRequirements(g_dev, buf, &mr);
            if ((mr.memoryTypeBits & (1u << h->memtype)) && mr.size <= h->size + nvmtl_buf_guard()
                && pvkBindBufferMemory(g_dev, buf, (VkDeviceMemory)h->mem, 0) == VK_SUCCESS) {
                nvk_cmdbuf c;
                if (!nvmtl_vk_cmd_begin(NULL, &c)) {
                    pvkCmdFillBuffer(c.cb, buf, 0, h->size & ~(VkDeviceSize)3, 0);
                    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
                    pvkCmdPipelineBarrier(c.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
                    ok = nvmtl_vk_submit_wait(&c) == 0;
                }
            }
            pvkDestroyBuffer(g_dev, buf, NULL);
        }
        if (!ok) { g_heap_zero_failed++; nvlog("heap zero-fill: %s heap %p of %llu bytes NOT cleared (buffer over its memory refused: type bits 0x%x vs %u, need %llu) - %llu failed so far",
                                               what, h->mem, (unsigned long long)h->size, mr.memoryTypeBits, h->memtype, (unsigned long long)mr.size, (unsigned long long)g_heap_zero_failed); return -1; }
    }
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    g_heap_zero_n++; g_heap_zero_bytes += h->size; g_heap_zero_ns += dt;
    nvlog("heap zero-fill: %s heap %p (VkDeviceMemory %p) %llu bytes cleared on creation in %.2f ms (%s); %llu heaps, %llu MB, %.1f ms so far",
          what, (void *)h, h->mem, (unsigned long long)h->size, dt / 1e6, how, (unsigned long long)g_heap_zero_n, (unsigned long long)(g_heap_zero_bytes >> 20), g_heap_zero_ns / 1e6);
    return 0;
}
static int nvmtl_vk_heap_create_body(size_t size, int host_visible, nvk_heap *out)
{
    if (nvmtl_vk_init()) return -1;
    memset(out, 0, sizeof *out); out->size = size; out->host_visible = host_visible;
    uint32_t bits = heap_memtype_bits();
    int mt = memtype(bits, host_visible ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) { nvlog("vk: no memory type serves a %s placement heap (bits 0x%x)", host_visible ? "shared" : "private", bits); return -1; }
    VkMemoryAllocateFlagsInfo mafi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &mafi, size + nvmtl_buf_guard(), (uint32_t)mt };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    { uint64_t hbud = 0, hused = 0, hfree = 0; int hmeas = 0;
      int hgate = host_visible ? 0 : nvmtl_vk_vram_wall(size, &hfree, &hbud, &hused, &hmeas);
      VkResult r_ = hgate ? VK_ERROR_OUT_OF_DEVICE_MEMORY : pvkAllocateMemory(g_dev, &mai, NULL, &mem);
      if (r_ == VK_SUCCESS && !host_visible) nvmtl_vk_budget_charge(size);
      if (r_ == VK_ERROR_OUT_OF_DEVICE_MEMORY && !host_visible) {
          int mt2 = -1; for (uint32_t i = 0; i < g_memp.memoryTypeCount; i++) if ((bits & (1u << i)) && !(g_memp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt2 = (int)i; break; }
          if (mt2 >= 0) { mai.memoryTypeIndex = (uint32_t)mt2; r_ = pvkAllocateMemory(g_dev, &mai, NULL, &mem); mt = mt2;
              if (r_ == VK_SUCCESS) { g_heap_vram_refused++;
                  nvlog("vk: private placement heap of %zu bytes REFUSED VRAM (%s) -> SYSTEM MEMORY: %llu MB free, "
                        "%llu MB headroom, heapUsage %llu of budget %llu MB (%s), %llu heaps refused so far",
                        size, hgate ? "our soft gate" : "RM refused it", (unsigned long long)(hfree >> 20),
                        (unsigned long long)(nvmtl_vk_headroom_eff(hbud, hmeas) >> 20), (unsigned long long)(hused >> 20),
                        (unsigned long long)(hbud >> 20), hmeas ? "measured" : "estimated",
                        (unsigned long long)g_heap_vram_refused); } }
      }
      if (r_ != VK_SUCCESS) { nvlog("vk: vkAllocateMemory(placement heap) -> %d", r_); return -1; } }
    out->mem = mem; out->memtype = (uint32_t)mt;
    if (host_visible) {
        VkResult mapped = pvkMapMemory(g_dev, mem, 0, VK_WHOLE_SIZE, 0, &out->map);
        if (mapped != VK_SUCCESS) { pvkFreeMemory(g_dev, mem, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    g_alloc_bytes += size;
    return 0;
}
void nvmtl_vk_heap_destroy(nvk_heap *h)
{
    if (g_state != 1 || !h || !h->mem) return;
    if (h->map && pvkUnmapMemory) { pvkUnmapMemory(g_dev, (VkDeviceMemory)h->mem); h->map = NULL; }
    pvkFreeMemory(g_dev, (VkDeviceMemory)h->mem, NULL); g_alloc_bytes -= h->size;
    if (!h->host_visible) nvmtl_vk_budget_discharge(h->size);   // the biggest single thing we return
    memset(h, 0, sizeof *h);
}
static int placed_ok(const VkMemoryRequirements *mr, const nvk_heap *heap, size_t offset, const char *what)
{
    if (!(mr->memoryTypeBits & (1u << heap->memtype))) { nvlog("vk: %s cannot live in memory type %u", what, heap->memtype); return -1; }
    if (mr->alignment && (offset % mr->alignment)) { nvlog("vk: %s offset %zu breaks alignment %llu", what, offset, (unsigned long long)mr->alignment); return -1; }
    if (offset + mr->size > heap->size) { nvlog("vk: %s at %zu + %llu overruns the heap (%zu)", what, offset, (unsigned long long)mr->size, heap->size); return -1; }
    return 0;
}
int nvmtl_vk_buffer_create_placed(size_t size, nvk_heap *heap, size_t offset, nvk_buffer *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    memset(out, 0, sizeof *out); out->size = size;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VKCK(nvmtl_opaque_CreateBuffer(g_dev, &bci, NULL, &out->buf), "vkCreateBuffer(placed)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, out->buf, &mr);
    if (placed_ok(&mr, heap, offset, "placed buffer")) { pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1; }
    if (pvkBindBufferMemory(g_dev, out->buf, (VkDeviceMemory)heap->mem, offset) != VK_SUCCESS) {
        pvkDestroyBuffer(g_dev, (VkBuffer)out->buf, NULL); memset(out, 0, sizeof *out); return -1;
    }
    out->mem = heap->mem; out->placed = 1; out->alloc = 0; out->mtype1 = (int)heap->memtype + 1;
    out->moff = offset;
    out->map = heap->map ? (char *)heap->map + offset : NULL;
    g_buf_made++;
    nvmtl_live_add(out, NVMTL_LV_PLACED);
    return 0;
}

// Format capabilities belong to the image's actual tiling. NVK's DRM modifier
// 0 supports colour attachments even when plain LINEAR tiling does not. Using
// linearTilingFeatures for a modifier image silently dropped RenderTarget and
// its required input-attachment usage for framebuffer fetch.
// One physical device is fixed for this process; avoid querying/allocating for
// every IOSurface wrapper and each candidate view format.
static _Atomic uint64_t g_alias_feature_cache[2][256];
static VkFormatFeatureFlags nvmtl_vk_buffer_tiling_features(PFN_vkGetPhysicalDeviceFormatProperties gfp, VkFormat format)
{
    const unsigned modifier = g_linmod != 0;
    const unsigned index = (unsigned)format;
    const uint64_t valid = 1ull << 32;
    if (index < 256) {
        const uint64_t cached = atomic_load_explicit(&g_alias_feature_cache[modifier][index], memory_order_acquire);
        if (cached & valid) return (VkFormatFeatureFlags)cached;
    }
    VkFormatFeatureFlags features = 0;
    if (!modifier) {
        if (!gfp) return 0;
        VkFormatProperties properties; memset(&properties, 0, sizeof properties);
        gfp(g_pdev, format, &properties);
        features = properties.linearTilingFeatures;
    } else {
        PFN_vkGetPhysicalDeviceFormatProperties2 query = (PFN_vkGetPhysicalDeviceFormatProperties2)
            pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties2");
        if (!query) return 0;
        VkDrmFormatModifierPropertiesListEXT list = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT };
        VkFormatProperties2 properties = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list };
        query(g_pdev, format, &properties);
        const uint32_t capacity = list.drmFormatModifierCount;
        if (!capacity) return 0;
        VkDrmFormatModifierPropertiesEXT *modifiers = calloc(capacity, sizeof *modifiers);
        if (!modifiers) return 0;
        list.pDrmFormatModifierProperties = modifiers;
        query(g_pdev, format, &properties);
        for (uint32_t i = 0; i < list.drmFormatModifierCount && i < capacity; i++) {
            if (!modifiers[i].drmFormatModifier && modifiers[i].drmFormatModifierPlaneCount == 1) {
                features = modifiers[i].drmFormatModifierTilingFeatures;
                break;
            }
        }
        free(modifiers);
    }
    if (index < 256) atomic_store_explicit(&g_alias_feature_cache[modifier][index], valid | features, memory_order_release);
    return features;
}

static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out);
int nvmtl_vk_image_create_buffer_alias(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_buffer_alias_lifetime_body(w, h, vkfmt, bpp, a8, storage, render, b, offset, row_pitch, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_buffer_alias_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, int storage, int render,
                                       const nvk_buffer *b, size_t offset, size_t row_pitch, nvk_image *out)
{
    if (nvmtl_vk_init() || !b || !b->buf || !b->mem || !w || !h) { nvlog("buffer texture: no buffer memory to alias (%ux%u)", w, h); return -1; }
    { uint32_t bw = 0, bh = 0, bb = 0;
      if (nvmtl_vk_format_block(vkfmt, &bw, &bh, &bb)) { nvlog("buffer texture: VkFormat %u is block-compressed; a linear alias of it is not built", vkfmt); return -1; } }
    if (!bpp) bpp = 4;
    if (row_pitch < (size_t)w * bpp || row_pitch > UINT32_MAX || row_pitch % bpp) {
        nvlog("buffer texture: bytesPerRow %zu cannot hold %u texels of %u B", row_pitch, w, bpp); return -1; }
    if (g_linmod && row_pitch % 32) {
        nvlog("buffer texture: bytesPerRow %zu is not a multiple of 32 B (the texture header's linear pitch unit)", row_pitch); return -1; }
    if (offset > b->size || (size_t)row_pitch * (h - 1) + (size_t)w * bpp > b->size - offset) {
        nvlog("buffer texture: %ux%u at offset %zu pitch %zu overruns the %zu-byte buffer", w, h, offset, row_pitch, b->size); return -1; }
    PFN_vkGetPhysicalDeviceFormatProperties gfp = (PFN_vkGetPhysicalDeviceFormatProperties)pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatFeatureFlags lf = nvmtl_vk_buffer_tiling_features(gfp, (VkFormat)vkfmt);
    if (!(lf & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) { nvlog("buffer texture: VkFormat %u cannot be sampled LINEAR (features 0x%x)", vkfmt, (unsigned)lf); return -1; }
    int wantS = storage, wantR = render;
    storage = storage && !a8 && (lf & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    render = render && (lf & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    if (wantS != storage || wantR != render)
        nvlog("buffer texture: VkFormat %u linear features 0x%x drop%s%s", vkfmt, (unsigned)lf, wantS != storage ? " ShaderWrite" : "", wantR != render ? " RenderTarget" : "");
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = 1; out->fmt = vkfmt; out->bpp = bpp;
    out->storage = storage ? 1 : 0; out->mtl_type = 2; out->layers = 1;
    VkSubresourceLayout pl = { 0, 0, (VkDeviceSize)row_pitch, 0, 0 };
    VkImageDrmFormatModifierExplicitCreateInfoEXT eci = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, NULL,
        0 , 1, &pl };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, g_linmod ? (void *)&eci : NULL, 0, VK_IMAGE_TYPE_2D, (VkFormat)vkfmt,
        { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, g_linmod ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_LINEAR,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0) | (render ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_PREINITIALIZED };
    /* Name every format of this texture's own size that the device will carry for this tiling and
       usage, so that a view of any of them is legal. A format that cannot be proved supported is
       left out, because naming it would fail the whole vkCreateImage, and the mask of the ones
       that made it in is kept on the image so a view of an unlisted format stays refused. */
    uint32_t vmask = 0;
    const VkFormat *vtbl = NULL;
    const uint32_t vtbln = a8 ? 0 : nvmtl_vk_view_group(bpp, &vtbl);
    VkFormat vlist[32];
    uint32_t nlist = 0;
    VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, ici.pNext, 0, vlist };
    if (vtbln) {
        const VkFormatFeatureFlags need = nvmtl_vk_usage_features(ici.usage);
        int self_listed = 0;
        for (uint32_t i = 0; i < vtbln && nlist < (uint32_t)(sizeof vlist / sizeof *vlist); i++) {
            if ((nvmtl_vk_buffer_tiling_features(gfp, vtbl[i]) & need) != need) continue;
            if ((uint32_t)vtbl[i] == vkfmt) self_listed = 1;
            vlist[nlist++] = vtbl[i];
            vmask |= 1u << i;
        }
        /* An image has to name its own format. If it did not survive the filter then this size
           group cannot describe it, so fall through to a single-format image rather than build a
           list the driver will reject. */
        if (!self_listed || nlist < 2) {
            if (nlist) nvlog("buffer texture: VkFormat %u stays single-format - only %u of its %u same-size format(s) are supported LINEAR for usage 0x%x%s",
                             vkfmt, nlist, vtbln, (unsigned)ici.usage, self_listed ? "" : " and its own format is not among them");
            vmask = 0; nlist = 0;
        }
    }
    if (nlist) {
        PFN_vkGetPhysicalDeviceImageFormatProperties2 gif = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
            pvkGetInstanceProcAddr(g_inst, "vkGetPhysicalDeviceImageFormatProperties2");
        VkImageFormatListCreateInfo qfl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, NULL, nlist, vlist };
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT qmi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, &qfl,
            0 , VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkPhysicalDeviceImageFormatInfo2 qi = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, g_linmod ? (void *)&qmi : (void *)&qfl,
            ici.format, ici.imageType, ici.tiling, ici.usage, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT };
        VkImageFormatProperties2 qo; memset(&qo, 0, sizeof qo); qo.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        VkResult qr = gif ? gif(g_pdev, &qi, &qo) : VK_ERROR_EXTENSION_NOT_PRESENT;
        if (qr == VK_SUCCESS) { ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT; fl.viewFormatCount = nlist; ici.pNext = &fl; }
        else { nvlog("buffer texture: VkFormat %u stays single-format - a mutable image over its %u same-size format(s) is refused (VkResult %d%s)",
                     vkfmt, nlist, (int)qr, gif ? "" : ", no vkGetPhysicalDeviceImageFormatProperties2"); vmask = 0; nlist = 0; }
    }
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(buffer texture)");
    out->layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    out->vkflags = (uint32_t)ici.flags; out->usage = (uint32_t)ici.usage; out->vfl = vmask;
    if (!g_linmod) {
        PFN_vkGetImageSubresourceLayout gsl = (PFN_vkGetImageSubresourceLayout)pvkGetInstanceProcAddr(g_inst, "vkGetImageSubresourceLayout");
        VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }; VkSubresourceLayout got; memset(&got, 0, sizeof got);
        if (gsl) gsl(g_dev, (VkImage)out->img, &sr, &got);
        if (!gsl || got.rowPitch != row_pitch || got.offset) {
            nvlog("buffer texture: LINEAR tiling picked pitch %llu offset %llu, the app's bytesPerRow is %zu - refused",
                  (unsigned long long)got.rowPitch, (unsigned long long)got.offset, row_pitch);
            pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    }
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)out->img, &mr);
    uint32_t all = g_memp.memoryTypeCount >= 32 ? 0xffffffffu : ((1u << g_memp.memoryTypeCount) - 1u);
    size_t at = b->moff + offset;
    // every buffer records its memory type; a linear image need only accept that one (ANV's take types 0-1 of 0-3)
    const uint32_t need = b->mtype1 ? 1u << (b->mtype1 - 1) : all;
    const char *why = (mr.memoryTypeBits & need) != need ? "memory types" : (mr.alignment && at % mr.alignment) ? "alignment" : NULL;
    if (why) {
        nvlog("buffer texture: refused on %s - image types 0x%x of 0x%x, bind at %zu (buffer %zu + %zu) vs alignment %llu",
              why, mr.memoryTypeBits, all, at, b->moff, offset, (unsigned long long)mr.alignment);
        pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    if (mr.size > b->size - offset)
        nvlog("buffer texture: image size %llu runs %llu B past the buffer's %zu at offset %zu (the tail of the last row, never addressed)",
              (unsigned long long)mr.size, (unsigned long long)(mr.size - (b->size - offset)), b->size, offset);
    VKCK(pvkBindImageMemory(g_dev, (VkImage)out->img, (VkDeviceMemory)b->mem, at), "vkBindImageMemory(buffer texture)");
    out->mem = b->mem; out->placed = 1; out->alloc = 0; out->hz_off = at; out->hz_len = mr.size;
    out->linear = (at % 128 || row_pitch % 128) ? 2 : 1;
    out->alias_a8 = (uint8_t)a8;
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(buffer texture)");

    nvlog("buffer texture: %ux%u VkFormat %u pitch %zu bound at %zu (%s, align %llu, size %llu, storage %d, render %d, view formats 0x%x)", w, h, vkfmt, row_pitch, at,
          g_linmod ? "DRM linear" : "LINEAR", (unsigned long long)mr.alignment, (unsigned long long)mr.size, storage, render, out->vfl);
    return 0;
}

typedef struct { size_t off, len; } pool_range;
typedef struct pool_block {
    struct pool_block *next; nvk_heap heap; size_t used; uint32_t nlive;
    int vram;
    pool_range *fr; uint32_t nfr, cfr;
} pool_block;
static pool_block *g_pool;
#define NVMTL_VPOOL_BLOCK (8u << 20)
static pool_block *g_vpool;
static pool_block *g_private_pool;   /* NVMTL_PRIVATE_POOL: small private buffers */
static pool_block *g_image_pool;     /* NVMTL_IMAGE_POOL: small optimal images */
static pool_block **pool_head(int vram);
static uint64_t g_vpool_blocks;
static pthread_mutex_t g_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t g_pool_align;

static size_t pool_align(void)
{
    if (g_pool_align) return g_pool_align;
    size_t a = 256;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &bci, NULL, &b) == VK_SUCCESS) {
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr);
        if (mr.alignment > a) a = (size_t)mr.alignment;
        pvkDestroyBuffer(g_dev, b, NULL);
    }
    g_pool_align = a; return a;
}
static int pool_block_take(pool_block *blk, size_t len, size_t *off)
{
    for (uint32_t i = 0; i < blk->nfr; i++) {
        if (blk->fr[i].len >= len) {
            *off = blk->fr[i].off; blk->fr[i].off += len; blk->fr[i].len -= len;
            if (!blk->fr[i].len) blk->fr[i] = blk->fr[--blk->nfr];
            return 1;
        }
    }
    if (blk->used + len <= blk->heap.size) { *off = blk->used; blk->used += len; return 1; }
    return 0;
}
static void pool_block_give(pool_block *blk, size_t off, size_t len)
{
    if (off + len == blk->used) { blk->used = off; }
    else {
        for (uint32_t i = 0; i < blk->nfr; i++) {
            if (blk->fr[i].off + blk->fr[i].len == off) { blk->fr[i].len += len; return; }
            if (off + len == blk->fr[i].off) { blk->fr[i].off = off; blk->fr[i].len += len; return; }
        }
        if (blk->nfr == blk->cfr) { uint32_t c = blk->cfr ? blk->cfr * 2 : 64; pool_range *n = realloc(blk->fr, c * sizeof *n); if (!n) return; blk->fr = n; blk->cfr = c; }
        blk->fr[blk->nfr].off = off; blk->fr[blk->nfr].len = len; blk->nfr++;
    }
    if (!blk->nlive) { blk->used = 0; blk->nfr = 0; }
}
static int vpool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_SHARED_POOL_VRAM"); on = !(e && e[0] == '0');
        if (!on) nvlog("vk: small Shared buffers stay in the system-RAM pool (NVMTL_SHARED_POOL_VRAM=0)"); }
    return on && bar1_on() && !g_bar1_off;
}
static const char *pool_place_why(int vram)
{
    if (vram) return "VRAM through BAR1";
    if (!bar1_on()) return "system RAM BY DESIGN - Shared is system RAM on a discrete GPU (batch 56; NVMTL_SHARED_VRAM=1 opts in)";
    if (g_bar1_off) return "system RAM - BAR1 REFUSED a VRAM block for this process (see the REFUSED line above)";
    return "system RAM - this request never asked for VRAM (host_visible != 2)";
}
static int vpool_heap_create(size_t size, nvk_heap *out)
{
    static uint32_t bits;
    memset(out, 0, sizeof *out);
    if (!bits) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, 4096, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        VkBuffer pb = VK_NULL_HANDLE;
        if (pvkCreateBuffer(g_dev, &bci, NULL, &pb) != VK_SUCCESS) return -1;
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, pb, &mr); pvkDestroyBuffer(g_dev, pb, NULL);
        bits = mr.memoryTypeBits; if (!bits) return -1;
    }
    int bt = bar1_memtype(bits, size); if (bt < 0) return -1;
    VkMemoryAllocateFlagsInfo bf = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo bi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &bf, size + nvmtl_buf_guard(), (uint32_t)bt };
    VkDeviceMemory bm = VK_NULL_HANDLE; void *bp = NULL;
    VkResult r1 = pvkAllocateMemory(g_dev, &bi, NULL, &bm);
    VkResult r2 = r1 == VK_SUCCESS ? pvkMapMemory(g_dev, bm, 0, VK_WHOLE_SIZE, 0, &bp) : r1;
    if (r2 != VK_SUCCESS || !bp) {
        if (r1 == VK_SUCCESS && r2 == VK_SUCCESS) pvkUnmapMemory(g_dev, bm);
        if (bm) pvkFreeMemory(g_dev, bm, NULL);
        g_bar1_off = 1;
        nvlog("buffer pool: VRAM block REFUSED (alloc %d, map %d) at %zu BAR bytes - small Shared buffers take system RAM for this process", r1, r2, g_bar1_bytes);
        return -1; }
    out->mem = bm; out->map = bp; out->size = size; out->memtype = (uint32_t)bt; out->host_visible = 1;
    g_alloc_bytes += size; g_bar1_bytes += size;
    return 0;
}
static int pool_buffer_create_in(int vram, size_t size, nvk_buffer *out)
{
    size_t al = pool_align(), len = (size + al - 1) / al * al; if (!len) len = al;
    pthread_mutex_lock(&g_pool_lock);
    pool_block **head = vram ? &g_vpool : &g_pool;
    pool_block *blk = *head; size_t off = 0; int got = 0;
    for (; blk; blk = blk->next) if (pool_block_take(blk, len, &off)) { got = 1; break; }
    if (!got) {
        pool_block *nb = calloc(1, sizeof *nb);
        if (!nb || (vram ? vpool_heap_create(NVMTL_VPOOL_BLOCK, &nb->heap) : nvmtl_vk_heap_create(NVMTL_POOL_BLOCK, 1, &nb->heap))) { free(nb); pthread_mutex_unlock(&g_pool_lock); return -1; }
        nb->vram = vram; nb->next = *head; *head = nb; g_pool_blocks++; if (vram) g_vpool_blocks++;
        nvmtl_vk_heap_zero(&nb->heap, vram ? "buffer pool (VRAM through BAR1)" : "buffer pool");   // mapped: a host memset, no submit under the pool lock
        nvlog("buffer pool: block #%llu mapped (%zu MiB, %s; %llu VRAM blocks, memory type %u); %llu pooled buffers live in %llu bytes of ranges",
              (unsigned long long)g_pool_blocks, nb->heap.size >> 20, pool_place_why(vram), (unsigned long long)g_vpool_blocks,
              nb->heap.memtype, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
        blk = nb; if (!pool_block_take(blk, len, &off)) { pthread_mutex_unlock(&g_pool_lock); return -1; }
    }
    blk->nlive++; g_pool_live++; g_pool_bytes += len;
    pthread_mutex_unlock(&g_pool_lock);
    nvk_buffer pb; memset(&pb, 0, sizeof pb);
    if (nvmtl_vk_buffer_create_placed(size, &blk->heap, off, &pb)) {
        pthread_mutex_lock(&g_pool_lock); blk->nlive--; g_pool_live--; g_pool_bytes -= len; pool_block_give(blk, off, len); pthread_mutex_unlock(&g_pool_lock);
        return -1;
    }
    *out = pb; out->pool = blk; out->poff = off; out->alloc = len; out->size = size;
    if (!out->map && blk->heap.map) out->map = (uint8_t *)blk->heap.map + off;
    if ((g_buf_made & 0xFFF) == 0) nvlog("buffer census: %llu made, %llu gone, %llu live, %zu bytes allocated; pool %llu blocks, %llu pooled live, %llu bytes in ranges",
        (unsigned long long)g_buf_made, (unsigned long long)g_buf_gone, (unsigned long long)(g_buf_made - g_buf_gone), g_alloc_bytes,
        (unsigned long long)g_pool_blocks, (unsigned long long)g_pool_live, (unsigned long long)g_pool_bytes);
    return 0;
}
static int pool_buffer_create(size_t size, nvk_buffer *out) { return pool_buffer_create_in(0, size, out); }
static void pool_buffer_release(nvk_buffer *b)
{
    pool_block *blk = (pool_block *)b->pool; if (!blk) return;
    pthread_mutex_lock(&g_pool_lock);
    blk->nlive--; g_pool_live--; g_pool_bytes -= b->alloc;
    pool_block_give(blk, b->poff, b->alloc);
    if (!blk->nlive) {
        pool_block **head = pool_head(blk->vram);
        uint32_t empties = 0; for (pool_block *p = *head; p; p = p->next) if (!p->nlive) empties++;
        if (empties > NVMTL_POOL_KEEP) {
            pool_block **pp = head; while (*pp && *pp != blk) pp = &(*pp)->next;
            if (*pp) { *pp = blk->next; const size_t hs = blk->heap.size; const int v = blk->vram;
                nvmtl_vk_heap_destroy(&blk->heap); free(blk->fr); free(blk); g_pool_blocks--;
                if (v == 1) { g_vpool_blocks--; g_bar1_bytes -= hs; } }
        }
    }
    pthread_mutex_unlock(&g_pool_lock);
    b->pool = NULL;
}

/* NVMTL_PRIVATE_POOL=1: private buffers of up to NVMTL_POOL_MAX bytes share VRAM blocks of NVMTL_POOL_BLOCK instead of
   each taking a vkAllocateMemory of its own (a kernel round trip per buffer, and the budget query in front of it).
   Each keeps its own VkBuffer and device address; the reservation is the memory requirement plus alignment slack, so
   the bound range stays inside it even when a free range is split. Off unless asked for: the sharing changes nothing a
   shader sees, but an app that makes and frees many small private buffers is the case it was measured for. */
static int private_pool_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("NVMTL_PRIVATE_POOL"); on = e && e[0] == '1';
        if (on) nvlog("vk: private buffers of up to %u KB share %u MiB VRAM blocks (NVMTL_PRIVATE_POOL=1)", NVMTL_POOL_MAX >> 10, NVMTL_POOL_BLOCK >> 20); }
    return on;
}
/* the block list for a pool kind: 0 system pool, 1 shared-in-VRAM pool, 2 private buffers, 3 optimal images */
static pool_block **pool_head(int vram)
{
    return vram == 3 ? &g_image_pool : vram == 2 ? &g_private_pool : vram ? &g_vpool : &g_pool;
}
/* Takes `reserved` bytes from a block of kind `vram` whose memory type is in `bits`, making a VRAM block when none fits.
   On success the block has one more live range and the lock is released; the caller binds at an aligned offset. */
static pool_block *pool_take_vram(int vram, uint32_t bits, size_t reserved, size_t *off, const char *what)
{
    pthread_mutex_lock(&g_pool_lock);
    pool_block *blk = *pool_head(vram); int got = 0;
    for (; blk; blk = blk->next) if ((bits & (1u << blk->heap.memtype)) && pool_block_take(blk, reserved, off)) { got = 1; break; }
    if (got) {
        blk->nlive++; g_pool_live++; g_pool_bytes += reserved;
        pthread_mutex_unlock(&g_pool_lock);
        return blk;
    }
    pthread_mutex_unlock(&g_pool_lock);

    // Creating/clearing a heap can submit and retire GPU work, which can take the pool lock. Keep the new block
    // private until its clear has completed: publishing it first lets another encoder submit a write which that
    // late clear can overwrite. A failed clear leaves no usable block and falls back to an ordinary allocation.
    pool_block *fresh = calloc(1, sizeof *fresh);
    if (!fresh || nvmtl_vk_heap_create(NVMTL_POOL_BLOCK, 0, &fresh->heap)) { free(fresh); return NULL; }
    if (!(bits & (1u << fresh->heap.memtype)) || !pool_block_take(fresh, reserved, off)
        || nvmtl_vk_heap_zero(&fresh->heap, what)) {
        nvmtl_vk_heap_destroy(&fresh->heap); free(fresh->fr); free(fresh); return NULL;
    }
    fresh->vram = vram;

    // Another encoder may have supplied a usable block while this one was being cleared. Prefer it and return the
    // unused new heap, so concurrent first allocations do not leave a block per encoding thread in the pool.
    pthread_mutex_lock(&g_pool_lock);
    for (blk = *pool_head(vram); blk; blk = blk->next)
        if ((bits & (1u << blk->heap.memtype)) && pool_block_take(blk, reserved, off)) { got = 1; break; }
    if (!got) {
        fresh->next = *pool_head(vram); *pool_head(vram) = fresh; g_pool_blocks++; blk = fresh;
        nvlog("%s pool: %zu MiB block, memory type %u, %llu pool blocks in all", what, fresh->heap.size >> 20, fresh->heap.memtype, (unsigned long long)g_pool_blocks);
        fresh = NULL;
    }
    blk->nlive++; g_pool_live++; g_pool_bytes += reserved;
    pthread_mutex_unlock(&g_pool_lock);
    if (fresh) { nvmtl_vk_heap_destroy(&fresh->heap); free(fresh->fr); free(fresh); }
    return blk;
}
static int private_pool_buffer_create(size_t size, nvk_buffer *out)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer buffer = VK_NULL_HANDLE;
    if (pvkCreateBuffer(g_dev, &ci, NULL, &buffer) != VK_SUCCESS) return -1;
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, buffer, &mr);
    const size_t alignment = mr.alignment ? (size_t)mr.alignment : 1;
    if (mr.size > SIZE_MAX - (alignment - 1) || (size_t)mr.size + alignment - 1 > NVMTL_POOL_BLOCK) { pvkDestroyBuffer(g_dev, buffer, NULL); return -1; }
    const size_t reserved = (size_t)mr.size + alignment - 1; size_t off = 0;
    pool_block *blk = pool_take_vram(2, mr.memoryTypeBits, reserved, &off, "private buffer");
    if (!blk) { pvkDestroyBuffer(g_dev, buffer, NULL); return -1; }
    const size_t bound = (off + alignment - 1) / alignment * alignment;
    if (pvkBindBufferMemory(g_dev, buffer, (VkDeviceMemory)blk->heap.mem, bound) != VK_SUCCESS) {
        nvk_buffer failed = { .pool = blk, .poff = off, .alloc = reserved }; pool_buffer_release(&failed);
        pvkDestroyBuffer(g_dev, buffer, NULL); return -1; }
    *out = (nvk_buffer){ .buf = (void *)buffer, .mem = blk->heap.mem, .size = size, .alloc = reserved, .placed = 1, .pool = blk, .poff = off, .moff = bound,
                         .sysmem = !(g_memp.memoryTypes[blk->heap.memtype].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    g_buf_made++;
    return 0;
}
/* WindowServer repeatedly creates small intermediate images while scrolling/moving windows. Pool their memory to
   avoid an RM allocation/free per image. Other processes keep their existing opt-in; NVMTL_IMAGE_POOL=0 restores
   individual allocations in WindowServer too. External, linear, placed, large and dedicated images keep their paths. */
static int image_pool_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("NVMTL_IMAGE_POOL"), *me = getprogname();
        on = e ? e[0] == '1' : nvmtl_vk_vendor() == 0x10de && me && !strcmp(me, "WindowServer");
        if (on) nvlog("vk: optimal images of up to %u KB share %u MiB VRAM blocks (NVMTL_IMAGE_POOL=0 disables)", NVMTL_POOL_MAX >> 10, NVMTL_POOL_BLOCK >> 20);
    }
    return on;
}
static int image_pool_bind(nvk_image *out)
{
    if (!image_pool_on()) return -1;
    VkMemoryDedicatedRequirements dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 requirements = { VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated };
    VkImageMemoryRequirementsInfo2 info = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, NULL, (VkImage)out->img };
    pvkGetImageMemoryRequirements2(g_dev, &info, &requirements);
    const VkMemoryRequirements *mr = &requirements.memoryRequirements;
    if (dedicated.requiresDedicatedAllocation || mr->size > NVMTL_POOL_MAX) return -1;
    const size_t alignment = mr->alignment ? (size_t)mr->alignment : 1;
    if (mr->size > SIZE_MAX - (alignment - 1) || (size_t)mr->size + alignment - 1 > NVMTL_POOL_BLOCK) return -1;
    const size_t reserved = (size_t)mr->size + alignment - 1; size_t off = 0;
    pool_block *blk = pool_take_vram(3, mr->memoryTypeBits, reserved, &off, "optimal image");
    if (!blk) return -1;
    const size_t bound = (off + alignment - 1) / alignment * alignment;
    if (pvkBindImageMemory(g_dev, (VkImage)out->img, (VkDeviceMemory)blk->heap.mem, bound) != VK_SUCCESS) {
        nvk_buffer failed = { .pool = blk, .poff = off, .alloc = reserved }; pool_buffer_release(&failed); return -1; }
    out->mem = blk->heap.mem; out->alloc = (size_t)mr->size; out->placed = 1; out->pool = blk; out->poff = off; out->poollen = reserved;
    out->hz_off = bound; out->hz_len = (size_t)mr->size;
    out->sysmem = !(g_memp.memoryTypes[blk->heap.memtype].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    return 0;
}
static void image_pool_release(nvk_image *out)
{
    nvk_buffer range = { .pool = out->pool, .poff = out->poff, .alloc = out->poollen };
    pool_buffer_release(&range); out->pool = NULL;
}

int nvmtl_vk_image_placed_fits(const nvk_image *img, size_t len)
{
    if (g_state != 1 || !img || !img->img) return 0;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, (VkImage)img->img, &mr);
    if ((size_t)mr.size <= len) return 1;
    nvlog("vk: placed image %ux%u fmt %u needs %llu B but its range is %zu B - REFUSED (the size query answered for a different image)",
          img->w, img->h, img->fmt, (unsigned long long)mr.size, len);
    return 0;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_image_create_typed_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_image_create_typed_placed_lifetime_body(w, h, vkfmt, bpp, a8, mips, storage, mtl_type, layers, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_image_create_typed_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t bpp, int a8, uint32_t mips, int storage, uint32_t mtl_type, uint32_t layers, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (!layers || (mtl_type < 2 && h != 1) || mtl_type == 4 || mtl_type > 7
        || ((mtl_type == 0 || mtl_type == 2) && layers != 1) || (mtl_type == 5 && layers != 6) || (mtl_type == 6 && layers % 6)) {
        nvlog("image_create: textureType %u with %u layer(s) is not carried", mtl_type, layers); return -1; }
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    if (!mips) mips = 1;
    VkFormat fmt = (VkFormat)vkfmt;
    const int wantStorage = storage;
    storage = storage && !a8 && nvmtl_vk_format_is_storage(vkfmt);
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->mips = mips; out->fmt = vkfmt; out->bpp = bpp ? bpp : 4;
    out->storage = storage ? 1 : 0; out->mtl_type = mtl_type; out->layers = layers;
    { uint32_t bb = 0; if (nvmtl_vk_format_block(vkfmt, &out->bw, &out->bh, &bb)) { out->bpp = bb; out->storage = 0; storage = 0; } }
    const int viewStorage = nvmtl_storage_view_needed(vkfmt, wantStorage, storage, a8, out->bw > 1);
    if (viewStorage) out->storage = 2;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (mtl_type == 5 || mtl_type == 6) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, mtl_type == 7 ? VK_IMAGE_TYPE_3D : mtl_type < 2 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        fmt, { w, h, mtl_type == 7 ? layers : 1 }, mips, mtl_type == 7 ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        (out->bw > 1 ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | ((storage || viewStorage) ? VK_IMAGE_USAGE_STORAGE_BIT : 0),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    if (viewStorage) ici.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    nvmtl_vk_image_mutable(&ici, out);
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed)");
    if (viewStorage && nvmtl_storage_view_add((VkImage)out->img, ici.usage | (nvmtl_fbfetch_on() ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0))) {
        pvkDestroyImage(g_dev, (VkImage)out->img, NULL); out->img = NULL; return -1;
    }
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0; out->hz_off = offset; out->hz_len = mr.size;
    out->alias_a8 = (uint8_t)a8;
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewType viewType = mtl_type == 0 ? VK_IMAGE_VIEW_TYPE_1D : mtl_type == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : mtl_type == 3 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                             : mtl_type == 5 ? VK_IMAGE_VIEW_TYPE_CUBE : mtl_type == 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : mtl_type == 7 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, viewType,
        fmt, swz, { VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, mtl_type == 7 ? 1 : layers } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed)");

    return 0;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out);
int nvmtl_vk_depth_create_ex_placed(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{
    nvk_image pending = {0};
    int result = nvmtl_vk_depth_create_ex_placed_lifetime_body(w, h, vkfmt, aspect, heap, offset, &pending);
    if (result) { nvmtl_failed_image(&pending); memset(out, 0, sizeof *out); }
    else { nvmtl_commit_image(&pending); *out = pending; }
    return result;
}
static int nvmtl_vk_depth_create_ex_placed_lifetime_body(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t aspect, nvk_heap *heap, size_t offset, nvk_image *out)
{
    if (nvmtl_vk_init() || !heap || !heap->mem) return -1;
    memset(out, 0, sizeof *out); out->w = w; out->h = h; out->fmt = vkfmt; out->bpp = 4; out->mtl_type = 2; out->layers = 1;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        NVMTL_DEPTH_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VKCK(nvmtl_opaque_CreateImage(g_dev, &ici, NULL, &out->img), "vkCreateImage(placed depth)");
    out->usage = (uint32_t)ici.usage;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, out->img, &mr);
    if (placed_ok(&mr, heap, offset, "placed depth image")) { pvkDestroyImage(g_dev, (VkImage)out->img, NULL); memset(out, 0, sizeof *out); return -1; }
    VKCK(pvkBindImageMemory(g_dev, out->img, (VkDeviceMemory)heap->mem, offset), "vkBindImageMemory(placed depth)");
    out->mem = heap->mem; out->placed = 1; out->alloc = 0; out->hz_off = offset; out->hz_len = mr.size;
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, out->img, VK_IMAGE_VIEW_TYPE_2D,
        (VkFormat)vkfmt, { 0 }, { (VkImageAspectFlags)aspect, 0, 1, 0, 1 } };
    VKCK(nvmtl_opaque_CreateImageView(g_dev, &vci, NULL, &out->view), "vkCreateImageView(placed depth)");
    return 0;
}
int nvmtl_vk_buffer_size_align(size_t size, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size ? size : 1, NVMTL_BUFFER_USAGE, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    VkBuffer b = VK_NULL_HANDLE;
    VKCK(pvkCreateBuffer(g_dev, &bci, NULL, &b), "vkCreateBuffer(size query)");
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(g_dev, b, &mr); pvkDestroyBuffer(g_dev, b, NULL);
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}
static int nvmtl_vk_image_size_align_uncached(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    if (!mips) mips = 1;
    if (!layers) layers = 1;
    uint32_t qbw = 1, qbh = 1, qbb = 0; int compressed = nvmtl_vk_format_block(vkfmt, &qbw, &qbh, &qbb);
    const int wantStorage = storage;
    storage = storage && !depth_attachment && !compressed && nvmtl_vk_format_is_storage(vkfmt);
    const int viewStorage = !depth_attachment && nvmtl_storage_view_needed(vkfmt, wantStorage, storage, 0, compressed);
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, (!depth_attachment && (mtl_type == 5 || mtl_type == 6)) ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, (!depth_attachment && mtl_type == 7) ? VK_IMAGE_TYPE_3D : (!depth_attachment && mtl_type < 2) ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        (VkFormat)vkfmt, { w, h, (!depth_attachment && mtl_type == 7) ? layers : 1 }, depth_attachment ? 1 : mips, (depth_attachment || mtl_type == 7) ? 1 : layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        depth_attachment ? NVMTL_DEPTH_USAGE
                         : ((compressed ? 0 : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT | ((storage || viewStorage) ? VK_IMAGE_USAGE_STORAGE_BIT : 0)),
        VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage im = VK_NULL_HANDLE;
    if (!depth_attachment) ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (viewStorage) ici.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    if (!depth_attachment && nvmtl_vk_cube_compat(mtl_type, w, h, layers))
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (!depth_attachment && ici.imageType == VK_IMAGE_TYPE_3D && (ici.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && nvmtl_vk_3d_slice_ok(ici.format, ici.usage))
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    VKCK(nvmtl_typed_CreateImage(g_dev, &ici, NULL, &im), "vkCreateImage(size query)");
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(g_dev, im, &mr); pvkDestroyImage(g_dev, im, NULL);
    *out_size = (size_t)mr.size; *out_align = (size_t)(mr.alignment ? mr.alignment : 256);
    return 0;
}

typedef struct {
    VkDevice dev;
    uint32_t key[8];
    size_t size, align;
    int valid;
} nvmtl_sizequery_entry;
static nvmtl_sizequery_entry nvmtl_sizequeries[256];
static unsigned nvmtl_sizequery_next;
static pthread_mutex_t nvmtl_sizequery_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long g_sq_hit, g_sq_miss;
int nvmtl_vk_image_size_align(uint32_t w, uint32_t h, uint32_t vkfmt, uint32_t mips, uint32_t mtl_type, uint32_t layers, int depth_attachment, int storage, size_t *out_size, size_t *out_align)
{
    if (nvmtl_vk_init()) return -1;
    const uint32_t key[8] = {w, h, vkfmt, mips, mtl_type, layers,
                            (uint32_t)depth_attachment, (uint32_t)storage};
    const char *disable = getenv("NVMTL_NO_SIZEQUERY_CACHE");
    const int enabled = !(disable && disable[0] && disable[0] != '0');
    if (enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        for (unsigned i = 0; i < 256; ++i) {
            const nvmtl_sizequery_entry *e = &nvmtl_sizequeries[i];
            if (e->valid && e->dev == g_dev && !memcmp(e->key, key, sizeof key)) {
                *out_size = e->size; *out_align = e->align;
                pthread_mutex_unlock(&nvmtl_sizequery_lock);
                unsigned long hn = ++g_sq_hit;
                if (!(hn & (hn - 1))) nvlog("sizequery: HIT %ux%u fmt %u -> %zu/%zu [%lu hit, %lu miss]", w, h, vkfmt, *out_size, *out_align, hn, (unsigned long)g_sq_miss);
                return 0;
            }
        }
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    const int rc = nvmtl_vk_image_size_align_uncached(w, h, vkfmt, mips, mtl_type,
                      layers, depth_attachment, storage, out_size, out_align);
    unsigned long mn = ++g_sq_miss;
    if (!(mn & (mn - 1))) nvlog("sizequery: %s %ux%u fmt %u rc %d [%lu hit, %lu miss]", enabled ? "miss" : "OFF", w, h, vkfmt, rc, (unsigned long)g_sq_hit, mn);
    if (!rc && enabled) {
        pthread_mutex_lock(&nvmtl_sizequery_lock);
        nvmtl_sizequery_entry *e = &nvmtl_sizequeries[nvmtl_sizequery_next++ % 256];
        e->dev = g_dev; memcpy(e->key, key, sizeof key);
        e->size = *out_size; e->align = *out_align; e->valid = 1;
        pthread_mutex_unlock(&nvmtl_sizequery_lock);
    }
    return rc;
}

/* Texture-to-texture copy with a depth range. A 3D image keeps its depth in ->layers; a Metal copy into or out of a 3D texture names
   the plane with origin.z and the plane count with size.depth (slice must be 0). WAS: z and depth were dropped, so every plane of a
   3D destination landed on plane 0 (Factorio builds its night colour-grading LUT, a 16x16x16 3D texture, from sixteen 16x16 copies). */
int nvmtl_vk_cmd_copy_image_sub3(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy, uint32_t sz,
                                 nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t dz,
                                 uint32_t w, uint32_t h, uint32_t depth)
{
    if (!depth) depth = 1;
    const int s3 = src && src->mtl_type == 7, d3 = dst && dst->mtl_type == 7;
    /* Two formats join when vkCmdCopyImage accepts them (nvmtl_copy_compat.h): the same texel size, or the same BC class.
     * WAS: an identical VkFormat only, so a Metal copy between an sRGB texture and its linear twin, a channel-order twin, or
     * a view in another format of the same size was dropped and its destination kept the bytes it held before.
     * NVMTL_COPY_EXACT_FORMAT=1 restores the exact-match refusal. */
    static int exact = -1;
    if (exact < 0) { const char *e = getenv("NVMTL_COPY_EXACT_FORMAT"); exact = e && e[0] == '1';
                     nvlog("copy_image_sub: formats join when %s (NVMTL_COPY_EXACT_FORMAT=%s)", exact ? "identical" : "size-compatible, as vkCmdCopyImage allows", e ? e : "unset"); }
    const int fmt_ok = src && dst && (exact ? src->fmt == dst->fmt : nvmtl_copy_formats_ok(src->fmt, dst->fmt));
    if (!c || !src || !dst || !w || !h || !fmt_ok
        || (src->samples ? src->samples : 1) != (dst->samples ? dst->samples : 1)
        || ss >= (src->layers ? src->layers : 1) || ds >= (dst->layers ? dst->layers : 1)
        || sl >= (src->mips ? src->mips : 1) || dl >= (dst->mips ? dst->mips : 1)) {
        static _Atomic unsigned long long refused;
        const unsigned long long k = atomic_fetch_add(&refused, 1) + 1;
        if (!src || !dst) nvlog("copy_image_sub: REFUSED - %s image is missing (%llu refused so far)", src ? "destination" : "source", k);
        else nvlog("copy_image_sub: REFUSED (%llu so far) - format %u -> %u%s, samples %u -> %u, layer %u of %u -> %u of %u, level %u of %u -> %u of %u, "
                   "%ux%u (src %ux%u type %u, dst %ux%u type %u)", k, src->fmt, dst->fmt, fmt_ok ? "" : " (not size-compatible)",
                   src->samples, dst->samples, ss, src->layers, ds, dst->layers, sl, src->mips, dl, dst->mips, w, h,
                   src->w, src->h, src->mtl_type, dst->w, dst->h, dst->mtl_type);
        return -1;
    }
    if (src->fmt != dst->fmt) {
        static _Atomic unsigned long long joined;
        const unsigned long long k = atomic_fetch_add(&joined, 1) + 1;
        if (!(k & (k - 1))) nvlog("copy_image_sub: %llu copy(ies) between size-compatible formats so far (latest %u -> %u, %ux%u)", k, src->fmt, dst->fmt, w, h);
    }
    const uint32_t sw = nvmtl_lvl(src->w, sl), sh = nvmtl_lvl(src->h, sl);
    const uint32_t dw = nvmtl_lvl(dst->w, dl), dh = nvmtl_lvl(dst->h, dl);
    {   /* Metal sizes a block-compressed copy in whole blocks: the 1x1 and 2x2 mips of a BC texture are copied as 4x4
         * (Unity's mip chains, Cult of the Lamb's font atlases). Vulkan wants the extent to end at the mip's edge instead;
         * clamp a region that runs past the edge by less than one block. WAS: "region outside selected mip extent". */
        uint32_t bw = 1, bh = 1, bb = 0;
        if (nvmtl_vk_format_block(src->fmt, &bw, &bh, &bb) && (bw > 1 || bh > 1)) {
            const uint32_t rw = (sw + bw - 1) / bw * bw, rh = (sh + bh - 1) / bh * bh;
            const uint32_t rdw = (dw + bw - 1) / bw * bw, rdh = (dh + bh - 1) / bh * bh;
            if (sx < sw && dx < dw && w <= rw - sx && w <= rdw - dx) { if (w > sw - sx) w = sw - sx; if (w > dw - dx) w = dw - dx; }
            if (sy < sh && dy < dh && h <= rh - sy && h <= rdh - dy) { if (h > sh - sy) h = sh - sy; if (h > dh - dy) h = dh - dy; }
            // Cropping at the destination edge must not split a source block. Offsets stay block-aligned;
            // a partial source block is valid only at the source mip's edge (vkCmdCopyImage-01728/01729).
            if (sx % bw || dx % bw || sy % bh || dy % bh
                || (w % bw && (uint64_t)sx + w != sw)
                || (h % bh && (uint64_t)sy + h != sh)) {
                nvlog("copy_image_sub: compressed region is not block-aligned or at the source mip edge");
                return -1;
            }
        }
    }
    if (sx > sw || w > sw - sx || sy > sh || h > sh - sy
        || dx > dw || w > dw - dx || dy > dh || h > dh - dy) {
        nvlog("copy_image_sub: region outside selected mip extent");
        return -1;
    }
    {   /* planes: a 3D image has nvmtl_lvl(layers, level) of them; a 2D image only plane 0 */
        const uint32_t sd = s3 ? nvmtl_lvl(src->layers ? src->layers : 1, sl) : 1u, dd = d3 ? nvmtl_lvl(dst->layers ? dst->layers : 1, dl) : 1u;
        if ((s3 ? (sz > sd || depth > sd - sz) : (sz != 0 || (!d3 && depth != 1)))
            || (d3 ? (dz > dd || depth > dd - dz) : (dz != 0 || (!s3 && depth != 1)))) {
            nvlog("copy_image_sub: depth range z %u/%u +%u is outside the 3D extent (%u / %u planes)", sz, dz, depth, sd, dd);
            return -1;
        }
    }

    const VkImageAspectFlags aspects = nvmtl_barrier_aspect(src);
    VkImageCopy regions[2]; uint32_t count = 0;
    for (VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
         aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; aspect <<= 1) {
        if (!(aspects & aspect)) continue;
        /* Vulkan: a 3D image uses base layer 0 / layer count 1 and offset.z; a 2D side of a 2D<->3D copy carries the plane count as its layerCount */
        regions[count++] = (VkImageCopy){ { aspect, sl, s3 ? 0u : ss, s3 ? 1u : (d3 ? depth : 1u) }, { (int32_t)sx, (int32_t)sy, s3 ? (int32_t)sz : 0 },
                                         { aspect, dl, d3 ? 0u : ds, d3 ? 1u : (s3 ? depth : 1u) }, { (int32_t)dx, (int32_t)dy, d3 ? (int32_t)dz : 0 },
                                         { w, h, depth } };
    }
    nvmtl_xfer_lead(c);
    img_to(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_to(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    pvkCmdCopyImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   (VkImage)dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
    img_to(c, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_xfer_end(c);
    return 0;
}
int nvmtl_vk_srgb_format(uint32_t fmt)
{
    switch (fmt) {
    case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return 1;
    default: return 0;
    }
}
// ---- DLSS Super Resolution (nvmtl_dlss.h), recorded on the command buffer the MetalFX temporal scaler encodes into ----
int nvmtl_vk_dlss_available(void)
{
    if (!nvmtl_dlss_wanted()) return 0;
    if (nvmtl_vk_init() || !g_dlss_exts) return 0;   // g_dlss_exts is settled while the device is created
    VkPhysicalDeviceProperties pp; pvkGetPhysicalDeviceProperties(g_pdev, &pp);
    return nvmtl_dlss_init(g_inst, g_pdev, g_dev, pvkGetInstanceProcAddr, pvkGetDeviceProcAddr, pp.vendorID, pp.deviceID) == 0;
}
/* The views DLSS reads and writes are its own: a plain 2D view of level 0 / layer 0 with ONE aspect and the image's own
 * format. The Metal texture's view can carry depth AND stencil (a combined depth-stencil texture), several levels or
 * layers, or a swizzle; the core turns each view into a descriptor handle (VK_NVX_image_view_handle).
 * The view is made ONCE per image and kept until the image itself is destroyed (nvmtl_dlss_views_drop, called from
 * nvmtl_vk_image_destroy_now after the GPU is done with it). The core keeps the handle it took for a view across
 * frames; a view destroyed and re-created every frame can come back with the same handle value naming another
 * image's descriptor. */
#define DLSS_VIEW_CACHE 48
#define DLSS_VIEW_CACHE_MAX 4096
typedef struct { VkImage img; uint32_t fmt; VkImageAspectFlags aspect; int rw; VkImageView v; } dlss_view_ent;
static dlss_view_ent *g_dlss_vc;
static int g_dlss_vc_cap;
static pthread_mutex_t g_dlss_vc_mu = PTHREAD_MUTEX_INITIALIZER;
static void nvmtl_dlss_views_drop(VkImage img)
{
    if (!img) return;
    pthread_mutex_lock(&g_dlss_vc_mu);
    for (int k = 0; k < g_dlss_vc_cap; k++)
        if (g_dlss_vc[k].img == img) { pvkDestroyImageView(g_dev, g_dlss_vc[k].v, NULL); memset(&g_dlss_vc[k], 0, sizeof g_dlss_vc[k]); }
    pthread_mutex_unlock(&g_dlss_vc_mu);
}
static VkImageView dlss_view(nvk_image *i, VkImageAspectFlags aspect, int rw)
{
    pthread_mutex_lock(&g_dlss_vc_mu);
    int freek = -1;
    for (int k = 0; k < g_dlss_vc_cap; k++) {
        const dlss_view_ent *e = &g_dlss_vc[k];
        if (e->img == (VkImage)i->img && e->fmt == i->fmt && e->aspect == aspect && e->rw == rw) { VkImageView v = e->v; pthread_mutex_unlock(&g_dlss_vc_mu); return v; }
        if (!e->img && freek < 0) freek = k;
    }
    if (freek < 0 && g_dlss_vc_cap < DLSS_VIEW_CACHE_MAX) {
        int cap = g_dlss_vc_cap ? g_dlss_vc_cap * 2 : DLSS_VIEW_CACHE;
        if (cap > DLSS_VIEW_CACHE_MAX) cap = DLSS_VIEW_CACHE_MAX;
        dlss_view_ent *entries = realloc(g_dlss_vc, (size_t)cap * sizeof *entries);
        if (entries) {
            memset(entries + g_dlss_vc_cap, 0, (size_t)(cap - g_dlss_vc_cap) * sizeof *entries);
            freek = g_dlss_vc_cap; g_dlss_vc = entries; g_dlss_vc_cap = cap;
        }
    }
    if (freek < 0) {
        static unsigned said;
        if (said < 8) { said++; nvlog("dlss: cannot retain another image view; evaluation refused"); }
        pthread_mutex_unlock(&g_dlss_vc_mu);
        return VK_NULL_HANDLE;
    }
    // The view keeps every usage of its image (no VkImageViewUsageCreateInfo): the core asks for a sampled handle of
    // the output as well as a storage one, and NVK makes a view's sampled or storage descriptor only for a usage the
    // view has - a storage-only output view returned sampled handle 0, a null descriptor the GPU faulted on (VA 0x0).
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)i->img, VK_IMAGE_VIEW_TYPE_2D,
                                  (VkFormat)i->fmt, { 0 }, { aspect, 0, 1, 0, 1 } };
    VkImageView v = VK_NULL_HANDLE;
    const VkResult r = pvkCreateImageView(g_dev, &vci, NULL, &v);
    if (r != VK_SUCCESS) { pthread_mutex_unlock(&g_dlss_vc_mu); nvlog("dlss: own %s view of VkFormat %u -> %d", rw ? "storage" : "sampled", i->fmt, r); return VK_NULL_HANDLE; }
    g_dlss_vc[freek] = (dlss_view_ent){ (VkImage)i->img, i->fmt, aspect, rw, v };
    nvlog("dlss: own view %p of image %p (VkFormat %u %ux%u usage 0x%x, %s)", (void *)v, i->img, i->fmt, i->w, i->h, i->usage, rw ? "output" : "input");
    pthread_mutex_unlock(&g_dlss_vc_mu);
    return v;
}
static int dlss_image(nvmtl_dlss_image *o, nvk_image *i, void *view, int rw)
{
    if (!i || !i->img || !view || (i->samples ? i->samples : 1) > 1) return -1;
    const VkImageAspectFlags a = nvmtl_barrier_aspect(i);
    const VkImageAspectFlags one = (a & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageView own = dlss_view(i, one, rw);
    if (!own) return -1;
    *o = (nvmtl_dlss_image){ own, (VkImage)i->img, one, (VkFormat)i->fmt, i->w, i->h };
    return 0;
}
static void dlss_describe(const char *what, const nvk_image *i)
{
    if (i) nvlog("dlss: %-8s VkFormat %u %ux%u mips %u layers %u type %u samples %u usage 0x%x storage %u aspect 0x%x",
                 what, i->fmt, i->w, i->h, i->mips, i->layers, i->mtl_type, i->samples, i->usage, i->storage, nvmtl_barrier_aspect(i));
}
int nvmtl_vk_cmd_dlss(nvk_cmdbuf *c, void **feature, const nvmtl_vk_dlss_args *a)
{
    if (!c || !feature || !a || !nvmtl_dlss_ready()) return -1;
    nvmtl_dlss_eval e = {0}; nvmtl_dlss_image ex, re;
    if (!*feature) {   // once per feature: what the game hands the scaler
        dlss_describe("color", a->color); dlss_describe("depth", a->depth); dlss_describe("motion", a->motion);
        dlss_describe("output", a->output); dlss_describe("exposure", a->exposure); dlss_describe("reactive", a->reactive);
    }
    if (a->output && !(a->output->usage & VK_IMAGE_USAGE_STORAGE_BIT)) {   // a storage view needs storage usage on the image itself
        nvlog("dlss: the output texture was created without shader-write usage - not recorded"); return -1;
    }
    if (dlss_image(&e.color, a->color, a->color_view, 0) || dlss_image(&e.depth, a->depth, a->depth_view, 0)
        || dlss_image(&e.motion, a->motion, a->motion_view, 0) || dlss_image(&e.output, a->output, a->output_view, 1)) {
        nvlog("dlss: a scaler texture has no usable Vulkan image/view (or is multisampled) - not recorded"); return -1;
    }
    if (a->exposure) { if (dlss_image(&ex, a->exposure, a->exposure_view, 0)) { nvlog("dlss: the exposure texture is unusable - not recorded"); return -1; } e.exposure = &ex; }
    if (a->reactive) { if (dlss_image(&re, a->reactive, a->reactive_view, 0)) { nvlog("dlss: the reactive mask is unusable - not recorded"); return -1; } e.reactive = &re; }
    e.jitter_x = a->jitter_x; e.jitter_y = a->jitter_y; e.mv_scale_x = a->mv_scale_x; e.mv_scale_y = a->mv_scale_y;
    e.pre_exposure = a->pre_exposure; e.reset = a->reset; e.render_w = a->cfg_in_w_used; e.render_h = a->cfg_in_h_used;
    e.color_x = a->color_x; e.color_y = a->color_y; e.depth_x = a->depth_x; e.depth_y = a->depth_y; e.motion_x = a->motion_x; e.motion_y = a->motion_y;
    // The game's render size and input offsets go to the core as they are; a region outside a texture is a read past
    // its end on the GPU. Refuse the frame (the scaler falls back) rather than hand the core an out-of-range region.
    if (!e.render_w || !e.render_h || e.render_w > a->in_w || e.render_h > a->in_h
        || (uint64_t)e.color_x + e.render_w > a->color->w || (uint64_t)e.color_y + e.render_h > a->color->h
        || (uint64_t)e.depth_x + e.render_w > a->depth->w || (uint64_t)e.depth_y + e.render_h > a->depth->h
        || (uint64_t)e.motion_x + (a->mv_lowres ? e.render_w : a->out_w) > a->motion->w
        || (uint64_t)e.motion_y + (a->mv_lowres ? e.render_h : a->out_h) > a->motion->h) {
        nvlog("dlss: render region %ux%u (color +%u,%u depth +%u,%u motion +%u,%u) is outside the textures (feature %ux%u) - not recorded",
              e.render_w, e.render_h, e.color_x, e.color_y, e.depth_x, e.depth_y, e.motion_x, e.motion_y, a->in_w, a->in_h);
        return -1;
    }
    const nvmtl_dlss_cfg want = { a->in_w, a->in_h, a->out_w, a->out_h, a->hdr, a->mv_lowres, a->mv_jittered, a->depth_inverted, a->auto_exposure };
    if (c->in_rp) nvmtl_vk_cmd_end_render(c);
    nvmtl_vk_cmd_barrier(c);
    nvk_image *all[6] = { a->color, a->depth, a->motion, a->output, a->exposure, a->reactive };
    for (int k = 0; k < 6; k++) if (all[k])
        img_to(c, all[k], VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    nvmtl_dlss_feature *f = (nvmtl_dlss_feature *)*feature;
    if (f && memcmp(nvmtl_dlss_feature_cfg(f), &want, sizeof want)) {
        nvlog("dlss: scaler settings changed - making a new feature (the old one is kept until the process ends)");
        f = NULL;
    }
    if (!f) {
        f = nvmtl_dlss_feature_create(c->cb, &want); if (!f) return -1; *feature = f;
        // The feature's setup (weights and tables the core uploads) is recorded into this same command buffer: its
        // writes must land before the first evaluation reads them. The standalone check submitted and waited between.
        nvmtl_vk_cmd_barrier(c);
    }
    c->direct_sass = 1;   // the core launches compiled machine code from this buffer: never reuse its pool
    const int rc = nvmtl_dlss_evaluate(c->cb, f, &e);
    nvmtl_vk_cmd_barrier(c);
    return rc;
}
int nvmtl_vk_dlss_rr_available(void) { return nvmtl_vk_dlss_available() && nvmtl_dlss_rr_ready(); }
int nvmtl_vk_cmd_dlss_rr(nvk_cmdbuf *c, void **feature, const nvmtl_vk_dlss_rr_args *a)
{
    if (!c || !feature || !a || !nvmtl_dlss_rr_ready()) return -1;
    if (!a->color || !a->depth || !a->motion || !a->output || !a->diffuse_albedo || !a->specular_albedo || !a->normals || !a->roughness) return -1;
    nvmtl_dlss_rr_eval e = {0}; nvmtl_dlss_image hit, ex, re;
    if (!*feature) {
        dlss_describe("color", a->color); dlss_describe("depth", a->depth); dlss_describe("motion", a->motion);
        dlss_describe("output", a->output); dlss_describe("diffuse", a->diffuse_albedo); dlss_describe("specular", a->specular_albedo);
        dlss_describe("normals", a->normals); dlss_describe("rough", a->roughness); dlss_describe("hitdist", a->hit_distance);
    }
    if (!(a->output->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { nvlog("dlss: RR output texture was created without shader-write usage - not recorded"); return -1; }
    if (dlss_image(&e.color, a->color, a->color_view, 0) || dlss_image(&e.depth, a->depth, a->depth_view, 0)
        || dlss_image(&e.motion, a->motion, a->motion_view, 0) || dlss_image(&e.output, a->output, a->output_view, 1)
        || dlss_image(&e.diffuse_albedo, a->diffuse_albedo, a->diffuse_albedo_view, 0)
        || dlss_image(&e.specular_albedo, a->specular_albedo, a->specular_albedo_view, 0)
        || dlss_image(&e.normals, a->normals, a->normals_view, 0) || dlss_image(&e.roughness, a->roughness, a->roughness_view, 0)) {
        nvlog("dlss: an RR texture has no usable Vulkan image/view (or is multisampled) - not recorded"); return -1;
    }
    if (a->hit_distance) { if (dlss_image(&hit, a->hit_distance, a->hit_distance_view, 0)) { nvlog("dlss: the RR hit distance texture is unusable - not recorded"); return -1; } e.hit_distance = &hit; }
    if (a->exposure) { if (dlss_image(&ex, a->exposure, a->exposure_view, 0)) { nvlog("dlss: the RR exposure texture is unusable - not recorded"); return -1; } e.exposure = &ex; }
    if (a->reactive) { if (dlss_image(&re, a->reactive, a->reactive_view, 0)) { nvlog("dlss: the RR reactive mask is unusable - not recorded"); return -1; } e.reactive = &re; }
    memcpy(e.world_to_view, a->world_to_view, sizeof e.world_to_view); memcpy(e.view_to_clip, a->view_to_clip, sizeof e.view_to_clip);
    e.jitter_x = a->jitter_x; e.jitter_y = a->jitter_y; e.mv_scale_x = a->mv_scale_x; e.mv_scale_y = a->mv_scale_y;
    e.pre_exposure = a->pre_exposure; e.reset = a->reset; e.render_w = a->in_w; e.render_h = a->in_h;
    // Every input is read over the full render size from its origin: refuse a texture that is smaller (a GPU read past its end).
    if (a->color->w < a->in_w || a->color->h < a->in_h || a->depth->w < a->in_w || a->depth->h < a->in_h
        || a->diffuse_albedo->w < a->in_w || a->diffuse_albedo->h < a->in_h || a->specular_albedo->w < a->in_w || a->specular_albedo->h < a->in_h
        || a->normals->w < a->in_w || a->normals->h < a->in_h || a->roughness->w < a->in_w || a->roughness->h < a->in_h
        || a->motion->w < (a->mv_lowres ? a->in_w : a->out_w) || a->motion->h < (a->mv_lowres ? a->in_h : a->out_h)
        || (a->hit_distance && (a->hit_distance->w < a->in_w || a->hit_distance->h < a->in_h))) {
        nvlog("dlss: an RR input texture is smaller than the %ux%u render size - not recorded", a->in_w, a->in_h);
        return -1;
    }
    const nvmtl_dlss_rr_cfg want = { a->in_w, a->in_h, a->out_w, a->out_h, a->hdr, a->mv_lowres, a->mv_jittered, a->depth_inverted, a->auto_exposure };
    if (c->in_rp) nvmtl_vk_cmd_end_render(c);
    nvmtl_vk_cmd_barrier(c);
    nvk_image *all[11] = { a->color, a->depth, a->motion, a->output, a->diffuse_albedo, a->specular_albedo, a->normals, a->roughness,
                           a->hit_distance, a->exposure, a->reactive };
    for (int k = 0; k < 11; k++) if (all[k])
        img_to(c, all[k], VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    nvmtl_dlss_rr_feature *f = (nvmtl_dlss_rr_feature *)*feature;
    if (f && memcmp(nvmtl_dlss_rr_feature_cfg(f), &want, sizeof want)) {
        nvlog("dlss: denoised scaler settings changed - making a new RR feature (the old one is kept until the process ends)");
        f = NULL;
    }
    if (!f) {
        f = nvmtl_dlss_rr_feature_create(c->cb, &want); if (!f) return -1; *feature = f;
        nvmtl_vk_cmd_barrier(c);   // the feature's setup is recorded into this buffer: it must land before the first evaluation
    }
    c->direct_sass = 1;
    const int rc = nvmtl_dlss_rr_evaluate(c->cb, f, &e);
    nvmtl_vk_cmd_barrier(c);
    return rc;
}
int nvmtl_vk_dlss_fg_available(void) { return nvmtl_vk_dlss_available() && nvmtl_dlss_fg_ready(); }
int nvmtl_vk_cmd_dlss_fg(nvk_cmdbuf *c, void **feature, const nvmtl_vk_dlss_fg_args *a)
{
    if (!c || !feature || !a || !nvmtl_dlss_fg_ready() || !a->color || !a->depth || !a->motion || !a->output) return -1;
    nvmtl_dlss_fg_eval e = {0}; nvmtl_dlss_image ui;
    if (!*feature) {
        dlss_describe("color", a->color); dlss_describe("depth", a->depth); dlss_describe("motion", a->motion);
        dlss_describe("output", a->output); dlss_describe("ui", a->ui);
    }
    if (!(a->output->usage & VK_IMAGE_USAGE_STORAGE_BIT)) { nvlog("dlss: FG output texture was created without shader-write usage - not recorded"); return -1; }
    if (dlss_image(&e.color, a->color, a->color_view, 0) || dlss_image(&e.depth, a->depth, a->depth_view, 0)
        || dlss_image(&e.motion, a->motion, a->motion_view, 0) || dlss_image(&e.output, a->output, a->output_view, 1)) {
        nvlog("dlss: an FG texture has no usable Vulkan image/view (or is multisampled) - not recorded"); return -1;
    }
    if (a->ui) { if (dlss_image(&ui, a->ui, a->ui_view, 0)) { nvlog("dlss: the FG UI texture is unusable - not recorded"); return -1; } e.ui = &ui; }
    // The core reads the colour and writes the output over the feature's output size, depth and motion over its input size.
    if (a->color->w < a->out_w || a->color->h < a->out_h || a->output->w < a->out_w || a->output->h < a->out_h
        || a->depth->w < a->in_w || a->depth->h < a->in_h || a->motion->w < a->in_w || a->motion->h < a->in_h
        || (a->ui && (a->ui->w < a->out_w || a->ui->h < a->out_h))) {
        nvlog("dlss: an FG texture is smaller than the interpolator's size (%ux%u, depth/motion %ux%u) - not recorded", a->out_w, a->out_h, a->in_w, a->in_h);
        return -1;
    }
    e.near_z = a->near_z; e.far_z = a->far_z; e.fov_y = a->fov_y; e.aspect = a->aspect;
    memcpy(e.cam_pos, a->cam_pos, sizeof e.cam_pos); memcpy(e.cam_right, a->cam_right, sizeof e.cam_right);
    memcpy(e.cam_up, a->cam_up, sizeof e.cam_up); memcpy(e.cam_fwd, a->cam_fwd, sizeof e.cam_fwd);
    memcpy(e.clip_to_prev, a->clip_to_prev, sizeof e.clip_to_prev); memcpy(e.prev_to_clip, a->prev_to_clip, sizeof e.prev_to_clip);
    memcpy(e.view_to_clip, a->view_to_clip, sizeof e.view_to_clip);
    e.mv_scale_x = a->mv_scale_x; e.mv_scale_y = a->mv_scale_y; e.jitter_x = a->jitter_x; e.jitter_y = a->jitter_y;
    e.reset = a->reset; e.camera_motion_included = a->camera_motion_included;
    e.frame_id = a->frame_id; e.multi_index = a->multi_index; e.multi_count = a->multi_count;
    const nvmtl_dlss_fg_cfg want = { a->out_w, a->out_h, a->in_w, a->in_h, (uint32_t)a->color->fmt, a->hdr, a->depth_inverted };
    if (c->in_rp) nvmtl_vk_cmd_end_render(c);
    nvmtl_vk_cmd_barrier(c);
    nvk_image *all[5] = { a->color, a->depth, a->motion, a->output, a->ui };
    for (int k = 0; k < 5; k++) if (all[k])
        img_to(c, all[k], VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    nvmtl_dlss_fg_feature *f = (nvmtl_dlss_fg_feature *)*feature;
    if (f && memcmp(nvmtl_dlss_fg_feature_cfg(f), &want, sizeof want)) {
        nvlog("dlss: frame interpolator settings changed - making a new FG feature (the old one is kept until the process ends)");
        f = NULL;
    }
    if (!f) {
        f = nvmtl_dlss_fg_feature_create(c->cb, &want); if (!f) return -1; *feature = f;
        nvmtl_vk_cmd_barrier(c);   // the feature's setup is recorded into this buffer: it must land before the first evaluation
    }
    c->direct_sass = 1;
    const int rc = nvmtl_dlss_fg_evaluate(c->cb, f, &e);
    nvmtl_vk_cmd_barrier(c);
    return rc;
}
int nvmtl_vk_cmd_blit_image_2d(nvk_cmdbuf *c, nvk_image *src, nvk_image *dst, uint32_t w, uint32_t h)
{
    if (!c || !src || !dst || !src->img || !dst->img || !w || !h || w > src->w || h > src->h || w > dst->w || h > dst->h
        || (src->samples ? src->samples : 1) > 1 || (dst->samples ? dst->samples : 1) > 1) {
        nvlog("blit_image_2d: refused (%ux%u, VkFormat %u -> %u)", w, h, src ? src->fmt : 0, dst ? dst->fmt : 0);
        return -1;
    }
    const VkImageBlit r = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
                            { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } } };
    nvmtl_xfer_lead(c);
    img_to(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_to(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    pvkCmdBlitImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    (VkImage)dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
    img_to(c, dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
           VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    nvmtl_xfer_end(c);
    return 0;
}
int nvmtl_vk_cmd_copy_image_sub(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                                nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    return nvmtl_vk_cmd_copy_image_sub3(c, src, sl, ss, sx, sy, 0, dst, dl, ds, dx, dy, 0, w, h, 1);
}
int nvmtl_vk_image_view_create_range(nvk_image *img, uint32_t vkfmt, int a8, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    nvk_image format_image = {.fmt = vkfmt};
    return nvmtl_vk_image_view_create_range_aspect(img, vkfmt, a8, nvmtl_copy_aspect(&format_image), baseLevel, levelCount, baseLayer, layerCount, mtl_view_type, out_view);
}
int nvmtl_vk_image_view_create_range_aspect(nvk_image *img, uint32_t vkfmt, int a8, uint32_t aspect, uint32_t baseLevel, uint32_t levelCount,
                                     uint32_t baseLayer, uint32_t layerCount, uint32_t mtl_view_type, void **out_view)
{
    if (!img || !out_view || nvmtl_vk_init()) return -1;
    nvk_image format_image = {.fmt = vkfmt};
    if (!aspect || (aspect & ~nvmtl_barrier_aspect(&format_image))) return -1;
    const uint32_t mips = img->mips ? img->mips : 1, layers = img->layers ? img->layers : 1;
    if (baseLevel >= mips || baseLayer >= layers) return -1;
    if (!levelCount) levelCount = mips - baseLevel;
    if (!layerCount) layerCount = layers - baseLayer;
    if (levelCount > mips - baseLevel) { nvlog("image_view_create(range): levels [%u,%u) is outside the %u level(s)", baseLevel, baseLevel + levelCount, mips); return -1; }
    if (layerCount > layers - baseLayer) { nvlog("image_view_create(range): slices [%u,%u) is outside the %u slice(s)", baseLayer, baseLayer + layerCount, layers); return -1; }
    VkImageViewType vt;
    switch (mtl_view_type) {
        case 0: vt = VK_IMAGE_VIEW_TYPE_1D; break;
        case 1: vt = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
        case 2: vt = VK_IMAGE_VIEW_TYPE_2D; if (layerCount != 1) { nvlog("image_view_create(range): a 2D view of %u slices", layerCount); return -1; } break;
        case 3: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
        case 4: vt = VK_IMAGE_VIEW_TYPE_2D; if ((img->mtl_type != 4 && img->mtl_type != 8) || layerCount != 1 || baseLevel != 0 || levelCount != 1) { nvlog("image_view_create(range): a multisample view of a %u-typed image / %u slices", img->mtl_type, layerCount); return -1; } break;
        case 8: vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY; if (img->mtl_type != 8 || baseLevel != 0 || levelCount != 1) return -1; break;
        case 5: vt = VK_IMAGE_VIEW_TYPE_CUBE; if (layerCount != 6) { nvlog("image_view_create(range): a cube view of %u slices", layerCount); return -1; } break;
        case 6: vt = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY; if (layerCount % 6) { nvlog("image_view_create(range): a cube-array view of %u slices", layerCount); return -1; } break;
        case 7: vt = VK_IMAGE_VIEW_TYPE_3D; if (img->mtl_type != 7) { nvlog("image_view_create(range): a 3D view of a non-3D image"); return -1; } layerCount = 1; break;
        default: nvlog("image_view_create(range): view textureType %u is not carried", mtl_view_type); return -1;
    }
    VkComponentMapping swz = nvmtl_a8_mapping(a8);
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, (VkImage)img->img, vt, (VkFormat)vkfmt, swz,
        { (VkImageAspectFlags)aspect, baseLevel, levelCount, baseLayer, layerCount } };
    VkImageViewUsageCreateInfo uci;
    int vg = nvmtl_vk_view_guard(img, vkfmt, a8, vci.viewType, vci.subresourceRange.levelCount, &uci, "image_view_create(range)");
    if (vg < 0) return -1;
    if (vg > 0) vci.pNext = &uci;
    VkImageView v = VK_NULL_HANDLE;
    VKCK(pvkCreateImageView(g_dev, &vci, NULL, &v), "vkCreateImageView(range)");
    *out_view = v;
    if (nvmtl_fx_records_on()) {
        pthread_mutex_lock(&g_sl_lock); nvmtl_vw_add_ex(&g_vw, v, vci.image, vci.viewType + 1, vci.subresourceRange.baseArrayLayer, vci.subresourceRange.layerCount, vci.subresourceRange.baseMipLevel, vci.subresourceRange.levelCount); nvmtl_vw_tic_note(v); pthread_mutex_unlock(&g_sl_lock);
    }
    return 0;
}

static void nvmtl_destroy_pipe_once(VkPipeline *seen, uint32_t *nseen, uint32_t cap, VkPipeline h)
{
    if (!h) return;
    for (uint32_t i = 0; i < *nseen; i++) if (seen[i] == h) return;
    if (*nseen < cap) seen[(*nseen)++] = h;
    pvkDestroyPipeline(g_dev, h, NULL);
}
void nvmtl_vk_pipeline_destroy(nvk_pipeline *p)
{
    if (!p || !g_dev) return;
    nvk_pipeline *uniform = p->gl_uniform_alt; p->gl_uniform_alt = NULL;
    if (uniform) { nvmtl_vk_pipeline_destroy(uniform); free(uniform); }
    VkPipeline seen[64]; uint32_t nseen = 0;
    os_unfair_lock *variant_lock = nvmtl_variant_lock(p);
    os_unfair_lock_lock(variant_lock);
    for (uint32_t i = 0; i < p->nvar; i++) nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->var[i].pipe);
    free(p->var); p->var = NULL; p->nvar = p->capvar = 0;
    os_unfair_lock_unlock(variant_lock);
    nvmtl_destroy_pipe_once(seen, &nseen, 64, (VkPipeline)p->pipe);
    pthread_mutex_lock(&g_ag_lock);
    nvk_pipeline *safe = (nvk_pipeline *)p->ag_safe; p->ag_safe = NULL;
    pthread_mutex_unlock(&g_ag_lock);
    if (safe) { nvmtl_vk_pipeline_destroy(safe); free(safe); }
    pthread_mutex_lock(&g_rpv_lock);
    for (uint32_t i = 1; i < 4; i++) if (p->rpv[i] && p->rpv[i] != p->rp) { nvmtl_fb_cache_drop_rp((VkRenderPass)p->rpv[i]); pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpv[i], NULL); }
    for (uint32_t i = 0; i < p->nrpx; i++) if (p->rpx[i] && p->rpx[i] != p->rp) { nvmtl_fb_cache_drop_rp((VkRenderPass)p->rpx[i]); pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rpx[i], NULL); }
    free(p->rpx); free(p->rpxk); p->rpx = NULL; p->rpxk = NULL; p->nrpx = p->crpx = 0;
    if (p->shape_identity) {
        uint32_t w = 0;
        for (uint32_t i = 0; i < g_nsrp; i++) {
            if (g_srp[i].identity == p->shape_identity) { if (g_srp[i].rp) { nvmtl_fb_cache_drop_rp((VkRenderPass)g_srp[i].rp); pvkDestroyRenderPass(g_dev, (VkRenderPass)g_srp[i].rp, NULL); } }
            else g_srp[w++] = g_srp[i];
        }
        g_nsrp = w;
    }
    pthread_mutex_unlock(&g_rpv_lock);
    if (p->rp) { nvmtl_fb_cache_drop_rp((VkRenderPass)p->rp); pvkDestroyRenderPass(g_dev, (VkRenderPass)p->rp, NULL); }
    if (p->mod) pvkDestroyShaderModule(g_dev, (VkShaderModule)p->mod, NULL);
    if (p->layout && !p->layout_shared) pvkDestroyPipelineLayout(g_dev, (VkPipelineLayout)p->layout, NULL);
    free(p->ag_src);
    memset(p, 0, sizeof *p);
    static _Atomic unsigned long long freed;
    const unsigned long long k = atomic_fetch_add(&freed, 1) + 1;
    if (!(k & (k - 1))) nvlog("psofree: %llu pipeline state(s) freed after their last command buffer completed", k);
}

// A copy between two images whose formats hold the same channels in different bit orders (R10G10B10A2 <-> B10G10R10A2):
// vkCmdBlitImage converts by channel meaning, which a raw copy cannot. One 2D level/slice, 1:1, nearest.
int nvmtl_vk_cmd_blit_convert(nvk_cmdbuf *c, nvk_image *src, uint32_t sl, uint32_t ss, uint32_t sx, uint32_t sy,
                              nvk_image *dst, uint32_t dl, uint32_t ds, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h)
{
    if (!c || !src || !dst || !src->img || !dst->img || !w || !h) return -1;
    nvmtl_vk_cmd_barrier(c);
    img_to(c, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_to(c, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, sl, ss, 1 }, { { (int32_t)sx, (int32_t)sy, 0 }, { (int32_t)(sx + w), (int32_t)(sy + h), 1 } },
                      { VK_IMAGE_ASPECT_COLOR_BIT, dl, ds, 1 }, { { (int32_t)dx, (int32_t)dy, 0 }, { (int32_t)(dx + w), (int32_t)(dy + h), 1 } } };
    pvkCmdBlitImage(c->cb, (VkImage)src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkImage)dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    nvmtl_vk_cmd_barrier(c);
    return 0;
}
