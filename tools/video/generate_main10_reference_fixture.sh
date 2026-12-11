#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' "usage: FFMPEG=/path/to/ffmpeg NVENCVT_CODEC=/path/to/libnvencvt.dylib $0 OUTPUT.mov" >&2
    exit 2
fi

: "${FFMPEG:?Set FFMPEG to an FFmpeg build with VideoToolbox and lavfi support}"
: "${NVENCVT_CODEC:?Set NVENCVT_CODEC to the NVEncVT plugin used to create the fixture}"

output=$1
output_dir=$(dirname "$output")
mkdir -p "$output_dir"

DYLD_INSERT_LIBRARIES="$NVENCVT_CODEC" NVENCVT_AMPERE_ENC=1 NVENCVT_LOG=1 \
    "$FFMPEG" -hide_banner -y \
    -f lavfi -i 'testsrc2=size=320x180:rate=24:duration=3' \
    -vf format=p010le -frames:v 72 -threads 2 \
    -c:v hevc_videotoolbox -profile:v main10 -bf 2 -g 24 -keyint_min 24 \
    -tag:v hvc1 -movflags +faststart "$output"

shasum -a 256 "$output"
