#define _DARWIN_C_SOURCE 1

#include <CoreGraphics/CoreGraphics.h>
#include <CoreVideo/CVDisplayLink.h>
#include <errno.h>
#include <math.h>
#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_DISPLAYS 16
#define RING_CAPACITY 8192
#define RING_MASK (RING_CAPACITY - 1)

typedef struct {
    uint64_t sequence;
    uint64_t callback_entry_ticks;
    uint64_t input_flags;
    uint64_t input_host_time;
    int64_t input_video_time;
    int32_t input_video_scale;
    double input_rate_scalar;
    int64_t input_refresh_period;
    uint64_t output_flags;
    uint64_t output_host_time;
    int64_t output_video_time;
    int32_t output_video_scale;
    double output_rate_scalar;
    int64_t output_refresh_period;
    uint64_t callback_flags_in;
    uint64_t callback_flags_out;
} FrameSample;

typedef struct {
    CGDirectDisplayID display_id;
    CVDisplayLinkRef link;
    FrameSample *samples;
    atomic_uint_fast64_t published;
    atomic_uint_fast64_t consumed;
    atomic_uint_fast64_t callback_count;
    atomic_uint_fast64_t ring_overflow_count;
    atomic_uint_fast64_t callback_overlap_count;
    atomic_flag callback_active;
    double mode_refresh_hz;
} DisplayCapture;

typedef struct {
    uint64_t mach_before;
    uint64_t mach_after;
    int64_t wall_utc_ns;
} ClockAnchor;

static DisplayCapture captures[MAX_DISPLAYS];
static size_t capture_count;

static int64_t realtime_nanoseconds(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
}

static ClockAnchor capture_clock_anchor(void)
{
    ClockAnchor anchor;
    anchor.mach_before = mach_absolute_time();
    anchor.wall_utc_ns = realtime_nanoseconds();
    anchor.mach_after = mach_absolute_time();
    return anchor;
}

static void write_anchor(FILE *output, const char *event, CGDirectDisplayID display_id)
{
    const ClockAnchor anchor = capture_clock_anchor();
    mach_timebase_info_data_t timebase = {0, 0};
    (void)mach_timebase_info(&timebase);
    fprintf(output,
            "{\"event\":\"%s\",\"display_id\":%u,"
            "\"mach_before\":%llu,\"mach_after\":%llu,"
            "\"wall_utc_ns\":%lld,\"mach_timebase_numer\":%u,"
            "\"mach_timebase_denom\":%u}\n",
            event, display_id,
            (unsigned long long)anchor.mach_before,
            (unsigned long long)anchor.mach_after,
            (long long)anchor.wall_utc_ns,
            timebase.numer, timebase.denom);
}

static CVReturn display_link_callback(CVDisplayLinkRef link,
                                      const CVTimeStamp *input,
                                      const CVTimeStamp *output,
                                      CVOptionFlags flags_in,
                                      CVOptionFlags *flags_out,
                                      void *context)
{
    (void)link;
    DisplayCapture *capture = context;
    if (flags_out) *flags_out = 0;

    atomic_fetch_add_explicit(&capture->callback_count, 1, memory_order_relaxed);
    if (atomic_flag_test_and_set_explicit(&capture->callback_active, memory_order_acquire)) {
        atomic_fetch_add_explicit(&capture->callback_overlap_count, 1, memory_order_relaxed);
        return kCVReturnSuccess;
    }

    const uint64_t published = atomic_load_explicit(&capture->published, memory_order_relaxed);
    const uint64_t consumed = atomic_load_explicit(&capture->consumed, memory_order_acquire);
    if (published - consumed >= RING_CAPACITY) {
        atomic_fetch_add_explicit(&capture->ring_overflow_count, 1, memory_order_relaxed);
        atomic_flag_clear_explicit(&capture->callback_active, memory_order_release);
        return kCVReturnSuccess;
    }

    FrameSample *sample = &capture->samples[published & RING_MASK];
    sample->sequence = published;
    sample->callback_entry_ticks = mach_absolute_time();
    sample->input_flags = input ? input->flags : 0;
    sample->input_host_time = input ? input->hostTime : 0;
    sample->input_video_time = input ? input->videoTime : 0;
    sample->input_video_scale = input ? input->videoTimeScale : 0;
    sample->input_rate_scalar = input ? input->rateScalar : 0.0;
    sample->input_refresh_period = input ? input->videoRefreshPeriod : 0;
    sample->output_flags = output ? output->flags : 0;
    sample->output_host_time = output ? output->hostTime : 0;
    sample->output_video_time = output ? output->videoTime : 0;
    sample->output_video_scale = output ? output->videoTimeScale : 0;
    sample->output_rate_scalar = output ? output->rateScalar : 0.0;
    sample->output_refresh_period = output ? output->videoRefreshPeriod : 0;
    sample->callback_flags_in = flags_in;
    sample->callback_flags_out = 0;
    atomic_store_explicit(&capture->published, published + 1, memory_order_release);
    atomic_flag_clear_explicit(&capture->callback_active, memory_order_release);
    return kCVReturnSuccess;
}

static void write_sample(FILE *output, const DisplayCapture *capture, const FrameSample *sample)
{
    fprintf(output,
            "{\"event\":\"display_callback\",\"display_id\":%u,\"sequence\":%llu,"
            "\"callback_entry_ticks\":%llu,"
            "\"input_flags\":%llu,\"input_host_time\":%llu,"
            "\"input_video_time\":%lld,\"input_video_scale\":%d,"
            "\"input_rate_scalar\":%.9g,\"input_refresh_period\":%lld,"
            "\"output_flags\":%llu,\"output_host_time\":%llu,"
            "\"output_video_time\":%lld,\"output_video_scale\":%d,"
            "\"output_rate_scalar\":%.9g,\"output_refresh_period\":%lld,"
            "\"callback_flags_in\":%llu,\"callback_flags_out\":%llu}\n",
            capture->display_id,
            (unsigned long long)sample->sequence,
            (unsigned long long)sample->callback_entry_ticks,
            (unsigned long long)sample->input_flags,
            (unsigned long long)sample->input_host_time,
            (long long)sample->input_video_time,
            sample->input_video_scale,
            sample->input_rate_scalar,
            (long long)sample->input_refresh_period,
            (unsigned long long)sample->output_flags,
            (unsigned long long)sample->output_host_time,
            (long long)sample->output_video_time,
            sample->output_video_scale,
            sample->output_rate_scalar,
            (long long)sample->output_refresh_period,
            (unsigned long long)sample->callback_flags_in,
            (unsigned long long)sample->callback_flags_out);
}

static bool display_is_active(CGDirectDisplayID target)
{
    uint32_t count = 0;
    if (CGGetActiveDisplayList(0, NULL, &count) != kCGErrorSuccess || count == 0) return false;
    CGDirectDisplayID *ids = calloc(count, sizeof(*ids));
    if (!ids) return false;
    const CGError result = CGGetActiveDisplayList(count, ids, &count);
    bool found = false;
    if (result == kCGErrorSuccess) {
        for (uint32_t index = 0; index < count; ++index) {
            if (ids[index] == target) {
                found = true;
                break;
            }
        }
    }
    free(ids);
    return found;
}

static int append_display(CGDirectDisplayID display_id)
{
    if (capture_count >= MAX_DISPLAYS || !display_is_active(display_id)) return -1;
    for (size_t index = 0; index < capture_count; ++index) {
        if (captures[index].display_id == display_id) return -1;
    }

    DisplayCapture *capture = &captures[capture_count];
    memset(capture, 0, sizeof(*capture));
    capture->display_id = display_id;
    atomic_init(&capture->published, 0);
    atomic_init(&capture->consumed, 0);
    atomic_init(&capture->callback_count, 0);
    atomic_init(&capture->ring_overflow_count, 0);
    atomic_init(&capture->callback_overlap_count, 0);
    atomic_flag_clear(&capture->callback_active);
    capture->samples = calloc(RING_CAPACITY, sizeof(*capture->samples));
    if (!capture->samples) return -1;

    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display_id);
    if (mode) {
        capture->mode_refresh_hz = CGDisplayModeGetRefreshRate(mode);
        CFRelease(mode);
    }

    const CVReturn created = CVDisplayLinkCreateWithCGDisplay(display_id, &capture->link);
    if (created != kCVReturnSuccess || !capture->link) {
        free(capture->samples);
        capture->samples = NULL;
        return -1;
    }
    const CVReturn callback_set = CVDisplayLinkSetOutputCallback(
        capture->link, display_link_callback, capture);
    if (callback_set != kCVReturnSuccess) {
        CVDisplayLinkRelease(capture->link);
        capture->link = NULL;
        free(capture->samples);
        capture->samples = NULL;
        return -1;
    }
    ++capture_count;
    return 0;
}

static void print_usage(const char *name)
{
    fprintf(stderr,
            "Usage: %s --duration SECONDS --output PATH [--display-id CG_ID ...]\n"
            "If no display IDs are specified, sample all active displays.\n"
            "Display callback timestamps are scheduling observations, not proof of panel scanout.\n",
            name);
}

int main(int argc, char **argv)
{
    double duration_seconds = 2.0;
    const char *output_path = NULL;
    CGDirectDisplayID selected[MAX_DISPLAYS];
    size_t selected_count = 0;

    for (int index = 1; index < argc; ++index) {
        if (strcmp(argv[index], "--duration") == 0 && index + 1 < argc) {
            char *end = NULL;
            duration_seconds = strtod(argv[++index], &end);
            if (!end || *end != '\0' || !isfinite(duration_seconds) ||
                duration_seconds <= 0.0 || duration_seconds > 1800.0) {
                fprintf(stderr, "Invalid duration. Use a value greater than 0 and at most 1800 seconds.\n");
                return 2;
            }
        } else if (strcmp(argv[index], "--output") == 0 && index + 1 < argc) {
            output_path = argv[++index];
        } else if (strcmp(argv[index], "--display-id") == 0 && index + 1 < argc) {
            if (selected_count == MAX_DISPLAYS) {
                fprintf(stderr, "Too many display IDs.\n");
                return 2;
            }
            const char *identifier = argv[++index];
            char *end = NULL;
            errno = 0;
            const unsigned long long value = strtoull(identifier, &end, 0);
            if (identifier[0] == '-' || errno == ERANGE || !end || end == identifier ||
                *end != '\0' || value > UINT32_MAX) {
                fprintf(stderr, "Invalid CG display ID.\n");
                return 2;
            }
            selected[selected_count++] = (CGDirectDisplayID)value;
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }
    if (!output_path) {
        print_usage(argv[0]);
        return 2;
    }

    if (selected_count == 0) {
        uint32_t active_count = 0;
        if (CGGetActiveDisplayList(0, NULL, &active_count) != kCGErrorSuccess ||
            active_count == 0 || active_count > MAX_DISPLAYS) {
            fprintf(stderr, "Could not enumerate active displays.\n");
            return 1;
        }
        if (CGGetActiveDisplayList(active_count, selected, &active_count) != kCGErrorSuccess) {
            fprintf(stderr, "Could not read active display IDs.\n");
            return 1;
        }
        selected_count = active_count;
    }
    if (selected_count == 0) {
        fprintf(stderr, "No display IDs selected.\n");
        return 1;
    }
    for (size_t index = 0; index < selected_count; ++index) {
        if (append_display(selected[index]) != 0) {
            fprintf(stderr, "Could not create a display link for CG display ID %u.\n", selected[index]);
            for (size_t cleanup = 0; cleanup < capture_count; ++cleanup) {
                CVDisplayLinkRelease(captures[cleanup].link);
                free(captures[cleanup].samples);
            }
            return 1;
        }
    }

    FILE *output = fopen(output_path, "w");
    if (!output) {
        perror("Could not open output path");
        for (size_t index = 0; index < capture_count; ++index) {
            CVDisplayLinkRelease(captures[index].link);
            free(captures[index].samples);
        }
        return 1;
    }

    mach_timebase_info_data_t timebase = {0, 0};
    (void)mach_timebase_info(&timebase);
    fprintf(output,
            "{\"event\":\"capture_start\",\"duration_seconds\":%.3f,"
            "\"display_count\":%zu,\"mach_timebase_numer\":%u,"
            "\"mach_timebase_denom\":%u,\"callback_semantics\":"
            "\"CVDisplayLink output callback scheduling target\"}\n",
            duration_seconds, capture_count, timebase.numer, timebase.denom);

    for (size_t index = 0; index < capture_count; ++index) {
        DisplayCapture *capture = &captures[index];
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(capture->display_id);
        const size_t mode_width_points = mode ? CGDisplayModeGetWidth(mode) : 0;
        const size_t mode_height_points = mode ? CGDisplayModeGetHeight(mode) : 0;
        const size_t mode_width_pixels = mode ? CGDisplayModeGetPixelWidth(mode) : 0;
        const size_t mode_height_pixels = mode ? CGDisplayModeGetPixelHeight(mode) : 0;
        fprintf(output,
                "{\"event\":\"display_metadata\",\"display_id\":%u,"
                "\"is_main\":%s,\"width_pixels\":%zu,\"height_pixels\":%zu,"
                "\"width_points\":%zu,\"height_points\":%zu,"
                "\"mode_refresh_hz\":%.9g}\n",
                capture->display_id,
                CGDisplayIsMain(capture->display_id) ? "true" : "false",
                mode_width_pixels, mode_height_pixels,
                mode_width_points, mode_height_points,
                capture->mode_refresh_hz);
        if (mode) CFRelease(mode);
        write_anchor(output, "clock_anchor_start", capture->display_id);
    }
    if (fflush(output) != 0) {
        perror("Could not flush output header");
        fclose(output);
        for (size_t index = 0; index < capture_count; ++index) {
            CVDisplayLinkRelease(captures[index].link);
            free(captures[index].samples);
        }
        return 1;
    }

    size_t started = 0;
    for (; started < capture_count; ++started) {
        const CVReturn result = CVDisplayLinkStart(captures[started].link);
        if (result != kCVReturnSuccess) {
            fprintf(stderr, "CVDisplayLinkStart failed for display ID %u: %d\n",
                    captures[started].display_id, result);
            break;
        }
    }
    if (started != capture_count) {
        for (size_t index = 0; index < started; ++index) (void)CVDisplayLinkStop(captures[index].link);
        fclose(output);
        for (size_t index = 0; index < capture_count; ++index) {
            CVDisplayLinkRelease(captures[index].link);
            free(captures[index].samples);
        }
        return 1;
    }

    const uint64_t start_ticks = mach_absolute_time();
    const double ticks_per_second = (double)timebase.denom / (double)timebase.numer * 1.0e9;
    const uint64_t duration_ticks = (uint64_t)(duration_seconds * ticks_per_second);
    const uint64_t end_ticks = start_ticks + duration_ticks;
    uint64_t last_flush_ticks = start_ticks;
    const uint64_t flush_interval_ticks = (uint64_t)(0.100 * ticks_per_second);
    while (mach_absolute_time() < end_ticks) {
        for (size_t index = 0; index < capture_count; ++index) {
            DisplayCapture *capture = &captures[index];
            uint64_t consumed = atomic_load_explicit(&capture->consumed, memory_order_relaxed);
            const uint64_t published = atomic_load_explicit(&capture->published, memory_order_acquire);
            while (consumed < published) {
                write_sample(output, capture, &capture->samples[consumed & RING_MASK]);
                ++consumed;
            }
            atomic_store_explicit(&capture->consumed, consumed, memory_order_release);
        }
        const uint64_t flush_now = mach_absolute_time();
        if (flush_now - last_flush_ticks >= flush_interval_ticks) {
            (void)fflush(output);
            last_flush_ticks = flush_now;
        }
        struct timespec pause = {.tv_sec = 0, .tv_nsec = 5000000};
        (void)nanosleep(&pause, NULL);
    }

    for (size_t index = 0; index < capture_count; ++index) {
        (void)CVDisplayLinkStop(captures[index].link);
    }
    for (size_t index = 0; index < capture_count; ++index) {
        DisplayCapture *capture = &captures[index];
        uint64_t consumed = atomic_load_explicit(&capture->consumed, memory_order_relaxed);
        const uint64_t published = atomic_load_explicit(&capture->published, memory_order_acquire);
        while (consumed < published) {
            write_sample(output, capture, &capture->samples[consumed & RING_MASK]);
            ++consumed;
        }
        atomic_store_explicit(&capture->consumed, consumed, memory_order_release);
        fprintf(output,
                "{\"event\":\"display_summary\",\"display_id\":%u,"
                "\"callbacks\":%llu,\"recorded\":%llu,\"ring_overflow\":%llu,"
                "\"callback_overlap\":%llu}\n",
                capture->display_id,
                (unsigned long long)atomic_load_explicit(&capture->callback_count, memory_order_relaxed),
                (unsigned long long)published,
                (unsigned long long)atomic_load_explicit(&capture->ring_overflow_count, memory_order_relaxed),
                (unsigned long long)atomic_load_explicit(&capture->callback_overlap_count, memory_order_relaxed));
        write_anchor(output, "clock_anchor_end", capture->display_id);
    }
    const uint64_t finish_ticks = mach_absolute_time();
    fprintf(output,
            "{\"event\":\"capture_end\",\"start_ticks\":%llu,"
            "\"end_ticks\":%llu,\"elapsed_seconds\":%.9g}\n",
            (unsigned long long)start_ticks,
            (unsigned long long)finish_ticks,
            (double)(finish_ticks - start_ticks) / ticks_per_second);

    const int flush_result = fflush(output);
    const int close_result = fclose(output);
    for (size_t index = 0; index < capture_count; ++index) {
        CVDisplayLinkRelease(captures[index].link);
        free(captures[index].samples);
    }
    if (flush_result != 0 || close_result != 0) {
        perror("Could not finish output file");
        return 1;
    }
    return 0;
}
