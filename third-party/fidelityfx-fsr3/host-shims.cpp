#include "api/internal/ffx_backends.h"
#include "framegeneration/fsr3/internal/ffx_frameinterpolation_shaderblobs.h"
#include "framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.h"
#include "upscalers/fsr3/internal/ffx_fsr3upscaler_shaderblobs.h"

namespace {
// Pass (effect, pass, permutation) to Garnet's Vulkan backend via FfxShaderBlob
// so fpCreatePipeline loads verified SPIR-V files instead of embedded blobs.
FfxErrorCode pack_shader_key(FfxEffect effect, FfxPass pass, uint32_t permutation, FfxShaderBlob *out) {
    if (!out) return FFX_ERROR_INVALID_POINTER;
    *out = {};
    out->entryName = "GARNET_FSR3_SHADER_KEY";
    out->size = static_cast<uint32_t>(effect);
    out->cbvCount = pass;
    out->srvTextureCount = permutation;
    return FFX_OK;
}
}  // namespace

extern "C" {

FfxErrorCode fsr3UpscalerGetPermutationBlobByIndex(FfxFsr3UpscalerPass passId, uint32_t permutationOptions,
                                                   FfxShaderBlob *outBlob) {
    return pack_shader_key(FFX_EFFECT_FSR3UPSCALER, passId, permutationOptions, outBlob);
}

FfxErrorCode frameInterpolationGetPermutationBlobByIndex(FfxFrameInterpolationPass passId, uint32_t permutationOptions,
                                                         FfxShaderBlob *outBlob) {
    return pack_shader_key(FFX_EFFECT_FRAMEINTERPOLATION, passId, permutationOptions, outBlob);
}

FfxErrorCode opticalflowGetPermutationBlobByIndex(FfxOpticalflowPass passId, uint32_t permutationOptions,
                                                  FfxShaderBlob *outBlob) {
    return pack_shader_key(FFX_EFFECT_OPTICALFLOW, passId, permutationOptions, outBlob);
}

}  // extern "C"

FfxErrorCode GetResourceSizeFromDescription(FfxDevice, const FfxCreateResourceDescription *, uint64_t *, uint64_t *) {
    return FFX_ERROR_BACKEND_API_ERROR;
}
