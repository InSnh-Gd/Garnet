#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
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

static inline VkFormat garnet_vt_encode_surface_format_range(uint32_t pixelFormat, uint32_t *depth, bool *fullRange) {
    if (fullRange) *fullRange = false;
    switch (pixelFormat) {
    case '420v':
    case 'BGRA':
    case 'RGBA':
        if (depth) *depth = 8;
        return garnet_vt_surface_format(pixelFormat);
    case '420f':
        if (depth) *depth = 8;
        if (fullRange) *fullRange = true;
        return garnet_vt_surface_format(pixelFormat);
    case 'x420':
    case 'l10r':
        if (depth) *depth = 10;
        return garnet_vt_surface_format(pixelFormat);
    case 'xf20':
        if (depth) *depth = 10;
        if (fullRange) *fullRange = true;
        return garnet_vt_surface_format(pixelFormat);
    default:
        if (depth) *depth = 0;
        return VK_FORMAT_UNDEFINED;
    }
}

static inline uint32_t garnet_vt_packed_surface_pitch(uint32_t width, uint32_t bytesPerElement, uint32_t alignment) {
    if (!width || !bytesPerElement || !alignment || (alignment & (alignment - 1u)) != 0u) return 0;
    const uint64_t row = (uint64_t)width * bytesPerElement;
    if (row > UINT32_MAX - (alignment - 1u)) return 0;
    return (uint32_t)((row + alignment - 1u) & ~((uint64_t)alignment - 1u));
}

static inline bool garnet_vt_copy_plane_rows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                                             size_t rowBytes, uint32_t height) {
    if (!dst || !src || !rowBytes || !height || dstPitch < rowBytes || srcPitch < rowBytes) return false;
    if ((size_t)(height - 1u) > (SIZE_MAX - rowBytes) / dstPitch ||
        (size_t)(height - 1u) > (SIZE_MAX - rowBytes) / srcPitch)
        return false;
    if (dstPitch == rowBytes && srcPitch == rowBytes) {
        memcpy(dst, src, rowBytes * height);
        return true;
    }
    for (uint32_t row = 0; row < height; ++row)
        memcpy(dst + (size_t)row * dstPitch, src + (size_t)row * srcPitch, rowBytes);
    return true;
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
    case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
    case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM:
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

static inline bool garnet_vt_whole_surface_copies(const struct garnet_vt_layout *layout, uint64_t alignment,
                                                  uint64_t *importBytes, VkBufferImageCopy copies[2],
                                                  uint32_t *copyCount) {
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(layout, planes);
    const uint64_t aligned = garnet_vt_import_size(layout->bytes, alignment);
    if (!count || !aligned || aligned > RDNA4N_IMPORT_MAX_BO) return false;
    for (uint32_t index = 0; index < count; ++index) {
        const struct garnet_vt_plane *plane = &planes[index];
        const uint32_t pitch = layout->pitch[index];
        const uint64_t offset = layout->offset[index];
        if ((offset & 3u) || (pitch % plane->element)) return false;
        copies[index] = (VkBufferImageCopy){
            .bufferOffset = offset,
            .bufferRowLength = pitch / plane->element,
            .imageSubresource = { .aspectMask = plane->aspect, .layerCount = 1 },
            .imageExtent = { plane->width, plane->height, 1 },
        };
    }
    *importBytes = aligned;
    *copyCount = count;
    return true;
}

static inline bool garnet_vt_staging_copies(const struct garnet_vt_layout *layout, uint64_t *stagingBytes,
                                            uint64_t offsets[2], uint32_t pitches[2],
                                            VkBufferImageCopy copies[2], uint32_t *copyCount) {
    struct garnet_vt_plane planes[2];
    const uint32_t count = garnet_vt_planes(layout, planes);
    if (!count) return false;
    uint64_t cursor = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const struct garnet_vt_plane *plane = &planes[index];
        if (plane->rowBytes > UINT32_MAX - 255u) return false;
        const uint32_t pitch = (uint32_t)((plane->rowBytes + 255ull) & ~255ull);
        const uint64_t planeBytes = (uint64_t)pitch * plane->height;
        if (cursor > UINT64_MAX - planeBytes) return false;
        offsets[index] = cursor;
        pitches[index] = pitch;
        copies[index] = (VkBufferImageCopy){
            .bufferOffset = cursor,
            .bufferRowLength = pitch / plane->element,
            .imageSubresource = { .aspectMask = plane->aspect, .layerCount = 1 },
            .imageExtent = { plane->width, plane->height, 1 },
        };
        cursor += planeBytes;
        if (cursor > UINT64_MAX - 255ull) return false;
        cursor = (cursor + 255ull) & ~255ull;
    }
    if (cursor > UINT64_MAX - 4095ull) return false;
    *stagingBytes = (cursor + 4095ull) & ~4095ull;
    *copyCount = count;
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
