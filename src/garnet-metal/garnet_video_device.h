#pragma once

#include <vulkan/vulkan.h>

struct garnet_video_device {
    VkInstance instance;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    VkQueue graphicsQueue;
    VkQueue videoQueue;
    uint32_t graphicsFamily;
    uint32_t videoFamily;
    PFN_vkGetInstanceProcAddr getInstanceProcAddr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr;
    PFN_vkQueueSubmit submit;
    VkBool32 encodeRgb;
};

typedef int (*garnet_metal_video_device_fn)(VkQueueFlagBits, struct garnet_video_device *);
typedef void (*garnet_vt_attach_metal_fn)(garnet_metal_video_device_fn);
__attribute__((visibility("default")))
int garnet_metal_video_device_v2(VkQueueFlagBits direction, struct garnet_video_device *out);
