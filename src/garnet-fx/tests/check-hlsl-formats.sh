#!/usr/bin/env bash
set -euo pipefail

directory=$1
(cd -- "$directory" && shasum -a 256 --status -c SHA256SUMS)
shaders=("$directory"/*/*.spv)
for shader in "${shaders[@]}"; do
    spirv-val --target-env vulkan1.4 "$shader"
done
printf 'PASS %s HLSL modules validated for Vulkan 1.4\n' "${#shaders[@]}"

while read -r module binding format; do
    spirv-dis --raw-id "$directory/$module.spv" | awk -v module="$module" -v binding="$binding" -v format="$format" '
        $1 == "OpEntryPoint" && $2 == "GLCompute" && $4 == "\"CS\"" { compute = 1 }
        $1 == "OpDecorate" && $3 == "Binding" && $4 == binding { variable = $2 }
        $1 == "OpDecorate" && $3 == "DescriptorSet" { sets[$2] = $4 }
        $3 == "OpTypeImage" && $9 == 2 { formats[$1] = $10 }
        $3 == "OpTypePointer" && $4 == "UniformConstant" { images[$1] = $5 }
        $3 == "OpVariable" && $5 == "UniformConstant" { pointers[$1] = $4 }
        END {
            actual = formats[images[pointers[variable]]]
            if (!compute || !(variable in sets) || sets[variable] != 0 || actual != format) {
                printf "%s: CS set 0 binding %s expected %s, got %s\n", module, binding, format, actual > "/dev/stderr"
                exit 1
            }
            printf "PASS %s set 0 binding %s %s\n", module, binding, actual
        }
    '
done <<'FORMATS'
fsr3upscaler/ffx_fsr3upscaler_rcas_pass.half0.000001 64 Rgba16f
fsr3upscaler/ffx_fsr3upscaler_prepare_inputs_pass.half0.000000 64 Rg16f
fsr3upscaler/ffx_fsr3upscaler_prepare_inputs_pass.half0.000000 66 R32ui
opticalflow/ffx_opticalflow_prepare_luma_pass.half0.0 64 R8ui
opticalflow/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.half0.0 64 Rg16i
frameinterpolation/ffx_frameinterpolation_inpainting_pass.half0.000 64 Rgba16f
FORMATS
