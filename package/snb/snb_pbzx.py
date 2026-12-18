#!/usr/bin/env python3
"""snb_pbzx.py PAYLOAD OUT.cpio|-

Turns the Payload of an Apple installer component package (macOS 10.10 to 10.15 Core.pkg) into a plain cpio archive
that /usr/bin/cpio can read (OUT "-" streams it to stdout, so the archive, about twice the payload, is never
written to disk). Two forms are accepted:
  pbzx   "pbzx" magic, an 8-byte flags word, then chunks of (8-byte uncompressed size, 8-byte stored size, data); a
         chunk whose stored size equals its uncompressed size is raw, any other chunk is one xz stream
  gzip   a gzip-compressed cpio (older component packages)
Anything else stops: a payload this script does not recognise is never passed on as if it were an archive.

Exit 0 and "PBZX_OK <bytes written>" (on stderr) when the whole payload was converted; anything unexpected exits 1.
"""
import gzip
import lzma
import os
import shutil
import struct
import sys


def die(msg):
    sys.exit(f"snb_pbzx: {msg}")


def main():
    if len(sys.argv) != 3:
        die(__doc__.strip().splitlines()[0])
    src, dst = sys.argv[1:]
    tmp = None if dst == "-" else dst + ".tmp"
    n = 0
    with open(src, "rb") as f:
        magic = f.read(4)
        with (open(tmp, "wb") if tmp else os.fdopen(sys.stdout.fileno(), "wb", closefd=False)) as o:
            if magic == b"pbzx":
                f.read(8)  # flags: only says whether more chunks follow, which the end of the file says too
                while True:
                    h = f.read(16)
                    if not h:
                        break
                    if len(h) != 16:
                        die("truncated chunk header")
                    usize, csize = struct.unpack(">QQ", h)
                    data = f.read(csize)
                    if len(data) != csize:
                        die("truncated chunk")
                    if csize == usize:
                        out = data
                    else:
                        if not data.startswith(b"\xfd7zXZ\x00"):
                            die(f"chunk at {f.tell() - csize} is neither raw nor xz")
                        out = lzma.decompress(data, format=lzma.FORMAT_XZ)
                        if len(out) != usize:
                            die(f"chunk decompressed to {len(out)} bytes, header says {usize}")
                    o.write(out)
                    n += len(out)
            elif magic[:2] == b"\x1f\x8b":
                f.seek(0)
                with gzip.GzipFile(fileobj=f) as g:
                    shutil.copyfileobj(g, o, 1 << 20)
                    n = g.tell()
            else:
                die(f"unknown payload format (magic {magic!r})")
    if tmp:
        os.replace(tmp, dst)
    print(f"PBZX_OK {n}", file=sys.stderr)


if __name__ == "__main__":
    main()
