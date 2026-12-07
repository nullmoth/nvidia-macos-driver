#!/bin/bash
# Part of the Local AI package: Hackintosh-cuda by GeekAudio (https://github.com/GeekAudio/Hackintosh-cuda),
# bundled in the NullMoth driver with his permission. This script was added by NullMoth on top of his launcher.
# Downloads the models llama-infer-fast is tested with and checks their SHA-256.
#   Qwen3-8B Q4_K_M            (Qwen/Qwen3-8B-GGUF, 5.0 GB)
#   Qwen3-8B DSpark drafter    (Anbeeld/Qwen3-8B-DSpark-GGUF Q8_0, 1.9 GB, converted to Q4_0)
# Usage: bash ./get-models.sh [directory]   (default: ~/Models/Qwen3-8B)
#        bash ./get-models.sh --hf <owner/repo> <file.gguf> [directory]   any GGUF on Hugging Face
#        (default directory for --hf: ~/Models; checked against the SHA-256 Hugging Face publishes)
# Re-running resumes partial downloads and skips files that already verify.
set -euo pipefail

if [[ ${1:-} == --hf ]]; then
    [[ $# -ge 3 ]] || { printf 'usage: get-models.sh --hf <owner/repo> <file.gguf> [directory]\n' >&2; exit 2; }
    repo=$2 file=$3 dir=${4:-"$HOME/Models"}
else
    dir=${1:-"$HOME/Models/Qwen3-8B"}
fi
mkdir -p "$dir"

fetch() {
    local url=$1 name=$2 sha=$3 path="$dir/$2"
    if [[ -f $path ]] && [[ $(shasum -a 256 "$path" | cut -d' ' -f1) == "$sha" ]]; then
        printf 'ok        %s\n' "$name"
        return
    fi
    printf 'download  %s\n' "$name"
    curl -fL --retry 5 --retry-delay 3 -C - -o "$path.part" "$url"
    if [[ $(shasum -a 256 "$path.part" | cut -d' ' -f1) != "$sha" ]]; then
        printf 'SHA-256 mismatch for %s; delete %s.part and run again.\n' "$name" "$path" >&2
        exit 1
    fi
    mv "$path.part" "$path"
    printf 'ok        %s\n' "$name"
}

if [[ -n ${repo:-} ]]; then
    # Hugging Face reports each LFS file's SHA-256 in the repository tree.
    sha=$(curl -fsL "https://huggingface.co/api/models/$repo/tree/main?recursive=true" |
          /usr/bin/python3 -c 'import json,sys; f=sys.argv[1]; print(next((e.get("lfs",{}).get("oid","") for e in json.load(sys.stdin) if e.get("path")==f), ""))' "$file")
    [[ -n $sha ]] || { printf '%s not found in %s\n' "$file" "$repo" >&2; exit 1; }
    fetch "https://huggingface.co/$repo/resolve/main/$file" "$(basename "$file")" "$sha"
    printf '\nRun:\n  ./llama-infer -m "%s/%s" -ngl 99 -p "Hello" -n 128\n' "$dir" "$(basename "$file")"
    printf '  ./llama-infer-fast -m "%s/%s" -p "Hello" -n 128   (n-gram speculation, no drafter)\n' "$dir" "$(basename "$file")"
    exit 0
fi

fetch https://huggingface.co/Qwen/Qwen3-8B-GGUF/resolve/main/Qwen3-8B-Q4_K_M.gguf \
      Qwen3-8B-Q4_K_M.gguf d98cdcbd03e17ce47681435b5150e34c1417f50b5c0019dd560e4882c5745785
# The drafter is fetched at 8 bits and converted to Q4_0 here: on RTX 5060 the
# Q4_0 drafter runs faster than the published Q4_K_M (138 vs 128 tokens/s).
drafter="$dir/Qwen3-8B-DSpark-Q4_0.gguf"
if [[ -f $drafter ]]; then
    printf 'ok        %s\n' "$(basename "$drafter")"
else
    fetch https://huggingface.co/Anbeeld/Qwen3-8B-DSpark-GGUF/resolve/main/Qwen3-8B-DSpark-Q8_0.gguf \
          Qwen3-8B-DSpark-Q8_0.gguf 8dd56f3a56ddc43bbad7054635539d9a4dfafca40f8e7b517b5b55da60245ef1
    here=$(cd "$(dirname "$0")" && pwd -P)
    printf 'convert   Qwen3-8B-DSpark-Q8_0.gguf -> Q4_0\n'
    DYLD_LIBRARY_PATH="$here/bin" "$here/bin/llama-quantize" --allow-requantize \
        "$dir/Qwen3-8B-DSpark-Q8_0.gguf" "$drafter.part" Q4_0 > "$dir/quantize.log" 2>&1 ||
        { printf 'Drafter conversion failed; see %s/quantize.log\n' "$dir" >&2; exit 1; }
    mv "$drafter.part" "$drafter"
    rm -f "$dir/Qwen3-8B-DSpark-Q8_0.gguf" "$dir/quantize.log"
    printf 'ok        %s\n' "$(basename "$drafter")"
fi

printf '\nModels are in %s\n' "$dir"
printf 'Run:\n  ./llama-infer-fast -m "%s/Qwen3-8B-Q4_K_M.gguf" -md "%s/Qwen3-8B-DSpark-Q4_0.gguf" -p "Hello" -n 256\n' "$dir" "$dir"
