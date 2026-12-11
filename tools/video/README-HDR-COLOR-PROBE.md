# Video color and HDR probes

These standalone probes measure YCbCr-to-RGB conversion and verify color/HDR
metadata on decoded NVDEC IOSurfaces. They require macOS frameworks and a
working Metal device; the HDR probe also requires a compatible NVEncVT library.

## Build and run

Run these commands from the repository root:

```sh
clang -fobjc-arc -framework Foundation -framework CoreVideo -framework CoreMedia -framework VideoToolbox -framework QuartzCore -framework CoreGraphics -framework IOSurface -framework Metal tools/video/vt_ycbcr_color_probe.m -o vt-ycbcr-color-probe
clang -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework IOSurface tools/video/vt_hdr_metadata_probe.m -o vt-hdr-metadata-probe

./vt-ycbcr-color-probe
./vt-ycbcr-color-probe --managed
NVENCVT_LOG=1 ./vt-hdr-metadata-probe /path/to/libnvencvt.dylib tools/video/fixtures/hdr-main10-bt2020-pq.mov
NVENCVT_LOG=1 ./vt-hdr-metadata-probe --fallback /path/to/libnvencvt.dylib tools/video/fixtures/hdr-main10-bt2020-pq.mov
```

The color probe creates known 64×64 color patches in NV12 and P010, with video
and full range and BT.601, BT.709, and BT.2020 matrix tags. It runs each case
through `VTPixelTransferSession` and `CARenderer`, targeting BGRA8, with both a
CVPixelBufferPool allocation and an independently created IOSurface. The
default mode attaches only the YCbCr matrix, so the RGB comparison measures
range and matrix conversion without transfer-function or primaries management.
For those SDR cases, the maximum absolute RGB error must be at most 0.006.
Each wrong-matrix reference must differ by at least 0.04, and the matrix-only
BT.601-to-BT.709 output delta must exceed 0.07 in every range and backing case.

`--managed` adds Rec.709 primaries and transfer metadata and asks Core Animation
to render into sRGB. It checks that the BT.601 and BT.709 tags produce distinct
output; it does not assert a platform-independent managed RGB value. PQ-tagged
P010 cases verify the HDR attachments but deliberately skip BGRA8 pixel
comparison because no tone-mapping operator or output peak is specified.

The HDR probe registers NVEncVT in the current process and requires hardware
VideoToolbox decoding to P010. It checks the input track's color metadata,
ordered PTS values, IOSurface backing, and exact attachment equality for every
decoded frame. The default path verifies NVEncVT's own destination pool;
`--fallback` sets `NVDEC_NOOWNPOOL=1` for that process and verifies the
VideoToolbox session pool. With `NVENCVT_LOG=1`, the log should identify an
`hvc1` NVDEC decoder instance and its HEVC session.

## Checked-in Main10 fixture

`fixtures/hdr-main10-bt2020-pq.mov` is a generated 12-frame, 128×72 HEVC Main10
sample at 6 fps. Its limited-range VUI declares BT.2020 primaries, SMPTE ST 2084
PQ transfer, and the BT.2020 non-constant-luminance matrix. Its SEI declares a
1000-nit mastering peak, 0.005-nit mastering minimum, MaxCLL 1000, and MaxFALL
400. Matching `mdcv` and `clli` sample-entry boxes make the mastering and
content-light values visible in the AVFoundation format description as well as
in the bitstream. This distinction matters: absent container metadata is an
input-description gap, not evidence that NVEncVT dropped an attachment.

The synthetic source was encoded with FFmpeg 6.0 and the x265 10-bit CLI from
commit `b81f650e21e8aacbe6a9ad04ce14aefc05b932c0`. The checked-in MOV is the
reproducible test input. Its SHA-256 is
`dbde312c76a6aaa30e5500df9c953b094525ca77cbfb549004783aae1297447b`.
