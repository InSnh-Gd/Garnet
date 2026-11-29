#ifndef GARNET_FSR3_DISPATCH_H
#define GARNET_FSR3_DISPATCH_H

#include "garnet_fsr3_reflect.h"
#include "garnet_fx_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct garnet_fsr3_kernel garnet_fsr3_kernel;

typedef struct {
    VkDescriptorType type;
    union {
        garnet_fx_image_t image;
        VkDescriptorBufferInfo buffer;
        VkSampler sampler;
    };
} garnet_fsr3_argument;

typedef VkDescriptorSet (*garnet_fsr3_allocate_set_fn)(void *, VkDescriptorSetLayout);

VkResult garnet_fsr3_kernel_create(const garnet_fx_vk_host_t *host, const uint32_t *code, size_t bytes,
                                  uint32_t subgroup_size, bool full_subgroups, garnet_fsr3_kernel **out);
const garnet_fsr3_shader_layout *garnet_fsr3_kernel_layout(const garnet_fsr3_kernel *kernel);
void garnet_fsr3_kernel_destroy(garnet_fsr3_kernel *kernel);
VkResult garnet_fsr3_record(const garnet_fsr3_kernel *kernel, VkCommandBuffer command,
                           const garnet_fsr3_argument *arguments, uint32_t count, const uint32_t groups[3],
                           garnet_fsr3_allocate_set_fn allocate_set, void *context);

#ifdef __cplusplus
}
#endif
#endif
