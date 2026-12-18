// Which NVENC engine a new encode session opens first, and what is remembered when an engine cannot be opened.
// A card can have one NVENC, and it is not always instance 0: floor-swept boards keep a single engine that the
// resource manager numbers 1, so asking it for engine 0 fails at the channel allocation (object not found).
// Pure, so tools/test_nvencvt_engine_fallback.py runs it on the host.
#ifndef NVENCVT_ENGINE_H
#define NVENCVT_ENGINE_H

// use[e]: active sessions on engine e in this process. failed[e]: engine e could not be opened while the other one could.
// The engine with fewer sessions wins (a second session runs on the other engine in parallel); an engine known to be
// unusable is never chosen while the other one is not.
static inline int nvencvt_engine_choose(const int use[2], const int failed[2])
{
    if (failed[0] && !failed[1]) return 1;
    if (failed[1] && !failed[0]) return 0;
    return use[1] < use[0] ? 1 : 0;
}

#endif
