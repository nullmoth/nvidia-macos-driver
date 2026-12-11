/*
 * Isolated GPU test for the production P010 upload API. Each upload is
 * followed by a separately submitted image-to-buffer consumer on the same
 * Vulkan queue. The caller's source is overwritten as soon as enqueue returns.
 *
 * Build:
 *   xcrun clang -O2 -I /absolute/Vulkan-Headers/include -I plugin \
 *     tools/test_p010_async_upload_gpu.c -o /tmp/test_p010_async_upload_gpu
 * Run:
 *   NVMTL_ICD_LIB=/path/to/candidate/libnvk.dylib \
 *     /tmp/test_p010_async_upload_gpu /path/to/candidate/NVMTLDriver
 */
#include <vulkan/vulkan_core.h>
#include "../plugin/nvmtl_vk.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The async declaration is part of the production header. */
typedef __typeof__(&nvmtl_vk_image_write_host_planes_async) async_upload_fn;

typedef __typeof__(&nvmtl_vk_image_copy_p010_source_planes_async) lease_upload_fn;
typedef struct {
    nvk_buffer buffer;
    void *memory;
    _Atomic unsigned releases;
    pthread_mutex_t lock;
    pthread_cond_t released;
} source_lease_owner;

typedef struct {
    nvk_cmdbuf command;
    nvmtl_inflight *flight;
    int submitted;
} pending_consumer;

typedef struct {
    __typeof__(&nvmtl_vk_init) init;
    __typeof__(&nvmtl_vk_vendor) vendor;
    __typeof__(&nvmtl_vk_device_name) device_name;
    __typeof__(&nvmtl_vk_queue_create) queue_create;
    __typeof__(&nvmtl_vk_queue_destroy) queue_destroy;
    __typeof__(&nvmtl_vk_image_create_typed) image_create;
    __typeof__(&nvmtl_vk_image_destroy) image_destroy;
    __typeof__(&nvmtl_vk_buffer_create) buffer_create;
    __typeof__(&nvmtl_vk_buffer_import_host) buffer_import_host;
    __typeof__(&nvmtl_vk_buffer_destroy) buffer_destroy;
    __typeof__(&nvmtl_vk_buffer_readback) buffer_readback;
    __typeof__(&nvmtl_vk_image_read) image_read;
    __typeof__(&nvmtl_vk_cmd_begin) cmd_begin;
    __typeof__(&nvmtl_vk_cmd_abandon) cmd_abandon;
    __typeof__(&nvmtl_vk_cmd_copy_image_to_buffer_layer) copy_image_to_buffer;
    __typeof__(&nvmtl_vk_submit_begin_at) submit_begin;
    __typeof__(&nvmtl_vk_submit_finish) submit_finish;
    __typeof__(&nvmtl_vk_inflight_new) inflight_new;
    __typeof__(&nvmtl_vk_inflight_free) inflight_free;
    __typeof__(&nvmtl_vk_image_upload_barrier) image_upload_barrier;
    __typeof__(&nvmtl_vk_host_import_align) host_import_align;
    async_upload_fn async_upload;
    lease_upload_fn lease_upload;
} backend_api;

static __typeof__(&nvmtl_vk_buffer_destroy) destroy_lease_buffer;

static void release_source_lease(void *context) {
    source_lease_owner *owner = context;
    destroy_lease_buffer(&owner->buffer);
    free(owner->memory);
    owner->memory = NULL;
    atomic_fetch_add_explicit(&owner->releases, 1, memory_order_release);
    pthread_mutex_lock(&owner->lock);
    pthread_cond_broadcast(&owner->released);
    pthread_mutex_unlock(&owner->lock);
}

static int wait_for_source_release(source_lease_owner *owner) {
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
    deadline.tv_sec += 5;
    pthread_mutex_lock(&owner->lock);
    while (!atomic_load_explicit(&owner->releases, memory_order_acquire)) {
        const int rc = pthread_cond_timedwait(&owner->released, &owner->lock,
                                              &deadline);
        if (rc == ETIMEDOUT) break;
        if (rc) { pthread_mutex_unlock(&owner->lock); return -1; }
    }
    const int released = atomic_load_explicit(&owner->releases, memory_order_acquire) == 1;
    pthread_mutex_unlock(&owner->lock);
    return released ? 0 : -1;
}

static void free_source_owner(source_lease_owner *owner) {
    pthread_cond_destroy(&owner->released);
    pthread_mutex_destroy(&owner->lock);
    free(owner);
}

static int load_symbol(void *image, const char *name, void *out, size_t size) {
    void *symbol = dlsym(image, name);
    if (!symbol) {
        fprintf(stderr, "missing candidate backend symbol %s: %s\n", name,
                dlerror());
        return -1;
    }
    if (size != sizeof symbol) return -1;
    memcpy(out, &symbol, size);
    return 0;
}

#define LOAD(api, field, symbol) \
    do { if (load_symbol(library, symbol, &api.field, sizeof api.field)) return 2; } while (0)

static double now_ms(void) {
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom) mach_timebase_info(&timebase);
    return (double)mach_absolute_time() * (double)timebase.numer /
           (double)timebase.denom / 1000000.0;
}

static size_t align_up(size_t value, size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

static uint16_t sample(uint32_t x, uint32_t y, uint32_t frame, uint32_t plane) {
    return (uint16_t)(((x * 13u + y * 17u + frame * 211u + plane * 47u) & 1023u) << 6);
}

static void fill_plane(uint8_t *base, size_t stride, uint32_t width,
                       uint32_t height, uint32_t bpp, uint32_t frame,
                       uint32_t component) {
    memset(base, 0xa7, stride * height);
    for (uint32_t y = 0; y < height; y++) {
        uint16_t *row = (uint16_t *)(base + (size_t)y * stride);
        for (uint32_t x = 0; x < width; x++) {
            row[x * (bpp / 2)] = sample(x, y, frame, component);
            if (bpp == 4) row[x * 2 + 1] = sample(x, y, frame, component + 1);
        }
    }
}

static unsigned verify_plane(const uint8_t *base, size_t stride,
                             uint32_t width, uint32_t height, uint32_t bpp,
                             uint32_t frame, uint32_t component) {
    unsigned errors = 0;
    for (uint32_t y = 0; y < height; y++) {
        const uint16_t *row = (const uint16_t *)(base + (size_t)y * stride);
        for (uint32_t x = 0; x < width; x++) {
            errors += row[x * (bpp / 2)] != sample(x, y, frame, component);
            if (bpp == 4)
                errors += row[x * 2 + 1] != sample(x, y, frame, component + 1);
        }
    }
    return errors;
}

static int record_consumer(backend_api *api, nvk_queue *queue,
                           nvk_image *const images[2],
                           nvk_buffer *const outputs[2], uint32_t count,
                           const uint32_t width[2], const uint32_t height[2],
                           const uint32_t bpp[2], pending_consumer *consumer) {
    if (api->cmd_begin(queue, &consumer->command)) return -1;
    for (uint32_t plane = 0; plane < count; plane++) {
        if (api->copy_image_to_buffer(&consumer->command, images[plane], 0, 0,
                                      width[plane], height[plane],
                                      outputs[plane], 0,
                                      width[plane] * bpp[plane], 0)) {
            api->cmd_abandon(&consumer->command);
            return -1;
        }
    }
    const int rc = api->submit_begin(&consumer->command, consumer->flight,
                                     "P010 test GPU consumer");
    consumer->submitted = rc == 0;
    return rc;
}

static int finish_consumers(backend_api *api, pending_consumer *consumers,
                            size_t count) {
    int result = 0;
    for (size_t i = 0; i < count; i++) {
        if (consumers[i].flight) {
            if (consumers[i].submitted && api->submit_finish(consumers[i].flight))
                result = -1;
            api->inflight_free(consumers[i].flight);
            consumers[i].flight = NULL;
        }
    }
    return result;
}

static int read_and_check(backend_api *api, nvk_buffer *buffer,
                          uint8_t *readback, size_t bytes, size_t row_bytes,
                          uint32_t width, uint32_t height, uint32_t bpp,
                          uint32_t frame, uint32_t component) {
    if (api->buffer_readback(buffer, 0, bytes, readback)) return -1;
    const unsigned errors = verify_plane(readback, row_bytes, width, height,
                                         bpp, frame, component);
    if (errors) {
        fprintf(stderr, "frame %u plane %u has %u incorrect P010 samples\n",
                frame, component, errors);
        return -1;
    }
    return 0;
}

static source_lease_owner *make_source_lease(backend_api *api,
                                            uint32_t width, uint32_t height,
                                            uint32_t frame,
                                            nvmtl_p010_source_lease *lease) {
    const uint32_t chroma_width = (width + 1) / 2;
    const uint32_t chroma_height = (height + 1) / 2;
    const size_t y_stride = align_up((size_t)width * 2, 64);
    const size_t uv_stride = align_up((size_t)chroma_width * 4, 64);
    const size_t uv_offset = align_up(y_stride * height, 4096);
    const size_t alignment = api->host_import_align();
    if (!alignment || (alignment & (alignment - 1))) return NULL;
    const size_t bytes = align_up(uv_offset + uv_stride * chroma_height, alignment);
    source_lease_owner *owner = calloc(1, sizeof *owner);
    if (!owner) return NULL;
    if (pthread_mutex_init(&owner->lock, NULL)) { free(owner); return NULL; }
    if (pthread_cond_init(&owner->released, NULL)) {
        pthread_mutex_destroy(&owner->lock);
        free(owner);
        return NULL;
    }
    if (posix_memalign(&owner->memory, alignment, bytes) ||
        api->buffer_import_host(owner->memory, bytes, &owner->buffer) ||
        !owner->buffer.map || !owner->buffer.imported) {
        if (owner->buffer.buf) api->buffer_destroy(&owner->buffer);
        free(owner->memory);
        free_source_owner(owner);
        return NULL;
    }
    fill_plane(owner->memory, y_stride, width, height, 2, frame, 0);
    fill_plane((uint8_t *)owner->memory + uv_offset, uv_stride,
               chroma_width, chroma_height, 4, frame, 1);
    *lease = (nvmtl_p010_source_lease){
        .buffer = &owner->buffer,
        .offsets = { 0, uv_offset },
        .row_bytes = { y_stride, uv_stride },
        .context = owner,
        .release = release_source_lease
    };
    return owner;
}

static int verify_image(backend_api *api, nvk_queue *queue, nvk_image *image,
                        uint8_t *readback, uint32_t width, uint32_t height,
                        uint32_t bpp, uint32_t frame, uint32_t component) {
    const size_t row_bytes = (size_t)width * bpp;
    if (api->image_read(queue, image, readback, row_bytes)) return -1;
    return verify_plane(readback, row_bytes, width, height, bpp, frame, component)
        ? -1 : 0;
}

static int run_leased_source_case(backend_api *api, nvk_queue *queue) {
    enum { Width = 257, Height = 73, FirstFrame = 71, RetryFrame = 83 };
    const uint32_t width[2] = { Width, (Width + 1) / 2 };
    const uint32_t height[2] = { Height, (Height + 1) / 2 };
    const uint32_t bpp[2] = { 2, 4 };
    const size_t size[2] = {
        (size_t)Width * Height * 2,
        (size_t)((Width + 1) / 2) * ((Height + 1) / 2) * 4
    };
    nvk_image image[2] = {{0}};
    nvk_buffer output[2] = {{0}};
    uint8_t *readback[2] = {0};
    nvk_image *images[2] = { &image[0], &image[1] };
    nvk_buffer *outputs[2] = { &output[0], &output[1] };
    pending_consumer consumer = {0};
    source_lease_owner *owner = NULL;
    nvmtl_p010_source_lease lease = {0};
    int result = -1;

    for (uint32_t p = 0; p < 2; p++) {
        const uint32_t format = p ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R16_UNORM;
        if (api->image_create(width[p], height[p], format, bpp[p], 0, 1, 0,
                              2, 1, &image[p]) ||
            api->buffer_create(size[p], 0, &output[p])) goto done;
        readback[p] = malloc(size[p]);
        if (!readback[p]) goto done;
    }

    owner = make_source_lease(api, Width, Height, FirstFrame, &lease);
    if (!owner) goto done;
    const int first_rc = api->lease_upload(queue, images, 2, lease);
    owner = NULL;  // ownership transfers on entry, including definite refusal
    if (first_rc != NVMTL_SURFACE_UPLOAD_QUEUED)
        goto done;
    consumer.flight = api->inflight_new();
    if (!consumer.flight || record_consumer(api, queue, images, outputs, 2,
                                             width, height, bpp, &consumer)) goto done;
    if (finish_consumers(api, &consumer, 1)) goto done;
    api->image_upload_barrier(&image[0]);
    api->image_upload_barrier(&image[1]);
    source_lease_owner *first_owner = lease.context;
    if (wait_for_source_release(first_owner)) {
        fprintf(stderr, "leased source release callback did not run exactly once after retirement\n");
        goto done;
    }
    for (uint32_t p = 0; p < 2; p++)
        if (read_and_check(api, &output[p], readback[p], size[p],
                           (size_t)width[p] * bpp[p], width[p], height[p],
                           bpp[p], FirstFrame, p ? 1 : 0)) goto done;
    free_source_owner(first_owner);
    lease.context = NULL;

    // Invalid source pitch must release synchronously and leave both images unchanged.
    owner = make_source_lease(api, Width, Height, FirstFrame + 1, &lease);
    if (!owner) goto done;
    lease.row_bytes[0] = (size_t)Width * 2 - 2;
    source_lease_owner *refused_owner = owner;
    const int refused = api->lease_upload(queue, images, 2, lease);
    owner = NULL;
    if (refused != NVMTL_SURFACE_UPLOAD_FALLBACK ||
        wait_for_source_release(refused_owner)) {
        fprintf(stderr, "invalid leased span did not take immediate one-time fallback\n");
        goto done;
    }
    free_source_owner(refused_owner);
    lease.context = NULL;
    for (uint32_t p = 0; p < 2; p++)
        if (verify_image(api, queue, &image[p], readback[p], width[p],
                         height[p], bpp[p], FirstFrame, p ? 1 : 0)) {
            fprintf(stderr, "fallback changed plane %u before a retry\n", p);
            goto done;
        }

    // A later valid lease must still queue and produce the new frame.
    lease = (nvmtl_p010_source_lease){0};
    owner = make_source_lease(api, Width, Height, RetryFrame, &lease);
    if (!owner) goto done;
    const int retry_rc = api->lease_upload(queue, images, 2, lease);
    owner = NULL;
    if (retry_rc != NVMTL_SURFACE_UPLOAD_QUEUED) goto done;
    consumer.flight = api->inflight_new();
    if (!consumer.flight || record_consumer(api, queue, images, outputs, 2,
                                             width, height, bpp, &consumer) ||
        finish_consumers(api, &consumer, 1)) goto done;
    api->image_upload_barrier(&image[0]);
    api->image_upload_barrier(&image[1]);
    source_lease_owner *retry_owner = lease.context;
    if (wait_for_source_release(retry_owner))
        goto done;
    for (uint32_t p = 0; p < 2; p++)
        if (read_and_check(api, &output[p], readback[p], size[p],
                           (size_t)width[p] * bpp[p], width[p], height[p],
                           bpp[p], RetryFrame, p ? 1 : 0)) goto done;
    free_source_owner(retry_owner);
    lease.context = NULL;
    puts("PASS: imported-buffer lease retained through GPU upload, one release after retirement, malformed-span fallback left pixels intact, later retry succeeded");
    result = 0;

done:
    if (consumer.flight) finish_consumers(api, &consumer, 1);
    if (owner) {
        if (owner->buffer.buf) api->buffer_destroy(&owner->buffer);
        free(owner->memory);
        free_source_owner(owner);
    }
    if (lease.context) {
        source_lease_owner *pending = lease.context;
        if (atomic_load_explicit(&pending->releases, memory_order_acquire) == 0) {
            api->image_upload_barrier(&image[0]);
            api->image_upload_barrier(&image[1]);
        }
        if (!wait_for_source_release(pending)) free_source_owner(pending);
    }
    for (uint32_t p = 0; p < 2; p++) {
        free(readback[p]);
        if (output[p].buf) api->buffer_destroy(&output[p]);
        if (image[p].img) api->image_destroy(&image[p]);
    }
    return result;
}

static int run_exact_frames(backend_api *api, nvk_queue *queue) {
    enum { Width = 257, Height = 73, Frames = 6 };
    const uint32_t width[2] = { Width, (Width + 1) / 2 };
    const uint32_t height[2] = { Height, (Height + 1) / 2 };
    const uint32_t bpp[2] = { 2, 4 };
    const size_t stride[2] = {
        align_up((size_t)Width * 2 + 2, 64),
        align_up((size_t)((Width + 1) / 2) * 4 + 4, 64)
    };
    nvk_image image[2] = {{0}};
    nvk_buffer output[Frames][2] = {{{0}}};
    pending_consumer consumers[Frames] = {0};
    uint8_t *source[2] = {0}, *readback[2] = {0};
    size_t size[2] = {0};
    int result = -1;

    for (uint32_t p = 0; p < 2; p++) {
        const uint32_t format = p ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R16_UNORM;
        if (api->image_create(width[p], height[p], format, bpp[p], 0, 1, 0,
                              2, 1, &image[p])) goto done;
        size[p] = (size_t)width[p] * height[p] * bpp[p];
        source[p] = malloc(stride[p] * height[p]);
        readback[p] = malloc(size[p]);
        if (!source[p] || !readback[p]) goto done;
    }

    for (uint32_t frame = 1; frame <= Frames; frame++) {
        const uint32_t count = frame == 3 ? 1 : 2;
        const void *bases[2] = { source[0], source[1] };
        const size_t strides[2] = { stride[0], stride[1] };
        const size_t available[2] = {
            stride[0] * height[0], stride[1] * height[1]
        };
        nvk_image *images[2] = { &image[0], &image[1] };
        nvk_buffer *outputs[2] = { &output[frame - 1][0], &output[frame - 1][1] };
        pending_consumer *consumer = &consumers[frame - 1];
        consumer->flight = api->inflight_new();
        if (!consumer->flight) goto done;
        for (uint32_t p = 0; p < count; p++) {
            fill_plane(source[p], stride[p], width[p], height[p], bpp[p],
                       frame, p ? 1 : 0);
            if (api->buffer_create(size[p], 0, &output[frame - 1][p])) goto done;
        }
        const int rc = api->async_upload(queue, images, bases, strides,
                                         available, count);
        if (rc != NVMTL_SURFACE_UPLOAD_QUEUED) {
            fprintf(stderr, "async upload frame %u returned %d\n", frame, rc);
            goto done;
        }
        for (uint32_t p = 0; p < count; p++)
            memset(source[p], 0x3c, available[p]);
        if (record_consumer(api, queue, images, outputs, count, width, height,
                            bpp, consumer)) goto done;
    }
    if (finish_consumers(api, consumers, Frames)) goto done;
    for (uint32_t frame = 1; frame <= Frames; frame++) {
        const uint32_t count = frame == 3 ? 1 : 2;
        for (uint32_t p = 0; p < count; p++)
            if (read_and_check(api, &output[frame - 1][p], readback[p], size[p],
                               (size_t)width[p] * bpp[p], width[p], height[p],
                               bpp[p], frame, p ? 1 : 0)) goto done;
    }
    puts("PASS: 6 queued consumers, paired Y+UV and one-plane submission, padded source rows, exact samples after immediate source reuse");
    result = 0;

done:
    finish_consumers(api, consumers, Frames);
    for (uint32_t f = 0; f < Frames; f++)
        for (uint32_t p = 0; p < 2; p++)
            if (output[f][p].buf) api->buffer_destroy(&output[f][p]);
    for (uint32_t p = 0; p < 2; p++) {
        free(readback[p]);
        free(source[p]);
        if (image[p].img) api->image_destroy(&image[p]);
    }
    return result;
}

static int compare_double(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void report(const char *name, double *samples, size_t count) {
    qsort(samples, count, sizeof *samples, compare_double);
    const size_t p50 = (count - 1) / 2;
    const size_t p95 = (count * 95 + 99) / 100 - 1;
    printf("%s CPU submission ms: n=%zu p50=%.3f p95=%.3f max=%.3f\n",
           name, count, samples[p50], samples[p95], samples[count - 1]);
    printf("%s sorted samples ms:", name);
    for (size_t i = 0; i < count; i++) printf(" %.3f", samples[i]);
    putchar('\n');
}

static int run_4k_queue_test(backend_api *api, nvk_queue *queue) {
    /* Five pairs fit below the backend's 128 MiB staging budget. */
    enum { Width = 3840, Height = 2160, Frames = 20, Batch = 5 };
    const uint32_t width[2] = { Width, Width / 2 };
    const uint32_t height[2] = { Height, Height / 2 };
    const uint32_t bpp[2] = { 2, 4 };
    const size_t stride[2] = { align_up((size_t)Width * 2, 4096),
                               align_up((size_t)(Width / 2) * 4, 4096) };
    nvk_image image[2] = {{0}};
    nvk_buffer output[Batch][2] = {{{0}}};
    pending_consumer consumers[Batch] = {0};
    uint8_t *source[2] = {0}, *readback[2] = {0};
    size_t size[2] = {0};
    double async_ms[Frames];
    int result = -1;

    for (uint32_t p = 0; p < 2; p++) {
        const uint32_t format = p ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R16_UNORM;
        if (api->image_create(width[p], height[p], format, bpp[p], 0, 1, 0,
                              2, 1, &image[p])) goto done;
        size[p] = (size_t)width[p] * height[p] * bpp[p];
        for (uint32_t slot = 0; slot < Batch; slot++)
            if (api->buffer_create(size[p], 0, &output[slot][p])) goto done;
        if (posix_memalign((void **)&source[p], 65536,
                           stride[p] * height[p])) goto done;
        readback[p] = malloc(size[p]);
        if (!readback[p]) goto done;
    }

    for (uint32_t frame = 0; frame < Frames; frame++) {
        const void *bases[2] = { source[0], source[1] };
        const size_t strides[2] = { stride[0], stride[1] };
        const size_t available[2] = {
            stride[0] * height[0], stride[1] * height[1]
        };
        nvk_image *images[2] = { &image[0], &image[1] };
        const uint32_t slot = frame % Batch;
        nvk_buffer *outputs[2] = { &output[slot][0], &output[slot][1] };
        pending_consumer *consumer = &consumers[slot];
        consumer->flight = api->inflight_new();
        if (!consumer->flight) goto done;
        for (uint32_t p = 0; p < 2; p++)
            fill_plane(source[p], stride[p], width[p], height[p], bpp[p],
                       frame + 20, p ? 1 : 0);

        const double begin = now_ms();
        const int rc = api->async_upload(queue, images, bases, strides,
                                         available, 2);
        async_ms[frame] = now_ms() - begin;
        if (rc != NVMTL_SURFACE_UPLOAD_QUEUED) {
            fprintf(stderr, "4K async pair %u returned %d\n", frame, rc);
            goto done;
        }
        for (uint32_t p = 0; p < 2; p++)
            memset(source[p], 0x3c, available[p]);
        if (record_consumer(api, queue, images, outputs, 2, width, height,
                            bpp, consumer)) goto done;
        if ((frame + 1) % Batch == 0) {
            if (finish_consumers(api, consumers, Batch)) goto done;
            api->image_upload_barrier(&image[0]);
            api->image_upload_barrier(&image[1]);
            const uint32_t first = frame + 1 - Batch;
            for (uint32_t i = 0; i < Batch; i++) {
                const uint32_t completed_frame = first + i + 20;
                if (read_and_check(api, &output[i][0], readback[0], size[0],
                                   (size_t)width[0] * bpp[0], width[0], height[0],
                                   bpp[0], completed_frame, 0) ||
                    read_and_check(api, &output[i][1], readback[1], size[1],
                                   (size_t)width[1] * bpp[1], width[1], height[1],
                                   bpp[1], completed_frame, 1)) goto done;
            }
        }
    }

    report("4K paired async", async_ms, Frames);
    puts("PASS: all 20 4K P010 pairs matched byte-exact through queued consumers in four bounded batches; async timings exclude downstream fence waits");

    result = 0;

done:
    finish_consumers(api, consumers, Batch);
    for (uint32_t slot = 0; slot < Batch; slot++)
        for (uint32_t p = 0; p < 2; p++)
            if (output[slot][p].buf) api->buffer_destroy(&output[slot][p]);
    for (uint32_t p = 0; p < 2; p++) {
        free(readback[p]);
        free(source[p]);
        if (image[p].img) api->image_destroy(&image[p]);
    }
    return result;
}

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: %s /absolute/path/to/candidate/NVMTLDriver\n", argv[0]);
        return 2;
    }
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "candidate plugin load failed: %s\n", dlerror());
        return 2;
    }
    backend_api api = {0};
    LOAD(api, init, "nvmtl_vk_init");
    LOAD(api, vendor, "nvmtl_vk_vendor");
    LOAD(api, device_name, "nvmtl_vk_device_name");
    LOAD(api, queue_create, "nvmtl_vk_queue_create");
    LOAD(api, queue_destroy, "nvmtl_vk_queue_destroy");
    LOAD(api, image_create, "nvmtl_vk_image_create_typed");
    LOAD(api, image_destroy, "nvmtl_vk_image_destroy");
    LOAD(api, buffer_create, "nvmtl_vk_buffer_create");
    LOAD(api, buffer_import_host, "nvmtl_vk_buffer_import_host");
    LOAD(api, buffer_destroy, "nvmtl_vk_buffer_destroy");
    LOAD(api, buffer_readback, "nvmtl_vk_buffer_readback");
    LOAD(api, image_read, "nvmtl_vk_image_read");
    LOAD(api, cmd_begin, "nvmtl_vk_cmd_begin");
    LOAD(api, cmd_abandon, "nvmtl_vk_cmd_abandon");
    LOAD(api, copy_image_to_buffer, "nvmtl_vk_cmd_copy_image_to_buffer_layer");
    LOAD(api, submit_begin, "nvmtl_vk_submit_begin_at");
    LOAD(api, submit_finish, "nvmtl_vk_submit_finish");
    LOAD(api, inflight_new, "nvmtl_vk_inflight_new");
    LOAD(api, inflight_free, "nvmtl_vk_inflight_free");
    LOAD(api, image_upload_barrier, "nvmtl_vk_image_upload_barrier");
    LOAD(api, host_import_align, "nvmtl_vk_host_import_align");
    LOAD(api, async_upload, "nvmtl_vk_image_write_host_planes_async");
    LOAD(api, lease_upload, "nvmtl_vk_image_copy_p010_source_planes_async");
    destroy_lease_buffer = api.buffer_destroy;
    if (api.init()) return 77;
    printf("candidate GPU: %s, vendor 0x%04x\n", api.device_name(), api.vendor());
    if (api.vendor() != 0x10de) return 77;
    nvk_queue queue = {0};
    if (api.queue_create(&queue)) return 2;
    int result = run_exact_frames(&api, &queue);
    if (!result) result = run_leased_source_case(&api, &queue);
    if (!result) result = run_4k_queue_test(&api, &queue);
    api.queue_destroy(&queue);
    return result;
}
