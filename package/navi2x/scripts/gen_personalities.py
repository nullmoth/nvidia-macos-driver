#!/usr/bin/env python3
"""gen_personalities.py - write the kext's Info.plist with IOKit personalities that point Apple's OWN
X6000 classes at the real Navi 22 / Navi 24 PCI ids (no device-id spoof).

usage: python3 -I gen_personalities.py <prelink_raw.xml> <Info.plist.in> <out Info.plist>

Input = the __PRELINK_INFO XML cut from the Tahoe SystemKernelExtensions.kc (DESIGN.md section 0); read
with plistlib so <data>/<integer> keep their types. Every personality is copied VERBATIM from Apple's (same IOClass, IOProviderClass,
IOPropertyMatch, IOProbeScore, IOMatchCategory, accelerator keys); only these change:
  - IOPCIMatch      -> the new ids only (Apple's own personalities keep matching Apple's ids)
  - CFBundleIdentifier stays Apple's bundle, so the class is loaded from Apple's kext
  - Navi 24: the IOGVA*Encode* keys are dropped - VCN 3.0.33 has no encoder (linux vcn_v3_0.c:146-149
    sets num_enc_rings = 0 for IP_VERSION(3, 0, 33)).
Sibling choice (DESIGN.md section 3): Navi 22 -> Navi21 classes (DCN 3.0.0, VCN 3.0.0 with encode);
Navi 24 -> Navi23 classes (closest: 2-SE class, DCN 3.0.2 resource).
"""
import plistlib, sys, copy, os

NAVI22 = [0x73C0, 0x73C1, 0x73C3, 0x73DA, 0x73DB, 0x73DC, 0x73DD, 0x73DE, 0x73DF]   # linux amdgpu_drv.c:2186-2194
NAVI24 = [0x7420, 0x7421, 0x7422, 0x7423, 0x7424, 0x743F]                          # linux amdgpu_drv.c:2226-2231

def ids(lst):
    return ' '.join('0x%04X1002' % d for d in lst)

# (Apple bundle, Apple personality name, which new ids, new personality name)
PLAN = [
    ('com.apple.kext.AMDRadeonX6000HWServices', 'AMD Radeon X6000 HW Services', NAVI22 + NAVI24, 'NV2X HW Services'),
    ('com.apple.kext.AMDRadeonX6000Framebuffer', 'AMDGPUWrangler', NAVI22 + NAVI24, 'NV2X Wrangler'),
    ('com.apple.kext.AMDRadeonX6000Framebuffer', 'AMDRadeonNavi21Controller', NAVI22, 'NV22 Controller (Navi21 class)'),
    ('com.apple.kext.AMDRadeonX6000Framebuffer', 'AMDRadeonNavi23Controller', NAVI24, 'NV24 Controller (Navi23 class)'),
    ('com.apple.kext.AMDRadeonX6000', 'AMDNavi21GraphicsAccelerator', NAVI22, 'NV22 Accelerator (Navi21 class)'),
    ('com.apple.kext.AMDRadeonX6000', 'AMDNavi23GraphicsAccelerator', NAVI24, 'NV24 Accelerator (Navi23 class)'),
]

def main(js, tmpl, out):
    x = open(js, 'rb').read()
    x = b'<?xml version="1.0" encoding="UTF-8"?><plist version="1.0">' + x[:x.find(b'</plist>')] + b'</plist>'
    src = {k.get('CFBundleIdentifier', ''): k for k in plistlib.loads(x)['_PrelinkInfoDictionary']}
    plist = plistlib.load(open(tmpl, 'rb'))
    pers = plist.setdefault('IOKitPersonalities', {})
    for bundle, name, newids, newname in PLAN:
        p = src.get(bundle, {}).get('IOKitPersonalities', {}).get(name)
        if p is None:   # fail loud: a renamed Apple personality means the KC is not the one measured
            sys.exit('gen_personalities: %s / %s not in %s - wrong KC?' % (bundle, name, js))
        q = copy.deepcopy(p)
        q['IOPCIMatch'] = ids(newids)
        q['CFBundleIdentifier'] = bundle
        if newids is NAVI24:
            for k in [k for k in q if 'Encode' in k]:
                del q[k]
        pers[newname] = q
    with open(out + '.tmp', 'wb') as f:
        plistlib.dump(plist, f)
    os.replace(out + '.tmp', out)
    print('gen_personalities: %d personalities written to %s' % (len(PLAN), out))

if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
