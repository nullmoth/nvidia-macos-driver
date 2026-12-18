#!/usr/bin/env python3
"""GHN-N12 (#687): the in-process LLVM reader runs one library at a time (source arms; the crash itself needs the app)."""
import pathlib, re, sys
S = (pathlib.Path(__file__).resolve().parents[1] / "plugin/NVMTLLibraryLoad.m").read_text()
F = []
def arm(n, ok):
    print(("ok   " if ok else "FAIL ") + n)
    if not ok: F.append(n)

def locked_entry_ok(src):
    """The entry point locks around the unlocked body, and nothing outside it reaches the body or the LLVM entry points."""
    i = src.find("static NSString *nvmtl_air_in_memory(NSData *air) {")
    if i < 0: return False, "no entry point"
    w = src[i:]; w = w[:w.index("\n}\n")]
    if not ("pthread_mutex_lock(&gAirLLVMLock)" in w and "pthread_mutex_unlock(&gAirLLVMLock)" in w
            and w.index("lock(&gAirLLVMLock)") < w.index("nvmtl_air_in_memory_unlocked(air)") < w.index("unlock(&gAirLLVMLock)")):
        return False, "entry point does not lock around the body"
    # call sites of the unlocked body: its definition, its forward declaration, and the one call inside the entry point
    calls = len(re.findall(r"nvmtl_air_in_memory_unlocked\(", src))
    if calls != 3: return False, f"unlocked body referenced {calls} times, want 3 (declaration, call, definition)"
    outside = src.replace(w, "")
    if re.search(r"nvmtl_air_in_memory_unlocked\(air\);", outside): return False, "unlocked body called outside the entry point"
    if len(re.findall(r"[^_\w]nvmtl_air_in_memory\(air\)", src)) != 1: return False, "locked entry point has != 1 caller"
    # any other user of the LLVM pass runner / parser must sit inside the unlocked body (between its definition and the next static)
    d = src.index("static NSString *nvmtl_air_in_memory_unlocked(NSData *air) {")
    body_end = src.index("\n}\n", d)
    for m in re.finditer(r"\bnvLLVM(RunPasses|ParseBitcodeInContext2|PrintModuleToString)\(", src):
        if not (d < m.start() < body_end): return False, f"{m.group(0)} used outside the locked body at offset {m.start()}"
    return True, ""

ok, why = locked_entry_ok(S)
arm("the reader is only reachable through the locked entry point" + ("" if ok else f" ({why})"), ok)
# negative arms: each mutation must be caught
arm("NEG: a second direct call to the unlocked body is caught",
    not locked_entry_ok(S + "\nstatic void x(NSData *a) { nvmtl_air_in_memory_unlocked(a); }\n")[0])
arm("NEG: the caller switched to the unlocked body is caught",
    not locked_entry_ok(S.replace("NSString *memoryIR = nvmtl_air_in_memory(air);", "NSString *memoryIR = nvmtl_air_in_memory_unlocked(air);"))[0])
arm("NEG: removing the lock is caught", not locked_entry_ok(S.replace("pthread_mutex_lock(&gAirLLVMLock);", ""))[0])
arm("NEG: a pass-runner call outside the locked body is caught",
    not locked_entry_ok(S + "\nstatic void y(void *m, void *o) { nvLLVMRunPasses(m, \"x\", NULL, o); }\n")[0])
arm("NEG: a second caller of the locked entry is still one lock, but an unlocked-body call from it is caught",
    not locked_entry_ok(S.replace("NSString *hit = [NSString", "NSString *z = nvmtl_air_in_memory_unlocked(air); NSString *hit = [NSString", 1))[0])
arm("the reader logs enter and leave with size and thread, and whether it waited",
    all(k in S for k in ('library: reader enter', 'library: reader leave', '(waited)', 'pthread_mutex_trylock(&gAirLLVMLock)')))
arm("NEG: without the enter/leave log lines the arm above fails",
    not all(k in S.replace('library: reader enter', '').replace('library: reader leave', '') for k in ('library: reader enter', 'library: reader leave')))
arm("the leave line is written before the lock is released",
    S.index('library: reader leave') < S.index('pthread_mutex_unlock(&gAirLLVMLock)'))
print("FAILED" if F else "all ok"); sys.exit(1 if F else 0)
