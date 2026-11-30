#ifndef GARNET_VERTEX_DIVISOR_H
#define GARNET_VERTEX_DIVISOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Matches MTLVertexStepFunction values for non-tessellation vertex layouts.
#define GARNET_VSTEP_CONSTANT     0u
#define GARNET_VSTEP_PER_VERTEX   1u
#define GARNET_VSTEP_PER_INSTANCE 2u

typedef struct garnet_vdiv_caps {
    uint8_t supported;
    uint8_t zero_divisor;
    uint32_t max_divisor;
} garnet_vdiv_caps_t;

// Validate a Metal vertex buffer layout step function/rate against device
// VK_EXT_vertex_attribute_divisor capabilities. Sets *out_need_ext = 1 only
// when a VkVertexInputBindingDivisorDescriptionEXT entry (divisor != 1) must
// be chained onto VkPipelineVertexInputStateCreateInfo.
static inline int garnet_vdiv_validate(uint32_t step_func, uint64_t step_rate,
                                       const garnet_vdiv_caps_t *caps,
                                       uint32_t *out_divisor, int *out_need_ext) {
    if (out_divisor) *out_divisor = 1u;
    if (out_need_ext) *out_need_ext = 0;
    if (step_func == GARNET_VSTEP_CONSTANT) {
        if (out_divisor) *out_divisor = 0u;
        return 1;
    }
    if (step_func == GARNET_VSTEP_PER_VERTEX)
        return 1;
    if (step_func != GARNET_VSTEP_PER_INSTANCE)
        return 0;
    if (step_rate == 1u)
        return 1;
    if (!caps || !caps->supported)
        return 0;
    if (step_rate == 0u) {
        if (!caps->zero_divisor)
            return 0;
        if (out_divisor) *out_divisor = 0u;
        if (out_need_ext) *out_need_ext = 1;
        return 1;
    }
    if (step_rate > (uint64_t)caps->max_divisor)
        return 0;
    if (out_divisor) *out_divisor = (uint32_t)step_rate;
    if (out_need_ext) *out_need_ext = 1;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_VERTEX_DIVISOR_H */
