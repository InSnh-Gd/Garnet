#!/bin/bash
# Copyright 2026 Garnet Contributors
# SPDX-License-Identifier: MIT
#
# Build thin x86_64 macOS OpenGL 4.6 / GLES 3.2 Zink runtime artifacts:
#   - libgallium-<mesa-version>.dylib (Zink-only, zero LLVM, rpath /Library/Vulkan/lib)
#   - libEGL.1.dylib (+ libEGL.dylib symlink, _EGL_PLATFORM_MACOS)
#   - libGLESv2.2.dylib (+ libGLESv2.dylib symlink)
#   - libGLzink.dylib (OSMesaGetProcAddress shim for LWJGL 3 + denylist fallback)
#   - libglfw.3.dylib (+ libglfw.dylib symlink, GLFW 3.4 + desktop-GL-over-EGL patch)
#   - garnet-gl-test (offscreen + onscreen OpenGL 4.6 Core self-test)
#
# Usage:
#   bash tools/rdna4/build-zink-gl.sh \
#       --mesa-dir MESA_SRC --glfw-dir GLFW_SRC --out-dir OUT_DIR \
#       [--vulkan-loader-lib PATH]
#
# Environment:
#   GARNET_MESA_SRC             Mesa 27 checkout (when --mesa-dir omitted)
#   GARNET_GLFW_SRC             GLFW 3.4 checkout (when --glfw-dir omitted)
#   GARNET_VULKAN_LOADER_LIB    Optional libvulkan.1.dylib to validate against
#   SIGN=0|1                    SIGN=1 signs with GARNET_SIGN_CA_DIR via sign-with-anchor.sh;
#                               SIGN=0 (default) applies ad-hoc codesign (unless AD_HOC_SIGN=0)
#   GARNET_SIGN_CA_DIR          CA directory required when SIGN=1
#   MACOSX_DEPLOYMENT_TARGET    Minimum macOS target (default: 14.0)
#   JOBS                        Parallel build jobs (default: 4)
#   KEEP_BUILD=0|1              Keep intermediate scratch build dirs (default: 0)
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired

MESA_SRC=${GARNET_MESA_SRC:-}
GLFW_SRC=${GARNET_GLFW_SRC:-}
VULKAN_LOADER_LIB=${GARNET_VULKAN_LOADER_LIB:-}
OUT_DIR=${GARNET_ZINK_GL_OUT:-}
MIN_MACOS=${MACOSX_DEPLOYMENT_TARGET:-14.0}
SIGN=${SIGN:-0}
AD_HOC_SIGN=${AD_HOC_SIGN:-1}
JOBS=${JOBS:-4}
KEEP_BUILD=${KEEP_BUILD:-0}
CC_BIN=${CC:-clang}

usage() {
    cat >&2 <<'EOF'
Usage:
  build-zink-gl.sh --mesa-dir MESA_SRC --glfw-dir GLFW_SRC --out-dir OUT_DIR [--vulkan-loader-lib PATH]
  build-zink-gl.sh MESA_SRC GLFW_SRC OUT_DIR
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --mesa-dir)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            MESA_SRC=$2
            shift 2
            ;;
        --glfw-dir)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            GLFW_SRC=$2
            shift 2
            ;;
        --vulkan-loader-lib)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            VULKAN_LOADER_LIB=$2
            shift 2
            ;;
        --out-dir)
            [ "$#" -ge 2 ] || { usage; exit 2; }
            OUT_DIR=$2
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            break
            ;;
        -*)
            dep_fail "unknown option: $1"
            ;;
        *)
            if [ -z "$MESA_SRC" ]; then
                MESA_SRC=$1
            elif [ -z "$GLFW_SRC" ]; then
                GLFW_SRC=$1
            elif [ -z "$OUT_DIR" ]; then
                OUT_DIR=$1
            else
                usage
                exit 2
            fi
            shift
            ;;
    esac
done

[ "$(uname -s)" = Darwin ] || dep_fail 'build-zink-gl.sh must run on macOS (Darwin)'
[ -n "$MESA_SRC" ] || dep_fail 'Mesa source directory required (--mesa-dir or GARNET_MESA_SRC)'
[ -n "$GLFW_SRC" ] || dep_fail 'GLFW 3.4 source directory required (--glfw-dir or GARNET_GLFW_SRC)'
[ -n "$OUT_DIR" ] || dep_fail 'output directory required (--out-dir or GARNET_ZINK_GL_OUT)'

MESA_SRC=$(cd "$MESA_SRC" && pwd -P)
GLFW_SRC=$(cd "$GLFW_SRC" && pwd -P)
OUT_DIR=$(dep_output "$OUT_DIR" "$repo")
OUT_DIR=$(dep_output "$OUT_DIR" "$MESA_SRC")
OUT_DIR=$(dep_output "$OUT_DIR" "$GLFW_SRC")

[ -f "$MESA_SRC/meson.build" ] || dep_fail "invalid Mesa source directory: $MESA_SRC"
[ -f "$MESA_SRC/src/egl/drivers/dri2/platform_macos.m" ] \
    || dep_fail "Mesa tree is missing src/egl/drivers/dri2/platform_macos.m"
[ -f "$GLFW_SRC/CMakeLists.txt" ] || dep_fail "invalid GLFW source directory: $GLFW_SRC"

for tool in meson ninja cmake "$CC_BIN" otool install_name_tool lipo nm shasum patch; do
    command -v "$tool" >/dev/null 2>&1 || dep_fail "Required tool not found in PATH: $tool"
done

if [ "$SIGN" = 1 ]; then
    [ -n "${GARNET_SIGN_CA_DIR:-}" ] \
        || dep_fail 'SIGN=1 requires GARNET_SIGN_CA_DIR pointing to Garnet Local Root CA material'
fi

if [ -n "$VULKAN_LOADER_LIB" ]; then
    [ -f "$VULKAN_LOADER_LIB" ] && [ ! -L "$VULKAN_LOADER_LIB" ] \
        || dep_fail "invalid --vulkan-loader-lib: $VULKAN_LOADER_LIB"
    [ "$(lipo -archs "$VULKAN_LOADER_LIB")" = x86_64 ] \
        || dep_fail "Vulkan loader is not thin x86_64: $VULKAN_LOADER_LIB"
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/garnet-zink-gl-build.XXXXXXXX")
cleanup() {
    if [ "$KEEP_BUILD" != 1 ]; then
        rm -rf "$WORK"
    else
        printf 'Keeping build scratch directory: %s\n' "$WORK" >&2
    fi
}
trap cleanup EXIT

strip_foreign_rpaths() {
    local bin=$1
    local rpath
    while IFS= read -r rpath; do
        [ -n "$rpath" ] || continue
        case "$rpath" in
            /Library/Vulkan/lib|/Library/Vulkan/gl|@loader_path) ;;
            *) install_name_tool -delete_rpath "$rpath" "$bin" ;;
        esac
    done < <(otool -l "$bin" | awk '
        /cmd LC_RPATH/ { in_rpath = 1; next }
        in_rpath && /^[[:space:]]*path / { print $2; in_rpath = 0 }
    ')
}

ensure_rpath() {
    local bin=$1
    local want=$2
    if ! otool -l "$bin" | awk -v want="$want" '
        /cmd LC_RPATH/ { in_rpath = 1; next }
        in_rpath && /^[[:space:]]*path / {
            if ($2 == want) found = 1
            in_rpath = 0
        }
        END { exit !found }
    '; then
        install_name_tool -add_rpath "$want" "$bin"
    fi
}

verify_macho_clean() {
    local target=$1
    local expected_id=${2:-}
    local actual_id deps dep

    [ -f "$target" ] && [ ! -L "$target" ] || dep_fail "missing binary: $target"
    [ "$(lipo -archs "$target")" = x86_64 ] || dep_fail "$target is not thin x86_64"

    if [ -n "$expected_id" ]; then
        actual_id=$(otool -D "$target" | sed -n '2p' | tr -d '[:space:]')
        [ "$actual_id" = "$expected_id" ] \
            || dep_fail "$target has install_name '$actual_id' (expected '$expected_id')"
        deps=$(otool -L "$target" | tail -n +3 | awk '{print $1}')
    else
        deps=$(otool -L "$target" | tail -n +2 | awk '{print $1}')
    fi

    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        case "$dep" in
            *LLVM*|*llvm*)
                dep_fail "$target unexpectedly links LLVM: $dep"
                ;;
            /System/Library/*|/usr/lib/*|/Library/Vulkan/*|@loader_path/*|@rpath/*)
                ;;
            *)
                dep_fail "$target links unexpected non-system library: $dep"
                ;;
        esac
    done <<< "$deps"
}

sign_artifact() {
    local target=$1
    case "$SIGN" in
        1)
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

# ---------------------------------------------------------------------------
# 1. Build Mesa 27 Zink-only Gallium + macOS EGL + GLESv2
# ---------------------------------------------------------------------------
MESA_BUILD="$WORK/mesa-build"
ARCH_FLAGS="-arch x86_64 -mmacosx-version-min=$MIN_MACOS"

meson setup "$MESA_BUILD" "$MESA_SRC" \
    -Dbuildtype=release \
    -Dplatforms=macos \
    -Degl-native-platform=macos \
    -Dgallium-drivers=zink \
    -Dvulkan-drivers= \
    -Degl=enabled \
    -Dopengl=true \
    -Dgles1=disabled \
    -Dgles2=enabled \
    -Dglx=disabled \
    -Dgbm=disabled \
    -Dllvm=disabled \
    -Dspirv-tools=disabled \
    -Dzstd=disabled \
    -Dvalgrind=disabled \
    -Dlibunwind=disabled \
    -Dbuild-tests=false \
    -Dvulkan-loader-rpath=/Library/Vulkan/lib \
    -Dc_args="$ARCH_FLAGS" \
    -Dcpp_args="$ARCH_FLAGS" \
    -Dobjc_args="$ARCH_FLAGS" \
    -Dc_link_args="$ARCH_FLAGS" \
    -Dcpp_link_args="$ARCH_FLAGS" \
    -Dobjc_link_args="$ARCH_FLAGS" >&2

MESA_VER=$(tr -d '[:space:]' < "$MESA_SRC/VERSION")
GALLIUM_NAME="libgallium-${MESA_VER}.dylib"
GALLIUM_REL="src/gallium/targets/dri/${GALLIUM_NAME}"
EGL_REL="src/egl/libEGL.1.dylib"
GLES2_REL="src/mesa/glapi/es2api/libGLESv2.2.dylib"

ninja -C "$MESA_BUILD" -j "$JOBS" \
    "$GALLIUM_REL" \
    "$EGL_REL" \
    "$GLES2_REL" >&2

mkdir -p "$OUT_DIR"
rm -f "$OUT_DIR/$GALLIUM_NAME" \
      "$OUT_DIR/libEGL.1.dylib" "$OUT_DIR/libEGL.dylib" \
      "$OUT_DIR/libGLESv2.2.dylib" "$OUT_DIR/libGLESv2.dylib" \
      "$OUT_DIR/libGLzink.dylib" \
      "$OUT_DIR/libglfw.3.dylib" "$OUT_DIR/libglfw.dylib" \
      "$OUT_DIR/garnet-gl-test" \
      "$OUT_DIR/MANIFEST.sha256"

cp -f "$MESA_BUILD/$GALLIUM_REL" "$OUT_DIR/$GALLIUM_NAME"
cp -f "$MESA_BUILD/$EGL_REL" "$OUT_DIR/libEGL.1.dylib"
cp -f "$MESA_BUILD/$GLES2_REL" "$OUT_DIR/libGLESv2.2.dylib"
chmod 755 "$OUT_DIR/$GALLIUM_NAME" "$OUT_DIR/libEGL.1.dylib" "$OUT_DIR/libGLESv2.2.dylib"

# Normalize install names and rpaths so /Library/Vulkan/gl/ is relocatable and clean.
install_name_tool -id "@loader_path/$GALLIUM_NAME" "$OUT_DIR/$GALLIUM_NAME"
strip_foreign_rpaths "$OUT_DIR/$GALLIUM_NAME"
ensure_rpath "$OUT_DIR/$GALLIUM_NAME" "/Library/Vulkan/lib"

for lib in "$OUT_DIR/libEGL.1.dylib" "$OUT_DIR/libGLESv2.2.dylib"; do
    base=$(basename "$lib")
    install_name_tool -id "@loader_path/$base" "$lib"
    old_gallium=$(otool -L "$lib" | awk '/libgallium-.*\.dylib/ { print $1; exit }')
    if [ -n "$old_gallium" ] && [ "$old_gallium" != "@loader_path/$GALLIUM_NAME" ]; then
        install_name_tool -change "$old_gallium" "@loader_path/$GALLIUM_NAME" "$lib"
    fi
    strip_foreign_rpaths "$lib"
done

ln -s "libEGL.1.dylib" "$OUT_DIR/libEGL.dylib"
ln -s "libGLESv2.2.dylib" "$OUT_DIR/libGLESv2.dylib"

# ---------------------------------------------------------------------------
# 2. Build libGLzink.dylib (OSMesaGetProcAddress shim + opengl-denylist)
# ---------------------------------------------------------------------------
"$CC_BIN" -arch x86_64 "-mmacosx-version-min=$MIN_MACOS" -O2 -std=c99 \
    -Wall -Wextra -Werror -fvisibility=hidden -dynamiclib \
    "$repo/src/garnet-gl/libGLzink.c" \
    "$repo/src/garnet-gl/garnet_gl_denylist.c" \
    "$OUT_DIR/libEGL.1.dylib" \
    -framework CoreFoundation \
    -install_name "@loader_path/libGLzink.dylib" \
    -compatibility_version 1.0.0 \
    -current_version 1.0.0 \
    -o "$OUT_DIR/libGLzink.dylib" >&2
chmod 755 "$OUT_DIR/libGLzink.dylib"

# ---------------------------------------------------------------------------
# 3. Build patched GLFW 3.4 (libglfw.3.dylib)
# ---------------------------------------------------------------------------
GLFW_STAGE="$WORK/glfw-src"
GLFW_BUILD="$WORK/glfw-build"
cp -R "$GLFW_SRC" "$GLFW_STAGE"
rm -rf "$GLFW_STAGE/.git"
cp -f "$repo/src/garnet-gl/garnet_gl_denylist.h" "$GLFW_STAGE/src/garnet_gl_denylist.h"
cp -f "$repo/src/garnet-gl/garnet_gl_denylist.c" "$GLFW_STAGE/src/garnet_gl_denylist.c"
patch -d "$GLFW_STAGE" -p1 --batch < "$repo/src/garnet-gl/glfw34-garnet-egl.patch" >&2

cmake -S "$GLFW_STAGE" -B "$GLFW_BUILD" \
    -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN_MACOS" \
    -DBUILD_SHARED_LIBS=ON \
    -DGLFW_BUILD_EXAMPLES=OFF \
    -DGLFW_BUILD_TESTS=OFF \
    -DGLFW_BUILD_DOCS=OFF \
    -DGLFW_INSTALL=OFF >&2

cmake --build "$GLFW_BUILD" --parallel "$JOBS" >&2

RAW_GLFW=$(find "$GLFW_BUILD/src" -maxdepth 1 -type f -name 'libglfw.3*.dylib' | head -n 1)
[ -n "$RAW_GLFW" ] && [ -f "$RAW_GLFW" ] \
    || dep_fail "built libglfw.3.dylib not found under $GLFW_BUILD/src"
cp -f "$RAW_GLFW" "$OUT_DIR/libglfw.3.dylib"
chmod 755 "$OUT_DIR/libglfw.3.dylib"
install_name_tool -id "@loader_path/libglfw.3.dylib" "$OUT_DIR/libglfw.3.dylib"
strip_foreign_rpaths "$OUT_DIR/libglfw.3.dylib"
ln -s "libglfw.3.dylib" "$OUT_DIR/libglfw.dylib"

# ---------------------------------------------------------------------------
# 4. Build garnet-gl-test (OpenGL 4.6 Core offscreen + onscreen self-test)
# ---------------------------------------------------------------------------
"$CC_BIN" -arch x86_64 "-mmacosx-version-min=$MIN_MACOS" -O2 -std=c99 \
    -Wall -Wextra -Werror \
    -c "$repo/src/garnet-gl/garnet_gl_test.c" \
    -o "$WORK/garnet_gl_test.o" >&2
"$CC_BIN" -arch x86_64 "-mmacosx-version-min=$MIN_MACOS" -O2 \
    -Wall -Wextra -Werror \
    -c "$repo/src/garnet-gl/garnet_gl_test_macos.m" \
    -o "$WORK/garnet_gl_test_macos.o" >&2
"$CC_BIN" -arch x86_64 "-mmacosx-version-min=$MIN_MACOS" \
    "$WORK/garnet_gl_test.o" "$WORK/garnet_gl_test_macos.o" \
    -framework AppKit -framework QuartzCore \
    -Wl,-rpath,@loader_path \
    -Wl,-rpath,/Library/Vulkan/gl \
    -Wl,-rpath,/Library/Vulkan/lib \
    -o "$OUT_DIR/garnet-gl-test" >&2
chmod 755 "$OUT_DIR/garnet-gl-test"

# ---------------------------------------------------------------------------
# 5. Audit Mach-O dependencies, exports, and sign every binary
# ---------------------------------------------------------------------------
verify_macho_clean "$OUT_DIR/$GALLIUM_NAME" "@loader_path/$GALLIUM_NAME"
verify_macho_clean "$OUT_DIR/libEGL.1.dylib" "@loader_path/libEGL.1.dylib"
verify_macho_clean "$OUT_DIR/libGLESv2.2.dylib" "@loader_path/libGLESv2.2.dylib"
verify_macho_clean "$OUT_DIR/libGLzink.dylib" "@loader_path/libGLzink.dylib"
verify_macho_clean "$OUT_DIR/libglfw.3.dylib" "@loader_path/libglfw.3.dylib"
verify_macho_clean "$OUT_DIR/garnet-gl-test" ""

otool -l "$OUT_DIR/$GALLIUM_NAME" | awk '
    /cmd LC_RPATH/ { in_rpath = 1; next }
    in_rpath && /^[[:space:]]*path / {
        if ($2 == "/Library/Vulkan/lib") found = 1
        in_rpath = 0
    }
    END { exit !found }
' || dep_fail "$GALLIUM_NAME missing LC_RPATH /Library/Vulkan/lib"

dep_check_exports "$OUT_DIR/libEGL.1.dylib" \
    eglGetProcAddress \
    eglInitialize \
    eglCreateWindowSurface \
    eglSwapBuffers

dep_check_exports "$OUT_DIR/libGLzink.dylib" \
    OSMesaGetProcAddress

dep_check_exports "$OUT_DIR/libGLESv2.2.dylib" \
    glDispatchCompute \
    glClear

dep_check_exports "$OUT_DIR/libglfw.3.dylib" \
    glfwInit \
    glfwCreateWindow

for bin in \
    "$OUT_DIR/$GALLIUM_NAME" \
    "$OUT_DIR/libEGL.1.dylib" \
    "$OUT_DIR/libGLESv2.2.dylib" \
    "$OUT_DIR/libGLzink.dylib" \
    "$OUT_DIR/libglfw.3.dylib" \
    "$OUT_DIR/garnet-gl-test"; do
    sign_artifact "$bin"
done

(
    cd "$OUT_DIR"
    shasum -a 256 \
        "$GALLIUM_NAME" \
        libEGL.1.dylib \
        libGLESv2.2.dylib \
        libGLzink.dylib \
        libglfw.3.dylib \
        garnet-gl-test > MANIFEST.sha256
)

printf 'ZINK_GL_OUT=%s\n' "$OUT_DIR"
printf 'MANIFEST=%s/MANIFEST.sha256\n' "$OUT_DIR"
