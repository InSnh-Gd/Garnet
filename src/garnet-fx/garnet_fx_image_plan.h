#ifndef GARNET_FX_IMAGE_PLAN_H
#define GARNET_FX_IMAGE_PLAN_H

#include <stdbool.h>

#include "garnet_fx_provider.h"

static inline VkResult garnet_fx_image_plan(garnet_fx_image_t *image, bool linear,
                                          VkFormat storage_format, VkImageLayout *after) {
    const bool writable = storage_format != VK_FORMAT_UNDEFINED;
    if (writable && image->format != storage_format) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkImageLayout before = image->layout;
    if (!writable && before == VK_IMAGE_LAYOUT_UNDEFINED) return VK_ERROR_INITIALIZATION_FAILED;
    image->layout = writable || linear ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    *after = before == VK_IMAGE_LAYOUT_UNDEFINED || before == VK_IMAGE_LAYOUT_PREINITIALIZED ? image->layout : before;
    return VK_SUCCESS;
}

#endif
