#ifndef GARNET_FSR3_SHADERS_H
#define GARNET_FSR3_SHADERS_H

#include <stdbool.h>
#include <stdio.h>

typedef enum {
    GARNET_FSR3_UPSCALER,
    GARNET_FSR3_OPTICAL_FLOW,
    GARNET_FSR3_INTERPOLATION,
} garnet_fsr3_effect;

typedef struct {
    char path[128];
    unsigned required_subgroup_size;
} garnet_fsr3_shader_selection;

static inline bool garnet_fsr3_select_shader(garnet_fsr3_effect effect, unsigned pass, unsigned options,
                                            garnet_fsr3_shader_selection *selection) {
    static const char *const upscaler[] = {
        "prepare_inputs_pass", "luma_pyramid_pass", "shading_change_pyramid_pass", "shading_change_pass",
        "prepare_reactivity_pass", "luma_instability_pass", "accumulate_pass", "accumulate_pass", "rcas_pass",
        "debug_view_pass", "autogen_reactive_pass",
    };
    static const char *const optical_flow[] = {
        "prepare_luma_pass", "compute_luminance_pyramid_pass", "generate_scd_histogram_pass", "compute_scd_divergence_pass",
        "compute_optical_flow_advanced_pass_v5", "filter_optical_flow_pass_v5", "scale_optical_flow_advanced_pass_v5",
    };
    static const char *const interpolation[] = {
        "reconstruct_and_dilate_pass", "setup_pass", "reconstruct_previous_depth_pass", "game_motion_vector_field_pass",
        "optical_flow_vector_field_pass", "disocclusion_mask_pass", "pass", "compute_inpainting_pyramid_pass",
        "inpainting_pass", "compute_game_vector_field_inpainting_pyramid_pass", "debug_view_pass",
    };
    const char *name, *shader;
    unsigned first_bit = 0, bit_count, fp16, wave64;
    switch (effect) {
    case GARNET_FSR3_UPSCALER:
        if (pass >= sizeof upscaler / sizeof upscaler[0] || (options & ~0xffu)) return false;
        name = "fsr3upscaler";
        shader = upscaler[pass];
        bit_count = 6;
        fp16 = options & 0x80u;
        wave64 = options & 0x40u;
        break;
    case GARNET_FSR3_OPTICAL_FLOW:
        if (pass >= sizeof optical_flow / sizeof optical_flow[0] || (options & ~0x07u)) return false;
        name = "opticalflow";
        shader = optical_flow[pass];
        first_bit = 2;
        bit_count = 1;
        fp16 = options & 0x02u;
        wave64 = options & 0x01u;
        break;
    case GARNET_FSR3_INTERPOLATION:
        if (pass >= sizeof interpolation / sizeof interpolation[0] || (options & ~0x1fu) || (options & 0x02u))
            return false;
        name = "frameinterpolation";
        shader = interpolation[pass];
        bit_count = 3;
        fp16 = options & 0x10u;
        wave64 = options & 0x08u;
        break;
    default:
        return false;
    }

    char bits[7];
    for (unsigned index = 0; index < bit_count; ++index)
        bits[index] = options & (1u << (first_bit + index)) ? '1' : '0';
    bits[bit_count] = '\0';
    int length = snprintf(selection->path, sizeof selection->path, "%s/ffx_%s_%s.half%d.%s.spv",
                          name, name, shader, fp16 != 0, bits);
    selection->required_subgroup_size = wave64 ? 64u : 0u;
    return length > 0 && (size_t)length < sizeof selection->path;
}

#endif
