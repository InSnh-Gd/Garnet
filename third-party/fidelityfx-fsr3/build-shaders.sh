#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
unset CDPATH

die() { printf 'build-shaders: %s\n' "$*" >&2; exit 1; }

if [[ ${1:-} == --hlsl ]]; then
    shift
fi
[[ $# == 2 ]] || die 'usage: build-shaders.sh [--hlsl] SDK_SOURCE NEW_OUT_DIR'
pin_dir=$(cd -P -- "$(dirname -- "$0")" && pwd)
source_dir=$(cd -P -- "$1" && pwd) || die 'expected an extracted SDK source directory'
out_parent=$(cd -P -- "$(dirname -- "$2")" && pwd) || die 'output parent must exist'
out_dir="$out_parent/$(basename -- "$2")"
case "$out_dir/" in
    "$source_dir/"*) die 'output must be outside the SDK source directory' ;;
esac
[[ ! -e "$out_dir" && ! -L "$out_dir" ]] || die 'output directory must not exist'

compiler=(dxc -spirv -fspv-target-env=vulkan1.3 -E CS -T cs_6_2 -O3
          -DFFX_HLSL=1 -DFFX_HLSL_SM=62 -Wno-for-redefinition -Wno-ambig-lit-shift
          -fvk-u-shift 64 0 -fvk-b-shift 128 0 -fvk-s-shift 192 0)
for tool in shasum "${compiler[0]}" spirv-val; do
    command -v "$tool" >/dev/null || die "missing $tool"
done

TMPDIR=$(cd -P -- "${TMPDIR:-/tmp}" && pwd) || die 'temporary directory must exist'
export TMPDIR
staged=$(mktemp -d "$TMPDIR/garnet-fsr3.XXXXXXXX")
trap 'rm -rf -- "$staged"' EXIT
while read -r digest relative; do
    input="$source_dir/$relative"
    directory="${input%/*}"
    [[ -f "$input" && ! -L "$input" && $(cd -P -- "$directory" && pwd) == "$directory" ]] ||
        die "missing or symlinked SDK input: $relative"
    mkdir -p -- "$staged/$(dirname -- "$relative")"
    cp -- "$input" "$staged/$relative"
done < "$pin_dir/HLSL-SOURCE-SHA256SUMS"
cd -- "$staged"
shasum -a 256 -c "$pin_dir/HLSL-SOURCE-SHA256SUMS" >/dev/null || die 'SDK source checksum mismatch'

apply_image_formats() {
    local callback=$1 format names
    local -a edits=()
    while read -r format names; do
        edits+=(-e "/RWTexture2D<[^>]+>[[:space:]]+($names)[[:space:]]+FFX_DECLARE_UAV\(/s/^([[:blank:]]*)/\1[[vk::image_format(\"$format\")]] /")
    done
    sed -E "${edits[@]}" "$callback" > "$callback.typed"
    ! cmp -s "$callback" "$callback.typed" || die "no RWTexture2D formats patched in $callback"
    mv -- "$callback.typed" "$callback"
}

api_gpu=Kits/FidelityFX/api/internal/gpu
upscaler_gpu=Kits/FidelityFX/upscalers/fsr3/include/gpu
framegen_gpu=Kits/FidelityFX/framegeneration/fsr3/include/gpu

apply_image_formats "$upscaler_gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_hlsl.h" <<'FORMATS'
rgba16f rw_upscaled_output|rw_internal_upscaled_color|rw_luma_history
r8 rw_accumulation|rw_shading_change|rw_new_locks
r16f rw_farthest_depth|rw_farthest_depth_mip1|rw_current_luma|rw_luma_instability
rg16f rw_dilated_motion_vectors|rw_spd_mip[0-5]
rgba8 rw_dilated_reactive_masks
FORMATS
apply_image_formats "$framegen_gpu/opticalflow/ffx_opticalflow_callbacks_hlsl.h" <<'FORMATS'
r8ui rw_optical_flow_input(_level_[1-6])?
rg16i rw_optical_flow(_next_level)?
FORMATS
apply_image_formats "$framegen_gpu/frameinterpolation/ffx_frameinterpolation_callbacks_hlsl.h" <<'FORMATS'
rgba16f rw_output|rw_inpainting_pyramid([0-9]|1[0-2])
rg16f rw_dilated_motion_vectors
r8 rw_inpainting_mask
rg8 rw_disocclusion_mask
FORMATS

mkdir -- "$out_dir"
total=0
for effect in fsr3upscaler opticalflow frameinterpolation; do
    fixed=(-DFFX_GPU=1)
    options=()
    case "$effect" in
        fsr3upscaler)
            fixed+=(-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
                    -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2)
            options=(-DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE
                     -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT
                     -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS
                     -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS
                     -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH
                     -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING)
            includes=(-I "$api_gpu" -I "$upscaler_gpu" -I "$upscaler_gpu/$effect")
            shaders=(Kits/FidelityFX/upscalers/fsr3/internal/shaders/ffx_fsr3upscaler_*.hlsl)
            ;;
        opticalflow)
            options=(-DFFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT)
            includes=(-I "$api_gpu" -I "$framegen_gpu" -I "$framegen_gpu/$effect")
            shaders=(Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_opticalflow_*.hlsl)
            ;;
        frameinterpolation)
            fixed+=(-DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
                    -DFFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2)
            options=(-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS
                     -DFFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS
                     -DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH)
            includes=(-I "$api_gpu" -I "$framegen_gpu" -I "$framegen_gpu/$effect")
            shaders=(Kits/FidelityFX/framegeneration/fsr3/internal/shaders/ffx_frameinterpolation_*.hlsl)
            ;;
    esac

    mkdir -- "$out_dir/$effect"
    count=0
    for shader in "${shaders[@]}"; do
        name=${shader##*/}
        for half in 0 1; do
            precision=("-DFFX_HALF=$half")
            if [[ $half == 1 ]]; then
                precision+=(-enable-16bit-types)
            fi
            for (( permutation = 0; permutation < (1 << ${#options[@]}); ++permutation )); do
                args=()
                bits=''
                for (( index = 0; index < ${#options[@]}; ++index )); do
                    bit=$(( (permutation >> (${#options[@]} - index - 1)) & 1 ))
                    args+=("${options[index]}=$bit")
                    bits+=$bit
                done
                output="$out_dir/$effect/${name%.*}.half$half.$bits.spv"
                if ! diagnostics=$("${compiler[@]}" "${precision[@]}" "${fixed[@]}" "${args[@]}" \
                    "${includes[@]}" "$shader" -Fo "$output" 2>&1); then
                    die "$name half=$half options=$bits: $diagnostics"
                fi
                spirv-val --target-env vulkan1.3 "$output"
                count=$((count + 1))
            done
        done
    done
    total=$((total + count))
    printf '%s: %s validated modules\n' "$effect" "$count"
done

cp -- "$pin_dir/LICENSE.txt" "$pin_dir/NOTICE" "$out_dir/"
cd -- "$out_dir"
mkdir garnet
"${compiler[@]}" "$pin_dir/../../src/garnet-fx/frame-ui.hlsl" -Fo garnet/frame-ui.spv
spirv-val --target-env vulkan1.4 garnet/frame-ui.spv
{
    "${compiler[0]}" --version
    spirv-val --version
} > BUILD-TOOLS.txt
shasum -a 256 -- */*.spv > SHA256SUMS.tmp
mv -- SHA256SUMS.tmp SHA256SUMS
printf '%s modules validated for Vulkan 1.3\n' "$total"
