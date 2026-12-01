#ifndef GARNET_FX_FSR41_MOCK_PROVIDER_H
#define GARNET_FX_FSR41_MOCK_PROVIDER_H

#include "garnet_fx_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    VkPipeline pipeline;
    VkPipelineLayout layout;
    VkDescriptorSet descriptors;
    uint32_t groups_x;
    uint32_t groups_y;
} fsr41_mock_dispatch_t;

typedef VkResult (*fsr41_mock_configure_fn)(const fsr41_mock_dispatch_t *);
VkResult fsr41_mock_configure(const fsr41_mock_dispatch_t *dispatch);

#ifdef __cplusplus
}
#endif
#endif
