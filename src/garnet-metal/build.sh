#!/usr/bin/env bash
# build.sh - Clean-room modular build script for GarnetMetal.bundle.
# Compiles the 12 Pure C11 Core modules (core/gm_*.c) alongside the Thin ObjC
# ABI Shell and all native GarnetMetal Objective-C units, embeds verified thin
# x86_64 RADV / libgarnetxlate / optional libgarnetvt dylibs, signs ad-hoc in
# a clean TMPDIR staging root, and runs an arm64 compile/link sanity build.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [[ -f "${REPO_ROOT}/tools/rdna4/dep-common.sh" ]]; then
    # shellcheck source=../../tools/rdna4/dep-common.sh
    source "${REPO_ROOT}/tools/rdna4/dep-common.sh"
fi

RDNA4_LAZY="${RDNA4_LAZY:-1}"
RDNA4_9D="${RDNA4_9D:-1}"
RDNA4_RELEASE="${RDNA4_RELEASE:-0}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"

VULKAN_INC="${VULKAN_INC:-${MESA_DIR:+${MESA_DIR}/include}}"
RADV_DYLIB="${RADV_DYLIB:-}"
XLATE_DYLIB="${XLATE_DYLIB:-}"
VT_DYLIB="${VT_DYLIB:-}"

OUT_DIR="${SCRIPT_DIR}/build"
STAGE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/garnet-metal-stage.XXXXXX")"
trap 'rm -rf "${STAGE_ROOT}"' EXIT

CORE_SRCS=(
    "${SCRIPT_DIR}/core/gm_gate_policy.c"
    "${SCRIPT_DIR}/core/gm_vk_device.c"
    "${SCRIPT_DIR}/core/gm_memory_pool.c"
    "${SCRIPT_DIR}/core/gm_managed_lifecycle.c"
    "${SCRIPT_DIR}/core/gm_texture_format.c"
    "${SCRIPT_DIR}/core/gm_surface_display.c"
    "${SCRIPT_DIR}/core/gm_shader_xlate.c"
    "${SCRIPT_DIR}/core/gm_pipeline_core.c"
    "${SCRIPT_DIR}/core/gm_binding_encode.c"
    "${SCRIPT_DIR}/core/gm_command_sched.c"
    "${SCRIPT_DIR}/core/gm_render_compute_encode.c"
    "${SCRIPT_DIR}/core/gm_states_residency.c"
)

OBJC_SRCS=(
    "${SCRIPT_DIR}/garnet_backend.m"
    "${SCRIPT_DIR}/garnet_resources.m"
    "${SCRIPT_DIR}/garnet_textures.m"
    "${SCRIPT_DIR}/garnet_heaps.m"
    "${SCRIPT_DIR}/garnet_states_residency.m"
    "${SCRIPT_DIR}/garnet_surface.m"
    "${SCRIPT_DIR}/garnet_shaders.m"
    "${SCRIPT_DIR}/garnet_spvcache.m"
    "${SCRIPT_DIR}/garnet_binary_archive.m"
    "${SCRIPT_DIR}/garnet_dynlib_vft.m"
    "${SCRIPT_DIR}/garnet_pipelines.m"
    "${SCRIPT_DIR}/garnet_compute_pipelines.m"
    "${SCRIPT_DIR}/garnet_pipeline_bindings.m"
    "${SCRIPT_DIR}/garnet_commands.m"
    "${SCRIPT_DIR}/garnet_command_buffer.m"
    "${SCRIPT_DIR}/garnet_counters.m"
    "${SCRIPT_DIR}/garnet_logstate.m"
    "${SCRIPT_DIR}/garnet_render_encoder.m"
    "${SCRIPT_DIR}/garnet_compute_blit_encoder.m"
    "${SCRIPT_DIR}/garnet_arguments.m"
    "${SCRIPT_DIR}/garnet_argument_encoder.m"
    "${SCRIPT_DIR}/garnet_argument_summary.m"
    "${SCRIPT_DIR}/garnet_argument_summary_owners.m"
    "${SCRIPT_DIR}/garnet_icb.m"
    "${SCRIPT_DIR}/garnet_icb_execute.m"
    "${SCRIPT_DIR}/garnet_dgc_execute.m"
    "${SCRIPT_DIR}/garnet_io_queue.m"
    "${SCRIPT_DIR}/garnet_sparse.m"
    "${SCRIPT_DIR}/garnet_rt_runtime.m"
    "${SCRIPT_DIR}/garnet_rt_accel.m"
    "${SCRIPT_DIR}/garnet_rt_plan.m"
    "${SCRIPT_DIR}/garnet_rt_encoder.m"
    "${SCRIPT_DIR}/garnet_mesh.m"
    "${SCRIPT_DIR}/garnet_device.m"
    "${SCRIPT_DIR}/garnet_metalfx.m"
    "${SCRIPT_DIR}/garnet_fsr3_metal.m"
    "${SCRIPT_DIR}/garnet_mtl4_cmd.m"
    "${SCRIPT_DIR}/garnet_mtl4_enc.m"
    "${SCRIPT_DIR}/garnet_mtl4_compiler.m"
    "${SCRIPT_DIR}/garnet_mtl4_ml.m"
)

if [[ -f "${SCRIPT_DIR}/garnet_video_device.m" ]]; then
    OBJC_SRCS+=("${SCRIPT_DIR}/garnet_video_device.m")
fi

# Verify external embedded dylibs when provided.
if [[ -n "${RADV_DYLIB}" && -x "${REPO_ROOT}/tools/rdna4/radv-guard.sh" ]]; then
    bash "${REPO_ROOT}/tools/rdna4/radv-guard.sh" verify "${REPO_ROOT}" "${RADV_DYLIB}"
fi
if [[ -n "${XLATE_DYLIB}" && -x "${REPO_ROOT}/tools/rdna4/xlate-guard.sh" ]]; then
    bash "${REPO_ROOT}/tools/rdna4/xlate-guard.sh" verify --abi 4 "${REPO_ROOT}" "${XLATE_DYLIB}"
fi
if [[ -n "${VT_DYLIB}" ]]; then
    nm -gU "${VT_DYLIB}" | grep -q '_garnet_vt_attach_metal_v2' || {
        echo "ERROR: libgarnetvt.dylib missing _garnet_vt_attach_metal_v2" >&2
        exit 1
    }
fi

COMMON_INC=(-I"${SCRIPT_DIR}" -I"${REPO_ROOT}/src/garnet/src")
if [[ -n "${VULKAN_INC}" ]]; then
    COMMON_INC+=(-I"${VULKAN_INC}")
fi

COMMON_DEFS=(
    -DGARNET_METAL_MODULAR_BUILD=1
    -DRDNA4_LAZY="${RDNA4_LAZY}"
    -DRDNA4_9D="${RDNA4_9D}"
    -DRDNA4_RELEASE="${RDNA4_RELEASE}"
)

build_arch() {
    local arch="$1"
    local out_bin="$2"
    local obj_dir="${STAGE_ROOT}/obj-${arch}"
    mkdir -p "${obj_dir}"

    local c_flags=(-arch "${arch}" -std=c11 -O2 -fvisibility=hidden -Wall -Wextra -Werror "${COMMON_INC[@]}" "${COMMON_DEFS[@]}")
    local m_flags=(-arch "${arch}" -fobjc-arc -O2 -fvisibility=hidden -Wall -Wextra "${COMMON_INC[@]}" "${COMMON_DEFS[@]}")

    local objs=()
    local pids=()
    for src in "${CORE_SRCS[@]}"; do
        local obj="${obj_dir}/$(basename "${src}" .c).o"
        objs+=("${obj}")
        clang "${c_flags[@]}" -c "${src}" -o "${obj}" &
        pids+=($!)
        if (( ${#pids[@]} >= JOBS )); then
            wait "${pids[0]}"
            pids=("${pids[@]:1}")
        fi
    done
    for src in "${OBJC_SRCS[@]}"; do
        local obj="${obj_dir}/$(basename "${src}" .m).o"
        objs+=("${obj}")
        clang "${m_flags[@]}" -c "${src}" -o "${obj}" &
        pids+=($!)
        if (( ${#pids[@]} >= JOBS )); then
            wait "${pids[0]}"
            pids=("${pids[@]:1}")
        fi
    done
    for pid in "${pids[@]}"; do
        wait "${pid}"
    done

    local link_libs=(-framework Foundation -framework Metal -framework IOKit -framework IOSurface)
    if [[ "${arch}" == "x86_64" && -n "${RADV_DYLIB}" && -f "${RADV_DYLIB}" ]]; then
        link_libs+=("${RADV_DYLIB}" -Wl,-rpath,@loader_path/../Frameworks)
    else
        link_libs+=(-Wl,-undefined,dynamic_lookup)
    fi
    if [[ -n "${GARNET_FFX_SDK:-}" && -n "${GARNET_FSR3_SHADERS:-}" ]]; then
        link_libs+=(-lc++)
    fi

    clang -arch "${arch}" -bundle -fvisibility=hidden "${objs[@]}" "${link_libs[@]}" -o "${out_bin}"
    strip -x "${out_bin}"
}

BUNDLE="${STAGE_ROOT}/GarnetMetal.bundle"
mkdir -p "${BUNDLE}/Contents/MacOS" "${BUNDLE}/Contents/Frameworks" "${BUNDLE}/Contents/Resources"
cp "${SCRIPT_DIR}/Info.plist" "${BUNDLE}/Contents/Info.plist"

build_arch x86_64 "${BUNDLE}/Contents/MacOS/GarnetMetal"

for dylib in "${RADV_DYLIB}" "${XLATE_DYLIB}" "${VT_DYLIB}"; do
    if [[ -n "${dylib}" && -f "${dylib}" ]]; then
        cp "${dylib}" "${BUNDLE}/Contents/Frameworks/"
    fi
done

xattr -cr "${BUNDLE}" 2>/dev/null || true
for f in "${BUNDLE}/Contents/Frameworks"/*.dylib; do
    [[ -f "${f}" ]] && codesign --force --sign - "${f}"
done
codesign --force --sign - "${BUNDLE}"
codesign --verify --strict "${BUNDLE}"

mkdir -p "${OUT_DIR}"
rm -rf "${OUT_DIR}/GarnetMetal.bundle" "${OUT_DIR}/GarnetMetal.bundle.tar"
cp -R "${BUNDLE}" "${OUT_DIR}/GarnetMetal.bundle"
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "${OUT_DIR}/GarnetMetal.bundle.tar" -C "${STAGE_ROOT}" GarnetMetal.bundle

# arm64 compile/link sanity build (not shipped).
build_arch arm64 "${OUT_DIR}/GarnetMetal-arm64.NOT-SHIPPED"
echo "GarnetMetal.bundle built cleanly -> ${OUT_DIR}/GarnetMetal.bundle"
