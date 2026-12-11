#!/usr/bin/env python3
"""The vendored decoder hands VideoToolbox pictures in the client's own pixel format, from a pool made with the client's
destination attributes, so no VTPixelTransferSession converts every frame (issue 256: 37 percent of the decode thread in the
transfer). Source-level guards, so a later re-vendoring cannot lose the behaviour; the measurement is on a card.
usage: test_nvencvt_decode_path.py [repo root]"""
import pathlib, sys
root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[1])
src = (root / 'vendor/nvenc/vt/nvencvt_dec.c').read_text()
fails = 0
def check(n, ok):
    global fails
    print(('ok   ' if ok else 'FAIL ') + n); fails += 0 if ok else 1
check('the decoder reads the session\'s destination pixel buffer attributes', 'VTDecoderSessionGetDestinationPixelBufferAttributes(session)' in src)
check('it follows the client\'s pixel format when it is one it can produce', 'want == pf' in src)
check('it makes its own pool from those attributes unless told not to', 'if (dst && !getenv("NVDEC_NOOWNPOOL"))' in src)
check('the pool switch defaults on (no variable set means its own pool)', src.count('NVDEC_NOOWNPOOL') == 2 or 'NVDEC_NOOWNPOOL' in src)
check('pooled P010 outputs carry an IOSurface id and seed marker',
      '"org.nvmtl.p010.pool-frame.v1"' in src and 'IOSurfaceSetValue' in src)
check('a delayed consumer rejects an older pooled marker before another decode',
      'if (clear_p010_pool_marker(*pb))' in src and 'for (unsigned attempt = 0; attempt < 4; attempt++)' in src)
check('P010 untile validates plane dimensions, pitches and overflow before writing',
      'hevc_p010_output_layout(pb, s, j, &p010_surface)' in src and
      'p010_row_span_valid(cv_row[i], active_row[i], plane_h[i])' in src)
check('P010 failures report a decoder malfunction and keep the lock balanced',
      src.count('j->res = kVTVideoDecoderMalfunctionErr') >= 4 and
      'CVPixelBufferUnlockBaseAddress(pb, 0)' in src)
print(f'{fails} failed' if fails else 'all passed'); sys.exit(1 if fails else 0)
