#import <Foundation/Foundation.h>
#import <CoreVideo/CVPixelBuffer.h>
#import <CoreVideo/CVPixelBufferIOSurface.h>

#include "../../garnet-vt/garnet_vt_iosurface.c"

static bool test_surface(OSType fourcc, VkFormat format, uint32_t pitch, bool direct) {
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @64,
        (__bridge NSString *)kIOSurfaceHeight: @16,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        (__bridge NSString *)kIOSurfaceAllocSize: @((pitch * 16u + 4095u) & ~4095u),
        (__bridge NSString *)kIOSurfacePixelFormat: @(fourcc),
    });
    if (!surface) return false;
    struct garnet_vt_surface described;
    bool valid = garnet_vt_describe_iosurface(surface, &described);
    if (format == VK_FORMAT_UNDEFINED) {
        CFRelease(surface);
        return !valid && !described.base;
    }
    const VkSubresourceLayout layout[2] = {{ .rowPitch = pitch, .size = (uint64_t)pitch * 16 }};
    valid = valid && described.layout.format == format && described.layout.pitch[0] == pitch &&
            described.id == IOSurfaceGetID(surface) &&
            garnet_vt_direct_layout(&described.layout, layout, 4096) == direct;
    if (valid && !direct) {
        struct garnet_vt_transfer transfer;
        valid = garnet_vt_transfer_rows(&described.layout, 4096, 0, 0, &transfer) &&
                transfer.copy.bufferRowLength == pitch / 4 && transfer.copy.imageExtent.height == 16;
    }
    CFRelease(surface);
    return valid;
}

static bool test_pixel_buffer(OSType fourcc, VkFormat format, uint32_t sampleBytes) {
    const uint32_t width = 3840, height = 2160;
    const CFDictionaryRef attributes = (__bridge CFDictionaryRef)@{
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    CVPixelBufferRef buffer = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, width, height, fourcc, attributes, &buffer) != kCVReturnSuccess)
        return false;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(buffer);
    struct garnet_vt_surface described;
    bool valid = garnet_vt_describe_iosurface(surface, &described);
    struct garnet_vt_plane planes[2];
    valid = valid && described.layout.format == format && garnet_vt_planes(&described.layout, planes) == 2 &&
            planes[0].width == width && planes[0].height == height && planes[0].element == sampleBytes &&
            planes[1].width == width / 2 && planes[1].height == height / 2 && planes[1].element == sampleBytes * 2;
    CVPixelBufferRelease(buffer);
    return valid;
}

int main(void) {
    @autoreleasepool {
        if (!test_surface(kCVPixelFormatType_32BGRA, VK_FORMAT_B8G8R8A8_UNORM, 256, true) ||
            !test_surface(kCVPixelFormatType_ARGB2101010LEPacked, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 320, false) ||
            !test_surface(kCVPixelFormatType_422YpCbCr10, VK_FORMAT_UNDEFINED, 256, false) ||
            !test_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                               VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 1) ||
            !test_pixel_buffer(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                               VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, 2)) {
            fputs("VideoToolbox IOSurface description test failed\n", stderr);
            return 1;
        }
        puts("VideoToolbox IOSurface description test passed");
        return 0;
    }
}
