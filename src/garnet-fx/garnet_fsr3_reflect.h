#ifndef GARNET_FSR3_REFLECT_H
#define GARNET_FSR3_REFLECT_H

#include <stdbool.h>
#include <stddef.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GARNET_FSR3_MAX_BINDINGS = 64, GARNET_FSR3_MAX_MODULE_BYTES = 1024 * 1024 };

typedef struct {
    uint32_t slot;
    VkDescriptorType type;
    VkFormat storage_format;
    uint32_t constant_bytes;
    char name[96];
} garnet_fsr3_binding;

typedef struct {
    uint32_t local_size[3];
    uint32_t binding_count;
    garnet_fsr3_binding bindings[GARNET_FSR3_MAX_BINDINGS];
} garnet_fsr3_shader_layout;

bool garnet_fsr3_reflect(const uint32_t *code, size_t bytes, garnet_fsr3_shader_layout *layout);

#ifdef __cplusplus
}
#endif
#endif
