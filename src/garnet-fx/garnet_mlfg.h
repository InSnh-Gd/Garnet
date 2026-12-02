#ifndef GARNET_MLFG_H
#define GARNET_MLFG_H

#include <stdbool.h>
#include <stdint.h>

#include "garnet_fx_provider.h"
#include "garnet_mlfg_weights.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Color-only AFMF / Multi-Frame Generation backend vtable.
 * Delegates to an external ABI v2 provider advertising GARNET_FX_PROV_CAP_COLOR_ONLY_FG
 * (via GARNET_AFMF_PROVIDER_PATH, then GARNET_FSR4_PROVIDER_PATH) when present, falling
 * through cleanly to built-in clean-room WMMA ML-FG. Returns NULL / error if neither is
 * available so callers fall back to analytical optical flow. */
typedef struct garnet_afmf_ml_backend {
    void *(*create)(const garnet_fx_vk_host_t *host,
                    uint32_t width, uint32_t height,
                    VkFormat color_format, uint32_t multiplier);
    void (*destroy)(void *ctx);
    VkResult (*dispatch)(void *ctx,
                         VkCommandBuffer command_buffer,
                         const garnet_fx_image_t *prev_color,
                         const garnet_fx_image_t *curr_color,
                         const garnet_fx_image_t *out_color,
                         uint32_t width, uint32_t height,
                         float phase_t,
                         float delta_time_seconds,
                         garnet_afmf_ml_confidence_t *confidence_out);
} garnet_afmf_ml_backend_t;

/* Host capability and format probes. */
bool garnet_mlfg_host_supports_wmma(const garnet_fx_vk_host_t *host, bool *has_fp8_out);
bool garnet_mlfg_format_supported(VkFormat format);

/* Built-in ABI v2 MetalFX frame-interpolation provider entrypoint. */
VkResult garnet_mlfg_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out);

/* Built-in color-only AFMF / 2x-4x MFG backend vtable (supports external ABI v2 delegation). */
const garnet_afmf_ml_backend_t *garnet_mlfg_afmf_backend(void);

/* Diagnostic queries on an active AFMF backend instance. */
bool garnet_mlfg_afmf_using_external(const void *ctx);
bool garnet_mlfg_afmf_using_fp8(const void *ctx);

#ifdef __cplusplus
}
#endif
#endif /* GARNET_MLFG_H */
