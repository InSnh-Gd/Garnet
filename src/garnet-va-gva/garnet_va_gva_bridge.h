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
    uint32_t outputSurfaceId;
    void *outputSurfaceRef;
    uint32_t inputSurfaceId;
    void *inputSurfaceRef;
    uint32_t tileOffsetX;
    uint32_t tileOffsetY;
    uint32_t picWidth;
    uint32_t picHeight;
    uint8_t nalLengthSize;
    uint32_t sliceCount;
    uint32_t sliceOffsets[GARNET_AVD_MAX_SLICES];
    bool forceKeyframe;
    uint8_t *encodeOutData;
    uint32_t encodeOutCapacity;
    uint32_t *encodeOutBytesDst;
    uint32_t *encodeFeedbackBitsDst;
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
    void (*release_fence)(void *userCtx, void *dev, uint64_t fence);
};

/* Override the active backend (pass NULL to restore the platform default). */
void garnet_va_gva_set_backend(const struct garnet_va_gva_backend *backend);
#ifdef __APPLE__
struct garnet_va_gva_backend garnet_va_gva_apple_backend(void);
#endif

/* Bounded safe-read/write seams (vm_read_overwrite/vm_write on macOS, injectable hooks for tests). */
typedef bool (*garnet_avd_safe_read_fn)(void *userCtx,
                                        const void *src,
                                        void *dst,
                                        size_t len);
typedef bool (*garnet_avd_safe_write_fn)(void *userCtx,
                                         void *dst,
                                         const void *src,
                                         size_t len);
void garnet_va_gva_set_safe_read_hook(garnet_avd_safe_read_fn fn, void *userCtx);
void garnet_va_gva_set_safe_write_hook(garnet_avd_safe_write_fn fn, void *userCtx);
bool garnet_avd_safe_read(const void *src, void *dst, size_t len);
bool garnet_avd_safe_write(void *dst, const void *src, size_t len);
bool garnet_avd_safe_read_at(const void *base, size_t offset, void *dst, size_t len);
int32_t garnet_avd_safe_read_slice_table(const void *tablePtr,
                                         uint32_t sliceCount,
                                         size_t entryBytes,
                                         void *outBuf,
                                         size_t outCapBytes);

/* Explicit per-context buffer pool ownership helpers (keyed by mediaContext). */
int32_t garnet_avd_allocate_context_buffer_pool(struct garnet_avd_data_path *dp,
                                                void *mediaContext,
                                                struct garnet_avd_buffer_pool_alloc *io);
int32_t garnet_avd_free_context_buffer_pool(struct garnet_avd_data_path *dp,
                                            void *mediaContext,
                                            uint32_t poolType);

/* Exported AppleGVA vendor bundle entry points (resolved by PluginConnect). */
__attribute__((visibility("default")))
int32_t AVD_CreateAVDAccelerator(struct garnet_avd_accelerator **outAccelerator,
                                 const struct garnet_avd_create_input *createInput,
                                 struct garnet_avd_driver_capability *outCapability);

__attribute__((visibility("default")))
int32_t AVD_DestroyAVDAccelerator(struct garnet_avd_accelerator *accelerator);
