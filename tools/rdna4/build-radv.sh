#!/bin/bash
# Build x86_64 RADV from the pinned Mesa fork. Prints the dylib path.
#
# Optimization env vars:
#   GARNET_OPT_BASELINE=0|1   Omit -march=x86-64-v3 for baseline A/B builds.
#   GARNET_DRY_RUN=0|1        Print resolved Meson optimization flags without building.
# Note: Mesa LTO (-Db_lto=true) is intentionally disabled (blocked upstream by allow-broken-lto).
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/opt-metrics.sh"
dep_reject_retired
case "$#" in
    1) SRC=${GARNET_MESA_SRC:?set GARNET_MESA_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) dep_fail 'usage: build-radv.sh [MESA_SRC] OUT_DIR' ;;
esac

BASELINE="${GARNET_OPT_BASELINE:-0}"
DRY_RUN="${GARNET_DRY_RUN:-0}"

MESON_OPT_ARGS=()
if [ "$BASELINE" != "1" ]; then
    MESON_OPT_ARGS+=("-Dc_args=['-march=x86-64-v3']" "-Dcpp_args=['-march=x86-64-v3']")
fi

if [ "$DRY_RUN" = "1" ]; then
    printf 'DRY_RUN=1\n'
    printf 'GARNET_OPT_BASELINE=%s\n' "$BASELINE"
    printf 'MESON_LTO=disabled\n'
    printf 'MESON_OPT_ARGS=%s\n' "${MESON_OPT_ARGS[*]:-none}"
    exit 0
fi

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
meson setup "$OUT/build" "$SRC" -Dbuildtype=release "${MESON_OPT_ARGS[@]}" -Dgallium-drivers= -Dvulkan-drivers=amd -Dplatforms=macos \
    -Dvideo-codecs=all -Dllvm=disabled "$AMD_LLVM_OPT" -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled \
    -Dgles2=disabled -Dspirv-tools=disabled -Dzstd=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false \
    -Dbuild-aco-tests=false >&2
garnet_opt_run_timed libvulkan_radeon.dylib ninja -C "$OUT/build" src/amd/vulkan/libvulkan_radeon.dylib >&2
LIB="$OUT/build/src/amd/vulkan/libvulkan_radeon.dylib"
[ "$(lipo -archs "$LIB")" = x86_64 ] || dep_fail "$LIB is not thin x86_64"
dep_write_rev "$LIB" mesa
bash "$repo/tools/rdna4/radv-guard.sh" verify "$repo" "$LIB"
garnet_opt_report_binary libvulkan_radeon.dylib "$LIB" off off
echo "$LIB"
