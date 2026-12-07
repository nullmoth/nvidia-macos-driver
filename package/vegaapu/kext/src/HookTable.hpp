// HookTable.hpp - every place NMVegaAPU touches Apple's Tahoe 26.7.1 AMD Vega stack.
//
// Rule: a site is used ONLY if the 16 bytes at the symbol Lilu resolves equal `expect` (measured offline from the
// 26.7.1 SystemKernelExtensions.kc, prologues.tsv). Verification is per kext and all-or-nothing: one unresolved
// symbol or one byte mismatch in a kext = nothing in that kext is routed.
//
// Kinds:
//   Route    - replace the function body with ours (no trampoline to the original).
//   Observe  - wrap: call the original through Lilu's trampoline, log, return its result unchanged.
//   Verify   - checked and logged only (documents that the site was examined and needs no change).
//   Failsafe - routed ONLY when the Route/Observe set of the same kext failed verification: it makes Apple's
//              accelerator refuse to start on an APU, so a half-patched stack never touches the GPU.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace nmvega {

enum class HookKind : uint8_t { Route, Observe, Verify, Failsafe };

struct HookSpec {
    const char *bundle;        // kext the symbol lives in
    const char *symbol;        // exact mangled symbol (nm of the extracted kext)
    uint64_t    kcAddr;        // address in the 26.7.1 KC (logs and offline cross-check only, never used to patch)
    uint8_t     expect[16];    // first 16 bytes, prologues.tsv
    HookKind    kind;
    void       *replacement;   // Route/Observe/Failsafe target, nullptr for Verify
    uint64_t   *orig;          // Observe/Failsafe: Lilu fills it with a callable trampoline; nullptr otherwise
    const char *why;
};

extern HookSpec     gHooks[];
extern const size_t gHookCount;

extern const char kBundleX5000[];
extern const char kBundleHWServices[];
extern const char kBundleHWLibs[];

} // namespace nmvega
