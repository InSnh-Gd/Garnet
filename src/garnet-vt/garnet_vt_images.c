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
    const VkMemoryAllocateInfo allocation = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = dedicated.requiresDedicatedAllocation ? &target : NULL,
        .allocationSize = req.memoryRequirements.size, .memoryTypeIndex = type };
    const VkResult result = allocate(device->device, &allocation, NULL, memory);
    return result == VK_SUCCESS ? bind(device->device, image, *memory, 0) : result;
}

static void transition_image(PFN_vkCmdPipelineBarrier2 barrier, VkCommandBuffer commands, VkImage image,
                              uint32_t layers, VkImageLayout oldLayout, VkImageLayout newLayout,
                              VkPipelineStageFlags2 destinationStage, VkAccessFlags2 destinationAccess) {
    const bool initialized = oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED;
    const VkImageMemoryBarrier2 transition = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = initialized ? VK_PIPELINE_STAGE_2_HOST_BIT : VK_PIPELINE_STAGE_2_NONE,
        .srcAccessMask = initialized ? VK_ACCESS_2_HOST_WRITE_BIT : VK_ACCESS_2_NONE,
        .dstStageMask = destinationStage, .dstAccessMask = destinationAccess, .oldLayout = oldLayout, .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
        .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = layers } };
    const VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &transition };
    barrier(commands, &dependency);
}

VkResult garnet_vt_destroy_surface_image(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                        struct garnet_vt_surface_image *picture, uint64_t timeout) {
    const VkResult result = garnet_vt_retire_frame(imports, &picture->frame, timeout);
    if (result != VK_SUCCESS) return result;
    if (picture->resource.imageViewBinding) DeviceProc(vkDestroyImageView)(device->device, picture->resource.imageViewBinding, NULL);
    if (picture->frame.image) DeviceProc(vkDestroyImage)(device->device, picture->frame.image, NULL);
    if (picture->frame.directMemory) garnet_vt_release_memory(imports, picture->frame.directMemory);
    if (picture->backing) DeviceProc(vkFreeMemory)(device->device, picture->backing, NULL);
    *picture = (struct garnet_vt_surface_image){0};
    return VK_SUCCESS;
}

VkResult garnet_vt_import_surface_image(const struct garnet_video_device *device, struct garnet_vt_import_device *imports,
                                       const struct garnet_vt_surface *surface, VkExtent2D codedExtent,
                                       const VkVideoProfileInfoKHR *profile,
                                       VkCommandBuffer videoCommands, VkCommandBuffer transferCommands,
                                       bool toSurface, struct garnet_vt_surface_image *picture) {
    *picture = (struct garnet_vt_surface_image){0};
    if (!videoCommands) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateImage create = DeviceProc(vkCreateImage);
    PFN_vkDestroyImage destroy = DeviceProc(vkDestroyImage);
    PFN_vkCreateImageView createView = DeviceProc(vkCreateImageView);
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!create || !destroy || !createView || !DeviceProc(vkDestroyImageView) || !barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    const struct garnet_vt_layout *layout = &surface->layout;
    struct garnet_vt_plane planes[2];
    if (!garnet_vt_planes(layout, planes)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkVideoProfileListInfoKHR profiles = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1, .pProfiles = profile };
    const VkExternalMemoryImageCreateInfo external = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext = &profiles, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    const VkImageUsageFlags usage = toSurface ? VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR : VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
    const VkImageLayout videoLayout = toSurface ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR : VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    VkImageCreateInfo imageInfo = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
        .flags = VK_IMAGE_CREATE_ALIAS_BIT, .imageType = VK_IMAGE_TYPE_2D, .format = layout->format,
        .extent = {codedExtent.width, codedExtent.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = toSurface ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_PREINITIALIZED };
    VkImage image = VK_NULL_HANDLE;
    const bool direct = codedExtent.width == layout->width && codedExtent.height == layout->height;
    VkResult result = direct ? create(device->device, &imageInfo, NULL, &image) : VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (result == VK_SUCCESS) {
        result = garnet_vt_prepare_frame(imports, surface, image, VK_NULL_HANDLE, VK_NULL_HANDLE, toSurface, &picture->frame);
        if (result != VK_SUCCESS) destroy(device->device, image, NULL);
    }
    if (result != VK_SUCCESS) {
        if (!transferCommands || !device->graphicsQueue ||
            (result != VK_ERROR_FORMAT_NOT_SUPPORTED && result != VK_ERROR_INVALID_EXTERNAL_HANDLE)) return result;
        const uint32_t families[] = { device->videoFamily, device->graphicsFamily };
        imageInfo.pNext = &profiles;
        imageInfo.flags = 0;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage |= toSurface ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (families[0] != families[1]) {
            imageInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
            imageInfo.queueFamilyIndexCount = 2;
            imageInfo.pQueueFamilyIndices = families;
        }
        result = create(device->device, &imageInfo, NULL, &image);
        if (result != VK_SUCCESS) return result;
        result = bind_device_image(device, image, &picture->backing);
        if (result == VK_SUCCESS) {
            transition_image(barrier, transferCommands, image, 1, toSurface ? videoLayout : VK_IMAGE_LAYOUT_UNDEFINED,
                             toSurface ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_PIPELINE_STAGE_2_TRANSFER_BIT, toSurface ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT);
            result = garnet_vt_prepare_frame(imports, surface, VK_NULL_HANDLE, image, transferCommands, toSurface, &picture->frame);
        }
        if (result != VK_SUCCESS) {
            picture->frame.image = image;
            garnet_vt_destroy_surface_image(device, imports, picture, 0);
            return result;
        }
    }
    const VkImageViewCreateInfo viewInfo = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = layout->format,
        .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1 } };
    picture->resource = (VkVideoPictureResourceInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = codedExtent };
    result = createView(device->device, &viewInfo, NULL, &picture->resource.imageViewBinding);
    if (result == VK_SUCCESS) {
        const VkImageLayout sourceLayout = !toSurface && picture->backing ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : imageInfo.initialLayout;
        transition_image(barrier, videoCommands, image, 1, sourceLayout, videoLayout,
                         toSurface ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR : VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                         toSurface ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR : VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR);
    } else {
        garnet_vt_destroy_surface_image(device, imports, picture, 0);
    }
    return result;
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
    const VkVideoProfileListInfoKHR profiles = { .sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR,
        .profileCount = 1, .pProfiles = profile };
    const VkImageCreateInfo imageInfo = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &profiles,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {extent.width, extent.height, 1},
        .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = encode ? VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkResult result = create(device->device, &imageInfo, NULL, &dpb->image);
    if (result != VK_SUCCESS) return result;
    result = bind_device_image(device, dpb->image, &dpb->backing);
    if (result == VK_SUCCESS) {
        const VkImageViewCreateInfo viewInfo = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = dpb->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = format,
            .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = layers } };
        result = createView(device->device, &viewInfo, NULL, &dpb->view);
    }
    if (result != VK_SUCCESS) {
        garnet_vt_destroy_dpb(device, dpb);
        return result;
    }
    dpb->layers = layers;
    dpb->encode = encode;
    for (uint32_t layer = 0; layer < layers; ++layer) {
        dpb->pictures[layer] = (VkVideoPictureResourceInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
            .codedExtent = extent, .baseArrayLayer = layer, .imageViewBinding = dpb->view };
    }
    return VK_SUCCESS;
}

VkResult garnet_vt_record_dpb(const struct garnet_video_device *device, const struct garnet_vt_dpb_image *dpb,
                              VkCommandBuffer commands) {
    PFN_vkCmdPipelineBarrier2 barrier = DeviceProc(vkCmdPipelineBarrier2);
    if (!barrier) return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkImageLayout layout = dpb->encode ? VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    const VkPipelineStageFlags2 stage = dpb->encode ? VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR : VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    const VkAccessFlags2 access = dpb->encode ? VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR :
                                              VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    transition_image(barrier, commands, dpb->image, dpb->layers, VK_IMAGE_LAYOUT_UNDEFINED, layout, stage, access);
    return VK_SUCCESS;
}
