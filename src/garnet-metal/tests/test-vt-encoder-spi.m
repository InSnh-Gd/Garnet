#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <stdatomic.h>

typedef struct opaque_base *probe_object;
typedef struct opaque_class *probe_class_id;
typedef struct opaque_session *probe_session;
typedef struct opaque_frame *probe_frame;

#pragma pack(push, 4)
struct probe_base_class {
    uint32_t version;
    size_t storageSize;
    Boolean (*equal)(probe_object, probe_object);
    OSStatus (*invalidate)(probe_object);
    void (*finalize)(probe_object);
    CFStringRef (*copyDebugDescription)(probe_object);
    OSStatus (*copyProperty)(probe_object, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*setProperty)(probe_object, CFStringRef, CFTypeRef);
    OSStatus (*notificationBarrier)(probe_object);
    const void *protocolTable;
};

struct probe_encoder_class {
    uint32_t version;
    OSStatus (*start)(probe_object, probe_session, CMVideoDimensions);
    OSStatus (*encode)(probe_object, probe_frame, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*complete)(probe_object, CMTime);
    OSStatus (*copySupported)(probe_object, CFDictionaryRef *);
    void *reserved[8];
};
#pragma pack(pop)

struct probe_base_table { const void *reserved; const struct probe_base_class *base; };
struct probe_encoder_table { struct probe_base_table base; const struct probe_encoder_class *encoder; };
typedef OSStatus (*probe_factory)(FourCharCode, CFAllocatorRef, probe_object *);

static OSStatus (*register_encoder)(FourCharCode, CFDictionaryRef, probe_factory);
static OSStatus (*create_derived)(CFAllocatorRef, const struct probe_base_table *, probe_class_id, probe_object *);
static probe_class_id (*encoder_class_id)(void);
static void *(*derived_storage)(probe_object);
static OSStatus (*emit_encoded)(probe_session, probe_frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);

enum { created = 1, started = 2, encoded = 4, completed = 8, received = 16 };
static atomic_uint observed;
static const int32_t size = 64;

static OSStatus start(probe_object object, probe_session session, CMVideoDimensions dimensions) {
    if (!session || dimensions.width != size || dimensions.height != size) return kVTParameterErr;
    *(probe_session *)derived_storage(object) = session;
    atomic_fetch_or(&observed, started);
    return noErr;
}

static OSStatus encode(probe_object object, probe_frame frame, CVImageBufferRef image, CMTime pts, CMTime duration,
                       CFDictionaryRef properties, VTEncodeInfoFlags *flags) {
    (void)properties;
    probe_session session = *(probe_session *)derived_storage(object);
    if (!session || !frame || !image || CVPixelBufferGetWidth(image) != size ||
        CMTimeCompare(pts, kCMTimeZero) || CMTimeCompare(duration, CMTimeMake(1, 30))) return kVTParameterErr;
    atomic_fetch_or(&observed, encoded);
    if (flags) *flags = kVTEncodeInfo_FrameDropped;
    return emit_encoded(session, frame, noErr, kVTEncodeInfo_FrameDropped, NULL);
}

static OSStatus complete(probe_object object, CMTime time) {
    (void)object;
    (void)time;
    atomic_fetch_or(&observed, completed);
    return noErr;
}

static OSStatus copy_supported(probe_object object, CFDictionaryRef *properties) {
    (void)object;
    *properties = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return *properties ? noErr : kVTAllocationFailedErr;
}

_Alignas(8) static const struct { uint32_t prefix; struct probe_base_class value; } baseClass = {
    .value = { .version = 1, .storageSize = sizeof(probe_session) },
};
_Alignas(8) static const struct { uint32_t prefix; struct probe_encoder_class value; } encoderClass = {
    .value = { .version = 1, .start = start, .encode = encode, .complete = complete, .copySupported = copy_supported },
};
static const struct probe_encoder_table encoderTable = { .base.base = &baseClass.value, .encoder = &encoderClass.value };

static OSStatus create(FourCharCode codec, CFAllocatorRef allocator, probe_object *object) {
    if (codec != kCMVideoCodecType_H264) return kVTParameterErr;
    const OSStatus status = create_derived(allocator, &encoderTable.base, encoder_class_id(), object);
    if (!status) atomic_fetch_or(&observed, created);
    return status;
}

static void output(void *context, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    if (frame == context && !status && (flags & kVTEncodeInfo_FrameDropped) && !sample)
        atomic_fetch_or(&observed, received);
}

int main(void) {
    @autoreleasepool {
        register_encoder = (typeof(register_encoder))dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        create_derived = (typeof(create_derived))dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
        encoder_class_id = (typeof(encoder_class_id))dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
        derived_storage = (typeof(derived_storage))dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
        emit_encoded = (typeof(emit_encoded))dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
        if (!register_encoder || !create_derived || !encoder_class_id || !derived_storage || !emit_encoded) {
            fputs("Encoder SPI symbol unavailable\n", stderr);
            return 1;
        }
        NSString *encoderID = @"org.garnet.tests.encoder-spi";
        NSDictionary *info = @{
            @"CMClassImplementationID": encoderID, @"CMClassImplementationName": @"Garnet encoder ABI probe",
            @"VTRating": @0,
        };
        OSStatus status = register_encoder(kCMVideoCodecType_H264, (__bridge CFDictionaryRef)info, create);
        if (status) {
            fprintf(stderr, "Encoder SPI registration failed (%d)\n", (int)status);
            return 1;
        }
        NSDictionary *specification = @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: encoderID,
        };
        VTCompressionSessionRef session = NULL;
        CVPixelBufferRef pixelBuffer = NULL;
        unsigned cookie = 0;
        status = VTCompressionSessionCreate(NULL, size, size, kCMVideoCodecType_H264, (__bridge CFDictionaryRef)specification,
                                            NULL, NULL, output, &cookie, &session);
        if (!status) status = VTCompressionSessionPrepareToEncodeFrames(session);
        if (!status) status = CVPixelBufferCreate(NULL, size, size, kCVPixelFormatType_32BGRA, NULL, &pixelBuffer);
        if (!status) status = VTCompressionSessionEncodeFrame(session, pixelBuffer, kCMTimeZero, CMTimeMake(1, 30),
                                                            NULL, &cookie, NULL);
        if (!status) status = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        const unsigned callbacks = atomic_load(&observed);
        if (session) {
            VTCompressionSessionInvalidate(session);
            CFRelease(session);
        }
        if (pixelBuffer) CVPixelBufferRelease(pixelBuffer);
        if (status || callbacks != (created | started | encoded | completed | received)) {
            fprintf(stderr, "Encoder SPI probe failed (%d, callbacks %#x)\n", (int)status, callbacks);
            return 1;
        }
        puts("PASS encoder registration, factory, start, encode, completion and output callbacks");
        return 0;
    }
}
