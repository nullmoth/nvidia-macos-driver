#!/bin/bash
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH

NULLMOTH_DIR=/Library/NullMoth
DEST=/Library/NullMoth/ai
SELF_DIR=$(cd "$(dirname "$0")" && pwd)
SELF_SCRIPT="$SELF_DIR/$(basename "$0")"

die() {
  printf 'STOP: %s\n' "$*" >&2
  exit 1
}

usage() {
  cat <<'EOF'
Usage:
  sudo ai_install.sh --stage
  sudo ai_install.sh --remove
  ai_install.sh [--version vX.Y.Z] [--check | --rollback vX.Y.Z]
EOF
}

require_no_symlink() {
  [ ! -L "$1" ] || die "refusing symlink: $1"
}

valid_tag() {
  case "$1" in
    *$'\n'*|"") return 1;;
  esac
  printf '%s\n' "$1" | grep -Eq '^v[0-9]+(\.[0-9]+)*$'
}

MODE=install
REQ_VERSION=""
PASS_ARGS=()

while [ "$#" -gt 0 ]; do
  case "$1" in
    --stage)
      [ "$MODE" = install ] && [ -z "$REQ_VERSION" ] && [ "${#PASS_ARGS[@]}" -eq 0 ] || { usage >&2; exit 2; }
      MODE=stage
      shift
      ;;
    --remove)
      [ "$MODE" = install ] && [ -z "$REQ_VERSION" ] && [ "${#PASS_ARGS[@]}" -eq 0 ] || { usage >&2; exit 2; }
      MODE=remove
      shift
      ;;
    --version)
      [ "$MODE" = install ] && [ "$#" -ge 2 ] || { usage >&2; exit 2; }
      REQ_VERSION=$2
      shift 2
      ;;
    --version=*)
      [ "$MODE" = install ] || { usage >&2; exit 2; }
      REQ_VERSION=${1#*=}
      shift
      ;;
    --check)
      [ "$MODE" = install ] || { usage >&2; exit 2; }
      PASS_ARGS+=(--check)
      shift
      ;;
    --rollback)
      [ "$MODE" = install ] && [ "$#" -ge 2 ] || { usage >&2; exit 2; }
      valid_tag "$2" || die "invalid rollback version tag: $2"
      PASS_ARGS+=(--rollback "$2")
      shift 2
      ;;
    --rollback=*)
      [ "$MODE" = install ] || { usage >&2; exit 2; }
      ROLLBACK_TAG=${1#*=}
      valid_tag "$ROLLBACK_TAG" || die "invalid rollback version tag: $ROLLBACK_TAG"
      PASS_ARGS+=(--rollback "$ROLLBACK_TAG")
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      usage >&2
      exit 2
      ;;
  esac
done

UID_NOW=$(id -u)

if [ "$MODE" = stage ]; then
  [ "$UID_NOW" -eq 0 ] || die "--stage must run as root"
  [ -f "$SELF_SCRIPT" ] && [ ! -L "$SELF_SCRIPT" ] || die "helper script is missing or a symlink"
  require_no_symlink "$NULLMOTH_DIR"
  if [ -e "$NULLMOTH_DIR" ]; then
    [ -d "$NULLMOTH_DIR" ] || die "$NULLMOTH_DIR is not a directory"
  else
    mkdir -m 755 "$NULLMOTH_DIR" || die "create $NULLMOTH_DIR"
  fi
  require_no_symlink "$NULLMOTH_DIR"
  chown root:wheel "$NULLMOTH_DIR" && chmod 755 "$NULLMOTH_DIR" || die "set permissions on $NULLMOTH_DIR"

  require_no_symlink "$DEST"
  if [ -e "$DEST" ]; then
    [ -d "$DEST" ] || die "$DEST is not a directory"
  else
    mkdir -m 755 "$DEST" || die "create $DEST"
  fi
  require_no_symlink "$DEST"
  chown root:wheel "$DEST" && chmod 755 "$DEST" || die "set permissions on $DEST"

  TMP_SCRIPT="$DEST/.ai_install.sh.tmp.$$"
  TMP_MARKER="$DEST/.enabled.tmp.$$"
  rm -f "$TMP_SCRIPT" "$TMP_MARKER" || die "clear temporary staging files"
  if ! (cp "$SELF_SCRIPT" "$TMP_SCRIPT" && chown root:wheel "$TMP_SCRIPT" && chmod 755 "$TMP_SCRIPT"); then
    rm -f "$TMP_SCRIPT"
    die "stage ai_install.sh"
  fi
  require_no_symlink "$DEST/ai_install.sh"
  if ! mv -f "$TMP_SCRIPT" "$DEST/ai_install.sh"; then
    rm -f "$TMP_SCRIPT"
    die "install ai_install.sh"
  fi

  if ! (printf 'enabled\n' > "$TMP_MARKER" && chown root:wheel "$TMP_MARKER" && chmod 644 "$TMP_MARKER"); then
    rm -f "$TMP_MARKER"
    die "stage opt-in marker"
  fi
  require_no_symlink "$DEST/enabled"
  if ! mv -f "$TMP_MARKER" "$DEST/enabled"; then
    rm -f "$TMP_MARKER"
    die "install opt-in marker"
  fi
  exit 0
fi

if [ "$MODE" = remove ]; then
  [ "$UID_NOW" -eq 0 ] || die "--remove must run as root"
  require_no_symlink "$NULLMOTH_DIR"
  require_no_symlink "$DEST"
  if [ -e "$DEST" ]; then
    [ -d "$DEST" ] || die "$DEST is not a directory"
    rm -rf "$DEST" || die "remove $DEST"
  fi
  echo "Local AI staging removed from $DEST."
  echo "Any per-user copy under ~/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference is GeekAudio's own install and was left in place."
  echo "To remove it for your user account, run:"
  echo '  rm -rf "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference"'
  echo "Downloaded models stay where you saved them (for example ~/Models/Qwen3-8B)."
  exit 0
fi

if [ "$UID_NOW" -eq 0 ]; then
  echo "Run Local AI installation as your normal user account (not root):" >&2
  echo "  /Library/NullMoth/ai/ai_install.sh" >&2
  exit 1
fi

removal_help() {
  echo "To remove Local AI from this account:"
  echo '  rm -rf "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference"'
  echo "Downloaded models stay where you saved them (for example ~/Models/Qwen3-8B); delete that folder too if you no longer need it."
  echo "To remove the driver's Local AI helper: sudo /Library/NullMoth/ai/ai_install.sh --remove"
}

if [ -n "$REQ_VERSION" ]; then
  valid_tag "$REQ_VERSION" || die "invalid version tag: $REQ_VERSION"
fi

if [ "${#PASS_ARGS[@]}" -gt 0 ]; then
  [ -z "$REQ_VERSION" ] || die "--version cannot be combined with --check or --rollback"
  INFERENCE_ROOT=${HACKINTOSH_CUDA_INFERENCE_HOME:-"$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference"}
  INSTALLED_SCRIPT="$INFERENCE_ROOT/current/install.sh"
  [ -f "$INSTALLED_SCRIPT" ] || die "Local AI is not installed for this account; run /Library/NullMoth/ai/ai_install.sh first"
  /bin/bash "$INSTALLED_SCRIPT" "${PASS_ARGS[@]}"
  exit $?
fi

API_BASE="https://api.github.com/repos/GeekAudio/Hackintosh-cuda"
DOWNLOAD_PREFIX="https://github.com/GeekAudio/Hackintosh-cuda/releases/download/"
CURL_PROTO="=https"

if [ -n "${NULLMOTH_AI_API:-}" ]; then
  API_BASE="${NULLMOTH_AI_API%/}"
  DOWNLOAD_PREFIX="${NULLMOTH_AI_DOWNLOAD_PREFIX:-}"
  [ -n "$DOWNLOAD_PREFIX" ] || die "NULLMOTH_AI_DOWNLOAD_PREFIX is required when NULLMOTH_AI_API is set"
  case "$API_BASE" in
    http://127.0.0.1:*|http://127.0.0.1/*|http://\[::1\]:*|http://\[::1\]/*)
      CURL_PROTO="=http,https"
      ;;
    https://*)
      CURL_PROTO="=https"
      ;;
    *)
      die "unsupported NULLMOTH_AI_API URL"
      ;;
  esac
fi

TMP_BASE="${NULLMOTH_AI_TMP:-${TMPDIR:-/tmp}}"
TMP_BASE="${TMP_BASE%/}"
[ -d "$TMP_BASE" ] && [ ! -L "$TMP_BASE" ] || die "temporary directory parent is missing or a symlink"

TMP_DIR=""
cleanup() {
  if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
    rm -rf "$TMP_DIR"
  fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

TMP_DIR=$(mktemp -d "$TMP_BASE/nullmoth-ai.XXXXXX") && [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ] || die "create private temporary folder"
chmod 700 "$TMP_DIR" || die "restrict private temporary folder"

if [ -n "$REQ_VERSION" ]; then
  RELEASE_URL="$API_BASE/releases/tags/$REQ_VERSION"
else
  RELEASE_URL="$API_BASE/releases/latest"
fi

/usr/bin/curl --proto "$CURL_PROTO" --proto-redir "$CURL_PROTO" --tlsv1.2 -fL --retry 3 --connect-timeout 20 -sS \
  -H 'Accept: application/vnd.github+json' \
  -H 'User-Agent: NullMoth-Local-AI' \
  -o "$TMP_DIR/release.json" \
  "$RELEASE_URL" || die "failed to fetch release metadata from $RELEASE_URL"

cat > "$TMP_DIR/parse.js" <<'EOF'
ObjC.import("Foundation");

function run(argv) {
  var jsonPath = argv[0];
  var requestedTag = argv.length > 1 ? argv[1] : "";
  var downloadPrefix = argv.length > 2 ? argv[2] : "";
  var data = $.NSData.dataWithContentsOfFile(jsonPath);
  var nsstr = data ? $.NSString.alloc.initWithDataEncoding(data, $.NSUTF8StringEncoding) : null;
  var text = nsstr ? ObjC.unwrap(nsstr) : null;
  if (typeof text !== "string" || text.length === 0) {
    throw new Error("cannot read release metadata");
  }
  var rel = JSON.parse(text);
  if (!rel || typeof rel !== "object" || Array.isArray(rel)) {
    throw new Error("release metadata is not a JSON object");
  }
  var tag = rel.tag_name;
  if (typeof tag !== "string" || !/^v[0-9]+(\.[0-9]+)*$/.test(tag)) {
    throw new Error("invalid release tag");
  }
  if (requestedTag !== "" && tag !== requestedTag) {
    throw new Error("release tag does not match requested version");
  }
  if (requestedTag === "" && rel.prerelease === true) {
    throw new Error("latest release is a prerelease");
  }
  if (!Array.isArray(rel.assets)) {
    throw new Error("release metadata has no assets array");
  }
  var pattern = /^Hackintosh-cuda-v[0-9]+(\.[0-9]+)*\.zip$/;
  var matches = [];
  for (var i = 0; i < rel.assets.length; i++) {
    var item = rel.assets[i];
    if (item && typeof item === "object" && typeof item.name === "string" && pattern.test(item.name)) {
      matches.push(item);
    }
  }
  if (matches.length === 0) {
    throw new Error("no matching Hackintosh-cuda asset found");
  }
  if (matches.length > 1) {
    throw new Error("multiple matching Hackintosh-cuda assets found");
  }
  var asset = matches[0];
  var expectedName = "Hackintosh-cuda-" + tag + ".zip";
  if (asset.name !== expectedName) {
    throw new Error("asset name does not match release tag");
  }
  if (typeof asset.digest !== "string" || !/^sha256:[0-9a-f]{64}$/.test(asset.digest)) {
    throw new Error("missing or invalid SHA-256 digest");
  }
  var sha = asset.digest.slice(7);
  var url = asset.browser_download_url;
  if (typeof url !== "string" || url.length === 0 || /[\r\n\t ]/.test(url)) {
    throw new Error("missing or invalid asset download URL");
  }
  if (downloadPrefix === "" || url.indexOf(downloadPrefix) !== 0) {
    throw new Error("asset download URL outside allowed prefix");
  }
  var size = asset.size;
  if (typeof size !== "number" || !isFinite(size) || size < 0 || Math.floor(size) !== size) {
    throw new Error("invalid asset size");
  }
  return [tag, asset.name, String(size), sha, url].join("\n");
}
EOF

META=$(/usr/bin/osascript -l JavaScript "$TMP_DIR/parse.js" "$TMP_DIR/release.json" "$REQ_VERSION" "$DOWNLOAD_PREFIX") || die "invalid release metadata"

TAG_NAME=""
ASSET_NAME=""
ASSET_SIZE=""
ASSET_SHA=""
ASSET_URL=""
{
  IFS= read -r TAG_NAME
  IFS= read -r ASSET_NAME
  IFS= read -r ASSET_SIZE
  IFS= read -r ASSET_SHA
  IFS= read -r ASSET_URL
} <<EOF
$META
EOF

valid_tag "$TAG_NAME" || die "invalid release tag"
[ "$ASSET_NAME" = "Hackintosh-cuda-$TAG_NAME.zip" ] || die "asset name does not match release tag"
printf '%s\n' "$ASSET_SIZE" | grep -Eq '^[0-9]+$' || die "invalid asset size"
printf '%s\n' "$ASSET_SHA" | grep -Eq '^[0-9a-f]{64}$' || die "invalid asset digest"
case "$ASSET_URL" in
  "$DOWNLOAD_PREFIX"*) ;;
  *) die "asset URL outside allowed prefix";;
esac

if [ "$ASSET_SIZE" -ge 1048576 ]; then
  SIZE_MB=$(( (ASSET_SIZE + 524288) / 1048576 ))
  SIZE_TEXT="${SIZE_MB} MB (${ASSET_SIZE} bytes)"
else
  SIZE_TEXT="${ASSET_SIZE} bytes"
fi

echo "Local AI: Hackintosh-cuda ${TAG_NAME} (${SIZE_TEXT})"
echo "Author: GeekAudio (https://github.com/GeekAudio/Hackintosh-cuda)"
echo "Licence: PolyForm Noncommercial 1.0.0"
echo "Downloading ${ASSET_NAME}..."

CURL_UI=(-sS)
if [ -t 2 ]; then
  CURL_UI=(--progress-bar)
fi

/usr/bin/curl --proto "$CURL_PROTO" --proto-redir "$CURL_PROTO" --tlsv1.2 -fL --retry 3 --connect-timeout 20 "${CURL_UI[@]}" \
  -o "$TMP_DIR/$ASSET_NAME" \
  "$ASSET_URL" || die "failed to download $ASSET_NAME"

GOT_SHA=$(shasum -a 256 "$TMP_DIR/$ASSET_NAME" | awk '{print $1}')
[ "$GOT_SHA" = "$ASSET_SHA" ] || die "SHA-256 mismatch for $ASSET_NAME (got $GOT_SHA, expected $ASSET_SHA)"

/usr/bin/unzip -tq "$TMP_DIR/$ASSET_NAME" >/dev/null 2>&1 || die "zip integrity check failed for $ASSET_NAME"
/usr/bin/unzip -Z1 "$TMP_DIR/$ASSET_NAME" > "$TMP_DIR/entries.txt" || die "failed to list entries in $ASSET_NAME"
[ -s "$TMP_DIR/entries.txt" ] || die "zip archive is empty"

EXPECTED_TOP="Hackintosh-cuda-$TAG_NAME"
while IFS= read -r entry; do
  case "$entry" in
    /*) die "zip entry has absolute path: $entry";;
    ..|../*|*/..|*/../*|*\\*) die "zip entry has parent traversal: $entry";;
    "$EXPECTED_TOP/"*) ;;
    *) die "zip entry outside $EXPECTED_TOP/: $entry";;
  esac
done < "$TMP_DIR/entries.txt"

mkdir -p "$TMP_DIR/unpack" || die "create unpack folder"
/usr/bin/unzip -q "$TMP_DIR/$ASSET_NAME" -d "$TMP_DIR/unpack" || die "failed to unpack $ASSET_NAME"

UNPACK_DIR="$TMP_DIR/unpack/$EXPECTED_TOP"
[ -d "$UNPACK_DIR" ] && [ ! -L "$UNPACK_DIR" ] || die "expected folder $EXPECTED_TOP missing after unpack"
[ -f "$UNPACK_DIR/install.sh" ] && [ ! -L "$UNPACK_DIR/install.sh" ] || die "$EXPECTED_TOP/install.sh is missing"
[ -f "$UNPACK_DIR/LICENSE" ] && [ ! -L "$UNPACK_DIR/LICENSE" ] || die "$EXPECTED_TOP/LICENSE is missing"

( cd "$UNPACK_DIR" && /bin/bash ./install.sh )
RC=$?

if [ "$RC" -ne 0 ]; then
  echo
  echo "Local AI did not install on this Mac (see the messages above). Your current Local AI version, if any, is unchanged."
  removal_help
fi

if [ "$RC" -eq 0 ]; then
  cat <<'EOF'

Local AI is installed (Hackintosh-cuda by GeekAudio).
To download Qwen3-8B and run fast inference:
  cd "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference/current"
  models="$HOME/Models/Qwen3-8B"
  bash ./get-models.sh "$models"
  ./llama-infer-fast -m "$models/Qwen3-8B-Q4_K_M.gguf" \
      -md "$models/Qwen3-8B-DSpark-Q4_0.gguf" \
      -p 'Explain how a CPU cache works.' -n 128
EOF
fi

exit "$RC"
