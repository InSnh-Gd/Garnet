#!/usr/bin/env zsh
# Build GarnetMetal.bundle (x86_64, ad-hoc signed) into src/garnet-metal/build/.
#   build.sh            -> build/GarnetMetal.bundle (x86_64, for the PC) + arm64 compile/link sanity build (NOT shipped)
#   RDNA4_LAZY=0 build.sh -> 9e variant (supportLazyInitialization not YES)
#   RDNA4_9D=0  build.sh  -> without the 9d feature overrides
set -euo pipefail
D="$(cd "$(dirname "$0")" && pwd)"
repo=$(cd "$D/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired
# Work dir is OUTSIDE the repo: the repo lives in a file-provider folder that stamps com.apple.FinderInfo on
# *.bundle directories, which codesign --verify rejects ("detritus not allowed").  The shippable artefact is
# build/GarnetMetal.bundle.tar (bsdtar --no-xattrs); extract it on the PC.
B="$D/build"; W="$(mktemp -d "${TMPDIR:-/tmp}/garnetmetal.XXXXXX")"; APP="$W/GarnetMetal.bundle"
LAZY="${RDNA4_LAZY:-1}"; F9D="${RDNA4_9D:-1}"; RELEASE="${RDNA4_RELEASE:-0}"
RADV="${GARNET_RADV_LIB:-}"
if [ -z "$RADV" ]; then
  RADV=$(bash "$repo/tools/rdna4/build-radv.sh" "${GARNET_MESA_SRC:?set GARNET_RADV_LIB or GARNET_MESA_SRC}" "$W/radv")
else
  bash "$repo/tools/rdna4/radv-guard.sh" verify "$repo" "$RADV"
fi
XL="${GARNET_XLATE_LIB:-}"
if [ -z "$XL" ]; then
  XL_PATH="$PATH"
  if [ -n "${GARNET_TOOLCHAIN_PATH:-}" ]; then
    XL_PATH="$GARNET_TOOLCHAIN_PATH:$XL_PATH"
  elif command -v brew >/dev/null 2>&1; then
    BREW_PREFIX="$(brew --prefix)"
    XL_PATH="$BREW_PREFIX/opt/rustup/bin:$BREW_PREFIX/bin:$XL_PATH"
  fi
  XL=$(PATH="$XL_PATH" bash "$repo/tools/rdna4/build-xlate.sh" \
    "${GARNET_M2V_SRC:?set GARNET_XLATE_LIB or GARNET_M2V_SRC}" "$W/xlate")
else
  bash "$repo/tools/rdna4/xlate-guard.sh" verify "$repo" "$XL"
  [ "$(lipo -archs "$XL")" = x86_64 ] || dep_fail "$XL is not thin x86_64"
fi
if [ -n "${GARNET_MESA_SRC:-}" ] && [ -z "${RDNA4_VK_INC:-}" ]; then
  if [ -n "${GARNET_RADV_LIB:-}" ]; then
    bash -eu -c '. "$1/tools/rdna4/dep-common.sh"; dep_load_lock "$1/deps/deps.lock"; dep_checkout "$2" "$MESA_COMMIT"' \
      _ "$repo" "$GARNET_MESA_SRC"
  fi
  RDNA4_VK_INC="-I$GARNET_MESA_SRC/include"
fi
if [ -n "${RDNA4_VK_INC:-}" ]; then
  VKINC="$RDNA4_VK_INC"
elif [ -n "${VULKAN_SDK:-}" ] && [ -d "$VULKAN_SDK/include" ]; then
  VKINC="-I$VULKAN_SDK/include"
elif command -v pkg-config >/dev/null 2>&1 && pkg-config --exists vulkan 2>/dev/null; then
  VKINC="$(pkg-config --cflags vulkan)"
elif command -v brew >/dev/null 2>&1; then
  VKINC="-I$(brew --prefix)/include"
else
  VKINC=""
fi
VT="${GARNET_VT_LIB:-}"
if [ -n "$VT" ]; then
  [ -f "$VT" ] && [ ! -L "$VT" ] && [ "$(lipo -archs "$VT")" = x86_64 ] || dep_fail 'GARNET_VT_LIB must name a thin x86_64 library'
  otool -hv "$VT" | awk '$5 == "DYLIB" { found = 1 } END { exit !found }' || dep_fail 'GARNET_VT_LIB must be a Mach-O dylib'
  nm -gUj "$VT" | awk '$0 == "_garnet_vt_attach_metal_v2" { found = 1 } END { exit !found }' || dep_fail 'GARNET_VT_LIB has an incompatible bridge ABI'
fi
rm -rf "$B"; mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$B/sanity"
cp "$D/Info.plist" "$APP/Contents/Info.plist"
cp "$RADV" "$APP/Contents/Resources/libvulkan_radeon.dylib"
cp "$XL" "$APP/Contents/Resources/libgarnetxlate.dylib"
if [ -n "$VT" ]; then
  install -m 755 "$VT" "$APP/Contents/MacOS/libgarnetvt.dylib"
fi
mkdir -p "$APP/Contents/Resources/spvcache"
cache_files=("$D"/spvcache/*.spv(N) "$D"/spvcache/*.meta.json(N))
for f in "${cache_files[@]}"; do cat "$f" > "$APP/Contents/Resources/spvcache/${f:t}"; done
if [ ${#cache_files[@]} -eq 0 ]; then
  echo "build.sh: no precompiled shader cache; applications need in-process translation, WindowServer cache is unprimed" >&2
fi
GARNET_UNITS=(
  garnet_backend
  garnet_resources
  garnet_textures
  garnet_heaps
  garnet_states_residency
  garnet_surface
  garnet_shaders
  garnet_spvcache
  garnet_binary_archive
  garnet_dynlib_vft
  garnet_pipelines
  garnet_compute_pipelines
  garnet_pipeline_bindings
  garnet_commands
  garnet_command_buffer
  garnet_counters
  garnet_logstate
  garnet_render_encoder
  garnet_compute_blit_encoder
  garnet_arguments
  garnet_argument_encoder
  garnet_argument_summary
  garnet_argument_summary_owners
  garnet_icb
  garnet_icb_execute
  garnet_dgc_execute
  garnet_io_queue
  garnet_sparse
  garnet_rt_runtime
  garnet_rt_accel
  garnet_rt_plan
  garnet_rt_encoder
  garnet_mesh
  garnet_device
  garnet_mtl4_cmd
  garnet_mtl4_enc
  garnet_mtl4_compiler
  garnet_mtl4_ml
)
FSR_SDK="${GARNET_FFX_SDK:-}"
FSR_SHADERS="${GARNET_FSR3_SHADERS:-}"
FSR_FLAGS=()
if [[ -n "$FSR_SDK" || -n "$FSR_SHADERS" ]]; then
  [[ -n "$FSR_SDK" && -n "$FSR_SHADERS" ]] || {
    echo 'build.sh: set both GARNET_FFX_SDK and GARNET_FSR3_SHADERS for built-in FSR 3.1' >&2; exit 1;
  }
  FSR_SDK="$(cd "$FSR_SDK" && pwd -P)"
  FSR_PIN="$D/../../third-party/fidelityfx-fsr3"
  bash "$D/../garnet-fx/tests/check-hlsl-formats.sh" "$FSR_SHADERS"
  bash "$FSR_PIN/stage-shaders.sh" "$FSR_SHADERS" "$APP/Contents/Resources/fsr3" "$W/garnet_fsr3_manifest.inc"
  FSR_FLAGS=(-DGARNET_BUILTIN_FSR3=1 -I"$W")
  GARNET_UNITS+=(garnet_fsr3_metal garnet_metalfx)
fi
compile_modular() {
  local arch="$1" objdir="$2" out="$3" minver_flag="$4"
  mkdir -p "$objdir"
  local pids=() objs=() extra=()
  if [[ -n "$FSR_SDK" ]]; then
    local host="$objdir/fsr3-host"
    local report="$objdir/fsr3-dispatch"
    CXX=clang++ bash "$FSR_PIN/build-host.sh" "$FSR_SDK" "$host" -arch "$arch" ${=minver_flag} -fvisibility=hidden
    make -C "$D/../garnet-fx/tests" BUILD="$report" FFX_SDK="$FSR_SDK" \
         CPPFLAGS="$VKINC" CFLAGS="-std=c11 -O2 -fvisibility=hidden -arch $arch $minver_flag" hlsl-runtime
    for effect in backend upscaler framegen; do
      local obj="$objdir/garnet_fsr3_$effect.o"
      clang++ $VKINC -arch "$arch" ${=minver_flag} -std=c++17 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
          -Wno-unknown-pragmas -include "$FSR_PIN/host-compat.h" -isystem "$host" \
          -c "$D/../garnet-fx/garnet_fsr3_$effect.cpp" -o "$obj"
      objs+=("$obj")
    done
    for mlunit in garnet_mlfg_weights garnet_mlfg; do
      local obj="$objdir/$mlunit.o"
      clang++ $VKINC -arch "$arch" ${=minver_flag} -std=c++17 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
          -I"$D/../garnet-fx" -c "$D/../garnet-fx/$mlunit.cpp" -o "$obj"
      objs+=("$obj")
    done
    extra=("$report/libgarnet-fsr3-dispatch.a" "$host/libgarnet-fsr3-host.a" -lc++)
    clang $VKINC -arch "$arch" ${=minver_flag} -std=c11 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
          -c "$D/../garnet-fx/garnet_fx_loader.c" -o "$objdir/garnet_fx_loader.o"
    objs+=("$objdir/garnet_fx_loader.o")
  fi
  for u in "${GARNET_UNITS[@]}"; do
    local obj="$objdir/$u.o"
    objs+=("$obj")
    clang $VKINC -arch "$arch" ${=minver_flag} -fobjc-arc -O2 -Wall -Wextra -Werror \
          -fvisibility=hidden -DGARNET_METAL_MODULAR_BUILD=1 -DRDNA4_LAZY=$LAZY -DRDNA4_9D=$F9D -DRDNA4_RELEASE=$RELEASE \
          "${FSR_FLAGS[@]}" -I"$D" -c "$D/$u.m" -o "$obj" &
    pids+=($!)
  done
  local fail=0
  for p in "${pids[@]}"; do
    wait "$p" || fail=1
  done
  [ "$fail" -eq 0 ] || { echo "build.sh: modular compile failed for arch=$arch" >&2; exit 1; }
  clang -arch "$arch" ${=minver_flag} -fobjc-arc -bundle \
        -framework Foundation -framework Metal -framework IOKit -framework IOSurface \
        -o "$out" "${objs[@]}" "${extra[@]}"
}
compile_modular x86_64 "$W/obj-x86_64" "$APP/Contents/MacOS/GarnetMetal" "-mmacosx-version-min=12.0"
strip -x "$APP/Contents/MacOS/GarnetMetal"
xattr -cr "$APP"
codesign --force --sign - "$APP/Contents/Resources/libvulkan_radeon.dylib"
codesign --force --sign - "$APP/Contents/Resources/libgarnetxlate.dylib"
if [ -n "$VT" ]; then
  codesign --force --sign - "$APP/Contents/MacOS/libgarnetvt.dylib"
fi
codesign --force --sign - "$APP"
# arm64 build of the same source: compile/link sanity only (there is no Rosetta here to load x86_64); never install it.
compile_modular arm64 "$W/obj-arm64" "$B/sanity/GarnetMetal-arm64.NOT-SHIPPED" ""
codesign --verify --strict -v "$APP"
tar --no-xattrs --no-mac-metadata -C "$W" -cf "$B/GarnetMetal.bundle.tar" GarnetMetal.bundle 2>/dev/null || \
  tar --no-xattrs -C "$W" -cf "$B/GarnetMetal.bundle.tar" GarnetMetal.bundle
file "$APP/Contents/MacOS/GarnetMetal"
echo "built (lazy=$LAZY 9d=$F9D): $APP  and  $B/GarnetMetal.bundle.tar ; install: see INSTALL.md"
