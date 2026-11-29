#pragma once

#include <stdbool.h>
#include <string.h>
#include <vulkan/vulkan.h>

static const VkQueueFlagBits garnet_video_directions[] = {VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_QUEUE_VIDEO_ENCODE_BIT_KHR};

struct garnet_video_plan {
    uint32_t family[2];
    uint32_t extensionCount;
    const char *extensions[11];
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR vp9;
    VkPhysicalDeviceVideoEncodeAV1FeaturesKHR av1Encode;
    VkPhysicalDeviceVideoEncodeRgbConversionFeaturesVALVE rgbEncode;
};

static inline bool garnet_video_has_extension(const VkExtensionProperties *extensions, uint32_t count, const char *name) {
    for (uint32_t index = 0; index < count; ++index)
        if (strcmp(extensions[index].extensionName, name) == 0) return true;
    return false;
}

static inline void garnet_video_plan_init(struct garnet_video_plan *plan, VkPhysicalDevice device,
                                         PFN_vkGetPhysicalDeviceFeatures2 queryFeatures,
                                         const VkExtensionProperties *extensions, uint32_t extensionCount,
                                         const VkQueueFamilyProperties *families, uint32_t familyCount) {
    *plan = (struct garnet_video_plan){ .family = {UINT32_MAX, UINT32_MAX},
        .vp9.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR,
        .av1Encode.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_AV1_FEATURES_KHR,
        .rgbEncode.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_ENCODE_RGB_CONVERSION_FEATURES_VALVE };
    if (!garnet_video_has_extension(extensions, extensionCount, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME)) return;

    const char *queueExtensions[] = {VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME};
    const char *codecExtensions[][4] = {
        {VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
         VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME},
        {VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME,
         VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME, NULL},
    };
    VkPhysicalDeviceFeatures2 features = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    if (garnet_video_has_extension(extensions, extensionCount, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME))
        features.pNext = &plan->vp9;
    if (garnet_video_has_extension(extensions, extensionCount, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME)) {
        plan->av1Encode.pNext = features.pNext;
        features.pNext = &plan->av1Encode;
    }
    if (garnet_video_has_extension(extensions, extensionCount, VK_VALVE_VIDEO_ENCODE_RGB_CONVERSION_EXTENSION_NAME)) {
        plan->rgbEncode.pNext = features.pNext;
        features.pNext = &plan->rgbEncode;
    }
    if (features.pNext && queryFeatures) queryFeatures(device, &features);
    plan->av1Encode.pNext = NULL;
    plan->rgbEncode.pNext = NULL;
    if (!plan->vp9.videoDecodeVP9) codecExtensions[0][3] = NULL;
    if (!plan->av1Encode.videoEncodeAV1) codecExtensions[1][2] = NULL;

    for (uint32_t direction = 0; direction < 2; ++direction) {
        if (!garnet_video_has_extension(extensions, extensionCount, queueExtensions[direction])) continue;
        uint32_t family = 0;
        for (; family < familyCount; ++family) {
            const VkQueueFlags flags = families[family].queueFlags;
            if (families[family].queueCount && (flags & garnet_video_directions[direction]) &&
                !(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) break;
        }
        if (family == familyCount) continue;
        const uint32_t firstCodec = plan->extensionCount;
        for (uint32_t codec = 0; codec < 4; ++codec) {
            const char *name = codecExtensions[direction][codec];
            if (name && garnet_video_has_extension(extensions, extensionCount, name))
                plan->extensions[plan->extensionCount++] = name;
        }
        if (plan->extensionCount == firstCodec) continue;
        plan->family[direction] = family;
        plan->extensions[plan->extensionCount++] = queueExtensions[direction];
    }
    if (plan->family[1] != UINT32_MAX && plan->rgbEncode.videoEncodeRgbConversion)
        plan->extensions[plan->extensionCount++] = VK_VALVE_VIDEO_ENCODE_RGB_CONVERSION_EXTENSION_NAME;
    if (plan->extensionCount) plan->extensions[plan->extensionCount++] = VK_KHR_VIDEO_QUEUE_EXTENSION_NAME;
}

static inline void garnet_video_plan_enable(struct garnet_video_plan *plan, VkPhysicalDeviceVulkan13Features *enabled) {
    if (!plan->extensionCount) return;
    enabled->synchronization2 = VK_TRUE;
    if (plan->family[0] != UINT32_MAX && plan->vp9.videoDecodeVP9) {
        plan->vp9.pNext = enabled->pNext;
        enabled->pNext = &plan->vp9;
    }
    if (plan->family[1] != UINT32_MAX && plan->av1Encode.videoEncodeAV1) {
        plan->av1Encode.pNext = enabled->pNext;
        enabled->pNext = &plan->av1Encode;
    }
    if (plan->family[1] != UINT32_MAX && plan->rgbEncode.videoEncodeRgbConversion) {
        plan->rgbEncode.pNext = enabled->pNext;
        enabled->pNext = &plan->rgbEncode;
    }
}
