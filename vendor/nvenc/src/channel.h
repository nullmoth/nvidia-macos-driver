// channel.h: a GPFIFO channel on one engine (here NVENC) with one engine object, a push buffer, and submission
// through the usermode doorbell. Sequence as NVK on this driver: notifier + context DMA, USERD, GPFIFO ring,
// channel (engineType), bind, object, schedule, work-submit token.
#pragma once
#include "rm.h"
#include <stdint.h>
#include <time.h>

typedef struct {
    Rm *rm;
    RmMem notifier, userd, gpfifo, push;
    NvHandle hCtxDma, hChannel, hObject, hUsermode;
    RmConn usermodeMap; volatile NvU32 *doorbell;
    NvU32 token, gpPut, entries;
    NvU32 *cur;                        // write position in push
    NvU32 *segStart;                   // start of the not yet submitted commands
    NvU32 *end;                        // one past the push buffer
    bool overflow;                     // a method did not fit and was dropped: the next chan_submit fails
    bool settled;                      // the engine reported everything submitted as done (chan_done)
} Chan;

// engineType: NV2080_ENGINE_TYPE_*; objClass/objParams: the engine object (e.g. 0xc9b7 + NV_NVENC_ALLOCATION_PARAMETERS)
NV_STATUS chan_create(Rm *rm, Chan *c, NvU32 engineType, NvU32 objClass, void *objParams);
void chan_destroy(Chan *c);
// incrementing method header + data: method byte offset, on subchannel subch
void chan_mthd(Chan *c, int subch, NvU32 mthd, int count, ...);
NV_STATUS chan_submit(Chan *c);                // everything since the last submit
NvU32 chan_gpget(Chan *c);                     // how far the channel has fetched
bool chan_rewind(Chan *c);                     // reuse the push buffer from its start (only when everything was fetched)
// The caller saw the engine's completion of its last submission (a semaphore release that was the last method of it).
// The host has then fetched every command, whatever the channel's GPGet word says: Blackwell's channel header
// (clc96f.h) documents GPPut alone, so GPGet cannot be what permits reuse there.
void chan_done(Chan *c);
size_t chan_push_used(Chan *c);                // bytes of push buffer in use
NvU32 chan_error(Chan *c);                     // RM's error notifier status (0 = none)
// the channel's last MMU fault (NV906F_CTRL_CMD_GET_MMU_FAULT_INFO; RM clears it on read)
NV_STATUS chan_fault(Chan *c, NvU64 *addr, NvU32 *type, char str[32]);

// Preserve the one-second completion deadline and the immediate fast path.
// On GA10x, yield the CPU in short intervals while the hardware owns the job.
static inline void nvdec_wait_ampere(volatile uint32_t *completion, uint32_t expected, double submit_ms)
{
    if (*completion == expected) return;
    const uint64_t start = (uint64_t)(submit_ms * 1000000.0);
    const uint64_t deadline = start + 1000000000ULL;
    const uint64_t spin_until = start + 50000ULL;
    while (*completion != expected) {
        const uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (now >= deadline) return;
        if (now < spin_until) {
            __builtin_ia32_pause();
            continue;
        }
        const uint64_t remaining = deadline - now;
        const struct timespec delay = { .tv_nsec = (long)(remaining < 50000ULL ? remaining : 50000ULL) };
        nanosleep(&delay, NULL);
    }
}
