#!/bin/bash
set -eu

output=${1:?supply the output executable path}
source_dir="$(cd "$(dirname "$0")" && pwd)"
sdk="$(xcrun --show-sdk-path)"
xcrun clang -arch x86_64 -mmacosx-version-min=15.5 -O2 -fobjc-arc \
    -Wall -Wextra -Wno-unused-parameter -Werror \
    -framework Foundation -framework ApplicationServices \
    -F"$sdk/System/Library/PrivateFrameworks" -framework DisplayServices \
    "$source_dir/main.m" -o "$output"
codesign --force --sign - --timestamp=none --identifier com.geekaudio.display-brightness-sync "$output"
codesign --verify --strict "$output"
