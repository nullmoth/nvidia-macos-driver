#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'kexts/NVRM/nvrm_kapi_fields.c').read_text()
begin = source.index('unsigned int nvrm_kapi_link_bpc(')
readback = source[begin:source.index('\n}', begin) + 2]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()

assert fb.count('removeProperty("NVRMLastModeLinkBpc");') >= 5
assert 'nvReadLinkBpc' in fb
assert 'NVRMLastModeLinkBpc' in fb

fixture = r'''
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

with tempfile.TemporaryDirectory() as tmp:
    source_path = Path(tmp) / 'link.c'
    source_path.write_text(fixture)
    binary = Path(tmp) / 'link'
    subprocess.run([
        'clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', str(source_path), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)

print('PASS: NVKMS link BPC readback rejects invalid depth and head changes')
