#import <Foundation/Foundation.h>

#include <dlfcn.h>
#include <stdatomic.h>
#include "../../garnet-vt/spi/VTVideoDecoderSPI.h"

typedef OSStatus (*register_with_info)(FourCharCode, CFDictionaryRef, VTVideoDecoderFunction_CreateInstance);

enum { created = 1, started = 2, decoded = 4, received = 8 };
static atomic_uint observed;
static const FourCharCode codec = 'grnp';
static const int32_t pictureSize = 64;

static OSStatus start(VTVideoDecoderRef object, VTVideoDecoderSession session, CMVideoFormatDescriptionRef format) {
    const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
    if (!session || CMFormatDescriptionGetMediaSubType(format) != codec || dimensions.width != pictureSize ||
        dimensions.height != pictureSize) return kVTParameterErr;
    *(VTVideoDecoderSession *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)object) = session;
    atomic_fetch_or(&observed, started);
    return noErr;
}

static OSStatus decode(VTVideoDecoderRef object, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                       VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    (void)flags;
    const VTVideoDecoderSession session = *(VTVideoDecoderSession *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)object);
    if (!session || !frame || !sample || CMSampleBufferGetNumSamples(sample) != 1 ||
        CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), kCMTimeZero)) return kVTParameterErr;
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    uint8_t payload = 0;
    if (!data || CMBlockBufferCopyDataBytes(data, 0, 1, &payload) || payload != 0x5a) return kVTParameterErr;
    atomic_fetch_or(&observed, decoded);
    if (info) *info = kVTDecodeInfo_FrameDropped;
    return VTDecoderSessionEmitDecodedFrame(session, frame, noErr, kVTDecodeInfo_FrameDropped, NULL);
}

_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    CMBaseClass value;
} baseClass = { .value = { .version = 1, .derivedStorageSize = sizeof(VTVideoDecoderSession) } };
_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    VTVideoDecoderClass value;
} decoderClass = { .value = { .version = 1, .startSession = start, .decodeFrame = decode } };
static const VTVideoDecoderVTable decoderTable = { .base.baseClass = &baseClass.value, .videoDecoderClass = &decoderClass.value };

static OSStatus create(FourCharCode format, CFAllocatorRef allocator, VTVideoDecoderRef *object) {
    if (format != codec) return kVTParameterErr;
    CMBaseObjectRef instance = NULL;
    const OSStatus status = CMDerivedObjectCreate(allocator, &decoderTable.base, VTVideoDecoderGetClassID(), &instance);
    if (!status) {
        *object = (VTVideoDecoderRef)instance;
        atomic_fetch_or(&observed, created);
    }
    return status;
}

static void output(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                   CMTime pts, CMTime duration) {
    if (frame == context && !status && (flags & kVTDecodeInfo_FrameDropped) && !image &&
        !CMTimeCompare(pts, kCMTimeZero) && !CMTimeCompare(duration, CMTimeMake(1, 30)))
        atomic_fetch_or(&observed, received);
}

static OSStatus run_probe(void) {
    CMVideoFormatDescriptionRef format = NULL;
    CMBlockBufferRef data = NULL;
    CMSampleBufferRef sample = NULL;
    VTDecompressionSessionRef session = NULL;
    unsigned cookie = 0;
    const VTDecompressionOutputCallbackRecord callback = { output, &cookie };
    const CMSampleTimingInfo timing = { .duration = CMTimeMake(1, 30), .presentationTimeStamp = kCMTimeZero,
                                        .decodeTimeStamp = kCMTimeInvalid };
    uint8_t payload = 0x5a;
    const size_t size = sizeof(payload);
    OSStatus status = CMVideoFormatDescriptionCreate(NULL, codec, pictureSize, pictureSize, NULL, &format);
    if (!status) status = CMBlockBufferCreateWithMemoryBlock(NULL, &payload, size, kCFAllocatorNull, NULL, 0, size, 0, &data);
    if (!status) status = CMSampleBufferCreateReady(NULL, data, format, 1, 1, &timing, 1, &size, &sample);
    if (!status) status = VTDecompressionSessionCreate(NULL, format, NULL, NULL, &callback, &session);
    if (!status) status = VTDecompressionSessionDecodeFrame(session, sample, 0, &cookie, NULL);
    if (!status) status = VTDecompressionSessionWaitForAsynchronousFrames(session);
    if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (sample) CFRelease(sample);
    if (data) CFRelease(data);
    if (format) CFRelease(format);
    return status;
}

static bool hardware_property(void) {
    const uint8_t sps[] = {0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10,
                           0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60};
    const uint8_t pps[] = {0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};
    const uint8_t *sets[] = { sps, pps };
    const size_t sizes[] = { sizeof(sps), sizeof(pps) };
    CMVideoFormatDescriptionRef format = NULL;
    VTDecompressionSessionRef session = NULL;
    CFDictionaryRef supported = NULL;
    CFTypeRef value = NULL;
    const CFStringRef key = kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;
    const NSDictionary *spec = @{ (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES };
    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &format);
    if (!status) status = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec, NULL, NULL, &session);
    if (!status) status = VTSessionCopySupportedPropertyDictionary(session, &supported);
    if (!status) status = VTSessionCopyProperty(session, key, NULL, &value);
    const CFDictionaryRef metadata = supported ? CFDictionaryGetValue(supported, key) : NULL;
    const bool found = !status && value == kCFBooleanTrue && metadata &&
        CFDictionaryGetValue(metadata, kVTPropertyReadWriteStatusKey) == kVTPropertyReadWriteStatus_ReadOnly &&
        CFDictionaryGetValue(metadata, kVTPropertyTypeKey) == kVTPropertyType_Boolean;
    if (!found) fprintf(stderr, "Hardware decoder property unavailable or invalid (%d)\n", (int)status);
    if (value) CFRelease(value);
    if (supported) CFRelease(supported);
    if (session) {
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (format) CFRelease(format);
    return found;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "hardware-property")) {
            if (!hardware_property()) return 1;
            puts("PASS hardware decoder property and metadata");
            return 0;
        }
        if (argc == 3 && !strcmp(argv[1], "garnet")) {
            if (setenv("GARNET_VT", "1", 1) || setenv("GARNET_NO_VT", "1", 1)) return 1;
            void *bridge = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
            if (!bridge) {
                fprintf(stderr, "%s\n", dlerror());
                return 1;
            }
            OSStatus (*registerGarnet)(void) = (typeof(registerGarnet))dlsym(bridge, "garnet_vt_register_decoders_v1");
            if (!registerGarnet || registerGarnet() != kVTVideoDecoderNotAvailableNowErr) {
                fputs("Garnet decoder registration must decline when disabled\n", stderr);
                return 1;
            }
            dlclose(bridge);
            puts("PASS Garnet decoder registration kill switch");
            return 0;
        }
        if (argc != 2 || (strcmp(argv[1], "legacy") && strcmp(argv[1], "with-info"))) {
            fprintf(stderr, "Usage: %s legacy|with-info|hardware-property|garnet <disabled-bridge-path>\n", argv[0]);
            return 2;
        }
        OSStatus status;
        if (!strcmp(argv[1], "legacy")) {
            status = VTRegisterVideoDecoder(codec, create);
        } else {
            register_with_info registerDecoder = (register_with_info)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
            if (!registerDecoder) {
                fputs("Decoder WithInfo SPI symbol unavailable\n", stderr);
                return 1;
            }
            NSDictionary *info = @{
                @"CMClassImplementationID": @"org.garnet.tests.decoder-spi",
                @"CMClassImplementationName": @"Garnet decoder ABI probe", @"VTRating": @0,
            };
            status = registerDecoder(codec, (__bridge CFDictionaryRef)info, create);
        }
        if (!status) status = run_probe();
        const unsigned callbacks = atomic_load(&observed);
        if (status || callbacks != (created | started | decoded | received)) {
            fprintf(stderr, "Decoder SPI probe failed (%d, callbacks %#x)\n", (int)status, callbacks);
            return 1;
        }
        puts("PASS decoder registration, factory, start, decode and output callbacks");
        return 0;
    }
}
