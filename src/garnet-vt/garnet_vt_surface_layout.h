#pragma once

#include <stdbool.h>
#include <vulkan/vulkan.h>

#include "../garnet/src/GarnetNativeABI.h"

static inline VkFormat garnet_vt_surface_format(uint32_t pixelFormat) {
    switch (pixelFormat) {
    case '420v':
    case '420f':
        return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    case 'x420':
    case 'xf20':
        return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    case 'BGRA':
        return VK_FORMAT_B8G8R8A8_UNORM;
    case 'RGBA':
        return VK_FORMAT_R8G8B8A8_UNORM;
    case 'l10r':
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

static inline VkFormat garnet_vt_encode_surface_format(uint32_t pixelFormat, uint32_t *depth) {
    switch (pixelFormat) {
    case '420v':
    case 'BGRA':
    case 'RGBA':
        *depth = 8;
        return garnet_vt_surface_format(pixelFormat);
    case 'x420':
    case 'l10r':
        *depth = 10;
        return garnet_vt_surface_format(pixelFormat);
    default:
        *depth = 0;
        return VK_FORMAT_UNDEFINED;
    }
}

struct garnet_vt_layout {
    VkFormat format;
    uint32_t width, height;
    uint64_t bytes, offset[2];
    uint32_t pitch[2];
};

struct garnet_vt_transfer {
    uint64_t importOffset, importSize;
    VkBufferImageCopy copy;
};

struct garnet_vt_plane {
    uint32_t width, height, element;
    VkImageAspectFlags aspect;
    uint64_t rowBytes, span;
};

static inline uint32_t garnet_vt_planes(const struct garnet_vt_layout *layout, struct garnet_vt_plane planes[2]) {
    if (!layout->width || !layout->height || layout->width > INT32_MAX || layout->height > INT32_MAX) return 0;
    uint32_t count = 1, element = 4;
    switch (layout->format) {
    case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
        count = 2;
        element = 1;
        break;
    case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
        count = 2;
        element = 2;
        break;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        break;
    default:
        return 0;
    }
    planes[0] = (struct garnet_vt_plane){ .width = layout->width, .height = layout->height, .element = element,
        .aspect = count == 1 ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT };
    if (count == 2)
        planes[1] = (struct garnet_vt_plane){ .width = (layout->width + 1) / 2, .height = (layout->height + 1) / 2,
            .element = element * 2, .aspect = VK_IMAGE_ASPECT_PLANE_1_BIT };

    uint64_t previousEnd = 0;
    for (uint32_t index = 0; index < count; ++index) {
        struct garnet_vt_plane *plane = &planes[index];
        plane->rowBytes = (uint64_t)plane->width * plane->element;
        if (layout->pitch[index] < plane->rowBytes || layout->offset[index] < previousEnd ||
            layout->offset[index] > layout->bytes) return 0;
        plane->span = (uint64_t)(plane->height - 1) * layout->pitch[index] + plane->rowBytes;
        if (plane->span > layout->bytes - layout->offset[index]) return 0;
        previousEnd = layout->offset[index] + plane->span;
    }
    return count;
}

static inline uint64_t garnet_vt_import_size(uint64_t bytes, uint64_t alignment) {
    if (!alignment || alignment > RDNA4N_IMPORT_MAX_BO || (alignment & (alignment - 1)) ||
        !bytes || bytes > UINT64_MAX - (alignment - 1)) return 0;
    return (bytes + alignment - 1) & ~(alignment - 1);
}

static inline bool garnet_vt_direct_layout(const struct garnet_vt_layout *layout, const VkSubresourceLayout gpu[2],
                                          uint64_t alignment) {
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(layout, planes);
    const uint64_t bytes = garnet_vt_import_size(layout->bytes, alignment);
    if (!count || !bytes || bytes < layout->bytes || bytes > RDNA4N_IMPORT_MAX_BO) return false;
    uint64_t previousEnd = 0;
    for (uint32_t index = 0; index < count; ++index) {
        if (((layout->pitch[index] | layout->offset[index]) & 255u) || layout->offset[index] != gpu[index].offset ||
            layout->pitch[index] != gpu[index].rowPitch || gpu[index].offset < previousEnd || gpu[index].size < planes[index].span ||
            gpu[index].size > bytes - gpu[index].offset) return false;
        previousEnd = gpu[index].offset + gpu[index].size;
    }
    return true;
}

static inline bool garnet_vt_transfer_rows(const struct garnet_vt_layout *layout, uint64_t alignment,
                                           uint32_t index, uint32_t firstRow, struct garnet_vt_transfer *transfer) {
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(layout, planes);
    if (index >= count || !garnet_vt_import_size(layout->bytes, alignment)) return false;
    const struct garnet_vt_plane *plane = &planes[index];
    const uint32_t pitch = layout->pitch[index];
    if (firstRow >= plane->height || pitch % plane->element) return false;
    const uint64_t start = layout->offset[index] + (uint64_t)firstRow * pitch;
    if (start & 3u) return false;
    const uint64_t importOffset = start & ~(alignment - 1);
    const uint64_t dataOffset = start - importOffset;
    if (dataOffset + plane->rowBytes > RDNA4N_IMPORT_MAX_BO) return false;
    uint64_t rows = 1 + (RDNA4N_IMPORT_MAX_BO - dataOffset - plane->rowBytes) / pitch;
    const uint32_t remaining = plane->height - firstRow;
    if (rows > remaining) rows = remaining;
    if (rows < remaining) {
        while (rows && ((start + rows * pitch) & 3u)) --rows;
        if (!rows) return false;
    }
    const uint64_t bytes = dataOffset + (rows - 1) * pitch + plane->rowBytes;
    const uint64_t importSize = garnet_vt_import_size(bytes, alignment);
    if (!importSize || importOffset >= garnet_vt_import_size(layout->bytes, alignment) ||
        importSize > garnet_vt_import_size(layout->bytes, alignment) - importOffset) return false;
    *transfer = (struct garnet_vt_transfer){ .importOffset = importOffset,
        .importSize = importSize, .copy = {
            .bufferOffset = dataOffset, .bufferRowLength = pitch / plane->element,
            .imageSubresource = { .aspectMask = plane->aspect, .layerCount = 1 },
            .imageOffset = {0, (int32_t)firstRow, 0}, .imageExtent = {plane->width, (uint32_t)rows, 1},
        } };
    return true;
}
