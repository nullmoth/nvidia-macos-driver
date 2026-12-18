// nvdec_class.h: which NVDEC classes the AV1 and VP9 decoders accept. Pure functions (tools/test_nvdec_class.py builds them
// on a host).
//
// GA10x (0xc7b0) and Ada (0xc9b0) have AV1 and are measured. Blackwell's class 0xcfb0 is public only as a number: its methods
// are in no public header, and the AV1 and VP9 picture setups here are written for the older classes. So Blackwell is
// accepted only when the user opts in (NVENCVT_BLACKWELL_AV1DEC=1), and the decoded planes are then read in Blackwell's
// block layout (blocklinear.h), not Turing's.
#pragma once
#define NVDEC_CLASS_GA10X 0xc7b0u
#define NVDEC_CLASS_ADA 0xc9b0u
#define NVDEC_CLASS_BLACKWELL 0xcfb0u
static inline int nvdec_class_blackwell(unsigned cls) { return cls == NVDEC_CLASS_BLACKWELL; }
// NVENCVT_BLACKWELL_AV1DEC: on for any value except unset, empty and "0" (it was on for "0" too, so =0 could not turn it off)
static inline int nvdec_blackwell_optin(const char *v) { return v && v[0] && !(v[0] == '0' && !v[1]); }
// does this NVDEC class decode AV1 (and, with it, run the VP9 setup this library has)
static inline int nvdec_class_av1(unsigned cls, int blackwellOptIn)
{
    return cls == NVDEC_CLASS_GA10X || cls == NVDEC_CLASS_ADA || (blackwellOptIn && cls == NVDEC_CLASS_BLACKWELL);
}
