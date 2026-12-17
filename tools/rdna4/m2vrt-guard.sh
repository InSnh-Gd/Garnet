#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
abi=m2vrt
[ "$#" -ge 1 ] && [ "$1" = verify ] || dep_fail 'usage: m2vrt-guard.sh verify [--abi m2vrt] REPO_ROOT LIB'
shift
if [ "$#" -ge 2 ] && [ "$1" = --abi ]; then
    abi=$2
    shift 2
fi
[ "$#" -eq 2 ] || dep_fail 'usage: m2vrt-guard.sh verify [--abi m2vrt] REPO_ROOT LIB'
case "$abi" in
    m2vrt) ;;
    *) dep_fail "unsupported runtime ABI: $abi (only pure gm2vrt ABI v2 / m2vrt is supported; legacy xlate ABI v3/v4/v5 is removed)" ;;
esac
dep_load_lock "$1/deps/deps.lock"
lib=$2

REQUIRED_SYMBOLS=(
    gm2vrt_abi_version
    gm2vrt_last_error
    gm2vrt_clear_last_error
    gm2vrt_bytes_free
    gm2vrt_instance_create
    gm2vrt_device_create
    gm2vrt_device_query_caps
    gm2vrt_compute_plan_threads
    gm2vrt_mtl4_compiler_create
    gm2vrt_mtl4_compiler_supports_gpl
    gm2vrt_shader_profile_fingerprint
    gm2vrt_shader_inspect_air
    gm2vrt_air_module_create
    gm2vrt_air_module_destroy
    gm2vrt_shader_translate_stage
    gm2vrt_shader_translate_stage_modules
    gm2vrt_shader_translate_matmul2d
    gm2vrt_shader_translate_render
    gm2vrt_shader_translate_render_linked
    gm2vrt_shader_translate_render_modules
    gm2vrt_shader_specialize_spirv
    gm2vrt_desc_texture_word
    gm2vrt_desc_bicubic_texels
    gm2vrt_desc_int_channels
    gm2vrt_desc_sampler_word
    gm2vrt_rt_pipeline_profile
    gm2vrt_rt_lower_raygen
    gm2vrt_rt_lower_stage
    gm2vrt_pipeline_profile_fingerprint
    gm2vrt_pipeline_variant_digest
    gm2vrt_pipeline_compile_compute
    gm2vrt_pipeline_compile_tile
    gm2vrt_pipeline_compile_render
    gm2vrt_pipeline_compile_mesh
)

for hdr in \
    "$1/src/garnet-metal/garnet_m2vrt_loader.h" \
    "$1/src/garnet-metal/garnet_m2vrt_bind.h"; do
    [ -f "$hdr" ] || continue
    while IFS= read -r sym; do
        [ -n "$sym" ] || continue
        case " ${REQUIRED_SYMBOLS[*]} " in
            *" $sym "*) ;;
            *) REQUIRED_SYMBOLS+=("$sym") ;;
        esac
    done < <(
        {
            grep -oE '"gm2vrt_[A-Za-z0-9_]+"' "$hdr" || [ "$?" -eq 1 ]
        } | tr -d '"' | sort -u
    )
done

dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}"

# Fail closed if any retired garnetx_* symbol is exported by libgarnet_m2vrt.
case $(uname -s) in
    Darwin) exported_syms=$(nm -arch x86_64 -gU "$lib") ;;
    *) exported_syms=$(nm -g --defined-only "$lib") ;;
esac || dep_fail "cannot inspect exports of $lib"
retired_exports=$(
    awk '{
        sym = $NF
        sub(/^_/, "", sym)
        if (sym ~ /^garnetx_/) print sym
    }' <<< "$exported_syms" | sort -u | tr '\n' ' ' | sed 's/[[:space:]]*$//'
)
if [ -n "$retired_exports" ]; then
    dep_fail "forbidden retired garnetx_* export(s) in $lib: $retired_exports"
fi

case $(uname -s) in
    Darwin)
        self_id=$(otool -D "$lib" | tail -n +2 | head -n 1)
        deps=$(otool -L "$lib" | tail -n +2 | awk '{print $1}') || dep_fail "cannot inspect dynamic deps of $lib"
        while IFS= read -r dep; do
            [ -z "$dep" ] && continue
            [ "$dep" = "$self_id" ] && continue
            case "$dep" in
                /usr/lib/libSystem.B.dylib) ;;
                *LLVM*|*GPUCompiler*) dep_fail "forbidden LLVM/GPUCompiler dependency in $lib: $dep" ;;
                *) dep_fail "unexpected dynamic dependency in $lib (must link only libSystem.B.dylib): $dep" ;;
            esac
        done <<< "$deps"
        ;;
    Linux)
        if command -v readelf >/dev/null 2>&1; then
            if readelf -d "$lib" 2>/dev/null | grep -E 'NEEDED.*(LLVM|GPUCompiler)' >/dev/null; then
                dep_fail "forbidden LLVM/GPUCompiler dependency in $lib"
            fi
        fi
        ;;
esac

stale_opt=GARNET_ALLOW_STALE_XLATE
if [ "${GARNET_ALLOW_STALE_M2VRT:-0}" = 1 ]; then
    stale_opt=GARNET_ALLOW_STALE_M2VRT
fi
dep_verify_rev "$lib" metal2vulkan "$M2V_COMMIT" "$stale_opt"
