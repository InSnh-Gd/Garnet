#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "garnet_va_gva_abi.h"

struct garnet_va_gva_context_desc {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t srcFourCC;
    uint32_t dstFourCC;
};

struct garnet_va_gva_submit_desc {
    enum garnet_avd_route route;
    void *backendContext;
    const void *codecParams;
    const void *chainedOutput;
    const void *bitstreamData;
    uint32_t bitstreamOffset;
    uint32_t bitstreamBytes;
    uint32_t poolType;
    uint32_t poolIndex;
    bool hasPoolRef;
};

/*
 * Injectable backend seam connecting GarnetVADriver.bundle to Garnet's VCN5
 * Vulkan Video / garnet-vt core (or to a deterministic host test mock).
 * Returning non-zero on probe or open fails AVD_CreateAVDAccelerator closed.
 */
struct garnet_va_gva_backend {
    void *userCtx;
    bool (*probe)(void *userCtx,
                  uint32_t service,
                  struct garnet_gva_probe_state *outState,
                  uint32_t *outRendererId,
                  bool *outAllowEncode);
    int32_t (*open_device)(void *userCtx, uint32_t service, void **outDev);
    void (*close_device)(void *userCtx, void *dev);
    int32_t (*create_context)(void *userCtx,
                              void *dev,
                              const struct garnet_va_gva_context_desc *desc,
                              void **outCtx);
    void (*destroy_context)(void *userCtx, void *dev, void *ctx);
    int32_t (*submit_command)(void *userCtx,
                              void *dev,
                              const struct garnet_va_gva_submit_desc *desc,
                              uint64_t *outFence);
    int32_t (*query_fence)(void *userCtx,
                           void *dev,
                           uint64_t fence,
                           bool wait,
                           uint32_t *outStatus);
};

/* Override the active backend (pass NULL to restore the platform default). */
void garnet_va_gva_set_backend(const struct garnet_va_gva_backend *backend);

/* Exported AppleGVA vendor bundle entry points (resolved by PluginConnect). */
__attribute__((visibility("default")))
int32_t AVD_CreateAVDAccelerator(struct garnet_avd_accelerator **outAccelerator,
                                 const struct garnet_avd_create_input *createInput,
                                 struct garnet_avd_driver_capability *outCapability);

__attribute__((visibility("default")))
int32_t AVD_DestroyAVDAccelerator(struct garnet_avd_accelerator *accelerator);
