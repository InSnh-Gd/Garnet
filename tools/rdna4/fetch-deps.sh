#!/bin/bash
set -euo pipefail
export LC_ALL=C
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired
[ "$#" -eq 1 ] && [ -n "$1" ] || dep_fail 'usage: fetch-deps.sh OUT_DIR'
dep_load_lock "$repo/deps/deps.lock"
out=$(dep_output "$1" "$repo")
mkdir -p "$out"

fetch() {
    local dir="$out/$1" url=$2 pin=$3
    [ ! -L "$dir" ] || dep_fail "checkout path is a symlink: $dir"
    dir=$(dep_output "$dir" "$repo")
    if [ ! -e "$dir" ]; then
        git init -q --template= "$dir"
        git -C "$dir" -c protocol.allow=never -c protocol.https.allow=always -c protocol.file.allow=always \
            fetch -q --depth 1 --no-tags -- "$url" "$pin"
        git -C "$dir" checkout -q --detach FETCH_HEAD
    fi
    dep_checkout "$dir" "$pin"
}

fetch mesa "${GARNET_MESA_FETCH_URL:-$MESA_REPO}" "$MESA_COMMIT"
fetch metal2vulkan "${GARNET_M2V_FETCH_URL:-$M2V_REPO}" "$M2V_COMMIT"
if [ -n "${VULKAN_LOADER_COMMIT:-}" ]; then
    fetch vulkan-loader "${GARNET_VULKAN_LOADER_FETCH_URL:-$VULKAN_LOADER_REPO}" "$VULKAN_LOADER_COMMIT"
    printf 'GARNET_MESA_SRC=%q\nGARNET_M2V_SRC=%q\nGARNET_VULKAN_LOADER_SRC=%q\n' \
        "$out/mesa" "$out/metal2vulkan" "$out/vulkan-loader"
else
    printf 'GARNET_MESA_SRC=%q\nGARNET_M2V_SRC=%q\n' "$out/mesa" "$out/metal2vulkan"
fi
