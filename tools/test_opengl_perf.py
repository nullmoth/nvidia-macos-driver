#!/usr/bin/env python3
"""Exercise production OpenGL descriptor reuse, encoder defaults and resource-cache lifetime without a GPU."""
import pathlib
import os
import re
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
vk = (ROOT / 'plugin/nvmtl_vk.c').read_text()
objects = (ROOT / 'plugin/NVMTLObjects.m').read_text()
header = (ROOT / 'plugin/NVMTLObjects.h').read_text()


def section(text, start, end):
    return text[text.index(start):text.index(end, text.index(start))]


cache = section(vk, 'static VkDescriptorSet nvmtl_snapshot_set_c(', '\nint nvmtl_vk_bind_buffer(')
macros = section(vk, '#define NVMTL_NBUF ', '#define NVMTL_DISPATCH_PC_BYTES')
slots = section(vk, 'enum { NVMTL_SLOT_NONE', '#define NVMTL_EMB_KEYMAX')
table_type = re.search(r'typedef struct \{ nvmtl_slot s\[.*?\} nvmtl_bindtable;', vk, re.S).group(0)
table_limit = re.search(r'#define NVMTL_EMB_KEYMAX \d+', vk).group(0)
fixture = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach.h>
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
''' + macros + r'''
#define NVMTL_E78_HAS(m,i) (!(m) || (((m)[(i)>>6] >> ((i)&63)) & 1))
#define NVMTL_TABLES_PER_PAGE 256
#define nvlog(...) ((void)0)
enum { NVMTL_E78_H3, E78C_SETREUSE, E78C_SETNEW };
''' + re.search(r'typedef struct \{ void \*mem;.*?\} hz_ent;', vk).group(0) + '\n' + slots + '\n' + table_limit + '\n' + table_type + r'''
typedef struct { nvk_buffer buffer; } nvmtl_address_page;
static nvk_buffer g_dummyBuf;
static int enabled=1, dynamic=1, snapshots, allocations, copies;
static uint64_t copied_bindings[NVMTL_BINDING_WORDS];
static int nvmtl_enc78_on(int flag) { return enabled; }
static int nvmtl_table_ubo(void) { return dynamic; }
static int nvmtl_dirty_only_on(void) { return 1; }
static nvmtl_bindtable *nvmtl_bindtable_alloc(void) { return (nvmtl_bindtable *)calloc(1, sizeof(nvmtl_bindtable)); }
static void nvmtl_enc78_count(int key, int count) {}
static int nvmtl_address_snapshot(nvk_cmdbuf *c, uint32_t which, VkDescriptorBufferInfo *out) {
    snapshots++;
    nvmtl_address_page *page=c->address_pages;
    if (!(c->address_count % NVMTL_TABLES_PER_PAGE)) page->buffer.buf=(void *)((uintptr_t)page->buffer.buf+1);
    *out=(VkDescriptorBufferInfo){(VkBuffer)page->buffer.buf,(c->address_count++ % NVMTL_TABLES_PER_PAGE)*256,256};
    return 0;
}
static VkDescriptorSet nvmtl_snapshot_set_md(nvk_cmdbuf *c, uint32_t which, uint32_t hi,
        const uint64_t *mask, const uint64_t *tb, VkDescriptorSet from, const uint64_t *cm,
        const VkDescriptorBufferInfo *uniform, uint32_t storage16_bias) {
    (void)storage16_bias;   // the 16-bit storage offset is not modelled by this fake
    if (uniform) assert(uniform->buffer && uniform->range && uniform->offset==0);
    allocations++; copies += from != VK_NULL_HANDLE;
    memset(copied_bindings,0,sizeof copied_bindings);
    if(cm) memcpy(copied_bindings,cm,sizeof copied_bindings);
    c->dyn_out[which]=0; c->tab_out[which]=NULL;
    if (NVMTL_E78_HAS(mask,NVMTL_ADDRESS_BINDING)) {
        VkDescriptorBufferInfo ai; assert(!nvmtl_address_snapshot(c,which,&ai));
        c->dyn_out[which]=dynamic ? ai.offset : 0; c->tab_out[which]=dynamic ? (void *)ai.buffer : NULL;
    }
    VkDescriptorSet set=(VkDescriptorSet)(uintptr_t)(100+allocations);
    c->sets[c->nsets++].set=(void *)set;
    return set;
}
static VkDescriptorSet nvmtl_snapshot_set_t(nvk_cmdbuf *c, uint32_t which, uint32_t hi, const uint64_t *tb) {
    return nvmtl_snapshot_set_md(c,which,hi,NULL,tb,VK_NULL_HANDLE,NULL,NULL,0);
}
'''
# The mask helpers start at nvmtl_spirv_bmask_x's forward declaration: nvmtl_spirv_bmask calls it, and it logs whether
# the framebuffer-fetch set is skipped, so a no-op nvlog stands in for the plugin's logger here.
mask = '#define nvlog(...) ((void)0)\n' + section(vk, 'static int nvmtl_spirv_bmask_x(const void *p, size_t n, uint64_t out[4], int skip_fetch);', '\nenum { NVMTL_SLOT_NONE')
checks = r'''
int main(void) {
    // Bindless heap binding 0 belongs to set 2, not to the stage's buffer 0. Decoration order is arbitrary.
    uint32_t spv[]={0x07230203,0x00010500,0,10,0,
        (4u<<16)|71,7,33,0, (4u<<16)|71,8,33,640,
        (4u<<16)|71,7,34,2, (4u<<16)|71,8,34,0};
    uint64_t used[4]; assert(nvmtl_spirv_bmask(spv,sizeof spv,used));
    assert(!used[0] && used[NVMTL_ADDRESS_BINDING>>6]==(1ull<<(NVMTL_ADDRESS_BINDING&63)));
    spv[16]=0; assert(nvmtl_spirv_bmask(spv,sizeof spv,used) && (used[0]&1));
    spv[5]=0; assert(!nvmtl_spirv_bmask(spv,sizeof spv,used));
    // Fetch and heap descriptors are bound separately. Neither may invalidate the
    // stage mask, even when Binding precedes DescriptorSet in the module.
    uint32_t fetch[]={0x07230203,0x00010500,0,10,0,
        (4u<<16)|71,7,33,192, (4u<<16)|71,8,33,640,
        (4u<<16)|71,9,33,0, (4u<<16)|71,7,34,3,
        (4u<<16)|71,8,34,1, (4u<<16)|71,9,34,2};
    assert(!nvmtl_spirv_bmask(fetch,sizeof fetch,used));
    assert(nvmtl_spirv_bmask_x(fetch,sizeof fetch,used,1));
    assert(!used[0] && used[NVMTL_ADDRESS_BINDING>>6]==(1ull<<(NVMTL_ADDRESS_BINDING&63)));
    fetch[20]=1; assert(!nvmtl_spirv_bmask_x(fetch,sizeof fetch,used,1)); // 192 in stage set is still invalid
    fetch[20]=3;
    fetch[5]=0; assert(!nvmtl_spirv_bmask_x(fetch,sizeof fetch,used,1));
    nvmtl_bindtable table={0}; nvmtl_address_page page={.buffer.buf=(void *)20}; nvk_setref sets[64]={0};
    nvk_cmdbuf c={.table=&table,.sets=sets,.address_pages=&page,.address_count=1};
    nvk_pipeline p={.bmask_ok=1};
    p.bmask[NVMTL_ADDRESS_BINDING>>6] |= 1ull<<(NVMTL_ADDRESS_BINDING&63);
    VkDescriptorSet original=nvmtl_snapshot_set_c(&c,0,&p);
    assert(allocations==1 && snapshots==1);
    assert(nvmtl_snapshot_set_c(&c,0,&p)==original && allocations==1 && snapshots==1);
    for (unsigned i=0; i<100; i++) {
        table.dirty[0]=1; table.chg[0][0]=1;
        assert(nvmtl_snapshot_set_c(&c,0,&p)==original && allocations==1);
    }
    assert(snapshots==101 && c.dyn_out[0]==101*256);
    // Rolling to another address-table page must write a new descriptor, not reuse the old page's set.
    c.address_count=256; table.dirty[0]=1; table.chg[0][0]=1;
    VkDescriptorSet rolled=nvmtl_snapshot_set_c(&c,0,&p); assert(rolled!=original && allocations==2);
    // The next pipeline reads a texel buffer where the prior one read an image.
    p.tbany=1; p.tbm[0][0]=1; p.bmask[0] |= 1ull<<NVMTL_NBUF;
    VkDescriptorSet texel=nvmtl_snapshot_set_c(&c,0,&p); assert(texel!=rolled && allocations==3);
    assert(nvmtl_snapshot_set_c(&c,0,&p)==texel && allocations==3);
    table.dirty[0]=1; table.chg[0][0]=1;
    assert(nvmtl_snapshot_set_c(&c,0,&p)==texel && allocations==3);
    p.tbany=0;
    VkDescriptorSet image=nvmtl_snapshot_set_c(&c,0,&p); assert(image!=texel && allocations==4);
    // Image/sampler changes and direct buffer descriptors cannot take the offset-only path.
    table.dirty[0]=1; table.chg[0][0]=1ull<<NVMTL_NBUF;
    VkDescriptorSet changed=nvmtl_snapshot_set_c(&c,0,&p); assert(changed!=image && allocations==5);
    p.bmask[0] |= 1;
    VkDescriptorSet direct=nvmtl_snapshot_set_c(&c,0,&p); assert(direct!=changed && allocations==6);
    table.dirty[0]=1; table.chg[0][0]=1;
    assert(nvmtl_snapshot_set_c(&c,0,&p)!=direct && allocations==7);
    // A descriptor from a retired/recycled slot must not be returned as live.
    sets[table.last_idx[0]].set=(void *)999;
    assert(nvmtl_snapshot_set_c(&c,0,&p)!=(VkDescriptorSet)(uintptr_t)999 && allocations==8);
    // A growing pipeline mask can copy compatible descriptors but must allocate its new bindings.
    p.bmask[1] |= 1;
    nvmtl_snapshot_set_c(&c,0,&p); assert(allocations==9 && copies>=1);
    enabled=0; nvmtl_snapshot_set_c(&c,0,&p); assert(allocations==10);
    enabled=1; p.bmask[0]&=~1ull; p.gl_uniform_layout=1;
    p.gl_uniform_slot[0]=8; p.gl_uniform_range[0]=80;
    table.s[0][7]=(nvmtl_slot){.kind=NVMTL_SLOT_BUF,.h=(void *)0x10000,.size=65536};
    c.address_count=1;
    VkDescriptorSet uniform=nvmtl_snapshot_set_c(&c,0,&p); assert(allocations==11);
    for(unsigned i=1;i<16;i++) {
        table.s[0][7].off=i*256; table.dirty[0]=1; table.chg[0][0]=1ull<<7;
        assert(nvmtl_snapshot_set_c(&c,0,&p)==uniform && allocations==11);
        assert(c.gl_uniform_dyn[0]==i*256);
    }
    p.gl_uniform_range[0]=96;
    assert(nvmtl_snapshot_set_c(&c,0,&p)!=uniform && allocations==12);
    table.s[0][7].h=(void *)0x10008;
    nvmtl_snapshot_set_c(&c,0,&p); assert(allocations==13);
    p.gl_uniform_layout=0;
    nvmtl_snapshot_set_c(&c,0,&p); assert(allocations==14);
    // A real fetch mask permits changing uniform bytes to reuse the descriptor
    // set. The opt-out keeps the conservative full-mask path.
    memset(&table,0,sizeof table); c.nsets=0; c.address_count=1;
    nvk_pipeline fp={.gmask2_ok=1};
    fp.gmask2[1][NVMTL_ADDRESS_BINDING>>6]=1ull<<(NVMTL_ADDRESS_BINDING&63);
    VkDescriptorSet first=nvmtl_snapshot_set_c(&c,1,&fp);
    int before=allocations;
    for(unsigned i=0;i<100;i++) {
        table.dirty[1]=1; table.chg[1][0]=1;
        VkDescriptorSet next=nvmtl_snapshot_set_c(&c,1,&fp);
        if(nvmtl_desc_mask_on()) assert(next==first);
        // Keep fixture storage bounded when the opt-out allocates each draw.
        if(!nvmtl_desc_mask_on()) { assert(next!=first); c.nsets=0; }
    }
    assert(allocations==before+(nvmtl_desc_mask_on()?0:100));
    // Missing new masks must still use the old pipeline mask (all the preceding
    // GL cases exercise this fallback). New compute masks also stay selective.
    memset(&table,0,sizeof table); c.nsets=0; c.address_count=1;
    fp=(nvk_pipeline){.bmask2_ok=1}; fp.bmask2[0]=1;
    nvmtl_snapshot_set_c(&c,0,&fp);
    if(nvmtl_desc_mask_on()) assert(table.lastw[0][0]==1 && !table.lastw[0][1]);
    // High storage bindings share neither dirty bits nor copy-mask storage with
    // the four-word shader mask. They must never take buffer-offset-only reuse.
    memset(&table,0,sizeof table); c.nsets=0; c.address_count=1;
    fp=(nvk_pipeline){.bmask_ok=1,.stex_hi={128,0}};
    fp.bmask[NVMTL_ADDRESS_BINDING>>6]=1ull<<(NVMTL_ADDRESS_BINDING&63);
    VkDescriptorSet high=nvmtl_snapshot_set_c(&c,0,&fp);
    for(unsigned binding=255;binding<NVMTL_NBIND;binding++) {
        table.dirty[0]=1; table.chg[0][binding>>6]=1ull<<(binding&63);
        VkDescriptorSet next=nvmtl_snapshot_set_c(&c,0,&fp); assert(next!=high); high=next;
        c.nsets=1; c.sets[0].set=(void *)high; table.last_idx[0]=0;
    }
    // Expanding the shader mask can copy all 128 already initialized storage
    // descriptors, including bindings 256 through 320, without reading past cm.
    fp.bmask[0]|=1;
    nvmtl_snapshot_set_c(&c,0,&fp);
    for(unsigned binding=NVMTL_STEX_BASE;binding<NVMTL_NBIND;binding++)
        assert((copied_bindings[binding>>6]>>(binding&63))&1);
    puts("PASS: high storage changes forbid stale-set reuse and all 128 storage copy bits remain in bounds");
    puts("PASS: fetch/heap exclusion, malformed/unknown binding refusal, selective graphics/compute masks, old-mask fallback and opt-out");
    nvmtl_slot bad={.kind=NVMTL_SLOT_BUF,.h=(void *)0xa3,.size=65536};
    assert(nvmtl_slot_checked(&bad,0,7)==NULL);
    nvmtl_slot good={.kind=NVMTL_SLOT_BUF,.h=(void *)0x10000,.size=65536};
    assert(nvmtl_slot_checked(&good,0,7)==&good);
    puts("PASS: unchanged/offset-only reuse, table-page rollover, texel/image masks, direct buffers, recycled sets, growing masks, opt-out");
}
'''

iface = re.search(r'@interface NVMTLResSet : NSMutableSet .*?@end', header, re.S).group(0)
size = re.search(r'^#define NVMTL_RESSET_DM\s+\d+.*$', header, re.M)
if size:
    iface = size.group(0) + '\n' + iface
impl = section(objects, '@implementation NVMTLResSet', '\n@end') + '\n@end\n'
# the identity-hashed set the class allocates sits just above it in NVMTLObjects.m
impl = objects[objects.index('static NSMutableSet *nvmtl_identity_set('):objects.index('@implementation NVMTLResSet')] + impl
resources = r'''
#import <Foundation/Foundation.h>
#include <assert.h>
#include <os/lock.h>
#include <stdatomic.h>
static _Atomic unsigned long gRes2Tick;
static long refs;
static id lastReleased;
static void nvmtl_resref(id o,int d) { refs+=d; if(d<0) lastReleased=o; }
// the argument guard (BUG-07) has its own oracle (b8 patches bug07_resset_guard_oracle); these tests are about the set, so it accepts everything
static BOOL nvmtl_resset_arg_ok(const void *op, void *ret) __attribute__((unused));
static BOOL nvmtl_resset_arg_ok(const void *op, void *ret) { (void)op; (void)ret; return YES; }
''' + iface + '\n' + impl + r'''
@interface EqualResource : NSObject { @public unsigned key; } @end
@implementation EqualResource
- (NSUInteger)hash { return key; }
- (BOOL)isEqual:(id)o { return [o isKindOfClass:[EqualResource class]] && ((EqualResource *)o)->key==key; }
@end
int main(void) { @autoreleasepool {
    NVMTLResSet *set=[NVMTLResSet new]; EqualResource *a=[EqualResource new], *alias=[EqualResource new];
    // Metal objects are equal only to themselves, so the set dedupes by identity: the same object twice is one
    // member, and an equal-but-distinct object is a second member (it never stands in for the first)
    a->key=alias->key=1; [set addObject:a]; [set addObject:a];
    assert(set.count==1 && refs==1);
    for(unsigned i=0;i<8;i++) assert(!set->_mru[i] || set->_mru[i]==(__bridge const void *)a);
    [set removeObject:alias]; assert(set.count==1 && refs==1);
    [set removeObject:a]; assert(!set.count && !refs && lastReleased==a);
    for(unsigned i=0;i<8;i++) assert(!set->_mru[i]);
    lastReleased=nil;
    for(unsigned i=0;i<32;i++) [set addObject:[NSObject new]];
    assert(set.count==32 && refs==32);
    NVMTLResSet *taken=[set nvmtlTakeAll]; assert(!set.count && taken.count==32 && refs==32);
    for(unsigned i=0;i<8;i++) assert(!set->_mru[i]);
    [set addObject:a]; assert(set.count==1 && refs==33);
    [set removeAllObjects]; assert(!set.count && refs==32);
    [taken removeAllObjects]; assert(!refs);
    puts("PASS: MRU retains canonical members, identity membership, sealing, clearing, residency balance");
} }
'''

defaults = section(objects, '    const float defaultBlend[4]', '    e->_visBuf')
state = r'''
#include <assert.h>
#include <stdio.h>
typedef struct { unsigned restart_off; } Commands;
typedef struct { Commands _c; } Owner;
static int provoking=1; static float bias=7,slope=8,clamp=9;
static void nvmtl_vk_cmd_set_blend_color(Commands *c,const float *v) {}
static void nvmtl_vk_cmd_set_line_width(Commands *c,float v) {}
static int nvmtl_vk_cmd_set_polygon_mode(Commands *c,int v) { return 0; }
static int nvmtl_vk_cmd_set_depth_clip(Commands *c,int v) { return 0; }
static void nvmtl_vk_cmd_set_provoking_last(Commands *c,int v) { provoking=v; }
static void nvmtl_vk_cmd_set_depth_bias(Commands *c,float b,float s,float cl) { bias=b;slope=s;clamp=cl; }
static void next_encoder(Owner *owner) {
#define _c owner->_c
''' + defaults + r'''
#undef _c
}
int main(void) {
    Owner owner={._c.restart_off=1}; next_encoder(&owner);
    assert(!owner._c.restart_off && !provoking && bias==0 && slope==0 && clamp==0);
    puts("PASS: depth bias, provoking vertex and strip restart defaults reset between render encoders");
}
'''

bias = section(vk, 'void nvmtl_vk_cmd_set_depth_bias(', '\nvoid nvmtl_vk_cmd_set_line_width(')
# the array grows as dynamic states are added (24 -> 26 with depth bounds), so the anchor names no size
pipeline_states = section(vk, '    VkDynamicState dyn[', '    // Metal has no depth-bias enable switch.')
bias_check = r'''
#include <assert.h>
#include <stdio.h>
#include <mach/mach.h>
#include <vulkan/vulkan.h>
#include "nvmtl_vk.h"
static int enabled; static float constant_value,slope_value,clamp_value;
static void pvkCmdSetDepthBiasEnable(void *c,int value) { enabled=value; }
static int bias_calls,state_cache;
static void pvkCmdSetDepthBias(void *c,float b,float cl,float s) { bias_calls++;constant_value=b;clamp_value=cl;slope_value=s; }
int nvmtl_vk_state_cache_on(void) { return state_cache; }
''' + bias + r'''
static int g_dyn3,g_provoking,g_clip,g_wide,g_sample_locations,g_depth_bounds;
static unsigned states(int hasDepth,nvk_pipeline *out,unsigned samples) {
''' + pipeline_states + r'''
    assert(dsci.dynamicStateCount<=sizeof dyn/sizeof dyn[0]);
    for(unsigned i=0;i<dsci.dynamicStateCount;i++) for(unsigned j=0;j<i;j++) assert(dyn[i]!=dyn[j]);
    return dsci.dynamicStateCount;
}
int main(void) {
    for(state_cache=0;state_cache<2;state_cache++) {
        nvk_cmdbuf c={0};
        nvmtl_vk_cmd_set_depth_bias(&c,0,0,0); assert(!enabled);
        nvmtl_vk_cmd_set_depth_bias(&c,1,2,3); assert(enabled && constant_value==1 && slope_value==2 && clamp_value==3);
        nvmtl_vk_cmd_set_depth_bias(&c,0,2,0); assert(enabled);
        nvmtl_vk_cmd_set_depth_bias(&c,0,0,0); assert(!enabled);
        bias_calls=0;
        nvmtl_vk_cmd_set_depth_bias(&c,0,0,0); assert(bias_calls==!state_cache);
        nvmtl_vk_cmd_set_depth_bias(&c,-0.0f,0,0); assert(bias_calls==1+!state_cache && !enabled);
        c.dyn_valid=0;
        nvmtl_vk_cmd_set_depth_bias(&c,-0.0f,0,0); assert(bias_calls==2+!state_cache);
    }
    for(unsigned flags=0;flags<256;flags++) {
        g_dyn3=flags&1;g_provoking=flags&2;g_clip=flags&4;g_wide=flags&8;g_sample_locations=flags&16;g_depth_bounds=!!(flags&128);
        nvk_pipeline p={.has_stencil=!!(flags&32),.vin_dyn=!!(flags&64)};
        states(0,&p,1);states(1,&p,4);
    }
    g_dyn3=g_provoking=g_clip=g_wide=g_sample_locations=g_depth_bounds=1;
    /* 16 depth/stencil + depth-bias enable + 2 depth bounds + polygon, provoking, clip, stride, width, sample locations */
    nvk_pipeline p={.has_stencil=1,.vin_dyn=1}; assert(states(1,&p,4)==25);
    puts("PASS: depth bias is disabled at zero, redundant updates are cached only when enabled; all 256 dynamic-state combinations fit without duplicates");
}
'''

with tempfile.TemporaryDirectory() as d:
    path = pathlib.Path(d)
    includes = ['-I' + str(ROOT / 'plugin'), '-I' + str(pathlib.Path.home() / 'Vulkan-Headers/include')]
    for name, code, objc in [('descriptors', fixture + mask + cache + checks, False), ('resources', resources, True),
                             ('defaults', state, False), ('bias', bias_check, False)]:
        src = path / (name + ('.m' if objc else '.c'))
        src.write_text(code)
        executable = path / name
        cmd = ['xcrun', 'clang', '-O2', '-Werror', *includes, str(src), '-o', str(executable)]
        if name == 'descriptors':
            cmd += ['-fsanitize=address,undefined']
        if objc:
            cmd += ['-fobjc-arc', '-framework', 'Foundation']
        subprocess.run(cmd, check=True)
        if name == 'descriptors':
            for enabled_mask in ('1', '0'):
                subprocess.run([str(executable)], check=True, env={**os.environ, 'NVMTL_DESC_MASK': enabled_mask})
        else:
            subprocess.run([str(executable)], check=True)
