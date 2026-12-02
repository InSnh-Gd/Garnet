#!/bin/bash
# Build thin x86_64 Khronos Vulkan-Loader (/Library/Vulkan/lib/libvulkan.1.dylib)
# and the zero-C-code Mach-O re-export bridge (/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib).
#
# Usage:
#   bash tools/rdna4/build-vulkan-loader.sh [VULKAN_LOADER_SRC] OUT_DIR
#   bash tools/rdna4/build-vulkan-loader.sh --bridge-only LIBVULKAN_DYLIB OUT_DIR
#
# Environment:
#   GARNET_VULKAN_LOADER_SRC   KhronosGroup/Vulkan-Loader checkout (when not passed as $1)
#   GARNET_VULKAN_HEADERS_SRC  Optional Vulkan-Headers install/source prefix for offline builds
#   SIGN=0|1                   SIGN=1 signs both dylibs with GARNET_SIGN_CA_DIR via sign-with-anchor.sh;
#                              SIGN=0 (default) applies ad-hoc codesign when available (or unsigned if AD_HOC_SIGN=0)
#   GARNET_SIGN_CA_DIR         CA directory required when SIGN=1
#   MACOSX_DEPLOYMENT_TARGET   Minimum macOS target (default: 14.0)
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired

LOADER_INSTALL_NAME=/Library/Vulkan/lib/libvulkan.1.dylib
BRIDGE_INSTALL_NAME=@rpath/libMoltenVK.dylib
MIN_MACOS=${MACOSX_DEPLOYMENT_TARGET:-14.0}
SIGN=${SIGN:-0}
AD_HOC_SIGN=${AD_HOC_SIGN:-1}

usage() {
    cat >&2 <<'EOF'
Usage:
  build-vulkan-loader.sh [VULKAN_LOADER_SRC] OUT_DIR
  build-vulkan-loader.sh --bridge-only LIBVULKAN_DYLIB OUT_DIR
EOF
}

verify_dylib_deps() {
    local dylib=$1
    local expected_id=$2
    local actual_id deps
    actual_id=$(otool -D "$dylib" | sed -n '2p' | tr -d '[:space:]')
    [ "$actual_id" = "$expected_id" ] \
        || dep_fail "$dylib has install_name '$actual_id' (expected '$expected_id')"
    [ "$(lipo -archs "$dylib")" = x86_64 ] \
        || dep_fail "$dylib is not thin x86_64"
    deps=$(otool -L "$dylib" | tail -n +3 | awk '{print $1}')
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        case "$dep" in
            /System/Library/*|/usr/lib/*|/Library/Vulkan/*|@rpath/*|@loader_path/*) ;;
            *) dep_fail "$dylib links unexpected non-system library: $dep" ;;
        esac
    done <<< "$deps"
}

verify_bridge_reexport() {
    local bridge=$1
    local expected_target=$2
    otool -l "$bridge" | awk -v target="$expected_target" '
        /cmd LC_REEXPORT_DYLIB/ { in_reexport = 1; next }
        in_reexport && /^[[:space:]]*name / {
            if ($2 == target) { found = 1 }
            in_reexport = 0
        }
        END { exit !found }
    ' || dep_fail "$bridge missing LC_REEXPORT_DYLIB targeting $expected_target"
}

sign_artifact() {
    local target=$1
    case "$SIGN" in
        1)
            [ -n "${GARNET_SIGN_CA_DIR:-}" ] \
                || dep_fail 'SIGN=1 requires GARNET_SIGN_CA_DIR pointing to Garnet Local Root CA material'
            bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$target"
            if command -v codesign >/dev/null 2>&1; then
                codesign --verify --strict "$target" >/dev/null \
                    || dep_fail "codesign verify failed for CA-signed $target"
            fi
            ;;
        0)
            if [ "$AD_HOC_SIGN" = 1 ] && command -v codesign >/dev/null 2>&1; then
                codesign --force -s - "$target" >/dev/null 2>&1 \
                    || dep_fail "ad-hoc codesign failed for $target"
                codesign --verify --strict "$target" >/dev/null \
                    || dep_fail "codesign verify failed for $target"
            fi
            ;;
        *)
            dep_fail "invalid SIGN value '$SIGN' (expected 0 or 1)"
            ;;
    esac
}

build_bridge() {
    local loader_dylib=$1
    local bridge_dir=$2
    local bridge_out="$bridge_dir/libMoltenVK.dylib"
    local compiler=${CC:-clang}
    mkdir -p "$bridge_dir"
    rm -f "$bridge_out"
    # Link an empty C translation unit with -Wl,-reexport_library so every Vulkan Loader
    # entry point (vkGetInstanceProcAddr, vkGetDeviceProcAddr, vkCreateMetalSurfaceEXT, ...)
    # is re-exported verbatim with zero custom wrapper code.
    "$compiler" -arch x86_64 -dynamiclib \
        "-mmacosx-version-min=$MIN_MACOS" \
        -x c /dev/null \
        "-Wl,-reexport_library,$loader_dylib" \
        -install_name "$BRIDGE_INSTALL_NAME" \
        -compatibility_version 1.0.0 \
        -current_version 1.0.0 \
        -o "$bridge_out" >&2
    verify_dylib_deps "$bridge_out" "$BRIDGE_INSTALL_NAME"
    verify_bridge_reexport "$bridge_out" "$LOADER_INSTALL_NAME"
    sign_artifact "$bridge_out"
    printf '%s\n' "$bridge_out"
}

bridge_only=0
if [ "${1:-}" = '--help' ] || [ "${1:-}" = '-h' ]; then
    usage
    exit 0
fi
if [ "${1:-}" = '--bridge-only' ]; then
    bridge_only=1
    shift
fi

[ "$(uname -s)" = Darwin ] || dep_fail 'build-vulkan-loader.sh must run on macOS (Darwin)'

if [ "$bridge_only" -eq 1 ]; then
    [ "$#" -eq 2 ] || { usage; exit 2; }
    EXISTING_LOADER=$(cd "$(dirname "$1")" && pwd -P)/$(basename "$1")
    [ -f "$EXISTING_LOADER" ] || dep_fail "loader dylib not found: $EXISTING_LOADER"
    OUT=$(dep_output "${2:?output directory required}" "$repo")
    verify_dylib_deps "$EXISTING_LOADER" "$LOADER_INSTALL_NAME"
    dep_check_exports "$EXISTING_LOADER" \
        vkGetInstanceProcAddr \
        vkGetDeviceProcAddr \
        vkCreateMetalSurfaceEXT \
        vkCreateInstance \
        vkEnumeratePhysicalDevices
    BRIDGE_OUT=$(build_bridge "$EXISTING_LOADER" "$OUT/garnet-mvk-bridge")
    printf '%s\n' "$BRIDGE_OUT"
    exit 0
fi

case "$#" in
    1) SRC=${GARNET_VULKAN_LOADER_SRC:?set GARNET_VULKAN_LOADER_SRC or pass VULKAN_LOADER_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) usage; exit 2 ;;
esac

dep_load_lock "$repo/deps/deps.lock"
[ -n "${VULKAN_LOADER_COMMIT:-}" ] || dep_fail 'deps/deps.lock is missing VULKAN_LOADER_COMMIT'

SRC=$(cd "${SRC:?Vulkan-Loader checkout required}" && pwd -P)
dep_checkout "$SRC" "$VULKAN_LOADER_COMMIT"
OUT=$(dep_output "${OUT:?output directory required}" "$repo")
OUT=$(dep_output "$OUT" "$SRC")

command -v cmake >/dev/null 2>&1 || dep_fail 'Required tool not found in PATH: cmake'
command -v otool >/dev/null 2>&1 || dep_fail 'Required tool not found in PATH: otool'
command -v install_name_tool >/dev/null 2>&1 || dep_fail 'Required tool not found in PATH: install_name_tool'
command -v lipo >/dev/null 2>&1 || dep_fail 'Required tool not found in PATH: lipo'

mkdir -p "$OUT"
BUILD_DIR="$OUT/build"
STAGE_DIR="$OUT/stage"
rm -rf "$BUILD_DIR" "$STAGE_DIR"

cmake_args=(
    -S "$SRC"
    -B "$BUILD_DIR"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_OSX_ARCHITECTURES=x86_64
    "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN_MACOS"
    -DCMAKE_INSTALL_PREFIX="$STAGE_DIR"
    -DCMAKE_INSTALL_NAME_DIR=/Library/Vulkan/lib
    -DBUILD_TESTS=OFF
    -DBUILD_WERROR=OFF
    -DENABLE_WERROR=OFF
)

if command -v ninja >/dev/null 2>&1; then
    cmake_args+=(-G Ninja)
fi

if [ -n "${GARNET_VULKAN_HEADERS_SRC:-}" ]; then
    HEADERS_SRC=$(cd "$GARNET_VULKAN_HEADERS_SRC" && pwd -P)
    if [ -d "$HEADERS_SRC/include/vulkan" ] && [ -d "$HEADERS_SRC/share/cmake/VulkanHeaders" ]; then
        cmake_args+=("-DVulkanHeaders_DIR=$HEADERS_SRC/share/cmake/VulkanHeaders")
    elif [ -f "$HEADERS_SRC/CMakeLists.txt" ]; then
        HEADERS_STAGE="$OUT/headers-stage"
        rm -rf "$OUT/headers-build" "$HEADERS_STAGE"
        cmake -S "$HEADERS_SRC" -B "$OUT/headers-build" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$HEADERS_STAGE" >&2
        cmake --install "$OUT/headers-build" >&2
        cmake_args+=("-DCMAKE_PREFIX_PATH=$HEADERS_STAGE")
    else
        dep_fail "invalid GARNET_VULKAN_HEADERS_SRC: $HEADERS_SRC"
    fi
else
    cmake_args+=(-DUPDATE_DEPS=ON)
fi

cmake "${cmake_args[@]}" >&2
cmake --build "$BUILD_DIR" --parallel "${JOBS:-4}" >&2
cmake --install "$BUILD_DIR" >&2

RAW_LOADER=$(find "$STAGE_DIR/lib" -maxdepth 1 -type f -name 'libvulkan.1.*.dylib' | head -n 1)
if [ -z "$RAW_LOADER" ] && [ -f "$STAGE_DIR/lib/libvulkan.1.dylib" ]; then
    RAW_LOADER="$STAGE_DIR/lib/libvulkan.1.dylib"
fi
[ -n "$RAW_LOADER" ] && [ -f "$RAW_LOADER" ] \
    || dep_fail "built libvulkan.1.dylib not found under $STAGE_DIR/lib"

mkdir -p "$OUT/lib" "$OUT/garnet-mvk-bridge"
LOADER_OUT="$OUT/lib/libvulkan.1.dylib"
cp -f "$RAW_LOADER" "$LOADER_OUT"
chmod 755 "$LOADER_OUT"
install_name_tool -id "$LOADER_INSTALL_NAME" "$LOADER_OUT"

verify_dylib_deps "$LOADER_OUT" "$LOADER_INSTALL_NAME"
dep_check_exports "$LOADER_OUT" \
    vkGetInstanceProcAddr \
    vkGetDeviceProcAddr \
    vkCreateMetalSurfaceEXT \
    vkCreateInstance \
    vkEnumeratePhysicalDevices

sign_artifact "$LOADER_OUT"
dep_write_rev "$LOADER_OUT" vulkan-loader

BRIDGE_OUT=$(build_bridge "$LOADER_OUT" "$OUT/garnet-mvk-bridge")

printf 'LOADER=%s\nBRIDGE=%s\n' "$LOADER_OUT" "$BRIDGE_OUT"
