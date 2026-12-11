#!/usr/bin/env python3
"""Compile the production P010 observer with controllable log-category gates."""
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = (ROOT / "plugin/NVMTLObjects.m").read_text()


def extract_function(source: str, signature: str) -> str:
    search_from = 0
    while True:
        start = source.find(signature, search_from)
        if start < 0:
            raise AssertionError(f"missing function: {signature}")
        brace = source.find("{", start)
        semicolon = source.find(";", start)
        if brace < 0 or (semicolon >= 0 and semicolon < brace):
            search_from = semicolon + 1
            continue
        depth = 0
        for end in range(brace, len(source)):
            if source[end] == "{":
                depth += 1
            elif source[end] == "}":
                depth -= 1
                if depth == 0:
                    return source[start : end + 1]
        raise AssertionError(f"unterminated function: {signature}")


logger = extract_function(SOURCE, "static os_log_t nvmtl_p010_upload_log(")
cache = extract_function(SOURCE, "static void nvmtl_frame_p010_cache_use(")
observer = extract_function(SOURCE, "static void nvmtl_frame_p010_upload(")
queued = extract_function(SOURCE, "static void nvmtl_p010_note_queued(")
legacy_pair = extract_function(SOURCE, "static BOOL nvmtl_upload_biplanar_pair(")
preflight = extract_function(SOURCE, "static void nvmtl_surface_in_for_cb(")
assert "nvmtl_vram_gen" not in queued, "queued observer must not add generation lookups"
assert '"snapshot",\n                            NULL, "queued"' in queued or 'NULL, "queued"' in queued
assert '"surface_in_cache", NULL, "reused"' in preflight, (
    "the shared-VRAM _surfSynced fast path must emit cache-reuse evidence"
)
assert '"legacy_pair", generations, "uploaded"' in legacy_pair, (
    "legacy pair logging must reuse its already-computed Y/UV generations"
)
fixture = r'''
#import <Foundation/Foundation.h>
#include <assert.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

typedef void *os_log_t;
typedef enum { OS_LOG_TYPE_DEFAULT=0, OS_LOG_TYPE_DEBUG=1 } os_log_type_t;
#define OS_LOG_DEFAULT ((os_log_t)1)
typedef enum { NVMTL_SURFACE_UPLOAD_Y=1, NVMTL_SURFACE_UPLOAD_UV=2, NVMTL_SURFACE_UPLOAD_PAIR=3 } nvmtl_surface_upload_plane;
typedef struct __IOSurface Surface;
struct __IOSurface { uint32_t id, format, planes; };
typedef struct { Surface *_surf; uint32_t _plane; } NVMTLTexture;

static const char *process_name="WindowServer";
static int frame_trace_enabled, debug_category_enabled;
static unsigned format_checks, generation_queries, debug_events, frame_events;
static const char *last_format;
static unsigned last_sid, last_seed, last_y_generation, last_uv_generation;
static const char *last_plane, *last_route, *last_stage;
static const char *test_getprogname(void) { return process_name; }
#define getprogname test_getprogname
static int nvmtl_frame_trace_on(void) { return frame_trace_enabled; }
static os_log_t os_log_create(const char *subsystem, const char *category) {
    assert(!strcmp(subsystem,"org.nullmoth.nvmtl") && !strcmp(category,"p010-upload"));
    return (os_log_t)2;
}
static int os_log_type_enabled(os_log_t log, os_log_type_t type) {
    return log==(os_log_t)2 && type==OS_LOG_TYPE_DEBUG && debug_category_enabled;
}
static void os_log_with_type(os_log_t log, os_log_type_t type, const char *format, ...) {
    last_format=format;
    if ((log==(os_log_t)2 && type==OS_LOG_TYPE_DEBUG) || (log==OS_LOG_DEFAULT && type==OS_LOG_TYPE_DEFAULT)) {
        va_list args; va_start(args,format);
        (void)va_arg(args,unsigned long long); (void)va_arg(args,int); (void)va_arg(args,const char *);
        (void)va_arg(args,unsigned long long); last_sid=va_arg(args,unsigned); last_seed=va_arg(args,unsigned);
        last_plane=va_arg(args,const char *); last_route=va_arg(args,const char *);
        if (strstr(format,"ygen=")) {
            last_y_generation=va_arg(args,unsigned); last_uv_generation=va_arg(args,unsigned);
        }
        if (log==(os_log_t)2 && type==OS_LOG_TYPE_DEBUG) last_stage=va_arg(args,const char *);
        va_end(args);
    }
    if (log==(os_log_t)2 && type==OS_LOG_TYPE_DEBUG) debug_events++;
    if (log==OS_LOG_DEFAULT && type==OS_LOG_TYPE_DEFAULT) frame_events++;
}
static BOOL nvmtl_p010_windowserver_texture(NVMTLTexture *t) {
    format_checks++;
    return t && t->_surf && t->_plane<2 && t->_surf->planes==2 &&
        (t->_surf->format==0x78343230u || t->_surf->format==0x78663230u);
}
static uint32_t nvmtl_vram_gen(IOSurfaceRef s, uint32_t plane) {
    (void)s; generation_queries++; return 100u+plane;
}
static uint32_t IOSurfaceGetID(IOSurfaceRef s) { return s->id; }
static const char *nvmtl_frame_process(void) { return "WindowServer"; }
static uint64_t nvmtl_frame_session(void) { return 1234; }
static const char *nvmtl_surface_upload_plane_name(nvmtl_surface_upload_plane p) {
    return p==NVMTL_SURFACE_UPLOAD_Y ? "y" : p==NVMTL_SURFACE_UPLOAD_UV ? "uv" : "pair";
}
'''

harness = r'''
int main(void) {
    Surface surface={.id=73,.format=0x78343230u,.planes=2};
    NVMTLTexture texture={._surf=&surface,._plane=0};

    // Both log gates off must return before P010 format/plane or generation queries.
    nvmtl_frame_p010_upload(&texture, 9001, NVMTL_SURFACE_UPLOAD_Y, "pool_warm", NULL, "queued");
    assert(format_checks==0 && generation_queries==0 && debug_events==0 && frame_events==0);

    // Enabling only the dedicated DEBUG category observes the real helper path.
    debug_category_enabled=1;
    nvmtl_frame_p010_upload(&texture, 9002, NVMTL_SURFACE_UPLOAD_UV, "pool_warm", NULL, "queued");
    assert(format_checks==1 && generation_queries==2 && debug_events==1 && frame_events==0);
    assert(last_sid==surface.id && last_seed==9002 && !strcmp(last_plane,"uv") &&
           !strcmp(last_route,"pool_warm") && !strcmp(last_stage,"queued") &&
           last_y_generation==100 && last_uv_generation==101);
    assert(strstr(last_format,"event=p010_upload") && strstr(last_format,"sid=") &&
           strstr(last_format,"seed=") && strstr(last_format,"plane=") &&
           strstr(last_format,"route=") && strstr(last_format,"stage="));

    // Dynamic disable takes effect on the next event without changing the frame gate.
    debug_category_enabled=0;
    const unsigned oldChecks=format_checks, oldQueries=generation_queries, oldEvents=debug_events;
    nvmtl_frame_p010_upload(&texture, 9003, NVMTL_SURFACE_UPLOAD_Y, "legacy_host", NULL, "uploaded");
    assert(format_checks==oldChecks && generation_queries==oldQueries && debug_events==oldEvents);

    // The existing NMFRAME opt-in remains independent and can reuse generations
    // already computed by its upload caller without another metadata lookup.
    frame_trace_enabled=1;
    const uint32_t generations[2]={77,88};
    nvmtl_frame_p010_upload(&texture, 9004, NVMTL_SURFACE_UPLOAD_PAIR, "legacy_pair", generations, "uploaded");
    assert(frame_events==1 && debug_events==oldEvents && generation_queries==oldQueries);
    assert(last_sid==surface.id && last_seed==9004 && !strcmp(last_plane,"pair") &&
           !strcmp(last_route,"legacy_pair") && last_y_generation==77 && last_uv_generation==88);
    nvmtl_frame_p010_cache_use(&texture, 9004, YES, "binding_cache", "reused");
    assert(frame_events==1 && debug_events==oldEvents && generation_queries==oldQueries);
    debug_category_enabled=1;
    nvmtl_frame_p010_cache_use(&texture, 9004, YES, "binding_cache", "reused");
    assert(frame_events==1 && debug_events==oldEvents+1 && generation_queries==oldQueries);
    assert(!strcmp(last_plane,"pair") && !strcmp(last_stage,"reused") && last_seed==9004);
    texture._plane=1;
    nvmtl_frame_p010_cache_use(&texture, 9004, NO, "binding_partial_cache", "reused");
    assert(debug_events==oldEvents+2 && !strcmp(last_plane,"uv") && generation_queries==oldQueries);
    puts("PASS: gated upload and cache logging preserve the legacy events");
}
'''

with tempfile.TemporaryDirectory() as temporary:
    test_source = Path(temporary) / "test.m"
    executable = Path(temporary) / "test"
    test_source.write_text("\n".join((fixture, logger, observer, cache, harness)))
    subprocess.run(
        ["clang", "-fobjc-arc", "-framework", "Foundation", str(test_source), "-o", str(executable)],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
