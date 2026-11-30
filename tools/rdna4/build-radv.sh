#!/bin/bash
# Build x86_64 RADV from the pinned Mesa fork. Prints the dylib path.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired
case "$#" in
    1) SRC=${GARNET_MESA_SRC:?set GARNET_MESA_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) dep_fail 'usage: build-radv.sh [MESA_SRC] OUT_DIR' ;;
esac
dep_load_lock "$repo/deps/deps.lock"
SRC=$(cd "${SRC:?Mesa checkout required}" && pwd -P)
dep_checkout "$SRC" "$MESA_COMMIT"
OUT=$(dep_output "${OUT:?output directory required}" "$repo")
OUT=$(dep_output "$OUT" "$SRC")
mkdir -p "$OUT"
rm -rf "$OUT/build"
AMD_LLVM_OPT=-Damd-use-llvm=false
if grep -q "'amd-options'" "$SRC/meson.options" 2>/dev/null; then
    AMD_LLVM_OPT=-Damd-options=
fi
LDFLAGS="${LDFLAGS:+$LDFLAGS }-framework CoreGraphics" \
meson setup "$OUT/build" "$SRC" -Dbuildtype=release -Dgallium-drivers= -Dvulkan-drivers=amd -Dplatforms=macos \
    -Dvideo-codecs=all -Dllvm=disabled "$AMD_LLVM_OPT" -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled \
    -Dgles2=disabled -Dspirv-tools=disabled -Dzstd=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false \
    -Dbuild-aco-tests=false >&2
ninja -C "$OUT/build" src/amd/vulkan/libvulkan_radeon.dylib >&2
LIB="$OUT/build/src/amd/vulkan/libvulkan_radeon.dylib"
[ "$(lipo -archs "$LIB")" = x86_64 ] || dep_fail "$LIB is not thin x86_64"
dep_write_rev "$LIB" mesa
bash "$repo/tools/rdna4/radv-guard.sh" verify "$repo" "$LIB"
echo "$LIB"
