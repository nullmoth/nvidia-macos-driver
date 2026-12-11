# Main10 NVDEC frame reference probe

`vt_main10_reference_probe.m` compares the candidate VideoToolbox NVDEC session's visible P010 output with FFmpeg's software HEVC decode. It checks the HEVC Main10 profile and 10-bit format, verifies the selected decoder factory and VideoToolbox hardware-decode property, associates decoded output with the software reference by output PTS, and hashes visible Y and UV rows using each plane's actual stride. Padding bytes do not affect the result.

The full pass submits the compressed stream from its first IDR through the read window and compares every software-reference PTS in the requested interval. The second pass starts a fresh decoder at a non-sync P anchor, continues through the next IDR and EOF, and compares the recovered presentation interval from that IDR's aligned PTS. Both passes flush delayed frames. A negative control flips one bit in an expected digest and confirms that the comparator rejects it.

## Sealed fixture

`fixtures/main10-bframes-closed-gop.mov` is the canonical 72-frame sample: HEVC Main10, 4:2:0, 10-bit, 320×180 at 24 fps, with three IDRs and B-frame presentation reordering. Its SHA-256 is recorded beside it. Confirm the sealed bytes from the repository root:

```sh
shasum -a 256 -c tools/video/fixtures/main10-bframes-closed-gop.sha256
```

To generate a fresh equivalent sample, provide an FFmpeg build with VideoToolbox/lavfi support and an NVEncVT plugin usable by the NVIDIA HEVC encoder:

```sh
FFMPEG=/path/to/ffmpeg \
NVENCVT_CODEC=/path/to/libnvencvt.dylib \
tools/video/generate_main10_reference_fixture.sh /tmp/main10-reference/closed-gop-main10.mov
```

The script requests 10-bit Main10, two B frames, and a 24-frame IDR interval. The committed fixture remains the exact input for reproducible replay; a regenerated bitstream can vary with encoder and driver versions.

## Build and replay

Set these paths for the machine under test:

- `NVMTL_DRIVER`: `NVMTLDriver` executable from the candidate driver bundle.
- `NVENCVT_CODEC`: codec add-on exporting `NVDecVT_CreateInstance`.
- `FFMPEG`: FFmpeg executable with its native software HEVC decoder.

Build the standalone probe:

```sh
xcrun --sdk macosx clang -O2 -fobjc-arc -Wno-deprecated-declarations -Wall -Wextra -Werror \
  tools/video/vt_main10_reference_probe.m \
  -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework Foundation \
  -framework IOSurface -framework IOKit -framework VideoToolbox -framework Metal \
  -o /tmp/vt-main10-reference-probe
```

Generate the independent software reference. Keep `-c:v hevc` before `-i` so FFmpeg selects its software decoder; `-hwaccel none` disables hardware acceleration:

```sh
INPUT=tools/video/fixtures/main10-bframes-closed-gop.mov
mkdir -p /tmp/main10-reference
"$FFMPEG" -hide_banner -hwaccel none -c:v hevc -i "$INPUT" \
  -map 0:v:0 -fps_mode passthrough -pix_fmt p010le -hash SHA256 \
  -f framemd5 /tmp/main10-reference/software-reference.framemd5
```

Run both hardware passes. `READ_SECONDS=3.1` reads the complete three-second fixture, including any reordered access units at the end; the half-open comparison interval `[0, 3.0)` contains all 72 visible frames:

```sh
/tmp/vt-main10-reference-probe \
  "$NVMTL_DRIVER" "$NVENCVT_CODEC" "$INPUT" \
  /tmp/main10-reference/software-reference.framemd5 \
  3.1 0.4 0 3.0
```

For a reference made from a trimmed source, set `REFERENCE_OFFSET_SECONDS` to put FFmpeg's reset PTS back on the source timeline. For a partial reference, the probe requires its adjusted PTS values to align with the compressed sample PTS. When the reference covers the full input, it infers one constant input/reference clock offset and validates every PTS.

The arguments are `READ_SECONDS`, `SEEK_DTS_SECONDS`, `REFERENCE_OFFSET_SECONDS`, and the exclusive `COMPARE_END_SECONDS`. Keep the read window long enough to include trailing decode-order packets; do not shorten the compressed input to the end of the comparison interval.

## RTX 3080 fixture result

On the RTX 3080 host, the sealed sample produced 72 compressed packets, 24 PTS reorder steps, and three IDRs. The VideoToolbox input/reference clock difference was 125 ms. The seek started at input packet 10 (raw PTS 625 ms, DTS 416.667 ms; aligned PTS 500 ms, an FFmpeg-confirmed P picture). The following IDR was packet 24 (raw PTS 1125 ms; aligned output PTS 1000 ms).

The full-IDR pass used hardware decode, flushed 72 callbacks, and matched all 72 visible P010 frames with zero missing or mismatched PTS. The cold P-to-IDR pass flushed 62 callbacks and matched all 48 frames from the 1000 ms recovery PTS through EOF. It had zero decoder errors, missing frames, or pixel mismatches. The intentional one-bit expected-digest mutation was rejected.

The fixture-generation, reference-decode and probe commands are replayable from the paths and settings above. Local build and run logs are kept outside the repository.
