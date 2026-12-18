#!/usr/bin/env python3
"""A barrier on a pass's own render targets must end and resume the pass, with every attachment loaded.

macOS 26's icon renderer (RenderBox) draws into a target, calls memoryBarrierWithScope: for render targets, then samples
that target in the same pass. A pipeline barrier recorded inside the Vulkan render pass did not order that read: it
returned what the pooled target held before the pass, so one app's icon showed inside the next one's.
This runs the plugin's own barrier methods and its pass restart with the Vulkan calls stubbed. An optional path checks
another revision of plugin/NVMTLObjects.m; the control is the same methods with the barrier left inside the pass."""
import pathlib, subprocess, sys, tempfile

R = pathlib.Path(__file__).resolve().parents[1]
source = (pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else R / "plugin/NVMTLObjects.m").read_text()
STAGES = "afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {"
METHODS = ["- (void)nvmtlHzRestart:(BOOL)forceFull {", "- (void)nvmtlBarrierOnTargets:(BOOL)targets {", "- (void)textureBarrier {",
           "- (void)memoryBarrierWithScope:(MTLBarrierScope)scope " + STAGES,
           "- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])r count:(NSUInteger)n " + STAGES]
RESTART = "if (targets && _begun) {"


def block(signature):
    start = source.find(signature)
    if start < 0:
        return ""
    at = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[at] == "{") - (source[at] == "}")
        at += 1
    return source[start:at] + "\n"


FIXTURE = r'''
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
enum { NVMTL_NCOL = 8, NVMTL_LOAD_DEPTH = 2, NVMTL_LOAD_STENCIL = 4, NVMTL_BARS_FENCE_API = 0, NVMTL_BARS_HAZARD_RESTART = 1 };
#define NVMTL_LOAD_COLOUR(i) ((i) ? 4u << (i) : 1u)
typedef struct { int unused; } nvk_image;
typedef struct { int in_rp; } nvk_cmdbuf;
typedef struct { uint32_t load; nvk_image *col[NVMTL_NCOL], *ds; } nvk_pass;
typedef struct { uint32_t ncol, cfmts[NVMTL_NCOL], has_depth; } nvk_rtsig;
typedef struct { int has_stencil; } nvk_pipeline;
static char events[64];   // E end, B barrier outside a pass, b barrier inside one, P begin
static void event(char c) { const size_t n = strlen(events); if (n + 1 < sizeof events) events[n] = c; }
static void nvmtl_vk_barrier_site(int s) {}
static void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c) { event(c->in_rp ? 'b' : 'B'); }
static void nvmtl_vk_cmd_end_render(nvk_cmdbuf *c) { event('E'); c->in_rp = 0; }
@interface NVMTLTexture : NSObject { @public nvk_image _i; } @end
@implementation NVMTLTexture
- (nvk_image *)nvi { return &_i; }
@end
@interface NVMTLRenderPipelineState : NSObject { @public nvk_pipeline _p; } @end
@implementation NVMTLRenderPipelineState @end
@interface NVMTLCommandBuffer : NSObject { @public nvk_cmdbuf _c; } @end
@implementation NVMTLCommandBuffer @end
@interface Encoder : NSObject { @public NVMTLCommandBuffer *_cb; NVMTLRenderPipelineState *_ps; nvk_pass _pass; nvk_rtsig _passSig;
    uint32_t _load; BOOL _begun, _hzFull, _visActive, _visPending; } @end
@implementation Encoder
- (void)nvmtlCloseVisibility { _visActive = NO; }
- (void)setRenderPipelineState:(id)p { if (!_begun) { event('P'); _cb->_c.in_rp = 1; _begun = YES; } }
METHOD_SOURCE
@end
static NVMTLTexture *colour0, *colour1, *stencil, *other;
static Encoder *pass(void) {
    Encoder *e = [Encoder new]; e->_cb = [NVMTLCommandBuffer new]; e->_ps = [NVMTLRenderPipelineState new]; e->_ps->_p.has_stencil = 1;
    e->_pass.col[0] = [colour0 nvi]; e->_pass.col[1] = [colour1 nvi]; e->_pass.ds = [stencil nvi];
    e->_passSig = (nvk_rtsig){ 2, { 97, 83 }, 1 };
    [e setRenderPipelineState:e->_ps]; memset(events, 0, sizeof events); return e;
}
static int bad;
static void arm(const char *name, BOOL ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", name); bad += !ok; }
#define SCOPE(e, s) [e memoryBarrierWithScope:(s) afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]
static void on(Encoder *e, id t) { id<MTLResource> __unsafe_unretained r[1] = { t };
    [e memoryBarrierWithResources:r count:1 afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]; }
int main(void) { @autoreleasepool {
    colour0 = [NVMTLTexture new]; colour1 = [NVMTLTexture new]; stencil = [NVMTLTexture new]; other = [NVMTLTexture new];
    const uint32_t all = NVMTL_LOAD_COLOUR(0) | NVMTL_LOAD_COLOUR(1) | NVMTL_LOAD_DEPTH | NVMTL_LOAD_STENCIL;
    Encoder *e = pass(); SCOPE(e, MTLBarrierScopeRenderTargets);
    arm("a render-target barrier ends the pass, barriers and resumes it", !strcmp(events, "EBP"));
    arm("the resumed pass loads every attachment instead of clearing it again", e->_begun && (e->_pass.load & all) == all);
    e = pass(); e->_visActive = YES; SCOPE(e, MTLBarrierScopeRenderTargets);
    arm("an open occlusion query is closed and opens again with the pass", !strcmp(events, "EBP") && !e->_visActive && e->_visPending);
    e = pass(); [e textureBarrier];
    arm("textureBarrier does the same", !strcmp(events, "EBP"));
    e = pass(); on(e, colour1);
    arm("a barrier that names a colour target does the same", !strcmp(events, "EBP"));
    e = pass(); on(e, stencil);
    arm("a barrier that names the depth/stencil target does the same", !strcmp(events, "EBP"));
    e = pass(); on(e, other);
    arm("a barrier on another texture keeps the pass", !strcmp(events, "b"));
    e = pass(); SCOPE(e, MTLBarrierScopeBuffers | MTLBarrierScopeTextures);
    arm("a buffer and texture barrier keeps the pass", !strcmp(events, "b"));
    e = pass(); e->_begun = NO; e->_cb->_c.in_rp = 0; SCOPE(e, MTLBarrierScopeRenderTargets);
    arm("before the pass has begun it is a plain barrier", !strcmp(events, "B") && !e->_pass.load);
} return bad != 0; }
'''


def run(methods):
    with tempfile.TemporaryDirectory() as tmp:
        src, exe = pathlib.Path(tmp, "t.m"), pathlib.Path(tmp, "t")
        src.write_text(FIXTURE.replace("METHOD_SOURCE", methods))
        built = subprocess.run(["xcrun", "clang", "-fobjc-arc", str(src), "-o", str(exe), "-framework", "Foundation", "-framework", "Metal"],
                               capture_output=True, text=True)
        if built.returncode:
            sys.exit(built.stderr[-3000:])
        return subprocess.run([str(exe)], capture_output=True, text=True)


methods = "".join(map(block, METHODS))
result = run(methods)
print(result.stdout, end="")
control = run(methods.replace(RESTART, "if (0) {"))
caught = "FAIL a render-target barrier ends the pass" in control.stdout
print(("ok   " if caught else "FAIL ") + "control: a barrier left inside the pass is caught")
sys.exit(1 if result.returncode or not caught else 0)
