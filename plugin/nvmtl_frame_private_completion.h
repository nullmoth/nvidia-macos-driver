/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

// A cross-command-buffer handoff can be checked for a standalone texture
// written exactly once. Hold that allocation until the consumer fence and
// recheck its generation there. Reusing it invalidates the observation.
static void nvmtl_frame_check_private_after_fence(NVMTLCommandBuffer *cb, NSUInteger part, NVMTLTexture *root) {
    pthread_mutex_lock(&g_nvmtl_frame_trace_lock);
    if (!cb->_frameTracePrivateReads) cb->_frameTracePrivateReads = [NSMutableDictionary new];
    NSMutableSet *reads = cb->_frameTracePrivateReads[@(part)];
    if (!reads) cb->_frameTracePrivateReads[@(part)] = reads = [NSMutableSet new];
    [reads addObject:root];
    pthread_mutex_unlock(&g_nvmtl_frame_trace_lock);
}

static void nvmtl_frame_check_private_reads(NVMTLCommandBuffer *cb, NSUInteger part, uint64_t submitSeq, uint64_t fenceTick) {
    if (!submitSeq) return;
    pthread_mutex_lock(&g_nvmtl_frame_trace_lock);
    NSSet *reads = cb->_frameTracePrivateReads[@(part)];
    [cb->_frameTracePrivateReads removeObjectForKey:@(part)];
    pthread_mutex_unlock(&g_nvmtl_frame_trace_lock);

    for (NVMTLTexture *root in reads) {
        pthread_mutex_lock(&g_nvmtl_frame_trace_lock);
        const uint64_t tex = root->_frameTracePrivateTex;
        const uint64_t generation = root->_frameTracePrivateGeneration;
        const BOOL valid = tex && generation == 1 && !root->_frameTracePrivatePoisoned;
        pthread_mutex_unlock(&g_nvmtl_frame_trace_lock);
        os_log_with_type(OS_LOG_DEFAULT, OS_LOG_TYPE_DEFAULT,
            "NMFRAME event=tex_read_check t=%{public}llu pid=%{public}d session=%{public}llu cb=%{public}llu part=%{public}lu tex=%{public}llu tex_gen=%{public}llu valid=%{public}u submit_seq=%{public}llu vkq=1",
            (unsigned long long)fenceTick, getpid(), (unsigned long long)nvmtl_frame_session(),
            (unsigned long long)nvmtl_frame_cb_id(cb), (unsigned long)part,
            (unsigned long long)tex, (unsigned long long)generation, (unsigned)valid, (unsigned long long)submitSeq);
    }
}
