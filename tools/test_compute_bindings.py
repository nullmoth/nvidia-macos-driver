#!/usr/bin/env python3
"""Exercise production compute binding caches and dispatch paths with a checking Vulkan backend."""
import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / 'plugin/nvmtl_vk.c').read_text()
def section(start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]

helpers = section('static VkPipeline nvmtl_compute_variant_cached(', '\nint nvmtl_vk_cmd_dispatch_sass(')
# Extract complete functions independently, without depending on the next unrelated declaration.
def function(start):
    i = source.index(start)
    brace = source.index('{', i)
    depth = 1
    j = brace + 1
    while depth:
        depth += (source[j] == '{') - (source[j] == '}')
        j += 1
    return source[i:j]
dispatch = '\n'.join(function(name) for name in (
    'void nvmtl_vk_get_host_copy_bindings(', 'void nvmtl_vk_note_host_copy_binding(',
    'int nvmtl_vk_cmd_dispatch_threads(', 'void nvmtl_vk_cmd_dispatch_indirect_tg(',
    'void nvmtl_vk_cmd_dispatch(', 'void nvmtl_vk_cmd_dispatch_indirect(',
    'int nvmtl_vk_cmd_sum_occlusion(', 'int nvmtl_vk_cmd_convert_instances('))
assert source.count('pvkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE,') == 1
assert source.count('pvkCmdBindDescriptorSets(c->cb, VK_PIPELINE_BIND_POINT_COMPUTE,') == 1
sass = function('int nvmtl_vk_cmd_dispatch_sass(')
assert sass.index('nvmtl_compute_bindings_invalidate(c)') < sass.index('int rc = hook(')
assert 'memset(out, 0, sizeof *out)' in function('int nvmtl_vk_cmd_begin(')
fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
#define NVMTL_NBUF 32
#define NVMTL_DISPATCH_PC_BYTES 48
#define nvlog(...) ((void)0)
// Upstream tracing hooks are outside this binding-state fixture.
#define nvmtl_fx_note_dispatch(...) ((void)0)
#define nvmtl_order_barrier(...) ((void)0)
#define nvmtl_order_barrier_tracked(...) ((void)0)
#define nvmtl_dt_begin(...) (-1)
#define nvmtl_dt_end(...) ((void)0)
#define nvmtl_dwit_mark(...) ((void)0)
#define nvmtl_igw_note(...) ((void)0)
static VkPhysicalDeviceLimits g_lim = {.maxComputeWorkGroupCount={65535,65535,65535}};
static VkDescriptorSet g_heapSet=(VkDescriptorSet)30;
static VkDescriptorSet g_emptySet=(VkDescriptorSet)29;
static VkPipeline g_visibility_sum_pipeline=(VkPipeline)90;
static VkPipelineLayout g_visibility_sum_layout=(VkPipelineLayout)91;
static VkPipeline g_convinst_pipeline=(VkPipeline)92;
static VkPipelineLayout g_convinst_layout=(VkPipelineLayout)93;
static unsigned fail_conversion_init;
static unsigned pipeline_calls, set_calls, dispatch_calls, push_calls, barrier_calls;
static unsigned ubo=1, fail_snapshot;
static unsigned variant_calls, fail_variant;
typedef struct { nvmtl_host_copy_bindings host_copies; } nvmtl_bindtable;
static VkPipeline bound_pipeline;
static VkDescriptorSet snapshots[2]={(VkDescriptorSet)10,(VkDescriptorSet)20};
static uint32_t snapshot_offsets[2]={0,256};
static unsigned snap_calls[2];
static VkDescriptorSet nvmtl_snapshot_set_c(nvk_cmdbuf *c,unsigned i,nvk_pipeline *p) {
    snap_calls[i]++;
    c->dyn_out[i]=snapshot_offsets[i]; return fail_snapshot ? VK_NULL_HANDLE : snapshots[i];
}
static VkDescriptorSet nvmtl_snapshot_set_t(nvk_cmdbuf *c,unsigned i,unsigned high,const uint64_t *mask) {
    return nvmtl_snapshot_set_c(c,i,NULL);
}
static int nvmtl_table_ubo(void) { return ubo; }
static nvk_pipeline *nvmtl_align_guard_pick(nvk_cmdbuf *c,nvk_pipeline *p) { return p; }
static VkPipeline nvmtl_compute_variant(nvk_pipeline *p,const uint32_t local[3]) {
    variant_calls++; if (fail_variant) return VK_NULL_HANDLE;
    return (VkPipeline)((uintptr_t)p->pipe + (local[0]==1 ? 1 : 0));
}
static int nvmtl_visibility_sum_init(void) { return 0; }
static int nvmtl_convinst_init(void) { return fail_conversion_init ? -1 : 0; }
uint64_t nvmtl_vk_buffer_address(nvk_buffer *b) { return (uintptr_t)b->buf; }
void nvmtl_vk_cmd_barrier(nvk_cmdbuf *c) { barrier_calls++; }
static void pvkCmdBindPipeline(VkCommandBuffer cb,VkPipelineBindPoint point,VkPipeline p) {
    assert(point==VK_PIPELINE_BIND_POINT_COMPUTE); pipeline_calls++; bound_pipeline=p;
}
static unsigned last_count, last_ndyn;
static void pvkCmdBindDescriptorSets(VkCommandBuffer cb,VkPipelineBindPoint point,VkPipelineLayout layout,
        unsigned first,unsigned count,const VkDescriptorSet *sets,unsigned ndyn,const unsigned *offsets) {
    assert(point==VK_PIPELINE_BIND_POINT_COMPUTE && first==0 && count>=1 && count<=3 && ndyn<=2);
    assert(sets[0] && (count<2 || sets[1])); last_count=count; last_ndyn=ndyn; set_calls++;
}
static void pvkCmdPushConstants(VkCommandBuffer cb,VkPipelineLayout layout,VkShaderStageFlags stage,
        unsigned offset,unsigned bytes,const void *data) { push_calls++; }
static void pvkCmdDispatch(VkCommandBuffer cb,unsigned x,unsigned y,unsigned z) {
    assert(bound_pipeline && x && y && z); dispatch_calls++;
}
static void pvkCmdDispatchIndirect(VkCommandBuffer cb,VkBuffer b,VkDeviceSize off) {
    assert(bound_pipeline && b); dispatch_calls++;
}
''' + function('static uint32_t nvmtl_spirv_compute_readonly(') + '\n' + helpers + '\n' + dispatch + r'''
static void check_copy_access(void) {
    #define INS(op, words) ((words << 16) | op)
    uint32_t spv[] = {
        0x07230203u, 0x00010400u, 0, 8, 0,
        INS(14, 3), 0, 1, // Logical GLSL450
        INS(71, 4), 3, 34, 0, INS(71, 4), 3, 33, 0,
        INS(71, 3), 3, 24, // binding zero is NonWritable
        INS(71, 4), 4, 34, 0, INS(71, 4), 4, 33, 1,
        INS(59, 4), 2, 3, 12, INS(59, 4), 2, 4, 12,
        INS(54, 5), 1, 5, 0, 6,
    };
    #undef INS
    assert(nvmtl_spirv_compute_readonly(spv,sizeof spv)==1);
    spv[26]=0; // a second, writable variable on the same binding
    assert(!nvmtl_spirv_compute_readonly(spv,sizeof spv));
    spv[26]=1;
    spv[6]=5348; // PhysicalStorageBuffer64
    assert(!nvmtl_spirv_compute_readonly(spv,sizeof spv));
    spv[6]=0;
    spv[22]=2; // set 2 is the bindless heap
    assert(!nvmtl_spirv_compute_readonly(spv,sizeof spv));
    assert(!nvmtl_spirv_compute_readonly(spv,sizeof spv-1));

    const void *input=(void *)4096, *output=(void *)8192;
    nvmtl_bindtable table={0};
    nvk_cmdbuf c={.table=&table,.compute_encoders=1};
    nvmtl_vk_note_host_copy_binding(&c,input,0);
    nvmtl_vk_note_host_copy_binding(&c,output,1);
    nvmtl_vk_note_host_copy_binding(&c,input,1); // also bound for writing
    nvmtl_vk_note_host_copy_binding(&c,input,0); // rebind cannot lose a previous use
    nvmtl_host_copy_bindings sealed={0};
    nvmtl_vk_get_host_copy_bindings(&c,1,&sealed);
    assert(sealed.count==2 && sealed.buffers[0]==input && sealed.slots[0]==3 &&
           sealed.buffers[1]==output && sealed.slots[1]==2);
    sealed=(nvmtl_host_copy_bindings){0};
    nvmtl_vk_get_host_copy_bindings(&c,2,&sealed); // mixed encoders
    assert(!sealed.count);
    c.direct_sass=1;
    nvmtl_vk_get_host_copy_bindings(&c,1,&sealed);
    assert(!sealed.count);
    c.direct_sass=0;
    for (unsigned i=2; i<=NVMTL_HOST_COPY_TRACK_LIMIT; i++)
        nvmtl_vk_note_host_copy_binding(&c,(void *)(uintptr_t)(12288+16*i),0);
    nvmtl_vk_get_host_copy_bindings(&c,1,&sealed);
    assert(c.host_copy_untracked && !sealed.count);
    puts("PASS: copyback uses explicit descriptor access and keeps writes across aliases and rebinds");
}
int main(void) {
    check_copy_access();
    nvk_cmdbuf c={0}; nvk_pipeline p={.pipe=(void *)50,.layout=(void *)40};
    nvk_buffer buffer={.buf=(void *)4096,.size=4096};
    const uint32_t threads[3]={64,1,1}, tg[3]={32,1,1}, tail[3]={65,1,1};
    for(unsigned i=0;i<10000;i++) nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg);
    assert(pipeline_calls==1 && set_calls==1 && dispatch_calls==10000 && push_calls==10000);
    assert(variant_calls==1);
    puts("PASS: 10000 identical dispatches issue 1 pipeline bind and 1 descriptor bind; all dispatches and push constants retained");
    // All key inputs must force a rebind; unused dynamic-offset values must not.
    for(unsigned i=0;i<2;i++) {
        snapshot_offsets[i]+=256;
        unsigned n=set_calls; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==n+1);
        snapshots[i]=(VkDescriptorSet)((uintptr_t)snapshots[i]+1);
        n=set_calls; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==n+1);
    }
    unsigned n=set_calls;
    g_heapSet=(VkDescriptorSet)31; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==++n);
    g_heapSet=VK_NULL_HANDLE; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==++n);
    ubo=0; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==++n);
    snapshot_offsets[0]+=256; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==n);
    ubo=1; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==++n);
    p.layout=(void *)41; nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(set_calls==++n);
    unsigned pipelines=pipeline_calls;
    // Tail variant must be restored to full variant on the next dispatch.
    nvmtl_vk_cmd_dispatch_threads(&c,&p,tail,tg); assert(bound_pipeline==(VkPipeline)51);
    nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(bound_pipeline==(VkPipeline)50);
    assert(pipeline_calls==pipelines+2 && set_calls==n);
    nvmtl_vk_cmd_dispatch_indirect_tg(&c,&p,&buffer,0,tg); assert(pipeline_calls==pipelines+2 && set_calls==n);
    nvmtl_vk_cmd_dispatch(&c,&p,1,1,1); assert(pipeline_calls==pipelines+2 && set_calls==n);
    nvmtl_vk_cmd_dispatch_indirect(&c,&p,&buffer,0); assert(pipeline_calls==pipelines+2);
    assert(nvmtl_vk_cmd_sum_occlusion(&c,&buffer,0,2,&buffer,16)==0);
    assert(bound_pipeline==g_visibility_sum_pipeline && barrier_calls==2);
    nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(bound_pipeline==(VkPipeline)50 && pipeline_calls==pipelines+4);
    nvmtl_compute_bindings_invalidate(&c); // SASS entry, including failed hooks
    nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(pipeline_calls==pipelines+5 && set_calls==++n);
    unsigned draws=dispatch_calls;
    fail_snapshot=1; assert(!nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg));
    assert(c.nobind && dispatch_calls==draws);
    fail_snapshot=0; assert(nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg)); assert(!c.nobind && dispatch_calls==draws+1);
    memset(&c,0,sizeof c);
    nvmtl_vk_cmd_dispatch_threads(&c,&p,threads,tg); assert(pipeline_calls==pipelines+6 && set_calls==++n);
    nvk_cmdbuf other={0};
    nvmtl_vk_cmd_dispatch_threads(&other,&p,threads,tg); assert(pipeline_calls==pipelines+7 && set_calls==++n);
    puts("PASS: layouts, descriptors, heap, offsets/counts, tail variants, indirect/raw dispatch, internal sums, SASS invalidation, failure and recording isolation");
    nvk_cmdbuf variants={0};
    unsigned calls=variant_calls;
    nvk_pipeline owners[9]={0};
    for(unsigned i=0;i<9;i++) {
        owners[i].pipe=(void *)(uintptr_t)(100+i);
        assert(nvmtl_compute_variant_cached(&variants,&owners[i],tg)==(VkPipeline)owners[i].pipe);
    }
    assert(variant_calls==calls+9);
    for(unsigned i=1;i<9;i++) nvmtl_compute_variant_cached(&variants,&owners[i],tg);
    assert(variant_calls==calls+9); // all eight recent entries remain cached
    nvmtl_compute_variant_cached(&variants,&owners[0],tg); assert(variant_calls==calls+10);
    uint32_t different[3]={32,2,1};
    fail_variant=1;
    assert(!nvmtl_compute_variant_cached(&variants,&owners[0],different));
    assert(!nvmtl_compute_variant_cached(&variants,&owners[0],different));
    assert(variant_calls==calls+12);
    fail_variant=0;
    assert(nvmtl_compute_variant_cached(&variants,&owners[0],different));
    nvmtl_compute_variant_cached(&variants,&owners[0],different); assert(variant_calls==calls+13);
    different[2]=2;
    nvmtl_compute_variant_cached(&variants,&owners[0],different); assert(variant_calls==calls+14);
    puts("PASS: repeated variant lookup avoids global mutex/search; bounded eviction, owner/size keys and failed-build retry");

    // An internal instance-conversion dispatch shares this Vulkan recording
    // with app compute work. Check the actual bound pipeline, not just the
    // cached value, including consecutive conversions and rejected requests.
    nvk_cmdbuf mixed={0};
    unsigned before_pipelines=pipeline_calls, before_sets=set_calls, before_dispatches=dispatch_calls;
    nvmtl_convinst_args args={.src=0x1000,.dst=0x2000,.uid=0x3000,.astab=0x4000,.stride=64,.count=1};
    nvmtl_vk_cmd_dispatch_threads(&mixed,&p,threads,tg);
    assert(bound_pipeline==(VkPipeline)p.pipe && pipeline_calls==before_pipelines+1);
    assert(nvmtl_vk_cmd_convert_instances(&mixed,&args)==0);
    assert(bound_pipeline==g_convinst_pipeline && pipeline_calls==before_pipelines+2);
    assert(nvmtl_vk_cmd_convert_instances(&mixed,&args)==0);
    assert(bound_pipeline==g_convinst_pipeline && pipeline_calls==before_pipelines+2);
    nvmtl_vk_cmd_dispatch_threads(&mixed,&p,threads,tg);
    assert(bound_pipeline==(VkPipeline)p.pipe && pipeline_calls==before_pipelines+3);
    nvmtl_vk_cmd_dispatch_threads(&mixed,&p,threads,tg);
    assert(pipeline_calls==before_pipelines+3 && set_calls==before_sets+1);
    assert(dispatch_calls==before_dispatches+5);
    args.count=0;
    assert(nvmtl_vk_cmd_convert_instances(&mixed,&args)==-1);
    args.count=1; args.src=0x1001;
    assert(nvmtl_vk_cmd_convert_instances(&mixed,&args)==-1);
    args.src=0x1000; fail_conversion_init=1;
    assert(nvmtl_vk_cmd_convert_instances(&mixed,&args)==-1);
    nvmtl_vk_cmd_dispatch_threads(&mixed,&p,threads,tg);
    assert(bound_pipeline==(VkPipeline)p.pipe && pipeline_calls==before_pipelines+3);
    assert(set_calls==before_sets+1 && dispatch_calls==before_dispatches+6);
    puts("PASS: instance conversion restores app pipeline; repeated app/conversion binds stay elided; rejected conversions preserve cached state");
    nvk_cmdbuf ns1={0};
    nvk_pipeline pns1={.pipe=(void *)55,.layout=(void *)45,.compute_no_set1=1};
    nvk_pipeline pns2={.pipe=(void *)56,.layout=(void *)45,.compute_no_set1=1};
    g_heapSet=(VkDescriptorSet)30; ubo=1;
    unsigned s1_before=snap_calls[1], sets_before=set_calls;
    nvmtl_vk_cmd_dispatch_threads(&ns1,&pns1,threads,tg);
    assert(snap_calls[1]==s1_before && set_calls==sets_before+1 && last_count==3 && last_ndyn==1);
    nvmtl_vk_cmd_dispatch_threads(&ns1,&pns2,threads,tg);
    assert(snap_calls[1]==s1_before && set_calls==sets_before+1);
    nvmtl_vk_cmd_dispatch_indirect_tg(&ns1,&pns1,&buffer,0,tg);
    assert(snap_calls[1]==s1_before && set_calls==sets_before+1);
    nvmtl_vk_cmd_dispatch(&ns1,&pns1,1,1,1);
    assert(snap_calls[1]==s1_before && set_calls==sets_before+1);
    g_heapSet=VK_NULL_HANDLE;
    nvmtl_vk_cmd_dispatch_threads(&ns1,&pns1,threads,tg);
    assert(snap_calls[1]==s1_before && set_calls==sets_before+2 && last_count==1 && last_ndyn==1);
    puts("PASS: compute_no_set1 skips set 1 snapshots, binds 1 dynamic offset, and elides binds across shared layouts");
}
'''
with tempfile.TemporaryDirectory(prefix='nvmtl-compute-bindings-') as tmp:
    path = pathlib.Path(tmp)
    (path / 'test.c').write_text(fixture)
    subprocess.run(['xcrun', 'clang', '-O2', '-fsanitize=address,undefined', str(path / 'test.c'),
                    '-I'+str(root/'plugin'), '-I'+str(pathlib.Path.home()/'Vulkan-Headers/include'),
                    '-o', str(path/'test')], check=True)
    subprocess.run([str(path/'test')], check=True)
