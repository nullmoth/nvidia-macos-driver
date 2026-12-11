#!/usr/bin/env python3
"""Exercise the SDR sink guard and the mode-time NVKMS readback without a GPU."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / 'kexts/NVRM/nvrm_kapi_fields.c').read_text()
begin = src.index('unsigned int nvrm_kapi_link_bpc(')
readback = src[begin:src.index('\n}', begin) + 2]
mock = r'''
#include <assert.h>
struct NvKmsKapiDevice { unsigned pKmsOpen, hKmsDevice, hKmsDisp; };
struct NvKmsGetDpyAttributeParams {
    struct { unsigned deviceHandle, dispHandle, dpyId, attribute; } request;
    struct { long long value; } reply;
};
enum { NVKMS_KAPI_MAX_HEADS=4, NVKMS_IOCTL_GET_DPY_ATTRIBUTE,
       NV_KMS_DPY_ATTRIBUTE_CURRENT_COLOR_BPC, NV_KMS_DPY_ATTRIBUTE_HEAD };
#define nvNvU32ToDpyId(x) (x)
static unsigned calls, failAt, changedAt, value;
static int nvkms_ioctl_from_kapi_try_pmlock(unsigned open, unsigned cmd,
    struct NvKmsGetDpyAttributeParams *a, unsigned long size) {
    assert(open==11 && cmd==NVKMS_IOCTL_GET_DPY_ATTRIBUTE && size==sizeof(*a));
    assert(a->request.deviceHandle==12 && a->request.dispHandle==13 && a->request.dpyId==16);
    assert(++calls<=3 && a->request.attribute==(calls==2 ?
        NV_KMS_DPY_ATTRIBUTE_CURRENT_COLOR_BPC : NV_KMS_DPY_ATTRIBUTE_HEAD));
    a->reply.value = calls==2 ? value : (calls==changedAt ? 0 : 1);
    return calls!=failAt;
}
''' + readback + r'''
int main(void) {
    const struct NvKmsKapiDevice d = {11,12,13};
    assert(!nvrm_kapi_link_bpc(0,16,1) && !nvrm_kapi_link_bpc(&d,16,4) && !calls);
    for (value=0; value<=16; ++value) {
        calls=0;
        unsigned expected=(value==6 || value==8 || value==10 || value==12) ? value : 0;
        assert(nvrm_kapi_link_bpc(&d,16,1)==expected);
        if (expected) assert(calls==3);
    }
    value=10;
    for (failAt=1; failAt<=3; ++failAt) {
        calls=0; assert(!nvrm_kapi_link_bpc(&d,16,1) && calls==failAt);
    }
    for (changedAt=1; changedAt<=3; changedAt+=2) {
        calls=0; assert(!nvrm_kapi_link_bpc(&d,16,1) && calls==changedAt);
    }
}
'''
edid = r'''
#include "kexts/NVRMFB/fb/nvrm-sdr-depth.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <vector>
void fix(unsigned char *b) {
    unsigned sum=0;
    for (int i=0;i<127;++i) sum+=b[i];
    b[127]=(unsigned char)(-sum);
}
int main(int argc, char **argv) {
    unsigned char b[256]={0,255,255,255,255,255,255,0};
    b[18]=1; b[19]=4; b[20]=0xa5; fix(b);
    assert(nvrmSdrRgbLimited(b,128));
    for (unsigned i=0;i<128;++i) assert(!nvrmSdrRgbLimited(b,i));
    for (auto input : {0xb5,0x85,0xa0,0x25}) {
        b[20]=input; fix(b); assert(!nvrmSdrRgbLimited(b,128));
    }
    b[19]=3; b[20]=0x80; b[126]=1; fix(b);
    auto c=b+128;
    c[0]=2; c[1]=3; c[2]=11; c[4]=0x66; c[5]=3; c[6]=12; fix(c);
    assert(nvrmSdrRgbLimited(b,256) && !nvrmSdrRgbLimited(b,128));
    c[127]^=1; assert(!nvrmSdrRgbLimited(b,256));
    for (auto dc : {16,32,64}) {
        c[10]=dc; fix(c); assert(!nvrmSdrRgbLimited(b,256));
    }
    c[10]=0; c[2]=10; fix(c); assert(!nvrmSdrRgbLimited(b,256));
    c[2]=13; c[11]=0xe1; c[12]=6; fix(c); assert(!nvrmSdrRgbLimited(b,256));
    c[0]=0x70; fix(c); assert(!nvrmSdrRgbLimited(b,256));
    for (int i=1;i<argc;++i) {
        std::ifstream f(argv[i],std::ios::binary);
        std::vector<unsigned char> data((std::istreambuf_iterator<char>(f)), {});
        assert(nvrmSdrRgbLimited(data.data(), data.size()));
    }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    for name, body, cc, std, args in [
            ('read.c', mock, 'clang', 'c11', []),
            ('edid.cpp', edid, 'clang++', 'c++17', sys.argv[1:])]:
        source = Path(tmp) / name
        source.write_text(body)
        out = source.with_suffix('')
        subprocess.run([cc, '-std='+std, '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-I', root, source, '-o', out], check=True)
        subprocess.run([out, *args], check=True)
print('PASS: link BPC, head reassignment, SDR EDID and', len(sys.argv)-1, 'captured sinks')
