#!/bin/bash
# Build the x86_64 translator from the pinned metal2vulkan workspace. Prints the dylib path.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired
case "$#" in
    1) SRC=${GARNET_M2V_SRC:?set GARNET_M2V_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) dep_fail 'usage: build-xlate.sh [M2V_SRC] OUT_DIR' ;;
esac
dep_load_lock "$repo/deps/deps.lock"
SRC=$(cd "${SRC:?metal2vulkan checkout required}" && pwd -P)
dep_checkout "$SRC" "$M2V_COMMIT"
OUT=$(dep_output "${OUT:?output directory required}" "$repo")
OUT=$(dep_output "$OUT" "$SRC")
mkdir -p "$OUT"
(cd "$SRC" && CARGO_TARGET_DIR="$OUT/target" MACOSX_DEPLOYMENT_TARGET=12.0 \
    cargo build --release -p garnetxlate --target x86_64-apple-darwin >&2)
LIB="$OUT/target/x86_64-apple-darwin/release/libgarnetxlate.dylib"
[ "$(lipo -archs "$LIB")" = x86_64 ] || dep_fail "$LIB is not thin x86_64"
install_name_tool -id @rpath/libgarnetxlate.dylib "$LIB"
dep_write_rev "$LIB" metal2vulkan
bash "$repo/tools/rdna4/xlate-guard.sh" verify "$repo" "$LIB"
echo "$LIB"
