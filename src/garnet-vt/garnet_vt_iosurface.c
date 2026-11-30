#include "garnet_vt_iosurface.h"

bool garnet_vt_describe_iosurface(IOSurfaceRef surface, struct garnet_vt_surface *out) {
    *out = (struct garnet_vt_surface){0};
    if (!surface) return false;
    const VkFormat format = garnet_vt_surface_format(IOSurfaceGetPixelFormat(surface));
    if (format == VK_FORMAT_UNDEFINED) return false;
    const bool planar = format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ||
                        format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const size_t planeCount = IOSurfaceGetPlaneCount(surface);
    const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
    if (planeCount != (planar ? 2u : 0u) || width > INT32_MAX || height > INT32_MAX) return false;
    struct garnet_vt_surface info = { .id = IOSurfaceGetID(surface), .owner = surface,
        .layout = { .format = format, .width = (uint32_t)width, .height = (uint32_t)height,
                    .bytes = IOSurfaceGetAllocSize(surface) } };
    const uint32_t options = kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(surface, options, NULL) != 0) return false;
    info.base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
    bool valid = info.id && info.base;
    for (size_t index = 0; valid && index < (planar ? 2u : 1u); ++index) {
        const uintptr_t plane = planar ? (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, index) : info.base;
        const size_t pitch = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, index) : IOSurfaceGetBytesPerRow(surface);
        valid = plane >= info.base && pitch <= UINT32_MAX;
        if (valid) {
            info.layout.offset[index] = plane - info.base;
            info.layout.pitch[index] = (uint32_t)pitch;
        }
    }
    if (IOSurfaceUnlock(surface, options, NULL) != 0 || !valid) return false;

    struct garnet_vt_plane planes[2];
    const uint32_t expected = garnet_vt_planes(&info.layout, planes);
    if (!expected) return false;
    for (uint32_t index = 0; index < expected; ++index) {
        const size_t element = planar ? IOSurfaceGetBytesPerElementOfPlane(surface, index) : IOSurfaceGetBytesPerElement(surface);
        if (element != planes[index].element) return false;
        if (planar && (IOSurfaceGetWidthOfPlane(surface, index) != planes[index].width ||
                       IOSurfaceGetHeightOfPlane(surface, index) != planes[index].height)) return false;
    }
    *out = info;
    return true;
}

void garnet_vt_retain_iosurface(const void *surface) {
    CFRetain(surface);
}

void garnet_vt_release_iosurface(const void *surface) {
    CFRelease(surface);
}

void *garnet_vt_lock_iosurface(const void *surface, bool readOnly) {
    IOSurfaceRef io = (IOSurfaceRef)surface;
    const uint32_t options = readOnly ? kIOSurfaceLockReadOnly : 0;
    if (IOSurfaceLock(io, options, NULL) != 0) return NULL;
    void *base = IOSurfaceGetBaseAddress(io);
    if (!base) IOSurfaceUnlock(io, options, NULL);
    return base;
}

void garnet_vt_unlock_iosurface(const void *surface, bool readOnly) {
    IOSurfaceUnlock((IOSurfaceRef)surface, readOnly ? kIOSurfaceLockReadOnly : 0, NULL);
}
