#!/usr/bin/env python3
"""Compile the plugin's live function-constant cache path with a counted translator. No GPU needed."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "plugin/NVMTLLibraryLoad.m").read_text()
first = source.index("static BOOL nvmtl_is_spirv(")
memo = source[first:source.index("static BOOL nvmtl_air_unroll_wanted(", first)]
start = source.index("\n}", source.index("static BOOL nvmtl_fcwarm_join(")) + 2
cache = source[start:source.index("static int nvmtl_reflect_air(", start)]

program = r'''
#import <Foundation/Foundation.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s\n", #x); exit(1); } } while (0)
#define nvlog(...) ((void)0)
#define NVMTL_FCWARM_RECORD_MS 100
#define NVMTL_FCWARM_JOIN_SEC 15
#define NVMTLAirDigest NSString
#define nvmtl_xlate_ready() YES
#define nvmtl_air_state(ll) (ll)
#define nvmtl_spvcache_memo_key_air(ad,json,stage) [ad stringByAppendingString:[json base64EncodedStringWithOptions:0]]
#define nvmtl_spvcache_path_air(ad,json,stage) (disk ? nvmtl_spvcache_memo_key_air(ad,json,stage) : nil)
#define nvmtl_fcwarm_kick(...) ((void)0)
#define nvmtl_fcwarm_join(path) NO
#define nvmtl_fcwarm_on() NO
#define nvmtl_fcwarm_record(...) ((void)0)
#define nvmtl_cache_touch(...) ((void)0)
#define nvmtl_fc_note_lookup() ((void)0)
#define nvmtl_cache_io(job) (job)()
static os_unfair_lock gFcWarmLock __attribute__((unused)) = OS_UNFAIR_LOCK_INIT;
static _Atomic unsigned gFcHit, gFcMemoHit, gFcMiss, gFcStored, calls;
static BOOL disk, stale, failFirst, timeout, stopFirst;
static dispatch_semaphore_t entered, releaseOwner, peer;
''' + memo + r'''
static NSData *module(uint32_t value) {
    uint32_t words[] = {0x07230203, value, 0, 0, 0};
    return [NSData dataWithBytes:words length:sizeof words];
}
static int nvmtl_cache_write(NSString *path, NSData *data) { return !path || !data; }
static NSData *nvmtl_cache_read(NSString *path) {
    if (stale) [nvmtl_memo() setObject:module(93) forKey:path];
    return nil;
}
static NSData *nvmtl_translate_with_fc(NSString *air, NSString *stage, const uint32_t *idx, const uint32_t *sz,
                                      const uint8_t *const *p, size_t n, NSString **err) {
    CHECK(air && stage && n == 1 && *idx == 0 && *sz == 1);
    unsigned first = !atomic_fetch_add(&calls, 1);
    if (!first && **p == 7 && stopFirst) dispatch_semaphore_signal(peer); // unpatched peer translates too
    if (first && stopFirst) {
        dispatch_semaphore_signal(entered);
        dispatch_semaphore_wait(releaseOwner, DISPATCH_TIME_FOREVER);
    }
    if (first && failFirst) { *err = @"first refusal"; return nil; }
    return module(**p);
}
// Signal that the peer really found the live job. Force the timeout arm without sleeping.
static long __attribute__((unused)) observe_wait(dispatch_group_t group, dispatch_time_t limit) {
    CHECK(limit != DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(peer);
    return dispatch_group_wait(group, timeout ? DISPATCH_TIME_NOW : limit);
}
#define dispatch_group_wait observe_wait
''' + cache + r'''
#undef dispatch_group_wait
static NSData *ask(uint8_t value, NSString **err) {
    uint32_t idx = 0, size = 1; const uint8_t *payload = &value;
    return nvmtl_translate_with_fc_cached(@"air", @"kernel", @"paint", @{@"0": @[@(value)]},
                                          &idx, &size, &payload, 1, err);
}
static void together(BOOL files, BOOL fail, BOOL expire) {
    [nvmtl_memo() removeAllObjects];
    calls = gFcStored = 0; disk = files; failFirst = fail; timeout = expire; stopFirst = YES;
    entered = dispatch_semaphore_create(0); releaseOwner = dispatch_semaphore_create(0); peer = dispatch_semaphore_create(0);
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    __block NSData *a, *b; __block NSString *why;
    dispatch_group_async(group, q, ^{ @autoreleasepool { NSString *e = nil; a = ask(7, &e); why = e; } });
    CHECK(!dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC)));
    dispatch_group_async(group, q, ^{ @autoreleasepool {
        NSString *e = nil; b = ask(7, &e); CHECK(!e); dispatch_semaphore_signal(finished);
    }});
    CHECK(!dispatch_semaphore_wait(peer, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC)));
    if (expire) CHECK(!dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC)));
    NSString *e = nil;
    CHECK([ask(8, &e) isEqual:module(8)] && !e); // unrelated constants progress before 7 is released
    dispatch_semaphore_signal(releaseOwner);
    CHECK(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC)));
    CHECK(fail ? !a && [why isEqual:@"first refusal"] : [a isEqual:module(7)] && !why);
    CHECK(calls == (fail || expire ? 3u : 2u));
    CHECK([b isEqual:module(7)] && (fail || expire || a == b));
    CHECK(gFcStored == (disk ? (expire ? 3u : 2u) : 0u));
    CHECK([ask(7, &e) isEqual:b] && calls == (fail || expire ? 3u : 2u));
}
int main(void) { @autoreleasepool {
    alarm(20); unsetenv("NVMTL_FCCACHE_OFF");
    together(YES, NO, NO); together(NO, NO, NO); together(YES, YES, NO); together(YES, NO, YES);
    [nvmtl_memo() removeAllObjects];
    calls = 0; stopFirst = NO; stale = YES; NSString *e = nil;
    CHECK([ask(93, &e) isEqual:module(93)] && !calls); // owner rechecks after a stale miss
    stale = NO; setenv("NVMTL_FCCACHE_OFF", "1", 1);
    CHECK(ask(93, &e) && ask(93, &e) && calls == 2);
    puts("PASS concurrent constants, independent keys, no folder, retry, timeout, stale miss and bypass");
    return 0;
}}
'''
with tempfile.TemporaryDirectory() as directory:
    exe = Path(directory) / "fc"
    subprocess.run(["xcrun", "clang", "-x", "objective-c", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
                    "-", "-framework", "Foundation", "-o", str(exe)], input=program, text=True, check=True)
    subprocess.run([str(exe)], timeout=25, check=True)
