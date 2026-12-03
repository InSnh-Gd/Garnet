#!/usr/bin/env bash
# build.sh - Clean-room modular build script for GarnetMetal.bundle.
# Compatible with both zsh (invoked by tools/rdna4/build-all.sh) and bash.
# Compiles the 12 Pure C11 Core modules (core/gm_*.c) alongside the GarnetMetal
# Objective-C compilation units, stages Contents/Resources/{libvulkan_radeon,
# libgarnetxlate}.dylib + spvcache + optional Contents/MacOS/libgarnetvt.dylib,
# and produces build/GarnetMetal.bundle + build/GarnetMetal.bundle.tar.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [ -f "${REPO_ROOT}/tools/rdna4/dep-common.sh" ]; then
    # shellcheck source=../../tools/rdna4/dep-common.sh
    . "${REPO_ROOT}/tools/rdna4/dep-common.sh"
fi

RDNA4_LAZY="${RDNA4_LAZY:-1}"
RDNA4_9D="${RDNA4_9D:-1}"
RDNA4_RELEASE="${RDNA4_RELEASE:-0}"
SIGN="${SIGN:-1}"
BUILD_ARM64_SANITY="${BUILD_ARM64_SANITY:-0}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"

# Accept both tools/rdna4/build-all.sh and standalone env var names.
RADV_LIB="${GARNET_RADV_LIB:-${RADV_DYLIB:-}}"
XLATE_LIB="${GARNET_XLATE_LIB:-${XLATE_DYLIB:-}}"
VT_LIB="${GARNET_VT_LIB:-${VT_DYLIB:-}}"
VK_INC_RAW="${RDNA4_VK_INC:-${VULKAN_INC:-${MESA_DIR:+${MESA_DIR}/include}}}"

OUT_DIR="${GARNET_METAL_OUT:-${SCRIPT_DIR}/build}"
STAGE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/garnet-metal-stage.XXXXXX")"
trap 'rm -rf "${STAGE_ROOT}"' EXIT

# Verify external embedded dylibs when provided.
if [ -n "${RADV_LIB}" ]; then
    [ -f "${RADV_LIB}" ] || { echo "ERROR: RADV dylib not found: ${RADV_LIB}" >&2; exit 1; }
    if [ -x "${REPO_ROOT}/tools/rdna4/radv-guard.sh" ]; then
        bash "${REPO_ROOT}/tools/rdna4/radv-guard.sh" verify "${REPO_ROOT}" "${RADV_LIB}"
    fi
fi
if [ -n "${XLATE_LIB}" ]; then
    [ -f "${XLATE_LIB}" ] || { echo "ERROR: libgarnetxlate dylib not found: ${XLATE_LIB}" >&2; exit 1; }
    if [ -x "${REPO_ROOT}/tools/rdna4/xlate-guard.sh" ]; then
        bash "${REPO_ROOT}/tools/rdna4/xlate-guard.sh" verify --abi 4 "${REPO_ROOT}" "${XLATE_LIB}"
    fi
fi
if [ -n "${VT_LIB}" ]; then
    [ -f "${VT_LIB}" ] || { echo "ERROR: libgarnetvt dylib not found: ${VT_LIB}" >&2; exit 1; }
    nm -gU "${VT_LIB}" | grep -q '_garnet_vt_attach_metal_v2' || {
        echo "ERROR: libgarnetvt.dylib missing _garnet_vt_attach_metal_v2" >&2
        exit 1
    }
fi

# Build Vulkan include flag string (accepts both "-I/path ..." and bare "/path").
VK_INC_FLAGS=""
if [ -n "${VK_INC_RAW}" ]; then
    case "${VK_INC_RAW}" in
        -I*|-isystem*) VK_INC_FLAGS="${VK_INC_RAW}" ;;
        *)             VK_INC_FLAGS="-I${VK_INC_RAW}" ;;
    esac
fi

FSR3_ENABLED=0
if [ -n "${GARNET_FFX_SDK:-}" ] && [ -n "${GARNET_FSR3_SHADERS:-}" ]; then
    FSR3_ENABLED=1
fi

CORE_LIST="${STAGE_ROOT}/core_srcs.txt"
cat > "${CORE_LIST}" <<EOF
${SCRIPT_DIR}/core/gm_gate_policy.c
${SCRIPT_DIR}/core/gm_vk_device.c
${SCRIPT_DIR}/core/gm_memory_pool.c
${SCRIPT_DIR}/core/gm_bytes_ring.c
${SCRIPT_DIR}/core/gm_managed_lifecycle.c
${SCRIPT_DIR}/core/gm_texture_format.c
${SCRIPT_DIR}/core/gm_surface_display.c
${SCRIPT_DIR}/core/gm_shader_xlate.c
${SCRIPT_DIR}/core/gm_pipeline_core.c
${SCRIPT_DIR}/core/gm_binding_encode.c
${SCRIPT_DIR}/core/gm_draw_dirty.c
${SCRIPT_DIR}/core/gm_command_sched.c
${SCRIPT_DIR}/core/gm_render_compute_encode.c
${SCRIPT_DIR}/core/gm_sdma_blit.c
${SCRIPT_DIR}/core/gm_states_residency.c
${SCRIPT_DIR}/core/gm_timeline_sync.c
EOF

OBJC_LIST="${STAGE_ROOT}/objc_srcs.txt"
cat > "${OBJC_LIST}" <<EOF
${SCRIPT_DIR}/garnet_backend.m
${SCRIPT_DIR}/garnet_resources.m
${SCRIPT_DIR}/garnet_textures.m
${SCRIPT_DIR}/garnet_heaps.m
${SCRIPT_DIR}/garnet_states_residency.m
${SCRIPT_DIR}/garnet_surface.m
${SCRIPT_DIR}/garnet_shaders.m
${SCRIPT_DIR}/garnet_spvcache.m
${SCRIPT_DIR}/garnet_binary_archive.m
${SCRIPT_DIR}/garnet_dynlib_vft.m
${SCRIPT_DIR}/garnet_pipelines.m
${SCRIPT_DIR}/garnet_compute_pipelines.m
${SCRIPT_DIR}/garnet_pipeline_bindings.m
${SCRIPT_DIR}/garnet_commands.m
${SCRIPT_DIR}/garnet_command_buffer.m
${SCRIPT_DIR}/garnet_counters.m
${SCRIPT_DIR}/garnet_logstate.m
${SCRIPT_DIR}/garnet_render_encoder.m
${SCRIPT_DIR}/garnet_compute_blit_encoder.m
${SCRIPT_DIR}/garnet_arguments.m
${SCRIPT_DIR}/garnet_argument_encoder.m
${SCRIPT_DIR}/garnet_argument_summary.m
${SCRIPT_DIR}/garnet_argument_summary_owners.m
${SCRIPT_DIR}/garnet_icb.m
${SCRIPT_DIR}/garnet_icb_execute.m
${SCRIPT_DIR}/garnet_dgc_execute.m
${SCRIPT_DIR}/garnet_io_queue.m
${SCRIPT_DIR}/garnet_sparse.m
${SCRIPT_DIR}/garnet_rt_runtime.m
${SCRIPT_DIR}/garnet_rt_accel.m
${SCRIPT_DIR}/garnet_rt_plan.m
${SCRIPT_DIR}/garnet_rt_encoder.m
${SCRIPT_DIR}/garnet_mesh.m
${SCRIPT_DIR}/garnet_device.m
${SCRIPT_DIR}/garnet_mtl4_cmd.m
${SCRIPT_DIR}/garnet_mtl4_enc.m
${SCRIPT_DIR}/garnet_mtl4_compiler.m
${SCRIPT_DIR}/garnet_mtl4_ml.m
EOF

if [ -f "${SCRIPT_DIR}/garnet_video_device.m" ]; then
    printf '%s\n' "${SCRIPT_DIR}/garnet_video_device.m" >> "${OBJC_LIST}"
elif [ -n "${VT_LIB}" ]; then
    echo "ERROR: VT_LIB is set (${VT_LIB}) but ${SCRIPT_DIR}/garnet_video_device.m is missing" >&2
    exit 1
fi
if [ "${FSR3_ENABLED}" = "1" ]; then
    printf '%s\n' "${SCRIPT_DIR}/garnet_metalfx.m" "${SCRIPT_DIR}/garnet_fsr3_metal.m" >> "${OBJC_LIST}"
fi

build_arch() {
    arch="$1"
    out_bin="$2"
    obj_dir="${STAGE_ROOT}/obj-${arch}"
    mkdir -p "${obj_dir}"

    export GM_ARCH="${arch}"
    export GM_OBJDIR="${obj_dir}"
    export GM_SCRIPT_DIR="${SCRIPT_DIR}"
    export GM_REPO_ROOT="${REPO_ROOT}"
    export GM_VK_INC_FLAGS="${VK_INC_FLAGS}"
    export GM_LAZY="${RDNA4_LAZY}"
    export GM_9D="${RDNA4_9D}"
    export GM_RELEASE="${RDNA4_RELEASE}"

    xargs -P "${JOBS}" -n 1 sh -c '
        set -eu
        src="$1"
        base="$(basename "${src}" .c)"
        # shellcheck disable=SC2086
        exec clang -arch "${GM_ARCH}" -std=c11 -O2 -fvisibility=hidden \
            -Wall -Wextra -Werror -DGM_HAS_VULKAN=1 \
            -I"${GM_SCRIPT_DIR}" -I"${GM_SCRIPT_DIR}/core" \
            -I"${GM_REPO_ROOT}/src/garnet/src" ${GM_VK_INC_FLAGS} \
            -DGARNET_METAL_MODULAR_BUILD=1 \
            -DRDNA4_LAZY="${GM_LAZY}" -DRDNA4_9D="${GM_9D}" -DRDNA4_RELEASE="${GM_RELEASE}" \
            -c "${src}" -o "${GM_OBJDIR}/core_${base}.o"
    ' _ < "${CORE_LIST}"

    xargs -P "${JOBS}" -n 1 sh -c '
        set -eu
        src="$1"
        base="$(basename "${src}" .m)"
        # shellcheck disable=SC2086
        exec clang -arch "${GM_ARCH}" -fobjc-arc -O2 -fvisibility=hidden \
            -I"${GM_SCRIPT_DIR}" -I"${GM_SCRIPT_DIR}/core" \
            -I"${GM_REPO_ROOT}/src/garnet/src" -I"${GM_REPO_ROOT}/src/garnet-fx" ${GM_VK_INC_FLAGS} \
            -DGARNET_METAL_MODULAR_BUILD=1 \
            -DRDNA4_LAZY="${GM_LAZY}" -DRDNA4_9D="${GM_9D}" -DRDNA4_RELEASE="${GM_RELEASE}" \
            -c "${src}" -o "${GM_OBJDIR}/${base}.o"
    ' _ < "${OBJC_LIST}"

    set -- -arch "${arch}" -bundle -fvisibility=hidden
    for obj in "${obj_dir}"/*.o; do
        set -- "$@" "${obj}"
    done
    if [ "${arch}" = "x86_64" ] && [ -n "${RADV_LIB}" ]; then
        set -- "$@" "${RADV_LIB}"
        if [ -n "${XLATE_LIB}" ]; then
            set -- "$@" "${XLATE_LIB}"
        fi
    else
        set -- "$@" -Wl,-undefined,dynamic_lookup
    fi
    set -- "$@" \
        -Wl,-rpath,@loader_path/../Resources \
        -Wl,-rpath,@loader_path \
        -framework Foundation -framework Metal -framework IOSurface \
        -framework IOKit -framework CoreFoundation -framework QuartzCore \
        -framework CoreVideo -lpthread -ldl
    if [ "${FSR3_ENABLED}" = "1" ]; then
        set -- "$@" -lc++ -framework MetalFX
    fi
    clang "$@" -o "${out_bin}"
    strip -x "${out_bin}"
}

BUNDLE="${STAGE_ROOT}/GarnetMetal.bundle"
mkdir -p "${BUNDLE}/Contents/MacOS" "${BUNDLE}/Contents/Resources/spvcache"
cp "${SCRIPT_DIR}/Info.plist" "${BUNDLE}/Contents/Info.plist"

build_arch x86_64 "${BUNDLE}/Contents/MacOS/GarnetMetal"

if [ -n "${RADV_LIB}" ]; then
    cp "${RADV_LIB}" "${BUNDLE}/Contents/Resources/libvulkan_radeon.dylib"
fi
if [ -n "${XLATE_LIB}" ]; then
    cp "${XLATE_LIB}" "${BUNDLE}/Contents/Resources/libgarnetxlate.dylib"
fi
if [ -d "${SCRIPT_DIR}/spvcache" ]; then
    find "${SCRIPT_DIR}/spvcache" -maxdepth 1 -type f \( -name '*.spv' -o -name '*.meta.json' \) \
        -exec cp {} "${BUNDLE}/Contents/Resources/spvcache/" \;
fi
if [ -n "${VT_LIB}" ]; then
    install -m 755 "${VT_LIB}" "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
fi

normalize_bundle_dylib_paths() {
    local bundle="$1"
    local bundle_bin="${bundle}/Contents/MacOS/GarnetMetal"
    local otool_bin="${OTOOL:-otool}"
    local int_bin="${INSTALL_NAME_TOOL:-install_name_tool}"
    local dylib_list="${STAGE_ROOT}/bundled_dylibs.txt"
    local target_list="${STAGE_ROOT}/bundle_targets.txt"
    local deps_list="${STAGE_ROOT}/bundle_deps.txt"
    local dylib base target_id old_id target_bin dep

    find "${bundle}/Contents/Resources" "${bundle}/Contents/MacOS" \
        -maxdepth 1 -type f -name '*.dylib' 2>/dev/null | sort > "${dylib_list}"
    printf '%s\n' "${bundle_bin}" > "${target_list}"
    cat "${dylib_list}" >> "${target_list}"

    while IFS= read -r dylib; do
        [ -n "${dylib}" ] || continue
        base="$(basename "${dylib}")"
        target_id="@rpath/${base}"
        old_id="$("${otool_bin}" -D "${dylib}" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')"
        if [ -n "${old_id}" ] && [ "${old_id}" != "${target_id}" ]; then
            "${int_bin}" -id "${target_id}" "${dylib}"
        fi
        while IFS= read -r target_bin; do
            [ -f "${target_bin}" ] || continue
            "${otool_bin}" -L "${target_bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1 }' > "${deps_list}"
            while IFS= read -r dep; do
                [ -n "${dep}" ] || continue
                [ "${dep}" = "${target_id}" ] && continue
                case "${dep}" in
                    @rpath/*|@loader_path/*) continue ;;
                esac
                if [ -n "${old_id}" ] && [ "${dep}" = "${old_id}" ]; then
                    "${int_bin}" -change "${dep}" "${target_id}" "${target_bin}"
                else
                    case "${dep}" in
                        */"${base}"|"${base}")
                            "${int_bin}" -change "${dep}" "${target_id}" "${target_bin}"
                            ;;
                    esac
                fi
            done < "${deps_list}"
        done < "${target_list}"
    done < "${dylib_list}"
}

verify_bundle_dylib_paths() {
    local bundle="$1"
    local otool_bin="${OTOOL:-otool}"
    local bin_list="${STAGE_ROOT}/verify_bins.txt"
    local deps_list="${STAGE_ROOT}/verify_deps.txt"
    local bin base cur_id expected_id dep

    printf '%s\n' "${bundle}/Contents/MacOS/GarnetMetal" > "${bin_list}"
    find "${bundle}/Contents/Resources" "${bundle}/Contents/MacOS" \
        -maxdepth 1 -type f -name '*.dylib' 2>/dev/null | sort >> "${bin_list}"

    while IFS= read -r bin; do
        [ -f "${bin}" ] || continue
        base="$(basename "${bin}")"
        cur_id="$("${otool_bin}" -D "${bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')"
        case "${cur_id}" in
            */Users/*|/Users/*)
                echo "ERROR: build-host /Users/ path in LC_ID_DYLIB of ${bin}: ${cur_id}" >&2
                return 1
                ;;
        esac
        case "${base}" in
            *.dylib)
                expected_id="@rpath/${base}"
                if [ "${cur_id}" != "${expected_id}" ]; then
                    echo "ERROR: bundled dylib ${bin} must have LC_ID_DYLIB ${expected_id}, got: ${cur_id:-<empty>}" >&2
                    return 1
                fi
                ;;
        esac
        "${otool_bin}" -L "${bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1 }' > "${deps_list}"
        while IFS= read -r dep; do
            [ -n "${dep}" ] || continue
            case "${dep}" in
                */Users/*|/Users/*)
                    echo "ERROR: build-host /Users/ path in LC_LOAD_DYLIB of ${bin}: ${dep}" >&2
                    return 1
                    ;;
                @rpath/*|@loader_path/*) ;;
                */libgarnetxlate.dylib|libgarnetxlate.dylib|\
                */libvulkan_radeon.dylib|libvulkan_radeon.dylib|\
                */libgarnetvt.dylib|libgarnetvt.dylib|\
                */libgarnetfx.dylib|libgarnetfx.dylib)
                    echo "ERROR: non-@rpath bundled dylib reference in ${bin}: ${dep}" >&2
                    return 1
                    ;;
            esac
        done < "${deps_list}"
    done < "${bin_list}"
}

normalize_bundle_dylib_paths "${BUNDLE}"
verify_bundle_dylib_paths "${BUNDLE}"

xattr -cr "${BUNDLE}" 2>/dev/null || true
if [ "${SIGN}" = "1" ]; then
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        bash "${REPO_ROOT}/tools/rdna4/sign-with-anchor.sh" "${GARNET_SIGN_CA_DIR}" "${BUNDLE}"
    else
        for dylib in \
            "${BUNDLE}/Contents/Resources/libvulkan_radeon.dylib" \
            "${BUNDLE}/Contents/Resources/libgarnetxlate.dylib" \
            "${BUNDLE}/Contents/Resources/libgarnetfx.dylib" \
            "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"; do
            if [ -f "${dylib}" ]; then
                codesign --force --sign - "${dylib}"
            fi
        done
        codesign --force --sign - "${BUNDLE}"
        codesign --verify --strict "${BUNDLE}"
    fi
fi

mkdir -p "${OUT_DIR}"
rm -rf "${OUT_DIR}/GarnetMetal.bundle" "${OUT_DIR}/GarnetMetal.bundle.tar"
cp -R "${BUNDLE}" "${OUT_DIR}/GarnetMetal.bundle"
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "${OUT_DIR}/GarnetMetal.bundle.tar" -C "${STAGE_ROOT}" GarnetMetal.bundle

if [ "${BUILD_ARM64_SANITY}" = "1" ]; then
    build_arch arm64 "${OUT_DIR}/GarnetMetal-arm64.NOT-SHIPPED"
fi
echo "GarnetMetal.bundle built cleanly -> ${OUT_DIR}/GarnetMetal.bundle"
