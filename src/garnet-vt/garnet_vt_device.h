#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "garnet_video_device.h"

struct garnet_vt_device {
    struct garnet_video_device handles;
    PFN_vkDestroyInstance destroyInstance;
    PFN_vkDestroyDevice destroyDevice;
    void *library;
};

__attribute__((visibility("default")))
void garnet_vt_attach_metal_v2(garnet_metal_video_device_fn share);
bool garnet_vt_radv_path(const char *bridge, char *path, size_t capacity);
VkResult garnet_vt_acquire_device(struct garnet_vt_device *device, garnet_metal_video_device_fn share,
                                  PFN_vkGetInstanceProcAddr proc, VkQueueFlagBits direction, bool needTransfer);
void garnet_vt_close_device(struct garnet_vt_device *device);
#ifdef __APPLE__
bool garnet_vt_video_allowed(void);
bool garnet_vt_video_allowed_refresh(void);
bool garnet_vt_videotoolbox_loaded(void);
int32_t garnet_vt_register_decoders_v1(void);
int32_t garnet_vt_register_encoders_v1(void);
#endif
