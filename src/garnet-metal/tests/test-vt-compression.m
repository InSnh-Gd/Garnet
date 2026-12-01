#import <Foundation/Foundation.h>
#import <CoreVideo/CVPixelBufferIOSurface.h>
#import <IOSurface/IOSurface.h>
#import <VideoToolbox/VideoToolbox.h>

#include <stdatomic.h>

enum { width = 320, height = 180, frameCount = 3, misalignedPitch = width * 4 + 64 };

struct output {
    CMVideoCodecType codec;
    unsigned bitDepth;
    atomic_uint frames;
    atomic_bool failed;
};

static bool matches_bit_depth(CMFormatDescriptionRef format, const struct output *output) {
    if (output->codec == kCMVideoCodecType_H264) return true;
    const CFTypeRef atoms = CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return false;
    const bool hevc = output->codec == kCMVideoCodecType_HEVC;
    const CFTypeRef configuration = CFDictionaryGetValue(atoms, hevc ? CFSTR("hvcC") : CFSTR("av1C"));
    if (!configuration || CFGetTypeID(configuration) != CFDataGetTypeID() ||
        CFDataGetLength(configuration) < (hevc ? 23 : 4)) return false;
    const uint8_t *bytes = CFDataGetBytePtr(configuration);
    if (hevc) {
        return bytes[0] == 1 && (bytes[17] & 7u) + 8 == output->bitDepth &&
               (bytes[18] & 7u) + 8 == output->bitDepth;
    }
    if (bytes[0] != 0x81 || (bytes[2] & 0x20u)) return false;
    return ((bytes[2] & 0x40u) ? 10u : 8u) == output->bitDepth;
}

static void compressed(void *context, void *source, OSStatus status, VTEncodeInfoFlags flags,
                       CMSampleBufferRef sample) {
    (void)source;
    struct output *output = context;
    if (status || (flags & kVTEncodeInfo_FrameDropped) || !sample || !CMSampleBufferDataIsReady(sample) ||
        CMSampleBufferGetNumSamples(sample) != 1 || !CMSampleBufferGetTotalSampleSize(sample)) {
        atomic_store(&output->failed, true);
        return;
    }
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    CMTime pts = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sample), 30, kCMTimeRoundingMethod_Default);
    if (!format || CMFormatDescriptionGetMediaSubType(format) != output->codec || !matches_bit_depth(format, output) ||
        !CMTIME_IS_NUMERIC(pts) ||
        pts.value < 0 || pts.value >= frameCount) {
        atomic_store(&output->failed, true);
        return;
    }
    const unsigned bit = 1u << pts.value;
    if (atomic_fetch_or(&output->frames, bit) & bit) atomic_store(&output->failed, true);
}

static CVReturn create_packed_iosurface_input(OSType fourcc, size_t bytesPerRow, CVPixelBufferRef *buffer) {
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(bytesPerRow),
        (__bridge NSString *)kIOSurfacePixelFormat: @(fourcc),
    });
    if (!surface) return kCVReturnAllocationFailed;
    const CVReturn status = CVPixelBufferCreateWithIOSurface(kCFAllocatorDefault, surface, NULL, buffer);
    CFRelease(surface);
    return status;
}

static CVReturn create_input(OSType fourcc, bool misaligned, CVPixelBufferRef *buffer) {
    if (misaligned) return create_packed_iosurface_input(fourcc, misalignedPitch, buffer);
    return CVPixelBufferCreate(kCFAllocatorDefault, width, height, fourcc, (__bridge CFDictionaryRef)@{
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @256,
    }, buffer);
}

static OSStatus configure(VTCompressionSessionRef session, CFStringRef profile, bool lowLatency, bool rateLimit) {
    NSMutableDictionary *properties = [@{
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate: @30,
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
        (__bridge NSString *)kVTCompressionPropertyKey_RealTime: @(lowLatency),
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate: @1000000,
    } mutableCopy];
    if (lowLatency) properties[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
    if (profile) properties[(__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel] = (__bridge NSString *)profile;
    if (rateLimit) properties[(__bridge NSString *)kVTCompressionPropertyKey_DataRateLimits] = @[@250000, @1];
    return VTSessionSetProperties(session, (__bridge CFDictionaryRef)properties);
}

static bool compress(const char *name, NSString *encoderID, CMVideoCodecType codec, OSType fourcc,
                     CFStringRef profile, bool misaligned, bool lowLatency, bool rateLimit) {
    NSMutableDictionary *specification = [@{
        (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: encoderID,
        (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
    } mutableCopy];
    if (lowLatency) specification[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
    const bool tenBit = fourcc == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || fourcc == kCVPixelFormatType_ARGB2101010LEPacked;
    struct output output = { .codec = codec, .bitDepth = tenBit ? 10 : 8 };
    VTCompressionSessionRef session = NULL;
    CVPixelBufferRef input = NULL;
    IOSurfaceRef inputSurface = NULL;
    CFTypeRef selected = NULL;
    CFTypeRef lowLatencyProp = NULL;
    const char *step = "create session";
    bool passed = false;
    const bool pooled = codec == kCMVideoCodecType_H264 && fourcc == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *attributes = pooled ? @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(fourcc),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(height),
    } : nil;
    OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, width, height, codec,
        (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, compressed, &output, &session);
    // On macOS x86_64, VideoToolbox rejects EnableLowLatencyRateControl in encoderSpecification (-12902)
    // before invoking dynamically registered encoders; create the session and apply it as a session property.
    if (lowLatency && status == kVTParameterErr) {
        if (session) {
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
            session = NULL;
        }
        [specification removeObjectForKey:(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl];
        status = VTCompressionSessionCreate(kCFAllocatorDefault, width, height, codec,
            (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, compressed, &output, &session);
    }
    if (status) goto done;
    step = "verify encoder ID";
    status = VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, kCFAllocatorDefault, &selected);
    if (status || !selected || !CFEqual(selected, (__bridge CFStringRef)encoderID)) goto done;
    step = "configure encoder";
    status = configure(session, profile, lowLatency, rateLimit);
    if (status) goto done;
    if (lowLatency) {
        step = "verify low latency";
        status = VTSessionCopyProperty(session, kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
                                       kCFAllocatorDefault, &lowLatencyProp);
        if (status || !lowLatencyProp || !CFEqual(lowLatencyProp, kCFBooleanTrue)) goto done;
    }
    step = "prepare encoder";
    status = VTCompressionSessionPrepareToEncodeFrames(session);
    if (status) goto done;
    step = "create IOSurface input";
    if (pooled) {
        CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
        if (!pool) goto done;
        status = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &input);
    } else {
        status = create_input(fourcc, misaligned, &input);
    }
    inputSurface = input ? CVPixelBufferGetIOSurface(input) : NULL;
    if (status || !input || !inputSurface || CVPixelBufferGetPixelFormatType(input) != fourcc ||
        IOSurfaceGetPixelFormat(inputSurface) != fourcc) goto done;
    step = "verify input pitch";
    if (CVPixelBufferIsPlanar(input)) {
        if (CVPixelBufferGetPlaneCount(input) != 2 || CVPixelBufferGetBytesPerRowOfPlane(input, 0) % 256 ||
            CVPixelBufferGetBytesPerRowOfPlane(input, 1) % 256) goto done;
    } else if (misaligned ? CVPixelBufferGetBytesPerRow(input) != misalignedPitch : CVPixelBufferGetBytesPerRow(input) % 256) {
        goto done;
    }
    step = "encode frame";
    for (int index = 0; index < frameCount; ++index) {
        status = VTCompressionSessionEncodeFrame(session, input, CMTimeMake(index, 30), CMTimeMake(1, 30), NULL, NULL, NULL);
        if (status) goto done;
    }
    step = "drain encoder";
    status = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    if (status) goto done;
    step = "verify compressed samples";
    passed = !atomic_load(&output.failed) && atomic_load(&output.frames) == (1u << frameCount) - 1;

done:
    if (session) VTCompressionSessionInvalidate(session);
    if (session) CFRelease(session);
    if (selected) CFRelease(selected);
    if (lowLatencyProp) CFRelease(lowLatencyProp);
    if (input) CVPixelBufferRelease(input);
    if (passed) printf("PASS %s\n", name);
    else fprintf(stderr, "FAIL %s (%s, status %d)\n", name, step, (int)status);
    return passed;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc != 2 && argc != 4) {
            fprintf(stderr, "Usage: %s H264_ENCODER_ID [HEVC_ENCODER_ID AV1_ENCODER_ID]\n", argv[0]);
            return 2;
        }
        NSString *h264 = @(argv[1]);
        if (!h264.length) return 2;
        const OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        const OSType p010 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
        bool passed = compress("H.264 NV12 low latency", h264, kCMVideoCodecType_H264, nv12,
                               kVTProfileLevel_H264_High_AutoLevel, false, true, false);
        passed &= compress("H.264 aligned BGRA input smoke", h264, kCMVideoCodecType_H264, kCVPixelFormatType_32BGRA,
                           kVTProfileLevel_H264_High_AutoLevel, false, false, false);
        passed &= compress("H.264 misaligned BGRA input smoke", h264, kCMVideoCodecType_H264, kCVPixelFormatType_32BGRA,
                           kVTProfileLevel_H264_High_AutoLevel, true, false, false);
        passed &= compress("H.264 RGBA input", h264, kCMVideoCodecType_H264, kCVPixelFormatType_32RGBA,
                           kVTProfileLevel_H264_High_AutoLevel, false, false, false);
        if (argc == 2) return passed ? 0 : 1;
        NSString *hevc = @(argv[2]), *av1 = @(argv[3]);
        if (!hevc.length || !av1.length) return 2;
        passed &= compress("HEVC NV12", hevc, kCMVideoCodecType_HEVC, nv12,
                           kVTProfileLevel_HEVC_Main_AutoLevel, false, false, false);
        passed &= compress("HEVC P010 capped bitrate", hevc, kCMVideoCodecType_HEVC, p010,
                           kVTProfileLevel_HEVC_Main10_AutoLevel, false, false, true);
        passed &= compress("HEVC RGB10 input", hevc, kCMVideoCodecType_HEVC, kCVPixelFormatType_ARGB2101010LEPacked,
                           kVTProfileLevel_HEVC_Main10_AutoLevel, false, false, false);
        passed &= compress("AV1 NV12", av1, kCMVideoCodecType_AV1, nv12, NULL, false, false, false);
        passed &= compress("AV1 P010", av1, kCMVideoCodecType_AV1, p010, NULL, false, false, false);
        return passed ? 0 : 1;
    }
}
