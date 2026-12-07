#!/bin/bash
# ai_install.sh [--stage-only]
#
# Local AI (llama.cpp on the GPU through CUDA over NVK). The inference package is Hackintosh-cuda by GeekAudio
# (https://github.com/GeekAudio/Hackintosh-cuda, PolyForm Noncommercial 1.0.0), bundled with his permission and
# shipped with its own LICENSE and NOTICE files. NullMoth contributed the RTX 5060 speed and stability work in it.
#
# As root with --stage-only (how install.sh runs it): copies the package and this script to /Library/NullMoth/ai and
# stops. As root without it: also installs for the logged-in user when the NVIDIA driver is already running.
# As a user (after the restart that loads a new driver):  /Library/NullMoth/ai/ai_install.sh
# The package's own install.sh does the work: it checks every file, runs a GPU test and installs under
# ~/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference. Nothing here downloads anything.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
HERE=$(cd "$(dirname "$0")" && pwd)
NAME=Hackintosh-cuda-v3.3.0
ZIP_SHA=@AI_ZIP_SHA256@
DEST=/Library/NullMoth/ai

say() { printf '   %s\n' "$*"; }

zip_ok() {
    [ -f "$1" ] && [ "$(shasum -a 256 "$1" | cut -d' ' -f1)" = "$ZIP_SHA" ]
}

run_as_user() {
    # $1 = user. Unpack into a private temp dir owned by the user and run the package's installer as that user.
    local user=$1 home tmp
    home=$(dscl . -read "/Users/$user" NFSHomeDirectory 2>/dev/null | awk '{print $2}')
    [ -n "$home" ] && [ -d "$home" ] || { say "Local AI: no home folder for $user; skipped"; return 1; }
    tmp=$(sudo -u "$user" mktemp -d /tmp/nullmoth-ai.XXXXXX) || return 1
    sudo -u "$user" /usr/bin/unzip -q "$DEST/$NAME.zip" -d "$tmp" || { rm -rf "$tmp"; return 1; }
    ( cd "$tmp/$NAME" && sudo -u "$user" -H env HOME="$home" /bin/bash ./install.sh )
    local rc=$?
    rm -rf "$tmp"
    return $rc
}

if [ "$(id -u)" = 0 ]; then
    zip_ok "$HERE/ai/$NAME.zip" || { say "Local AI: the bundled package is missing or its SHA-256 differs; skipped"; exit 1; }
    mkdir -p "$DEST" && chmod 755 /Library/NullMoth "$DEST"
    cp "$HERE/ai/$NAME.zip" "$DEST/$NAME.zip" && cp "$HERE/ai_install.sh" "$DEST/ai_install.sh" || exit 1
    chown -R root:wheel "$DEST"; chmod 644 "$DEST/$NAME.zip"; chmod 755 "$DEST/ai_install.sh"
    [ "${1:-}" = --stage-only ] && exit 0
    user=$(stat -f%Su /dev/console)
    if [ -z "$user" ] || [ "$user" = root ] || [ "$user" = loginwindow ]; then
        say "Local AI is staged. After logging in, run: /Library/NullMoth/ai/ai_install.sh"
        exit 0
    fi
    if ! /usr/sbin/kextstat -l 2>/dev/null | grep -q 'NVRM'; then
        say "Local AI is staged. After the restart, run: /Library/NullMoth/ai/ai_install.sh"
        exit 0
    fi
    run_as_user "$user" && exit 0
    say "Local AI did not install (see above). After the restart, run: /Library/NullMoth/ai/ai_install.sh"
    exit 1
fi

# As the user.
zip_ok "$DEST/$NAME.zip" || { echo "The Local AI package in $DEST is missing or damaged; reinstall the driver."; exit 1; }
tmp=$(mktemp -d /tmp/nullmoth-ai.XXXXXX) || exit 1
/usr/bin/unzip -q "$DEST/$NAME.zip" -d "$tmp" || { rm -rf "$tmp"; exit 1; }
( cd "$tmp/$NAME" && /bin/bash ./install.sh ); rc=$?
rm -rf "$tmp"
[ $rc = 0 ] && cat <<'EOF'

Local AI is installed (Hackintosh-cuda by GeekAudio). Download Qwen3-8B and its drafter, then run:
  cd "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference/current"
  bash ./get-models.sh && ./llama-infer-fast -m ~/Models/Qwen3-8B/Qwen3-8B-Q4_K_M.gguf \
      -md ~/Models/Qwen3-8B/Qwen3-8B-DSpark-Q4_0.gguf -p 'Hello' -n 256
EOF
exit $rc
