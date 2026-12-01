#include "garnet_vt_images.h"

#define DeviceProc(name) ((PFN_##name)device->getDeviceProcAddr(device->device, #name))

static VkResult bind_device_image(const struct garnet_video_device *device, VkImage image, VkDeviceMemory *memory) {
    PFN_vkGetImageMemoryRequirements2 requirements = DeviceProc(vkGetImageMemoryRequirements2);
    PFN_vkAllocateMemory allocate = DeviceProc(vkAllocateMemory);
    PFN_vkBindImageMemory bind = DeviceProc(vkBindImageMemory);
    PFN_vkGetPhysicalDeviceMemoryProperties getTypes = (PFN_vkGetPhysicalDeviceMemoryProperties)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!requirements || !allocate || !bind || !getTypes || !DeviceProc(vkFreeMemory)) return VK_ERROR_FEATURE_NOT_PRESENT;

    const VkImageMemoryRequirementsInfo2 query = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image };
    VkMemoryDedicatedRequirements dedicated = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 req = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated };
    requirements(device->device, &query, &req);
    VkPhysicalDeviceMemoryProperties types;
    getTypes(device->physicalDevice, &types);
    uint32_t type = 0;
    while (type < types.memoryTypeCount && (!(req.memoryRequirements.memoryTypeBits & (1u << type)) ||
           !(types.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) ++type;
    if (type == types.memoryTypeCount || !req.memoryRequirements.size) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const VkMemoryDedicatedAllocateInfo target = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image };
    const VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = dedicated.requiresDedicatedAllocation ? &target : NULL,
        .allocationSize = req.memoryRequirements.size,
        .memoryTypeIndex = type,
    };
    const VkResult result = allocate(device->device, &allocation, NULL, memory);
    return result == VK_SUCCESS ? bind(device->device, image, *memory, 0) : result;
}

static void emit_image_barrier(PFN_vkCmdPipelineBarrier2 barrier, VkCommandBuffer commands, VkImage image,
                               uint32_t layers, VkImageLayout oldLayout, VkImageLayout newLayout,
                               VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                               VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    const VkImageMemoryBarrier2 transition = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = srcStage,
        .srcAccessMask = srcAccess,
        .dstStageMask = dstStage,
        .dstAccessMask = dstAccess,
        .oldLayout = oldLayout,
        .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = layers },
    };
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &transition,
    };
    barrier(commands, &dependency);
}

VkResult garnet_vt_record_image_transition(const struct garnet_video_device *device, VkCommandBuffer commands,
                                           VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                                           VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                                           VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    emit_image_barrier(barrier, commands, image, 1, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess);
    return VK_SUCCESS;
}

void garnet_vt_destroy_optimal_image(const struct garnet_video_device *device, struct garnet_vt_optimal_image *image) {
    if (image->view) DeviceProc(vkDestroyImageView)(device->device, image->view, NULL);
    if (image->image) DeviceProc(vkDestroyImage)(device->device, image->image, NULL);
    if (image->backing) DeviceProc(vkFreeMemory)(device->device, image->backing, NULL);
    *image = (struct garnet_vt_optimal_image){0};
}

VkResult garnet_vt_create_optimal_image(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                                        VkExtent2D codedExtent, VkFormat format, bool toSurface,
                                        struct garnet_vt_optimal_image *out) {
    *out = (struct garnet_vt_optimal_image){0};
    if (!profile || !codedExtent.width || !codedExtent.height || format == VK_FORMAT_UNDEFINED)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    PFN_vkCreateImage create = DeviceProc(vkCreateImage);
    PFN_vkCreateImageView createView = DeviceProc(vkCreateImageView);
    if (!create || !createView || !DeviceProc(vkDestroyImage) || !DeviceProc(vkDestroyImageView))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    const VkVideoProfileListInfoKHR profiles = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1,
        .pProfiles = profile,
    };
    const uint32_t families[] = { device->videoFamily, device->graphicsFamily };
    VkImageUsageFlags usage = toSurface ? (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                                        : (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    /* VCN 5.0 AV1 selects Tier 3 (per-ref pitch/VA) only when optimal decode targets also carry DPB usage. */
    if (toSurface && profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
        usage |= VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
    VkImageCreateInfo imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &profiles,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = { codedExtent.width, codedExtent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (device->graphicsQueue && families[0] != families[1]) {
        imageInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
        imageInfo.queueFamilyIndexCount = 2;
        imageInfo.pQueueFamilyIndices = families;
    }

    VkResult result = create(device->device, &imageInfo, NULL, &out->image);
    if (result != VK_SUCCESS) return result;
    result = bind_device_image(device, out->image, &out->backing);
    if (result == VK_SUCCESS) {
        const VkImageViewCreateInfo viewInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = out->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1 },
        };
        result = createView(device->device, &viewInfo, NULL, &out->view);
    }
    if (result != VK_SUCCESS) {
        garnet_vt_destroy_optimal_image(device, out);
        return result;
    }
    out->resource = (VkVideoPictureResourceInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = codedExtent,
        .imageViewBinding = out->view,
    };
    out->format = format;
    out->extent = codedExtent;
    out->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    out->toSurface = toSurface;
    return VK_SUCCESS;
}

void garnet_vt_destroy_output_pool(const struct garnet_video_device *device, struct garnet_vt_output_pool *pool) {
    for (uint32_t index = 0; index < GARNET_VT_OUTPUT_POOL_SIZE; ++index)
        garnet_vt_destroy_optimal_image(device, &pool->slots[index]);
    *pool = (struct garnet_vt_output_pool){0};
}

VkResult garnet_vt_output_pool_acquire(const struct garnet_video_device *device, struct garnet_vt_output_pool *pool,
                                       VkFormat format, VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                       bool toSurface, struct garnet_vt_optimal_image **out) {
    *out = NULL;
    if (pool->format != format || pool->extent.width != codedExtent.width ||
        pool->extent.height != codedExtent.height || pool->toSurface != toSurface) {
        garnet_vt_destroy_output_pool(device, pool);
        pool->format = format;
        pool->extent = codedExtent;
        pool->toSurface = toSurface;
        pool->next = 0;
    }
    const uint32_t slotIndex = pool->next % GARNET_VT_OUTPUT_POOL_SIZE;
    struct garnet_vt_optimal_image *slot = &pool->slots[slotIndex];
    if (!slot->image) {
        const VkResult result = garnet_vt_create_optimal_image(device, profile, codedExtent, format, toSurface, slot);
        if (result != VK_SUCCESS) return result;
    }
    pool->next = (slotIndex + 1u) % GARNET_VT_OUTPUT_POOL_SIZE;
    *out = slot;
    return VK_SUCCESS;
}

VkResult garnet_vt_retire_surface_image(struct garnet_vt_import_device *imports,
                                        struct garnet_vt_surface_image *picture, uint64_t timeout) {
    const VkResult result = garnet_vt_retire_frame(imports, &picture->frame, timeout);
    if (result != VK_SUCCESS) return result;
    *picture = (struct garnet_vt_surface_image){0};
    return VK_SUCCESS;
}

VkResult garnet_vt_prepare_optimal_download(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                            struct garnet_vt_optimal_image *optimal, const struct garnet_vt_surface *surface,
                                            VkCommandBuffer transferCommands, VkImageLayout sourceLayout,
                                            struct garnet_vt_surface_image *picture) {
    *picture = (struct garnet_vt_surface_image){0};
    if (!optimal || !optimal->image || !transferCommands || !device->graphicsQueue)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (surface->layout.width > optimal->extent.width || surface->layout.height > optimal->extent.height)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    if (sourceLayout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        emit_image_barrier(barrier, transferCommands, optimal->image, 1, sourceLayout,
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    const VkResult result = garnet_vt_prepare_frame(imports, surface, optimal->image, transferCommands, true, &picture->frame);
    if (result != VK_SUCCESS) return result;
    picture->optimal = optimal;
    picture->resource = optimal->resource;
    return VK_SUCCESS;
}

VkResult garnet_vt_prepare_pooled_surface(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                          struct garnet_vt_output_pool *pool, const struct garnet_vt_surface *surface,
                                          VkExtent2D codedExtent, const VkVideoProfileInfoKHR *profile,
                                          VkCommandBuffer videoCommands, VkCommandBuffer transferCommands,
                                          bool toSurface, struct garnet_vt_surface_image *picture) {
    *picture = (struct garnet_vt_surface_image){0};
    if (!videoCommands || !transferCommands || !device->graphicsQueue) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    struct garnet_vt_plane planes[2];
    if (!garnet_vt_planes(&surface->layout, planes)) return VK_ERROR_FORMAT_NOT_SUPPORTED;

    struct garnet_vt_optimal_image *slot = NULL;
    VkResult result = garnet_vt_output_pool_acquire(device, pool, surface->layout.format, codedExtent,
                                                    profile, toSurface, &slot);
    if (result != VK_SUCCESS) return result;

    const VkImageLayout videoLayout = toSurface ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR : VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    emit_image_barrier(barrier, transferCommands, slot->image, 1,
                       toSurface ? videoLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                       toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                       toSurface ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT);
    result = garnet_vt_prepare_frame(imports, surface, slot->image, transferCommands, toSurface, &picture->frame);
    if (result != VK_SUCCESS) return result;

    emit_image_barrier(barrier, videoCommands, slot->image, 1,
                       toSurface ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       videoLayout, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                       toSurface ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR : VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                       toSurface ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR : VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR);
    picture->optimal = slot;
    picture->resource = slot->resource;
    return VK_SUCCESS;
}

void garnet_vt_destroy_dpb(const struct garnet_video_device *device, struct garnet_vt_dpb_image *dpb) {
    if (dpb->view) DeviceProc(vkDestroyImageView)(device->device, dpb->view, NULL);
    if (dpb->image) DeviceProc(vkDestroyImage)(device->device, dpb->image, NULL);
    if (dpb->backing) DeviceProc(vkFreeMemory)(device->device, dpb->backing, NULL);
    *dpb = (struct garnet_vt_dpb_image){0};
}

VkResult garnet_vt_create_dpb(const struct garnet_video_device *device, const VkVideoProfileInfoKHR *profile,
                              VkExtent2D extent, VkFormat format, uint32_t layers, bool encode, struct garnet_vt_dpb_image *dpb) {
    *dpb = (struct garnet_vt_dpb_image){0};
    if (!layers || layers > sizeof(dpb->pictures) / sizeof(dpb->pictures[0])) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateImage create = DeviceProc(vkCreateImage);
    PFN_vkCreateImageView createView = DeviceProc(vkCreateImageView);
    if (!create || !createView || !DeviceProc(vkDestroyImage) || !DeviceProc(vkDestroyImageView)) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkVideoProfileListInfoKHR profiles = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1,
        .pProfiles = profile,
    };
    const VkImageCreateInfo imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &profiles,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkResult result = create(device->device, &imageInfo, NULL, &dpb->image);
    if (result != VK_SUCCESS) return result;
    result = bind_device_image(device, dpb->image, &dpb->backing);
    if (result == VK_SUCCESS) {
        const VkImageViewCreateInfo viewInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = dpb->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
            .format = format,
            .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = layers },
        };
        result = createView(device->device, &viewInfo, NULL, &dpb->view);
    }
    if (result != VK_SUCCESS) {
        garnet_vt_destroy_dpb(device, dpb);
        return result;
    }
    dpb->layers = layers;
    dpb->encode = encode;
    for (uint32_t layer = 0; layer < layers; ++layer) {
        dpb->pictures[layer] = (VkVideoPictureResourceInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent,
            .baseArrayLayer = layer,
            .imageViewBinding = dpb->view,
        };
    }
    return VK_SUCCESS;
}

VkResult garnet_vt_record_dpb(const struct garnet_video_device *device, const struct garnet_vt_dpb_image *dpb,
                              VkCommandBuffer commands) {
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkImageLayout layout = dpb->encode ? VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    const VkPipelineStageFlags2 stage = dpb->encode ? VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR : VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    const VkAccessFlags2 access = dpb->encode ? (VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR)
                                              : (VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
    emit_image_barrier(barrier, commands, dpb->image, dpb->layers, VK_IMAGE_LAYOUT_UNDEFINED, layout,
                       VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, stage, access);
    return VK_SUCCESS;
}
