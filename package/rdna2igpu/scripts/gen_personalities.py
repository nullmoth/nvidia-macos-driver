#!/usr/bin/env python3
"""gen_personalities.py - write RDNA2iGPU's Info.plist with copies of Apple's OWN X6000 personalities bound to the
RDNA 2 APU PCI ids (no device-id spoof).

usage: python3 -I gen_personalities.py <prelink_raw.xml> <Info.plist.in> <out Info.plist>

Input = the __PRELINK_INFO XML cut from the Tahoe SystemKernelExtensions.kc (the Navi 22/24 kit's
prelink_raw.xml). Each personality is copied VERBATIM; only these change:
  - IOPCIMatch       -> the APU ids only (Apple's own personalities keep matching Apple's ids)
  - IOPropertyMatch  -> Apple's keys PLUS a NullMoth gate key: HWServices waits for NMRDNA2iGPU-Ready (set after
                        the VBIOS is published from VFCT), the accelerator for NMRDNA2iGPU-HWLibs (set only after
                        every HWLibs site verified and was patched, stage 2). Nothing of Apple's starts early.
  - accelerator      -> IOGVA* video keys dropped: VCN 3.1.x has no Apple engine and the kext releases VCN3.
No framebuffer personality: Apple's DAL has no DCN 3.1 (resource_parse_asic_id returns -1 for families
above 0x8f, measured 0xc0071e3..0xc0071ec) - the display stays on the firmware GOP framebuffer.
"""
import plistlib, sys, copy, os

APU = [0x1681, 0x164E, 0x13C0, 0x1506]   # Rembrandt, Raphael, Granite Ridge, Mendocino (r2i.cpp kChips)

PLAN = [   # (Apple bundle, Apple personality, gate key, new name)
    ('com.apple.kext.AMDRadeonX6000HWServices', 'AMD Radeon X6000 HW Services', 'NMRDNA2iGPU-Ready', 'R2I HW Services'),
    ('com.apple.kext.AMDRadeonX6000', 'AMDNavi23GraphicsAccelerator', 'NMRDNA2iGPU-HWLibs', 'R2I Accelerator (Navi23 class)'),
]

def main(xml, tmpl, out):
    x = open(xml, 'rb').read()
    x = b'<?xml version="1.0" encoding="UTF-8"?><plist version="1.0">' + x[:x.find(b'</plist>')] + b'</plist>'
    src = {k.get('CFBundleIdentifier', ''): k for k in plistlib.loads(x)['_PrelinkInfoDictionary']}
    plist = plistlib.load(open(tmpl, 'rb'))
    pers = plist.setdefault('IOKitPersonalities', {})
    for bundle, name, gate, newname in PLAN:
        p = src.get(bundle, {}).get('IOKitPersonalities', {}).get(name)
        if p is None:
            sys.exit('gen_personalities: %s / %s not in %s - wrong KC?' % (bundle, name, xml))
        q = copy.deepcopy(p)
        q['IOPCIMatch'] = ' '.join('0x%04X1002' % d for d in APU)
        q['CFBundleIdentifier'] = bundle
        pm = q.get('IOPropertyMatch', {})
        if not isinstance(pm, dict):
            sys.exit('gen_personalities: %s IOPropertyMatch is not a dict' % name)
        pm = dict(pm); pm[gate] = True; q['IOPropertyMatch'] = pm
        for k in [k for k in q if k.startswith('IOGVA') or k == 'IODVDBundleName']:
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
