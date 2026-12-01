#include "garnet_vt_iosurface.h"

#include <pthread.h>

static void register_rgba_pixel_format_once(void) {
    CFDictionaryRef existing = CVPixelFormatDescriptionCreateWithPixelFormatType(
        kCFAllocatorDefault, kCVPixelFormatType_32RGBA);
    if (existing) {
        CFRelease(existing);
        return;
    }
    CFDictionaryRef bgra = CVPixelFormatDescriptionCreateWithPixelFormatType(
        kCFAllocatorDefault, kCVPixelFormatType_32BGRA);
    if (!bgra) return;
    CFMutableDictionaryRef rgba = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, bgra);
    CFRelease(bgra);
    if (!rgba) return;
    const int32_t fourcc = (int32_t)kCVPixelFormatType_32RGBA;
    CFNumberRef formatNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fourcc);
    if (formatNumber) {
        CFDictionarySetValue(rgba, kCVPixelFormatConstant, formatNumber);
        CFRelease(formatNumber);
        CFDictionaryRemoveValue(rgba, kCVPixelFormatCGBitmapInfo);
        CFDictionaryRemoveValue(rgba, kCVPixelFormatCGBitmapContextCompatibility);
        CFDictionaryRemoveValue(rgba, kCVPixelFormatCGImageCompatibility);
        CFDictionaryRemoveValue(rgba, CFSTR("OpenGLCompatibility"));
        CFDictionaryRemoveValue(rgba, CFSTR("OpenGLFormat"));
        CFDictionaryRemoveValue(rgba, CFSTR("OpenGLInternalFormat"));
        CFDictionaryRemoveValue(rgba, CFSTR("OpenGLTextureCacheCompatibility"));
        CFDictionaryRemoveValue(rgba, CFSTR("OpenGLType"));
        CVPixelFormatDescriptionRegisterDescriptionWithPixelFormatType(rgba, kCVPixelFormatType_32RGBA);
    }
    CFRelease(rgba);
}

void garnet_vt_ensure_rgba_pixel_format_description(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, register_rgba_pixel_format_once);
}

bool garnet_vt_describe_iosurface(IOSurfaceRef surface, struct garnet_vt_surface *out) {
    *out = (struct garnet_vt_surface){0};
    if (!surface) return false;
    const VkFormat format = garnet_vt_surface_format(IOSurfaceGetPixelFormat(surface));
    if (format == VK_FORMAT_UNDEFINED) return false;
    const bool planar = format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ||
                        format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const size_t planeCount = IOSurfaceGetPlaneCount(surface);
    const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
    const bool usePlaneApi = planar || planeCount == 1u;
    if ((planar ? planeCount != 2u : planeCount > 1u) || width > INT32_MAX || height > INT32_MAX) return false;
    struct garnet_vt_surface info = { .id = IOSurfaceGetID(surface), .owner = surface,
        .layout = { .format = format, .width = (uint32_t)width, .height = (uint32_t)height,
                    .bytes = IOSurfaceGetAllocSize(surface) } };
    const uint32_t options = kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(surface, options, NULL) != 0) return false;
    info.base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
    bool valid = info.id && info.base;
    for (size_t index = 0; valid && index < (planar ? 2u : 1u); ++index) {
        const uintptr_t plane = usePlaneApi ? (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, index) : info.base;
        const size_t pitch = usePlaneApi ? IOSurfaceGetBytesPerRowOfPlane(surface, index) : IOSurfaceGetBytesPerRow(surface);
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
        const size_t element = usePlaneApi ? IOSurfaceGetBytesPerElementOfPlane(surface, index) : IOSurfaceGetBytesPerElement(surface);
        if (element != planes[index].element) return false;
        if (usePlaneApi && (IOSurfaceGetWidthOfPlane(surface, index) != planes[index].width ||
                            IOSurfaceGetHeightOfPlane(surface, index) != planes[index].height)) return false;
    }
    *out = info;
    return true;
}

bool garnet_vt_stage_pixel_buffer(CVPixelBufferRef source, CVPixelBufferRef *stagingSlot,
                                  uint32_t width, uint32_t height, OSType pixelFormat,
                                  struct garnet_vt_surface *out) {
    *out = (struct garnet_vt_surface){0};
    if (!source || !stagingSlot || !width || !height || width > INT32_MAX || height > INT32_MAX) return false;
    if (CVPixelBufferGetWidth(source) != width || CVPixelBufferGetHeight(source) != height ||
        CVPixelBufferGetPixelFormatType(source) != pixelFormat) return false;

    const VkFormat format = garnet_vt_surface_format(pixelFormat);
    if (format == VK_FORMAT_UNDEFINED) return false;
    const bool planar = format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ||
                        format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    if ((bool)CVPixelBufferIsPlanar(source) != planar || (planar && CVPixelBufferGetPlaneCount(source) != 2u))
        return false;

    CVPixelBufferRef staging = *stagingSlot;
    if (!staging || CVPixelBufferGetWidth(staging) != width || CVPixelBufferGetHeight(staging) != height ||
        CVPixelBufferGetPixelFormatType(staging) != pixelFormat || !CVPixelBufferGetIOSurface(staging)) {
        if (pixelFormat == kCVPixelFormatType_32RGBA)
            garnet_vt_ensure_rgba_pixel_format_description();
        const int32_t align = 256;
        CFNumberRef pitch = CFNumberCreate(NULL, kCFNumberSInt32Type, &align);
        CFDictionaryRef ioProps = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks);
        const void *keys[] = { kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferIOSurfacePropertiesKey };
        const void *values[] = { pitch, ioProps };
        CFDictionaryRef attrs = pitch && ioProps ? CFDictionaryCreate(NULL, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
        CVPixelBufferRef next = NULL;
        CVReturn created = attrs ? CVPixelBufferCreate(kCFAllocatorDefault, width, height, pixelFormat, attrs, &next)
                                 : kCVReturnAllocationFailed;
        if (attrs) CFRelease(attrs);
        if (ioProps) CFRelease(ioProps);
        if (pitch) CFRelease(pitch);
        /* Fallback to explicit IOSurfaceCreate if CoreVideo refuses direct allocation for a packed 32-bit format. */
        if ((created != kCVReturnSuccess || !next || !CVPixelBufferGetIOSurface(next)) && !planar) {
            if (next) {
                CVPixelBufferRelease(next);
                next = NULL;
            }
            const uint32_t rowBytes = garnet_vt_packed_surface_pitch(width, 4u, 256u);
            if (rowBytes && (uint64_t)rowBytes * height <= INT32_MAX) {
                const int32_t wVal = (int32_t)width;
                const int32_t hVal = (int32_t)height;
                const int32_t bpeVal = 4;
                const int32_t bprVal = (int32_t)rowBytes;
                const int32_t fmtVal = (int32_t)pixelFormat;
                CFNumberRef nW = CFNumberCreate(NULL, kCFNumberSInt32Type, &wVal);
                CFNumberRef nH = CFNumberCreate(NULL, kCFNumberSInt32Type, &hVal);
                CFNumberRef nBpe = CFNumberCreate(NULL, kCFNumberSInt32Type, &bpeVal);
                CFNumberRef nBpr = CFNumberCreate(NULL, kCFNumberSInt32Type, &bprVal);
                CFNumberRef nFmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmtVal);
                const void *ioKeys[] = {
                    kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                    kIOSurfaceBytesPerRow, kIOSurfacePixelFormat,
                };
                const void *ioVals[] = { nW, nH, nBpe, nBpr, nFmt };
                CFDictionaryRef surfDict = (nW && nH && nBpe && nBpr && nFmt)
                    ? CFDictionaryCreate(NULL, ioKeys, ioVals, 5, &kCFTypeDictionaryKeyCallBacks,
                                         &kCFTypeDictionaryValueCallBacks)
                    : NULL;
                IOSurfaceRef surf = surfDict ? IOSurfaceCreate(surfDict) : NULL;
                if (surf) {
                    created = CVPixelBufferCreateWithIOSurface(kCFAllocatorDefault, surf, NULL, &next);
                    CFRelease(surf);
                }
                if (surfDict) CFRelease(surfDict);
                if (nFmt) CFRelease(nFmt);
                if (nBpr) CFRelease(nBpr);
                if (nBpe) CFRelease(nBpe);
                if (nH) CFRelease(nH);
                if (nW) CFRelease(nW);
            }
        }
        if (created != kCVReturnSuccess || !next || !CVPixelBufferGetIOSurface(next)) {
            if (next) CVPixelBufferRelease(next);
            return false;
        }
        if (staging) CVPixelBufferRelease(staging);
        *stagingSlot = staging = next;
    }

    if (CVPixelBufferLockBaseAddress(source, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
    if (CVPixelBufferLockBaseAddress(staging, 0) != kCVReturnSuccess) {
        CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
        return false;
    }

    bool copied = false;
    if (!planar) {
        const size_t rowBytes = (size_t)width * 4u;
        copied = garnet_vt_copy_plane_rows(
            CVPixelBufferGetBaseAddress(staging), CVPixelBufferGetBytesPerRow(staging),
            CVPixelBufferGetBaseAddress(source), CVPixelBufferGetBytesPerRow(source),
            rowBytes, height);
    } else if (CVPixelBufferGetPlaneCount(staging) == 2u) {
        const size_t sampleBytes = format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 ? 2u : 1u;
        const uint32_t expW[2] = { width, (width + 1u) / 2u };
        const uint32_t expH[2] = { height, (height + 1u) / 2u };
        const size_t rowBytes[2] = { (size_t)expW[0] * sampleBytes, (size_t)expW[1] * sampleBytes * 2u };
        copied = true;
        for (size_t p = 0; copied && p < 2u; ++p) {
            if (CVPixelBufferGetWidthOfPlane(source, p) < expW[p] ||
                CVPixelBufferGetHeightOfPlane(source, p) < expH[p] ||
                CVPixelBufferGetWidthOfPlane(staging, p) != expW[p] ||
                CVPixelBufferGetHeightOfPlane(staging, p) != expH[p]) {
                copied = false;
                break;
            }
            copied = garnet_vt_copy_plane_rows(
                CVPixelBufferGetBaseAddressOfPlane(staging, p), CVPixelBufferGetBytesPerRowOfPlane(staging, p),
                CVPixelBufferGetBaseAddressOfPlane(source, p), CVPixelBufferGetBytesPerRowOfPlane(source, p),
                rowBytes[p], expH[p]);
        }
    }

    CVPixelBufferUnlockBaseAddress(staging, 0);
    CVPixelBufferUnlockBaseAddress(source, kCVPixelBufferLock_ReadOnly);
    if (!copied) return false;
    return garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(staging), out) &&
           out->layout.width == width && out->layout.height == height && out->layout.format == format;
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
