#!/usr/bin/env python3
"""unslide.py <cache> <cache.map> <image path in cache> <dsc-extracted file> <out>

Turn one dylib/bundle extracted from an x86_64 dyld shared cache (slide info v2, macOS 11) back into a
stand-alone Mach-O that dyld can load outside the cache:
  - segments re-ordered by address and page-aligned (padding in the file), TEXT->DATA distances unchanged, so code
    is byte-identical;
  - every pointer slot the cache's slide info marks becomes a rebase (own target), a bind (exported symbol of another
    image, with addend) or a rebase to a copied string (selector / name strings the cache moved into libobjc);
  - Objective-C metadata the cache marked as pre-optimised is put back into the on-disk form the runtime fixes up
    itself (method lists, protocols, image info), and canonical protocol pointers go to the image's own copies.
Every slot is accounted for; anything unresolved is listed and the tool exits 1 without writing.
"""
import bisect
import glob
import collections
import mmap
import struct
import sys

PAGE = 0x1000


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7f
        n >>= 7
        out.append(b | (0x80 if n else 0))
        if not n:
            return bytes(out)


def sleb(n):
    out = bytearray()
    while True:
        b = n & 0x7f
        n >>= 7
        done = (n == 0 and not b & 0x40) or (n == -1 and b & 0x40)
        out.append(b | (0 if done else 0x80))
        if done:
            return bytes(out)


def rd_uleb(buf, o):
    r = s = 0
    while True:
        b = buf[o]
        o += 1
        r |= (b & 0x7f) << s
        s += 7
        if not b & 0x80:
            return r, o


class Cache:
    """One x86_64 shared cache: a single file (macOS 11) or a main file plus .1 .. .N sub-caches (macOS 12).
    Every read goes by unslid address. Image segment ranges come from the .map file when given, else from the
    images' own load commands."""

    def __init__(self, path, mapf):
        self.mm = []
        self.maps = []  # (addr, size, file index, file offset, slide info offset, slide info size)
        files = [path] + sorted(glob.glob(path + '.[0-9]*'), key=lambda p: int(p.rsplit('.', 1)[1]))
        for fi, p in enumerate(files):
            f = open(p, 'rb')
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            self.mm.append(m)
            assert struct.unpack_from('<I', m, 16)[0] >= 0x140, 'needs mappingWithSlide header (macOS 11+)'
            off, cnt = struct.unpack_from('<II', m, 0x138)
            for i in range(cnt):
                a, s, fo, sio, sis = struct.unpack_from('<QQQQQ', m, off + 56 * i)
                self.maps.append((a, s, fi, fo, sio, sis))
        self.imgs = []
        if mapf != '-':
            cur = None
            for line in open(mapf):
                if line.startswith('/'):
                    cur = line.strip()
                elif cur and '->' in line:
                    p = line.split()
                    self.imgs.append((int(p[1], 16), int(p[3], 16), p[0], cur))
        else:
            m = self.mm[0]
            io, ic = struct.unpack_from('<II', m, 0x1c0) if struct.unpack_from('<I', m, 16)[0] > 0x1c0 else (0, 0)
            if not ic:
                io, ic = struct.unpack_from('<II', m, 24)
            for i in range(ic):
                addr, _, _, po = struct.unpack_from('<QQQI', m, io + 32 * i)
                name = m[po:m.find(b'\0', po)].decode()
                for sname, va, vs in self.segments(addr):
                    self.imgs.append((va, va + vs, sname, name))
        self.imgs.sort()
        self.starts = [a for a, _, _, _ in self.imgs]
        self.exports = {}

    def loc(self, a):
        for addr, size, fi, fo, _, _ in self.maps:
            if addr <= a < addr + size:
                return self.mm[fi], fo + a - addr
        raise KeyError(hex(a))

    def read(self, a, n):
        m, o = self.loc(a)
        return m[o:o + n]

    def u64(self, a):
        m, o = self.loc(a)
        return struct.unpack_from('<Q', m, o)[0]

    def u32(self, a):
        m, o = self.loc(a)
        return struct.unpack_from('<I', m, o)[0]

    def cstr(self, a):
        m, o = self.loc(a)
        return m[o:m.find(b'\0', o)]

    def segments(self, hdr):
        m, h = self.loc(hdr)
        ncmds = struct.unpack_from('<I', m, h + 16)[0]
        o = h + 32
        out = []
        for _ in range(ncmds):
            cmd, sz = struct.unpack_from('<II', m, o)
            if cmd == 0x19:
                out.append((m[o + 8:o + 24].rstrip(b'\0').decode(),) + struct.unpack_from('<QQ', m, o + 24))
            o += sz
        return out

    def who(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        if i >= 0 and self.imgs[i][0] <= a < self.imgs[i][1]:
            return self.imgs[i][3], self.imgs[i][2]
        return None, None

    def text_base(self, path):
        return next(a for a, _, s, p in self.imgs if p == path and s == '__TEXT')

    def slots(self, lo, hi):
        """(address, decoded target) for every pointer the slide info marks in [lo, hi)."""
        out = []
        for addr, size, fi, fo, sio, sis in self.maps:
            if not sis or not (addr <= lo < addr + size):
                continue
            m = self.mm[fi]
            ver, psz, pso, psc, peo, pec = struct.unpack_from('<6I', m, sio)
            dmask, vadd = struct.unpack_from('<QQ', m, sio + 24)
            assert ver == 2, f'slide info v{ver} not handled'
            shift = (dmask & -dmask).bit_length() - 1 - 2
            for pg in range((lo - addr) // psz, (min(hi, addr + size) - addr + psz - 1) // psz):
                st = struct.unpack_from('<H', m, sio + pso + 2 * pg)[0]
                if st == 0x4000:
                    continue
                chains = []
                if st & 0x8000:
                    j = st & 0x3fff
                    while True:
                        e = struct.unpack_from('<H', m, sio + peo + 2 * j)[0]
                        chains.append(e & 0x3fff)
                        j += 1
                        if e & 0x8000:
                            break
                else:
                    chains = [st]
                for c in chains:
                    o = c * 4
                    while True:
                        raw = struct.unpack_from('<Q', m, fo + pg * psz + o)[0]
                        delta = (raw & dmask) >> shift
                        val = raw & ~dmask
                        va = addr + pg * psz + o
                        if lo <= va < hi:
                            out.append((va, val + vadd if val else 0))
                        if not delta:
                            break
                        o += delta
        return out

    def export_map(self, path):
        """address -> name for every symbol the cache image exports (its own export trie, read by address)."""
        if path in self.exports:
            return self.exports[path]
        base = self.text_base(path)
        m, h = self.loc(base)
        ncmds = struct.unpack_from('<I', m, h + 16)[0]
        o = h + 32
        toff = tsize = 0
        le = None
        for _ in range(ncmds):
            cmd, sz = struct.unpack_from('<II', m, o)
            if cmd == 0x19 and m[o + 8:o + 24].rstrip(b'\0') == b'__LINKEDIT':
                lva, _, lfo = struct.unpack_from('<QQQ', m, o + 24)
                le = (lva, lfo)
            elif cmd == 0x80000022:
                toff, tsize = struct.unpack_from('<II', m, o + 40)
            elif cmd == 0x80000033:
                toff, tsize = struct.unpack_from('<II', m, o + 8)
            o += sz
        res = {}
        if tsize:
            buf = self.read(le[0] + toff - le[1], tsize)
            stack = [(0, b'')]
            while stack:
                node, pre = stack.pop()
                ts, p = rd_uleb(buf, node)
                if ts:
                    flags, q = rd_uleb(buf, p)
                    if not flags & 0x08:
                        a, q = rd_uleb(buf, q)
                        res.setdefault(base + a, pre.decode())
                p += ts
                n = buf[p]
                p += 1
                for _ in range(n):
                    e = buf.index(b'\0', p)
                    edge = buf[p:e]
                    child, p = rd_uleb(buf, e + 1)
                    stack.append((child, pre + edge))
        keys = sorted(res)
        self.exports[path] = (res, keys)
        return self.exports[path]


def image_from_cache(C, path):
    """The image as a stand-alone byte buffer read straight from the cache: its TEXT segment (header and load
    commands included) followed by its own symbol table, string table, indirect symbols, function starts and
    export trie copied out of the shared LINKEDIT, with the load commands pointed at those copies. Same result on
    every Mac, no dependence on the system's cache extractor."""
    tva = C.text_base(path)
    ncmds, sizeofcmds = struct.unpack('<II', C.read(tva + 16, 8))
    hdr = C.read(tva, 32 + sizeofcmds)
    tfs = None
    le = None
    o = 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', hdr, o)
        if cmd == 0x19:
            nm = hdr[o + 8:o + 24].rstrip(b'\0')
            va, vs, fo, fs = struct.unpack_from('<4Q', hdr, o + 24)
            if nm == b'__TEXT':
                tfs = fs
            elif nm == b'__LINKEDIT':
                le = (va, fo)
        o += sz
    buf = bytearray(C.read(tva, tfs))
    lea = lambda off: le[0] + off - le[1]

    def add(data):
        buf.extend(bytes((-len(buf)) % 8))
        at = len(buf)
        buf.extend(data)
        return at

    o = 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', buf, o)
        if cmd == 0x19:
            nsec = struct.unpack_from('<I', buf, o + 64)[0]
            if buf[o + 8:o + 24].rstrip(b'\0') == b'__TEXT':
                struct.pack_into('<Q', buf, o + 40, 0)  # file offset of TEXT = 0 in the stand-alone file
                for j in range(nsec):
                    s0 = o + 72 + 80 * j
                    a = struct.unpack_from('<Q', buf, s0 + 32)[0]
                    if struct.unpack_from('<I', buf, s0 + 48)[0]:
                        struct.pack_into('<I', buf, s0 + 48, a - tva)
        o += sz
    o = 32
    symtab = dysym = None
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', buf, o)
        if cmd == 0x2:
            symtab = o
        elif cmd == 0xb:
            dysym = o
        elif cmd in (0x26, 0x29):  # function starts, data in code
            off, size = struct.unpack_from('<II', buf, o + 8)
            struct.pack_into('<I', buf, o + 8, add(C.read(lea(off), size)) if size else 0)
        elif cmd == 0x80000033:
            off, size = struct.unpack_from('<II', buf, o + 8)
            struct.pack_into('<I', buf, o + 8, add(C.read(lea(off), size)) if size else 0)
        elif cmd == 0x80000022:
            v = list(struct.unpack_from('<10I', buf, o + 8))
            v[8] = add(C.read(lea(v[8]), v[9])) if v[9] else 0
            for k in (0, 2, 4, 6):
                v[k] = 0
                v[k + 1] = 0
            struct.pack_into('<10I', buf, o + 8, *v)
        o += sz
    symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', buf, symtab + 8)
    raw = C.read(lea(symoff), 16 * nsyms)
    strs = bytearray(b'\0')
    syms = bytearray()
    for i in range(nsyms):
        strx, = struct.unpack_from('<I', raw, 16 * i)
        name = C.cstr(lea(stroff) + strx)
        syms += struct.pack('<I', len(strs)) + raw[16 * i + 4:16 * i + 16]
        strs += name + b'\0'
    so = add(syms)
    st = add(strs)
    struct.pack_into('<4I', buf, symtab + 8, so, nsyms, st, len(strs))
    d = list(struct.unpack_from('<18I', buf, dysym + 8))
    d[12] = add(C.read(lea(d[12]), 4 * d[13])) if d[13] else 0
    struct.pack_into('<18I', buf, dysym + 8, *d)
    return buf


def main():
    cache_p, map_p, img_path, ext_p, out_p = sys.argv[1:6]
    C = Cache(cache_p, map_p)
    ext = bytearray(open(ext_p, 'rb').read()) if ext_p != '-' else image_from_cache(C, img_path)
    magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<8I', ext, 0)
    assert magic == 0xfeedfacf

    # ---- load commands of the extracted file
    cmds = []
    o = 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', ext, o)
        cmds.append((cmd, bytes(ext[o:o + sz])))
        o += sz
    segs = {}
    for cmd, b in cmds:
        if cmd == 0x19:
            name = b[8:24].rstrip(b'\0').decode()
            va, vs, fo, fs, mp, ip, ns, fl = struct.unpack_from('<4Q4I', b, 24)
            secs = []
            for j in range(ns):
                s = 72 + 80 * j
                secs.append(bytearray(b[s:s + 80]))
            segs[name] = dict(va=va, vs=vs, fo=fo, fs=fs, mp=mp, ip=ip, fl=fl, secs=secs)
    text, link = segs['__TEXT'], segs['__LINKEDIT']
    datas = sorted((n for n in segs if n not in ('__TEXT', '__LINKEDIT')), key=lambda n: segs[n]['va'])

    def sec_of(va):
        for n in datas:
            for s in segs[n]['secs']:
                a, z = struct.unpack_from('<QQ', s, 32)
                if a <= va < a + z:
                    return s[0:16].rstrip(b'\0').decode(), s
        return None, None

    # ---- symbol tables of the extracted file (names for GOT / lazy pointer slots)
    lc = {cmd: b for cmd, b in cmds}
    symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', lc[0x2], 8)
    dys = struct.unpack_from('<18I', lc[0xb], 8)
    indoff, nind = dys[12], dys[13]

    def symname(i):
        n_strx = struct.unpack_from('<I', ext, symoff + 16 * i)[0]
        e = ext.index(b'\0', stroff + n_strx)
        return ext[stroff + n_strx:e].decode()

    slotname, slotord = {}, {}
    # two-level binds: ordinal = position in this image's dependency list (a flat lookup cannot see libraries
    # loaded RTLD_LOCAL, measured: the AIR plugin missed libLLVM symbols that way)
    deps = []
    for cmd, b in cmds:
        if cmd in (0xc, 0x80000018, 0x8000001f, 0x80000023):
            no = struct.unpack_from('<I', b, 8)[0]
            deps.append(b[no:b.index(b'\0', no)].decode())

    def ordinal(path):
        if path in deps:
            return deps.index(path) + 1
        if path and path.startswith('/usr/lib/system/') and '/usr/lib/libSystem.B.dylib' in deps:
            return deps.index('/usr/lib/libSystem.B.dylib') + 1
        return -2  # flat lookup, last resort
    for n in datas:
        for s in segs[n]['secs']:
            typ = struct.unpack_from('<I', s, 64)[0] & 0xff
            if typ in (6, 7):  # non-lazy / lazy symbol pointers
                a, z = struct.unpack_from('<QQ', s, 32)
                r1 = struct.unpack_from('<I', s, 68)[0]
                for k in range(z // 8):
                    idx = struct.unpack_from('<I', ext, indoff + 4 * (r1 + k))[0]
                    if idx & 0xC0000000:
                        continue
                    slotname[a + 8 * k] = symname(idx)
                    slotord[a + 8 * k] = (struct.unpack_from('<H', ext, symoff + 16 * idx + 6)[0] >> 8) & 0xff

    # ---- new layout: TEXT unchanged, then each data segment rounded to pages, then new string segment, LINKEDIT
    lay = []
    fcur = text['fo'] + text['fs']
    for n in datas:
        sg = segs[n]
        nva = sg['va'] & ~(PAGE - 1)
        pad = sg['va'] - nva
        # macOS 26 dyld reads sections at (vmaddr - TEXT vmaddr) from the start of the image before every segment
        # is placed (measured: a plain clang dylib with -segaddr gaps segfaults in hasSwiftOrObjC), so file
        # offsets mirror VM offsets; the gaps are holes in a sparse file and take no disk space.
        fcur = nva - text['va']
        nfs = (pad + sg['fs'] + PAGE - 1) & ~(PAGE - 1)
        nvs = (pad + sg['vs'] + PAGE - 1) & ~(PAGE - 1)
        lay.append(dict(name=n, va=nva, vs=nvs, fo=fcur, fs=nfs))
        fcur += nfs
    last_end = max(l['va'] + l['vs'] for l in lay)
    for i in range(len(lay) - 1):
        assert lay[i]['va'] + lay[i]['vs'] <= lay[i + 1]['va'], 'segments overlap after rounding'
    strseg = dict(name='__OBJC_STRS', va=last_end, fo=last_end - text['va'])

    # data bytes come from the cache (exact cache contents), indexed by address
    region = {}
    for l in lay:
        sg = segs[l['name']]
        buf = bytearray(l['fs'])
        buf[sg['va'] - l['va']:sg['va'] - l['va'] + sg['fs']] = C.read(sg['va'], sg['fs'])
        region[l['name']] = (l, buf)
    region['__TEXT'] = (dict(name='__TEXT', va=text['va'], fs=text['fs']), ext)

    def put(va, val, size=8):
        for l, buf in region.values():
            if l['va'] <= va < l['va'] + l['fs']:
                struct.pack_into('<Q' if size == 8 else '<I', buf, va - l['va'], val)
                return
        raise KeyError(hex(va))

    def get(va, size=8):
        for l, buf in region.values():
            if l['va'] <= va < l['va'] + l['fs']:
                return struct.unpack_from('<Q' if size == 8 else '<I', buf, va - l['va'])[0]
        return C.u64(va) if size == 8 else C.u32(va)

    lo_hi = [(segs[n]['va'], segs[n]['va'] + segs[n]['vs']) for n in ['__TEXT'] + datas]
    own = lambda a: any(lo <= a < hi for lo, hi in lo_hi)
    segidx = {n: i for i, n in enumerate(['__TEXT'] + datas)}

    # ---- own protocols by name (cache points adopted protocols at its canonical copies)
    myproto = {}
    for n in datas:
        for s in segs[n]['secs']:
            if s[0:16].rstrip(b'\0') == b'__objc_protolist':
                a, z = struct.unpack_from('<QQ', s, 32)
                for k in range(z // 8):
                    p = C.slots(a + 8 * k, a + 8 * k + 8)[0][1]
                    nm = C.cstr(C.slots(p + 8, p + 16)[0][1])
                    myproto[nm] = p

    strings = collections.OrderedDict()
    rebases, binds, unresolved = [], [], []
    stats = collections.Counter()
    for n in datas:
        sg = segs[n]
        for va, tgt in C.slots(sg['va'], sg['va'] + sg['vs']):
            if tgt == 0:
                put(va, 0)
                stats['null'] += 1
                continue
            if own(tgt):
                put(va, tgt)
                rebases.append(va)
                stats['own'] += 1
                continue
            path, tseg = C.who(tgt)
            if va in slotname:
                o_ = slotord.get(va, 0)
                binds.append((va, slotname[va], 0, -2 if o_ in (0, 0xfe) else (-1 if o_ == 0xff else o_)))
                put(va, 0)
                stats['import'] += 1
                continue
            lib = path.rsplit('/', 1)[-1] if path else '?'
            if lib == 'libobjc.A.dylib' and tseg == '__OBJC_RW':
                nm = C.cstr(C.slots(tgt + 8, tgt + 16)[0][1])
                if nm in myproto:
                    put(va, myproto[nm])
                    rebases.append(va)
                    stats['protocol'] += 1
                else:
                    unresolved.append((va, hex(tgt), 'canonical protocol not in image: ' + nm.decode()))
                continue
            if lib == 'libobjc.A.dylib' and tseg == '__OBJC_RO':
                s = C.cstr(tgt)
                strings.setdefault(s, None)
                rebases.append(va)
                put(va, 0)
                stats['string'] += 1
                binds.append((va, None, s, 0))  # resolved to the new string address below
                continue
            if path:
                ex, keys = C.export_map(path)
                i = bisect.bisect_right(keys, tgt) - 1
                if i >= 0 and tgt - keys[i] < 0x100:
                    binds.append((va, ex[keys[i]], tgt - keys[i], ordinal(path)))
                    put(va, 0)
                    stats['bind'] += 1
                    continue
            sn = sec_of(va)[0]
            if any(lo - 0x1000 <= tgt < lo for lo, _ in lo_hi):
                # a compiler-folded "array base minus offset" pointer just below one of this image's own
                # segments (it lands in the neighbouring cache image); in the original file it was a rebase
                put(va, tgt)
                rebases.append(va)
                stats['near-own'] += 1
                continue
            if sn == '__objc_data' and lib == 'libobjc.A.dylib' and tseg == '__TEXT':
                put(va, 0)  # pre-built method cache (cache-only); the runtime builds its own
                stats['preopt-cache'] += 1
                continue
            unresolved.append((va, hex(tgt), f'{lib}:{tseg} from {sn}'))

    # ---- Objective-C: put cache-optimised metadata back into the form the runtime fixes up itself
    objc_fix = collections.Counter()

    selref_by_str, selref_addrs, selref_tgts, rel_strs = {}, set(), set(), []
    for n in datas:
        for sec in segs[n]['secs']:
            if sec[0:16].rstrip(b'\0') == b'__objc_selrefs':
                sa, sz = struct.unpack_from('<QQ', sec, 32)
                for va, tgt in C.slots(sa, sa + sz):
                    selref_by_str.setdefault(C.cstr(tgt), va)
                    selref_addrs.add(va)
                    selref_tgts.add(tgt)

    # macOS 12 caches (objc4-833) store a small method name as an offset from one cache-wide selector base, not from
    # the entry. The base is not in the image, so it is recovered from the image itself: every name offset plus the
    # base lands on a selector string that one of the image's own selrefs points at, so base = target - offset votes.
    selbase = []

    def selector_base(sample):
        votes = collections.Counter()
        for n in sample:
            for t in selref_tgts:
                votes[t - n] += 1
        if not votes:
            raise SystemExit('no selrefs to recover the selector base from')
        base, hits = votes.most_common(1)[0]
        if hits < min(20, len(sample) // 2):
            raise SystemExit(f'selector base not found (best {base:#x} with {hits} of {len(sample)} names)')
        return base

    def fix_mlist(a):
        if not a:
            return
        ef = get(a, 4)
        if ef & 0x80000000 and ef & 0x40000000 and not selbase:
            # decide once per image which way the names point (macOS 11: at the string; macOS 12: base-relative)
            sample = []
            cnt = get(a + 4, 4)
            for i in range(min(cnt, 64)):
                sample.append(struct.unpack('<i', struct.pack('<I', get(a + 8 + 12 * i, 4)))[0])
            e0 = a + 8
            if C.cstr(e0 + sample[0]) in selref_by_str or (e0 + sample[0]) in selref_addrs:
                selbase.append(None)
            else:
                selbase.append(selector_base(sample))
                objc_fix[f'selector base {selbase[0]:#x}'] += 1
        if ef & 0x80000000:
            # macOS 11 caches set 0x40000000 with name offsets aimed straight at the uniqued selector string
            # (objc4-818: small().inSharedCache()); outside the cache the runtime expects a selref, so each name
            # is re-aimed at the image's own selref for the same selector (no selref = stop, never guess).
            cnt = get(a + 4, 4)
            for i in range(cnt):
                e = a + 8 + 12 * i
                no = struct.unpack('<i', struct.pack('<I', get(e, 4)))[0]
                t = e + no if not selbase or selbase[0] is None or not (ef & 0x40000000) else selbase[0] + no
                if t not in selref_addrs:
                    sel = C.cstr(t)
                    if sel not in selref_by_str:
                        raise SystemExit(f'no selref for {sel!r} (method list {a:#x})')
                    put(e, (selref_by_str[sel] - e) & 0xffffffff, 4)
                    objc_fix['small name -> selref'] += 1
                to = struct.unpack('<i', struct.pack('<I', get(e + 4, 4)))[0]
                if not own(e + 4 + to):
                    st = C.cstr(e + 4 + to)
                    strings.setdefault(st, None)
                    rel_strs.append((e + 4, st))
            if ef != 0x8000000c:
                put(a, 0x8000000c, 4)
                objc_fix['small method list'] += 1
            return
        if ef != 24:
            put(a, 24, 4)
            objc_fix['method list'] += 1

    for n in datas:
        for s in segs[n]['secs']:
            sn = s[0:16].rstrip(b'\0')
            a, z = struct.unpack_from('<QQ', s, 32)
            if sn == b'__objc_imageinfo':
                fl = get(a + 4, 4)
                put(a + 4, fl & ~((1 << 3) | (1 << 7)), 4)
                objc_fix[f'imageinfo {fl:#x}->{fl & ~((1 << 3) | (1 << 7)):#x}'] += 1
            if sn == b'__objc_classlist':
                for k in range(z // 8):
                    cls = get(a + 8 * k)
                    for c in (cls, get(cls)):
                        ro = get(c + 32) & 0x00007ffffffffff8
                        fix_mlist(get(ro + 32))
            if sn == b'__objc_protolist':
                for k in range(z // 8):
                    p = get(a + 8 * k)
                    for f in (24, 32, 40, 48):
                        fix_mlist(get(p + f))
                    pf = get(p + 0x44, 4)
                    if pf & 0xE0000000:
                        put(p + 0x44, pf & 0x1FFFFFFF, 4)
                        objc_fix['protocol flags'] += 1

    # string segment
    sbuf = bytearray()
    for s in strings:
        strings[s] = strseg['va'] + len(sbuf)
        sbuf += s + b'\0'
    strseg['fs'] = (len(sbuf) + PAGE - 1) & ~(PAGE - 1)
    strseg['vs'] = strseg['fs']
    sbuf += bytes(strseg['fs'] - len(sbuf))
    for fa, st in rel_strs:
        d = strings[st] - fa
        assert -2**31 <= d < 2**31, 'string segment out of int32 reach'
        put(fa, d & 0xffffffff, 4)
    real_binds = []
    for va, name, x, od in binds:
        if name is None:
            put(va, strings[x])
        else:
            real_binds.append((va, name, x, od))

    print('slots', dict(stats), 'strings', len(strings), 'binds', len(real_binds), 'objc', dict(objc_fix))
    if unresolved:
        for u in unresolved[:40]:
            print('UNRESOLVED', hex(u[0]), u[1], u[2])
        print(f'{len(unresolved)} unresolved: nothing written')
        sys.exit(1)

    # ---- LINKEDIT: rebase + bind opcodes, then the old symbol table
    seg_of = lambda va: next(n for n in ['__TEXT'] + datas if segs[n]['va'] <= va < segs[n]['va'] + segs[n]['vs'])
    order = ['__TEXT'] + datas + ['__OBJC_STRS', '__LINKEDIT']
    nseg = lambda va: order.index(seg_of(va))
    base_of = {'__TEXT': text['va']}
    for l in lay:
        base_of[l['name']] = l['va']
    reb = bytearray([0x11])
    for va in sorted(rebases):
        sn = seg_of(va)
        reb += bytes([0x20 | order.index(sn)]) + uleb(va - base_of[sn]) + bytes([0x51])
    reb += b'\0'
    bnd = bytearray([0x51])
    for va, name, add, od in sorted(real_binds):
        sn = seg_of(va)
        if od > 0:
            bnd += bytes([0x10 | od]) if od < 16 else bytes([0x20]) + uleb(od)
        else:
            bnd += bytes([0x30 | (od & 0xf)])
        # dyld_stub_binder only served lazy binding, which a rebuilt image never uses (every bind is immediate);
        # macOS 26's libSystem no longer exports it, so it is a weak import (flag 1) and may be absent.
        flags = 0x41 if name == 'dyld_stub_binder' else 0x40
        bnd += bytes([flags]) + name.encode() + b'\0' + bytes([0x60]) + sleb(add)
        bnd += bytes([0x70 | order.index(sn)]) + uleb(va - base_of[sn]) + bytes([0x90])
    bnd += b'\0'
    for b in (reb, bnd):
        b += bytes((-len(b)) % 8)
    le_fo = strseg['fo'] + strseg['fs']
    le = bytearray()
    reb_off = le_fo + len(le); le += reb
    bnd_off = le_fo + len(le); le += bnd
    # the image's export trie (offsets are from its own header, so it carries over as-is); macOS 12 images keep
    # it in LC_DYLD_EXPORTS_TRIE and have no LC_DYLD_INFO_ONLY at all
    exp_off = exp_size = 0
    if 0x80000022 in lc:
        exp_off, exp_size = struct.unpack_from('<II', lc[0x80000022], 40)
    elif 0x80000033 in lc:
        exp_off, exp_size = struct.unpack_from('<II', lc[0x80000033], 8)
    exp_new = le_fo + len(le); le += ext[exp_off:exp_off + exp_size]
    le += bytes((-len(le)) % 8)
    # standard LINKEDIT order (dyld info, function starts, symbols, indirect symbols, strings) so the stock
    # tools (install_name_tool, codesign) accept the file
    fs_cmd = lc.get(0x26)
    fs_new = 0
    if fs_cmd:
        fo_, fz_ = struct.unpack_from('<II', fs_cmd, 8)
        fs_new = le_fo + len(le); le += ext[fo_:fo_ + fz_]
        le += bytes((-len(le)) % 8)
    sym_new = le_fo + len(le); le += ext[symoff:symoff + 16 * nsyms]
    ind_new = le_fo + len(le); le += ext[indoff:indoff + 4 * nind]
    le += bytes((-len(le)) % 8)
    str_new = le_fo + len(le); le += ext[stroff:stroff + strsize]
    # the string table owns the padding that ends LINKEDIT (as ld does); install_name_tool refuses a file whose
    # LINKEDIT has bytes no load command claims
    pad = (-len(le)) % 8
    le += bytes(pad)
    strsize += pad
    le_va = (strseg['va'] + strseg['vs'])

    # ---- new load commands
    def segcmd(name, va, vs, fo, fs, mp, ip, secs, fl=0):
        b = struct.pack('<II16s4Q4I', 0x19, 72 + 80 * len(secs), name.encode(), va, vs, fo, fs, mp, ip, len(secs), fl)
        return b + b''.join(bytes(s) for s in secs)

    newcmds = [segcmd('__TEXT', text['va'], text['vs'], 0, text['fs'], text['mp'], text['ip'], text['secs'], text['fl'])]
    for l in lay:
        sg = segs[l['name']]
        secs = []
        for s in sg['secs']:
            s = bytearray(s)
            a = struct.unpack_from('<Q', s, 32)[0]
            typ = struct.unpack_from('<I', s, 64)[0] & 0xff
            if typ not in (1, 0x0c, 0x12):  # zerofill kinds have no file bytes
                struct.pack_into('<I', s, 48, l['fo'] + a - l['va'])
            secs.append(s)
        newcmds.append(segcmd(l['name'], l['va'], l['vs'], l['fo'], l['fs'], sg['mp'], sg['ip'], secs, sg['fl']))
    strsec = bytearray(struct.pack('<16s16sQQIIIIIIII', b'__objc_strs', b'__OBJC_STRS', strseg['va'], len(sbuf),
                                   strseg['fo'], 0, 0, 0, 2, 0, 0, 0))
    newcmds.append(segcmd('__OBJC_STRS', strseg['va'], strseg['vs'], strseg['fo'], strseg['fs'], 1, 1, [strsec]))
    lefs = len(le)
    newcmds.append(segcmd('__LINKEDIT', le_va, (lefs + PAGE - 1) & ~(PAGE - 1), le_fo, lefs, 1, 1, []))
    for cmd, b in cmds:
        if cmd == 0x19:
            continue
        b = bytearray(b)
        if cmd in (0x80000022, 0x80000033, 0x80000034):
            continue  # replaced by the one LC_DYLD_INFO_ONLY below
        elif cmd == 0x2:
            struct.pack_into('<4I', b, 8, sym_new, nsyms, str_new, strsize)
        elif cmd == 0xb:
            v = list(struct.unpack_from('<18I', b, 8))
            v[12] = ind_new if nind else 0
            for k in (6, 7, 8, 9, 10, 11, 14, 15, 16, 17):  # toc, modtab, extref, extrel, locrel: none here
                v[k] = 0
            struct.pack_into('<18I', b, 8, *v)
        elif cmd == 0x26:
            struct.pack_into('<I', b, 8, fs_new)
        elif cmd in (0x1d, 0x29, 0x2b, 0x1e):  # code signature, data in code, split info, segment split
            continue
        newcmds.append(bytes(b))
    newcmds.append(struct.pack('<12I', 0x80000022, 48, reb_off, len(reb), bnd_off, len(bnd), 0, 0, 0, 0,
                               exp_new if exp_size else 0, exp_size))
    lcb = b''.join(newcmds)
    first_sec = min(struct.unpack_from('<I', s, 48)[0] for s in text['secs'] if struct.unpack_from('<I', s, 48)[0])
    assert 32 + len(lcb) <= first_sec, 'no room for load commands'

    head = bytearray(ext[0:text['fs']])
    head[32:first_sec] = bytes(first_sec - 32)
    struct.pack_into('<8I', head, 0, magic, cpu, sub, ftype, len(newcmds), len(lcb), flags & ~0x80000000, 0)
    head[32:32 + len(lcb)] = lcb
    with open(out_p, 'wb') as fo:
        fo.write(head)
        for l, buf in region.values():
            if l['name'] != '__TEXT':
                fo.seek(l['fo']); fo.write(buf)
        fo.seek(strseg['fo']); fo.write(sbuf)
        fo.seek(le_fo); fo.write(le)
    out = range(le_fo + lefs)
    print(f'wrote {out_p} {len(out)} bytes; rebases {len(rebases)}, binds {len(real_binds)}')


if __name__ == '__main__':
    main()
