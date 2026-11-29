#ifndef WMMA_PROVIDER_H
#define WMMA_PROVIDER_H

#include "garnet_fx_provider.h"

typedef struct {
    VkComponentTypeKHR type;
    uint32_t tile, groups;
    VkPipeline pipeline;
    VkPipelineLayout layout;
    VkDescriptorSet descriptors;
} wmma_dispatch_t;

typedef VkResult (*wmma_configure_fn)(const wmma_dispatch_t *dispatch);
VkResult wmma_configure(const wmma_dispatch_t *dispatch);

#endif
