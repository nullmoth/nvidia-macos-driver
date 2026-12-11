#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
fb = (root / 'kexts/NVRMFB/fb/nvrm-fb.cpp').read_text()

assert 'fHdrWant || (gTenBit && !fSdrRgbLimited)' in fb
assert 'gTenBit && !fHdrWant && !gColorBpc && gColorFormat == (int)kNvrmColorFormatAuto' in fb
assert 'nvrmOffer10Bpc(gTenBit && !fSdrRgbLimited, gHdrOn, fHdrCapable)' in fb
assert fb.count('fSdrRgbLimited = false;') >= 2

source = r'''
#include "kexts/NVRMFB/fb/nvrm-sdr-depth.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <vector>
static void fix(unsigned char *b) {
    unsigned sum = 0;
    for (int i = 0; i < 127; ++i) sum += b[i];
    b[127] = (unsigned char)(-sum);
}
int main(int argc, char **argv) {
    unsigned char b[256] = {0,255,255,255,255,255,255,0};
    b[18] = 1; b[19] = 4; b[20] = 0xa5; fix(b);
    assert(nvrmSdrRgbLimited(b, 128));
    for (unsigned i = 0; i < 128; ++i) assert(!nvrmSdrRgbLimited(b, i));
    for (auto input : {0xb5,0x85,0xa0,0x25}) {
        b[20] = input; fix(b); assert(!nvrmSdrRgbLimited(b, 128));
    }
    b[19] = 3; b[20] = 0x80; b[126] = 1; fix(b);
    auto c = b + 128;
    c[0] = 2; c[1] = 3; c[2] = 11; c[4] = 0x66; c[5] = 3; c[6] = 12; fix(c);
    assert(nvrmSdrRgbLimited(b, 256) && !nvrmSdrRgbLimited(b, 128));
    c[127] ^= 1; assert(!nvrmSdrRgbLimited(b, 256));
    for (auto dc : {16,32,64}) {
        c[10] = dc; fix(c); assert(!nvrmSdrRgbLimited(b, 256));
    }
    c[10] = 0; c[2] = 10; fix(c); assert(!nvrmSdrRgbLimited(b, 256));
    c[2] = 13; c[11] = 0xe1; c[12] = 6; fix(c); assert(!nvrmSdrRgbLimited(b, 256));
    c[0] = 0x70; fix(c); assert(!nvrmSdrRgbLimited(b, 256));
    for (int i = 1; i < argc; ++i) {
        std::ifstream f(argv[i], std::ios::binary);
        std::vector<unsigned char> data((std::istreambuf_iterator<char>(f)), {});
        assert(nvrmSdrRgbLimited(data.data(), data.size()));
    }
}
'''

with tempfile.TemporaryDirectory() as tmp:
    source_path = Path(tmp) / 'sdr.cpp'
    source_path.write_text(source)
    binary = Path(tmp) / 'sdr'
    subprocess.run([
        'clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-I', str(root), str(source_path), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)

print('PASS: SDR RGB10 is suppressed only for an explicit limited sink')
