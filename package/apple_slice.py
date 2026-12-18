#!/usr/bin/env python3
"""apple_slice: take only the files a kit needs out of Apple's macOS installer, read from Apple's own server.

The older-card kits need a few drivers and a dyld shared cache out of a macOS 11 or 12 installer. The installer is one
12.4 GB file, but every layer inside it can be read in place:

  InstallAssistant.pkg   xar archive; SharedSupport.dmg is stored in it uncompressed
  SharedSupport.dmg      UDIF image whose HFS partition is stored as raw chunks (byte offsets map straight through)
  HFS volume             holds one zip (MobileAsset), contiguous; its entries payload.NNN are stored, not deflated
  payload.NNN            pbzx: independent xz blocks of 16 MB each, together one Apple Archive (aa) stream per chunk

So the Mac fetches, by HTTP range from Apple's server, only the pbzx blocks that hold the wanted aa entries, checks each
block against the SHA-256 recorded when the plan was made, cuts the entries out into a small aa stream, lets Apple's own
`aa` extract it, and checks every file against its recorded SHA-256. Nothing Apple wrote passes through NullMoth: the plan
holds byte offsets and hashes only.

  apple_slice.py plan  INSTALLER(.pkg path or https URL) --url URL --re REGEX [--re REGEX ...] --out PLAN.json
  apple_slice.py fetch PLAN.json --dest DIR [--pkg LOCAL.pkg]

`plan` reads every block once (run it where the installer is on disk); `fetch` reads only what the plan names.
"""
import argparse
import hashlib
import json
import lzma
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zlib

CURL = "/usr/bin/curl"
AA = "/usr/bin/aa"


class Source:
    """A local file or an https URL read by byte range."""

    def __init__(self, loc):
        self.loc = loc
        self.remote = loc.startswith("https://")
        self.fh = None if self.remote else open(loc, "rb")

    def read(self, off, n):
        if n <= 0:
            return b""
        if not self.remote:
            self.fh.seek(off)
            b = self.fh.read(n)
        else:
            r = subprocess.run([CURL, "-fsS", "--proto", "=https", "--retry", "5", "--retry-delay", "3",
                                "--max-time", "1800", "-r", f"{off}-{off + n - 1}", self.loc], capture_output=True)
            if r.returncode:
                raise SystemExit(f"apple_slice: download of bytes {off}+{n} failed: {r.stderr.decode(errors='replace')[-300:]}")
            b = r.stdout
        if len(b) != n:
            raise SystemExit(f"apple_slice: read {len(b)} of {n} bytes at {off}")
        return b


# ---- layer 1: xar ---------------------------------------------------------------------------------------------------
def xar_member(src, name):
    magic, hs, _ver, tlc, _tlu, _ck = struct.unpack(">4sHHQQI", src.read(0, 28))
    if magic != b"xar!":
        raise SystemExit("apple_slice: not a xar package")
    toc = ET.fromstring(zlib.decompress(src.read(hs, tlc)))
    heap = hs + tlc
    for f in toc.find("toc").findall("file"):          # top level only: SharedSupport.dmg sits at the root
        if f.findtext("name") == name:
            d = f.find("data")
            enc = d.find("encoding").get("style")
            if enc != "application/octet-stream":
                raise SystemExit(f"apple_slice: {name} is stored {enc}, not uncompressed")
            return heap + int(d.findtext("offset")), int(d.findtext("length"))
    raise SystemExit(f"apple_slice: the package has no {name}")


# ---- layer 2: UDIF image, HFS partition as raw chunks ---------------------------------------------------------------
class Partition:
    def __init__(self, src, base, length):
        koly = src.read(base + length - 512, 512)
        if koly[:4] != b"koly":
            raise SystemExit("apple_slice: SharedSupport.dmg has no UDIF trailer")
        dfo, = struct.unpack(">Q", koly[24:32])
        xo, xl = struct.unpack(">QQ", koly[216:232])
        pl = plistlib.loads(src.read(base + xo, xl))
        parts = [p for p in pl["resource-fork"]["blkx"] if "Apple_HFS" in p.get("Name", "")]
        if len(parts) != 1:
            raise SystemExit("apple_slice: expected one HFS partition in SharedSupport.dmg")
        d = parts[0]["Data"]
        n, = struct.unpack(">I", d[200:204])
        self.chunks = [struct.unpack(">IIQQQQ", d[204 + 40 * i:244 + 40 * i]) for i in range(n)]
        bad = {hex(t) for t, *_ in self.chunks if t not in (0, 1, 2, 0x7FFFFFFE, 0xFFFFFFFF)}
        if bad:
            raise SystemExit(f"apple_slice: the HFS partition has compressed chunks {sorted(bad)}; this reader takes raw only")
        self.src, self.data = src, base + dfo
        self.end = max((s + c) * 512 for t, _, s, c, *_ in self.chunks if t == 1)

    def segments(self, off, n):
        """Partition bytes [off, off+n) as installer byte ranges: [[pkg offset, length], ...], -1 for zero fill. A file can
        cross a seam between image chunks, so one range of the volume is not always one range of the installer."""
        out = []
        for t, _, s, c, co, _cl in self.chunks:
            a, b = s * 512, (s + c) * 512
            lo, hi = max(off, a), min(off + n, b)
            if lo >= hi or t not in (0, 1, 2):
                continue
            pk = self.data + co + lo - a if t == 1 else -1
            if out and pk >= 0 and out[-1][0] >= 0 and out[-1][0] + out[-1][1] == pk:
                out[-1][1] += hi - lo
            else:
                out.append([pk, hi - lo])
        if sum(x[1] for x in out) != n:
            raise SystemExit("apple_slice: a range lies outside the partition")
        return out

    def read(self, off, n):
        out = bytearray()
        for t, _, s, c, co, _cl in self.chunks:
            a, b = s * 512, (s + c) * 512
            lo, hi = max(off, a), min(off + n, b)
            if lo >= hi:
                continue
            out += self.src.read(self.data + co + lo - a, hi - lo) if t == 1 else bytes(hi - lo)
        if len(out) != n:
            raise SystemExit("apple_slice: read outside the partition")
        return bytes(out)


# ---- layer 3: the zip in the HFS volume -----------------------------------------------------------------------------
def zip_payloads(part):
    """-> {name: (partition offset of the entry's data, its size in the zip, zip method)} for AssetData/payloadv2/payload.NNN, every one checked."""
    tail_n = 16 * 1024 * 1024
    tail = part.read(part.end - tail_n, tail_n)
    i = tail.rfind(b"PK\x06\x07")                       # zip64 end-of-central-directory locator
    if i < 0:
        raise SystemExit("apple_slice: no zip64 directory at the end of the volume")
    loc = part.end - tail_n + i
    rel64, = struct.unpack("<Q", tail[i + 8:i + 16])
    z64 = tail.rfind(b"PK\x06\x06", 0, i)
    zstart = part.end - tail_n + z64 - rel64
    cdsize, cdoff = struct.unpack("<QQ", tail[z64 + 40:z64 + 56])
    del loc
    cd = part.read(zstart + cdoff, cdsize)
    out, j = {}, 0
    while cd[j:j + 4] == b"PK\x01\x02":
        meth, = struct.unpack("<H", cd[j + 10:j + 12])
        csz, usz = struct.unpack("<II", cd[j + 20:j + 28])
        nl, el, cl = struct.unpack("<HHH", cd[j + 28:j + 34])
        lho, = struct.unpack("<I", cd[j + 42:j + 46])
        name = cd[j + 46:j + 46 + nl].decode()
        ex, k = cd[j + 46 + nl:j + 46 + nl + el], 0
        while k + 4 <= len(ex):
            hid, hl = struct.unpack("<HH", ex[k:k + 4])
            v, q = ex[k + 4:k + 4 + hl], 0
            if hid == 1:
                if usz == 0xFFFFFFFF:
                    usz, = struct.unpack("<Q", v[q:q + 8]); q += 8
                if csz == 0xFFFFFFFF:
                    csz, = struct.unpack("<Q", v[q:q + 8]); q += 8
                if lho == 0xFFFFFFFF:
                    lho, = struct.unpack("<Q", v[q:q + 8]); q += 8
            k += 4 + hl
        if re.fullmatch(r"AssetData/payloadv2/payload\.\d{3}", name):
            h = part.read(zstart + lho, 30 + nl)
            lnl, lel = struct.unpack("<HH", h[26:30])
            if h[:4] != b"PK\x03\x04" or h[30:30 + nl].decode() != name:
                raise SystemExit(f"apple_slice: {name}'s local header is not where the directory says (fragmented volume?)")
            if meth not in (0, 8):
                raise SystemExit(f"apple_slice: {name} uses zip method {meth}")
            out[name.rsplit("/", 1)[1]] = (zstart + lho + 30 + lnl + lel, csz, meth)
        j += 46 + nl + el + cl
    if not out:
        raise SystemExit("apple_slice: the zip has no payload chunks")
    return out


class View:
    """Reads one payload chunk by its own offsets, through the partition."""

    def __init__(self, part, off):
        self.part, self.off = part, off

    def read(self, o, n):
        return self.part.read(self.off + o, n)


def read_segments(src, segs, step=64 << 20):
    """Yield the bytes of [[pkg offset, length], ...] in pieces (zero fill for -1)."""
    for pk, n in segs:
        p = 0
        while p < n:
            k = min(step, n - p)
            yield bytes(k) if pk < 0 else src.read(pk + p, k)
            p += k


def inflate_to(src, segs, path, sha=None):
    """A deflated payload chunk cannot be read in place: take it whole (checked), inflate it to path."""
    h, d = hashlib.sha256(), zlib.decompressobj(-15)
    with open(path, "wb") as out:
        for b in read_segments(src, segs):
            h.update(b); out.write(d.decompress(b))
        out.write(d.flush())
    if sha and h.hexdigest() != sha:
        raise SystemExit("apple_slice: a deflated chunk differs from its SHA-256; nothing was kept")
    return h.hexdigest()


# ---- layer 4: pbzx blocks and the Apple Archive stream --------------------------------------------------------------
def pbzx_blocks(src, off, size):
    """-> [(pkg offset of block data, csize, usize)] walking the 16-byte block headers."""
    if src.read(off, 4) != b"pbzx":
        raise SystemExit("apple_slice: a payload chunk is not pbzx")
    p, end, out = off + 12, off + size, []
    while p < end:
        usz, csz = struct.unpack(">QQ", src.read(p, 16))
        out.append((p + 16, csz, usz))
        p += 16 + csz
    if p != end:
        raise SystemExit("apple_slice: pbzx blocks do not fill their chunk")
    return out


def unblock(data, csz, usz):
    if csz == usz:
        return data
    out = lzma.decompress(data)
    if len(out) != usz:
        raise SystemExit("apple_slice: a block decompressed to the wrong size")
    return out


FIXED = {"*": 0, "1": 1, "2": 2, "4": 4, "8": 8, "S": 8, "T": 12, "F": 4, "G": 20, "H": 32, "I": 48, "J": 64}
BLOB = {"A": 2, "B": 4, "C": 8}


def aa_header(h):
    """Parse one Apple Archive header (bytes from its magic). -> (header size, path, total blob bytes after it)."""
    if h[:4] not in (b"AA01", b"YAA1"):
        raise SystemExit(f"apple_slice: no Apple Archive header here ({h[:4]!r})")
    hs, = struct.unpack("<H", h[4:6])
    p, path, blobs = 6, None, 0
    while p < hs:
        key, sub = h[p:p + 3], chr(h[p + 3])
        p += 4
        if sub == "P":
            n, = struct.unpack("<H", h[p:p + 2])
            if key == b"PAT":
                path = h[p + 2:p + 2 + n].decode("utf-8", "surrogateescape")
            p += 2 + n
        elif sub in BLOB:
            w = BLOB[sub]
            blobs += int.from_bytes(h[p:p + w], "little")
            p += w
        elif sub in FIXED:
            p += FIXED[sub]
        else:
            raise SystemExit(f"apple_slice: unknown Apple Archive field {key!r}{sub}")
    if p != hs:
        raise SystemExit("apple_slice: an Apple Archive header did not parse to its own size")
    return hs, path, blobs


def scan_chunk(src, blocks, want):
    """Decompress a chunk block by block and walk its entries. -> [(uncompressed offset, length, path)] matching want."""
    buf, base, pos, hits = b"", 0, 0, []       # buf holds stream bytes [base, base+len(buf)); pos = next entry start
    for boff, csz, usz in blocks:
        buf += unblock(src.read(boff, csz), csz, usz)
        while True:
            rel = pos - base
            if rel + 6 > len(buf):
                break
            hs, = struct.unpack("<H", buf[rel + 4:rel + 6])
            if rel + hs > len(buf):
                break
            hsz, path, blobs = aa_header(buf[rel:rel + hs])
            if path is not None and any(r.search(path) for r in want):
                hits.append((pos, hsz + blobs, path))
            pos += hsz + blobs
        cut = min(pos - base, len(buf))
        buf, base = buf[cut:], base + cut
    end = base + len(buf)
    if pos != end:
        raise SystemExit("apple_slice: a chunk's stream ended inside an entry")
    return hits


# ---- plan ------------------------------------------------------------------------------------------------------------
def make_plan(installer, url, regexes, out):
    make_plans(installer, url, {out: regexes})


def make_plans(installer, url, sets):
    """One pass over the installer (decompressing it is the slow part) -> one plan per {output path: [regex, ...]}."""
    src = Source(installer)
    dmg_off, dmg_len = xar_member(src, "SharedSupport.dmg")
    part = Partition(src, dmg_off, dmg_len)
    chunks = zip_payloads(part)
    comp = {out: [re.compile(r) for r in rx] for out, rx in sets.items()}
    want = [r for rx in comp.values() for r in rx]
    runs = {out: [] for out in sets}
    tmpdir = tempfile.mkdtemp(prefix="apple_slice.")
    try:
        for name in sorted(chunks):
            off, size, meth = chunks[name]
            whole, path = None, None
            if meth == 8:                     # read from an inflated copy; a fetch takes the whole entry
                path = os.path.join(tmpdir, name)
                segs = part.segments(off, size)
                whole = {"segments": segs, "size": size, "sha256": inflate_to(src, segs, path)}
                csrc, size = Source(path), os.path.getsize(path)
            else:
                csrc = View(part, off)
            blocks = pbzx_blocks(csrc, 0, size)
            allhits = scan_chunk(csrc, blocks, want)
            starts, acc = [], 0
            for _b, _c, u in blocks:
                starts.append(acc); acc += u
            for out, rx in comp.items():
                hits = [h for h in allhits if any(r.search(h[2]) for r in rx)]
                need = sorted({i for s0, n, _ in hits for i, a in enumerate(starts) if a < s0 + n and s0 < a + blocks[i][2]})
                groups = []                                     # contiguous blocks -> one run, one range request
                for i in need:
                    if groups and i == groups[-1][-1] + 1:
                        groups[-1].append(i)
                    else:
                        groups.append([i])
                for g in groups:
                    bl = [blocks[i] for i in g]
                    ustart, uend = starts[g[0]], starts[g[-1]] + blocks[g[-1]][2]
                    lo, hi = bl[0][0] - 16, bl[-1][0] + bl[-1][1]   # chunk offsets: first block header to last block end
                    runs[out].append({"chunk": name, "whole": whole, "range": [lo, hi - lo],
                                      "segments": None if whole else part.segments(off + lo, hi - lo),
                                      "blocks": [[c, u, hashlib.sha256(csrc.read(o, c)).hexdigest()] for o, c, u in bl],
                                      "entries": [[s0 - ustart, n] for s0, n, _ in hits if ustart <= s0 and s0 + n <= uend]})
                if hits:
                    print(f"  {os.path.basename(out)} {name}: {len(hits)} entries in {len(need)} of {len(blocks)} blocks", file=sys.stderr)
            if path:
                csrc.fh.close(); os.remove(path)
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)
    for out, rs in runs.items():
        if not rs:
            raise SystemExit(f"apple_slice: nothing in the installer matches {sets[out]}")
        wholes = {r["whole"]["sha256"]: r["whole"]["size"] for r in rs if r["whole"]}      # fetched once each
        total = sum(wholes.values()) + sum(r["range"][1] for r in rs if not r["whole"])
        plan = {"url": url, "regexes": sets[out], "runs": rs, "download_bytes": total}
        with tempfile.TemporaryDirectory() as t:                 # the plan's own fetch path, so the hashes are its output
            fetch(plan, os.path.join(t, "x"), src)
            plan["files"] = tree_hashes(os.path.join(t, "x"))
        tmp = out + ".tmp"
        with open(tmp, "w") as fh:
            json.dump(plan, fh, indent=1, sort_keys=True)
        os.replace(tmp, out)
        print(f"plan {out}: {len(plan['files'])} files, {total / 2**20:.0f} MB to download", file=sys.stderr)


def tree_hashes(root):
    out = {}
    for d, _dirs, files in os.walk(root):
        for f in files:
            p = os.path.join(d, f)
            if os.path.islink(p):
                out[os.path.relpath(p, root)] = "link:" + os.readlink(p)
            else:
                h = hashlib.sha256()
                with open(p, "rb") as fh:
                    for b in iter(lambda: fh.read(1 << 20), b""):
                        h.update(b)
                out[os.path.relpath(p, root)] = h.hexdigest()
    return out


# ---- fetch -----------------------------------------------------------------------------------------------------------
def fetch(plan, dest, src=None):
    src = src or Source(plan["url"])
    os.makedirs(dest, exist_ok=True)
    stream, inflated = dest + ".aa", {}                          # sha -> inflated local copy of a deflated chunk
    try:
        with open(stream, "wb") as out:
            for run in plan["runs"]:
                w = run["whole"]
                if w:
                    if w["sha256"] not in inflated:
                        inflated[w["sha256"]] = dest + f".{run['chunk']}"
                        inflate_to(src, w["segments"], inflated[w["sha256"]], w["sha256"])
                    pieces = read_segments(Source(inflated[w["sha256"]]), [run["range"]])
                else:
                    pieces = read_segments(src, run["segments"])     # 64 MB requests, block headers included
                # streamed block by block: a run can be a whole dyld cache, more than a Mac can hold in memory at once
                buf, it, u = bytearray(), iter(pieces), 0
                ents = sorted(run["entries"])

                def need(n):
                    while len(buf) < n:
                        b = next(it, None)
                        if b is None:
                            raise SystemExit(f"apple_slice: {run['chunk']}: short read")
                        buf.extend(b)
                for csz, usz, sha in run["blocks"]:
                    need(16)
                    if struct.unpack(">QQ", bytes(buf[:16])) != (usz, csz):
                        raise SystemExit(f"apple_slice: {run['chunk']} block header differs from the plan")
                    need(16 + csz)
                    blk = bytes(buf[16:16 + csz])
                    del buf[:16 + csz]
                    if hashlib.sha256(blk).hexdigest() != sha:
                        raise SystemExit(f"apple_slice: a block of {run['chunk']} differs from its SHA-256; nothing was kept")
                    data = unblock(blk, csz, usz)
                    for s0, n in ents:                               # the parts of wanted entries in this block
                        lo, hi = max(s0, u), min(s0 + n, u + usz)
                        if lo < hi:
                            out.write(data[lo - u:hi - u])
                    u += usz
    finally:
        for p in inflated.values():
            if os.path.exists(p):
                os.remove(p)
    r = subprocess.run([AA, "extract", "-d", dest, "-i", stream], capture_output=True)
    os.remove(stream)
    if r.returncode:
        raise SystemExit(f"apple_slice: aa extract failed: {r.stderr.decode(errors='replace')[-300:]}")


def verify(plan, dest):
    got = tree_hashes(dest)
    bad = sorted(k for k, v in plan["files"].items() if got.get(k) != v)
    extra = sorted(set(got) - set(plan["files"]))
    if bad or extra:
        raise SystemExit(f"apple_slice: {len(bad)} file(s) differ from the plan ({bad[:3]}), {len(extra)} unexpected")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("plan"); a.add_argument("installer"); a.add_argument("--url", required=True)
    a.add_argument("--re", action="append"); a.add_argument("--out")
    a.add_argument("--set", action="append", default=[], help="OUT.json=REGEX: one more plan from the same pass")
    b = sub.add_parser("fetch"); b.add_argument("plan"); b.add_argument("--dest", required=True); b.add_argument("--pkg")
    b.add_argument("--expect-re", help="refuse (exit 3) unless the plan was made for exactly this regex")
    o = ap.parse_args()
    if o.cmd == "plan":
        sets = {o.out: o.re} if o.out and o.re else {}
        for x in o.set:
            out, _, rx = x.partition("=")
            sets[out] = [rx]
        if not sets:
            ap.error("plan needs --re/--out or --set")
        make_plans(o.installer, o.url, sets)
    else:
        with open(o.plan) as fh:
            plan = json.load(fh)
        if o.expect_re is not None and plan["regexes"] != [o.expect_re]:
            print("apple_slice: the plan is for other files; take the whole installer instead", file=sys.stderr)
            sys.exit(3)
        if os.path.exists(o.dest) and os.listdir(o.dest):
            shutil.rmtree(o.dest)
        fetch(plan, o.dest, Source(o.pkg) if o.pkg else None)
        verify(plan, o.dest)
        print(f"apple_slice: {len(plan['files'])} files from {plan['download_bytes'] / 2**20:.0f} MB of Apple's installer")


if __name__ == "__main__":
    main()
