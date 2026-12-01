#import <CoreFoundation/CoreFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <MediaExtension/MediaExtension.h>
#import <VideoToolbox/VideoToolbox.h>

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "garnet_me_pure.h"
#include "../garnet-vt/garnet_vt_av1.h"
#include "../garnet-vt/garnet_vt_av1_decode.h"
#include "../garnet-vt/garnet_vt_device.h"
#include "../garnet-vt/garnet_vt_images.h"
#include "../garnet-vt/garnet_vt_import.h"
#include "../garnet-vt/garnet_vt_iosurface.h"
#include "../garnet-vt/garnet_vt_sample.h"
#include "../garnet-vt/garnet_vt_session.h"
#include "../garnet-vt/garnet_vt_vp9.h"

/* Satisfy unused registration references from shared garnet_vt_device.c without pulling
 * VideoToolbox SPI constructors into the ExtensionKit process. */
__attribute__((visibility("hidden"))) int32_t garnet_vt_register_decoders_v1(void) { return 0; }
__attribute__((visibility("hidden"))) int32_t garnet_vt_register_encoders_v1(void) { return 0; }

extern int NSExtensionMain(int argc, const char * _Nullable argv[]);

/* Keep pure Vulkan status table locked to Vulkan headers at compile time. */
_Static_assert(GARNET_ME_VK_ERR_LAYOUT_KHR == (int32_t)VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR,
               "GARNET_ME_VK_ERR_LAYOUT_KHR must match Vulkan");
_Static_assert(GARNET_ME_VK_ERR_PROFILE_FMT_KHR == (int32_t)VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR,
               "GARNET_ME_VK_ERR_PROFILE_FMT_KHR must match Vulkan");
_Static_assert(GARNET_ME_VK_ERR_INVALID_STD_KHR == (int32_t)VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR,
               "GARNET_ME_VK_ERR_INVALID_STD_KHR must match Vulkan");

struct garnet_me_state {
    void *radvLib;
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
    struct garnet_vt_av1_parameters av1Parameters;
    struct garnet_vt_av1_dpb av1;
    struct garnet_vt_vp9_dpb vp9;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_output_pool outputPool;
    struct garnet_vt_optimal_image slotImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    struct garnet_vt_optimal_image av1Mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES];
    struct garnet_vt_import_device imports;
    struct garnet_vt_surface_image picture;
    struct garnet_vt_surface_image pendingStep;
    struct garnet_vt_bitstream bitstream;
    struct garnet_vt_commands commands;
    uint8_t *vp9Sample;
    size_t vp9SampleCapacity;
    CMVideoFormatDescriptionRef format;
    CVPixelBufferRef quarantinedPixel;
    struct garnet_me_format_key formatKey;
    VkExtent2D coded;
    VkExtent2D pixelBufferExtent;
    VkFormat pixelFormat;
    OSType cvPixelFormat;
    pthread_mutex_t frameLock;
    bool initializedFrameLock;
    bool importLock;
    bool initializedDpb;
    bool poisoned;
};

static NSError *make_me_error(int32_t code, NSString *reason) {
    NSDictionary *info = reason ? @{ NSLocalizedDescriptionKey: reason } : nil;
    return [NSError errorWithDomain:MediaExtensionErrorDomain code:(NSInteger)code userInfo:info];
}

static bool probe_kernel_gate(void) {
    struct stat st;
    const int primary = stat(RDNA4_KILL_FILE, &st), primaryErr = errno;
    int legacy = -1, legacyErr = ENOENT;
    if (rdna4g_kill_state(primary, primaryErr) == RDNA4G_KILL_ABSENT) {
        legacy = stat(RDNA4_LEGACY_KILL_FILE, &st);
        legacyErr = errno;
    }
    const int killState = rdna4g_kill_state_pair(primary, primaryErr, legacy, legacyErr, NULL);
    const int killErr = rdna4g_kill_state(primary, primaryErr) == RDNA4G_KILL_ABSENT ? legacyErr : primaryErr;

    bool haveProbe = false;
    uint32_t abiMinor = 0, infoFlags = 0, budgetFlags = 0;

    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(RDNA4G_SVC_ACCEL));
    if (svc) {
        io_connect_t conn = 0;
        kern_return_t kr = KERN_FAILURE;
        for (int tries = 0;; ++tries) {
            kr = IOServiceOpen(svc, mach_task_self(), RDNA4G_UC_TYPE, &conn);
            if (!rdna4g_probe_retry((uint32_t)kr, tries)) break;
            usleep(10000);
        }
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS) {
            uint64_t in[2] = { 1ull, RDNA4G_HELLO_F_MINOR }, out[4] = { 0 };
            uint32_t outCnt = 4;
            const kern_return_t hk = IOConnectCallScalarMethod(conn, RDNA4G_SEL_HELLO, in, 2, out, &outCnt);
            if (hk == KERN_SUCCESS) {
                abiMinor = (uint32_t)(out[0] >> 16);
                uint8_t info[RDNA4G_INFO_SIZE];
                size_t isz = sizeof(info);
                memset(info, 0, sizeof(info));
                const kern_return_t ik = IOConnectCallStructMethod(conn, RDNA4G_SEL_QUERYINFO, NULL, 0, info, &isz);
                if (ik == KERN_SUCCESS && isz == sizeof(info)) {
                    memcpy(&infoFlags, info + RDNA4G_INFO_FLAGS_OFF, sizeof(infoFlags));
                    memcpy(&budgetFlags, info + RDNA4G_INFO_BUDGET_OFF, sizeof(budgetFlags));
                    uint32_t infoMinor = 0;
                    memcpy(&infoMinor, info + RDNA4G_INFO_MINOR_OFF, sizeof(infoMinor));
                    if (infoMinor > abiMinor) abiMinor = infoMinor;
                    haveProbe = true;
                }
            }
            IOServiceClose(conn);
        }
    }

    return garnet_me_gate_allows(geteuid(), getenv("GARNET_NO_VT"), killState, killErr,
                                 haveProbe, abiMinor, infoFlags, budgetFlags);
}

static PFN_vkGetInstanceProcAddr open_extension_radv(void **libOut) {
    *libOut = NULL;
    Dl_info own;
    char path[PATH_MAX];
    if (!dladdr((const void *)&open_extension_radv, &own) || !own.dli_fname ||
        !garnet_me_radv_path(own.dli_fname, path, sizeof(path))) {
        return NULL;
    }
    /* Keep RADV mapped for process lifetime so Mesa's atexit handlers never jump into unmapped text. */
    void *lib = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST | RTLD_NODELETE);
    if (!lib) return NULL;
    PFN_vkGetInstanceProcAddr proc = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    int (*setService)(const char *) = (int (*)(const char *))dlsym(lib, RDNA4G_MESA_SETTER);
    if (!proc || !setService || setService(RDNA4G_SVC_ACCEL) != 0)
        return NULL;
    *libOut = lib;
    return proc;
}

static void destroy_me_state(struct garnet_me_state *state) {
    if (!state) return;
    const struct garnet_video_device *device = &state->owner.handles;
    /* Keep in-flight Vulkan memory and quarantined IOSurface alive if GPU retire timed out. */
    if ((state->pendingStep.frame.timeline &&
         garnet_vt_retire_surface_image(&state->imports, &state->pendingStep, 0) != VK_SUCCESS) ||
        (state->picture.frame.timeline &&
         garnet_vt_retire_surface_image(&state->imports, &state->picture, 0) != VK_SUCCESS)) {
        return;
    }
    if (state->quarantinedPixel) CVPixelBufferRelease(state->quarantinedPixel);
    garnet_vt_destroy_commands(device, &state->commands);
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
        garnet_vt_destroy_optimal_image(device, &state->slotImages[s]);
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m)
        garnet_vt_destroy_optimal_image(device, &state->av1Mirrors[m]);
    garnet_vt_destroy_output_pool(device, &state->outputPool);
    garnet_vt_destroy_dpb(device, &state->dpb);
    garnet_vt_destroy_bitstream(device, &state->bitstream);
    garnet_vt_destroy_session(device, &state->video);
    free(state->vp9Sample);
    if (state->importLock) {
        garnet_vt_import_purge(&state->imports);
        pthread_mutex_destroy(&state->imports.lock);
    }
    garnet_vt_close_device(&state->owner);
    if (state->format) CFRelease(state->format);
    if (state->initializedFrameLock) pthread_mutex_destroy(&state->frameLock);
    free(state);
}

static VkResult ensure_bitstream(struct garnet_me_state *state, size_t bytes) {
    const struct garnet_video_device *device = &state->owner.handles;
    if (!bytes || bytes > GARNET_ME_MAX_SAMPLE_BYTES) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes * 2 > state->bitstream.bytes) {
        garnet_vt_destroy_bitstream(device, &state->bitstream);
        return garnet_vt_create_bitstream(device, &state->video, &state->profile.info, bytes * 2, &state->bitstream);
    }
    return VK_SUCCESS;
}

static VkResult ensure_vp9_sample_buffer(struct garnet_me_state *state, size_t bytes) {
    if (!bytes || bytes > GARNET_ME_MAX_SAMPLE_BYTES) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes <= state->vp9SampleCapacity) return VK_SUCCESS;
    uint8_t *grown = realloc(state->vp9Sample, bytes);
    if (!grown) return VK_ERROR_OUT_OF_HOST_MEMORY;
    state->vp9Sample = grown;
    state->vp9SampleCapacity = bytes;
    return VK_SUCCESS;
}

static VkResult flush_video_step(void *context) {
    struct garnet_me_state *state = context;
    const struct garnet_video_device *device = &state->owner.handles;
    VkResult result = garnet_vt_end_selected_commands(device, &state->commands, true, false);
    if (result != VK_SUCCESS) return result;
    state->pendingStep = (struct garnet_vt_surface_image){0};
    result = garnet_vt_submit_frame(device, &state->pendingStep.frame, state->commands.video, state->commands.timeline,
                                    state->commands.nextSignal);
    state->commands.nextSignal += 1u;
    if (result != VK_SUCCESS) {
        state->poisoned = true;
        return result;
    }
    const VkResult retired = garnet_vt_retire_surface_image(&state->imports, &state->pendingStep, 2000000000ull);
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        return retired;
    }
    result = garnet_vt_begin_selected_commands(device, &state->commands, true, false);
    if (result != VK_SUCCESS) state->poisoned = true;
    return result;
}

static void apply_color_attachments(const struct garnet_me_state *state, CMFormatDescriptionRef format,
                                    CVPixelBufferRef buffer) {
    const struct { CFStringRef source; CFStringRef target; } attachments[] = {
        { kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey },
        { kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey },
        { kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey },
        { kCMFormatDescriptionExtension_PixelAspectRatio, kCVImageBufferPixelAspectRatioKey },
        { kCMFormatDescriptionExtension_ChromaLocationTopField, kCVImageBufferChromaLocationTopFieldKey },
        { kCMFormatDescriptionExtension_ChromaLocationBottomField, kCVImageBufferChromaLocationBottomFieldKey },
        { kCMFormatDescriptionExtension_MasteringDisplayColorVolume, kCVImageBufferMasteringDisplayColorVolumeKey },
        { kCMFormatDescriptionExtension_ContentLightLevelInfo, kCVImageBufferContentLightLevelInfoKey },
        { kCMFormatDescriptionExtension_GammaLevel, kCVImageBufferGammaLevelKey },
        { kCMFormatDescriptionExtension_CleanAperture, kCVImageBufferCleanApertureKey },
    };
    bool hasColor[3] = { false, false, false };
    for (size_t i = 0; i < sizeof(attachments) / sizeof(attachments[0]); ++i) {
        CFTypeRef value = CMFormatDescriptionGetExtension(format, attachments[i].source);
        if (!value && attachments[i].source != attachments[i].target)
            value = CMFormatDescriptionGetExtension(format, attachments[i].target);
        if (value) {
            CVBufferSetAttachment(buffer, attachments[i].target, value, kCVAttachmentMode_ShouldPropagate);
            if (i < 3) hasColor[i] = true;
        } else {
            CVBufferRemoveAttachment(buffer, attachments[i].target);
        }
    }
    if (state->formatKey.codec == GARNET_ME_CODEC_AV1 &&
        state->av1Parameters.color.flags.color_description_present_flag) {
        const StdVideoAV1ColorConfig *color = &state->av1Parameters.color;
        if (!hasColor[0] && color->color_primaries != STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED) {
            CFStringRef p = CVColorPrimariesGetStringForIntegerCodePoint((int32_t)color->color_primaries);
            if (p) CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, p, kCVAttachmentMode_ShouldPropagate);
        }
        if (!hasColor[1] && color->transfer_characteristics != STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED) {
            CFStringRef t = CVTransferFunctionGetStringForIntegerCodePoint((int32_t)color->transfer_characteristics);
            if (t) CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, t, kCVAttachmentMode_ShouldPropagate);
        }
        if (!hasColor[2] && color->matrix_coefficients != STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED) {
            CFStringRef m = CVYCbCrMatrixGetStringForIntegerCodePoint((int32_t)color->matrix_coefficients);
            if (m) CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, m, kCVAttachmentMode_ShouldPropagate);
        }
    }
}

@interface GarnetMediaExtDecoder : NSObject <MEVideoDecoder>
@property (nonatomic, strong, readonly) MEVideoDecoderPixelBufferManager *pixelBufferManager;
- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                        pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                     error:(NSError *__autoreleasing _Nullable * _Nullable)error;
@end

@implementation GarnetMediaExtDecoder {
    struct garnet_me_state *_state;
}

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                        pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager
                                     error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    if (!garnet_me_codec_supported(codecType) ||
        CMFormatDescriptionGetMediaSubType(formatDescription) != codecType) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Unsupported codec type");
        return nil;
    }

    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (!garnet_me_dimensions_valid(dims.width, dims.height)) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Video dimensions outside VCN5 limits");
        return nil;
    }

    if (!probe_kernel_gate()) {
        if (error) *error = make_me_error(GARNET_ME_ERR_UNSUPPORTED, @"Garnet VCN5 video gate unavailable");
        return nil;
    }

    struct garnet_me_state *state = calloc(1, sizeof(*state));
    if (!state) {
        if (error) *error = make_me_error(GARNET_ME_ERR_ALLOCATION, @"Out of host memory");
        return nil;
    }

    PFN_vkGetInstanceProcAddr proc = open_extension_radv(&state->radvLib);
    if (!proc) {
        destroy_me_state(state);
        if (error) *error = make_me_error(GARNET_ME_ERR_INTERNAL, @"Failed to open bundled RADV ICD");
        return nil;
    }

    VkResult result = garnet_vt_acquire_device(&state->owner, NULL, proc, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true);
    if (result != VK_SUCCESS) {
        destroy_me_state(state);
        if (error) *error = make_me_error(garnet_me_map_vk_error((int32_t)result, false), @"Failed to acquire VCN5 Vulkan device");
        return nil;
    }

    const struct garnet_video_device *device = &state->owner.handles;
    VkExtent2D extent = {0};
    VkExtent2D initialVisible = {0};
    VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    uint32_t layers = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
    bool fullRange = false;

    if (codecType == kCMVideoCodecType_AV1) {
        result = garnet_vt_create_av1_decode_session(device, formatDescription, &state->av1Parameters, &state->video);
        if (result == VK_SUCCESS) {
            const StdVideoAV1SequenceHeader *seq = &state->av1Parameters.sequence;
            extent = (VkExtent2D){ seq->max_frame_width_minus_1 + 1u, seq->max_frame_height_minus_1 + 1u };
            if (!garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height) ||
                dims.width > (int32_t)extent.width || dims.height > (int32_t)extent.height) {
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
            } else {
                initialVisible = (VkExtent2D){ (uint32_t)dims.width, (uint32_t)dims.height };
            }
        }
        if (result == VK_SUCCESS) {
            result = garnet_vt_init_profile(&state->profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                            VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, state->video.bitDepth,
                                            STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        }
        if (result == VK_SUCCESS) {
            state->profile.codec.decodeAV1.filmGrainSupport = state->av1Parameters.sequence.flags.film_grain_params_present;
            if (state->video.bitDepth == 10u) pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
            fullRange = state->video.fullRange;
        }
    } else {
        result = garnet_vt_vp9_format(formatDescription, &state->profile, &extent, &fullRange);
        if (result == VK_SUCCESS && !garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height))
            result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (result == VK_SUCCESS) {
            initialVisible = extent;
            if (state->profile.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)
                pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
            const VkVideoSessionCreateInfoKHR sessionInfo = {
                .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
                .queueFamilyIndex = device->videoFamily,
                .pVideoProfile = &state->profile.info,
                .maxCodedExtent = extent,
                .pictureFormat = pixel,
                .referencePictureFormat = pixel,
                .maxDpbSlots = layers,
                .maxActiveReferencePictures = VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR,
            };
            result = garnet_vt_create_session(device, &sessionInfo, NULL, &state->video);
            if (result == VK_SUCCESS) {
                state->video.bitDepth = (pixel == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) ? 8u : 10u;
                state->video.fullRange = fullRange;
            }
        }
    }

    const OSType cvPixelFormat = garnet_me_pixel_format(state->video.bitDepth, fullRange);
    if (result == VK_SUCCESS && cvPixelFormat == 0u) result = VK_ERROR_FORMAT_NOT_SUPPORTED;

    if (result == VK_SUCCESS) {
        PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
            device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
        if (!query) {
            result = VK_ERROR_INITIALIZATION_FAILED;
        } else {
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT
            };
            VkPhysicalDeviceProperties2 props = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host
            };
            query(device->physicalDevice, &props);
            if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) {
                result = VK_ERROR_FEATURE_NOT_PRESENT;
            } else {
                state->imports.instance = device->instance;
                state->imports.physicalDevice = device->physicalDevice;
                state->imports.device = device->device;
                state->imports.instanceProc = device->getInstanceProcAddr;
                state->imports.proc = device->getDeviceProcAddr;
                state->imports.alignment = host.minImportedHostPointerAlignment;
                state->imports.retain = garnet_vt_retain_iosurface;
                state->imports.release = garnet_vt_release_iosurface;
                state->imports.lockSurface = garnet_vt_lock_iosurface;
                state->imports.unlockSurface = garnet_vt_unlock_iosurface;
            }
        }
    }

    if (result == VK_SUCCESS && pthread_mutex_init(&state->frameLock, NULL) == 0) state->initializedFrameLock = true;
    else if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result == VK_SUCCESS && pthread_mutex_init(&state->imports.lock, NULL) == 0) state->importLock = true;
    else if (result == VK_SUCCESS) result = VK_ERROR_OUT_OF_HOST_MEMORY;

    if (result == VK_SUCCESS) result = garnet_vt_create_commands(device, &state->commands);
    if (result == VK_SUCCESS) {
        if (codecType == kCMVideoCodecType_AV1) {
            for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) {
                result = garnet_vt_create_optimal_image(device, &state->profile.info, extent, pixel, true,
                                                        &state->slotImages[s]);
            }
        } else {
            result = garnet_vt_create_dpb(device, &state->profile.info, extent, pixel, layers, false, &state->dpb);
        }
    }

    if (result != VK_SUCCESS) {
        destroy_me_state(state);
        if (error) *error = make_me_error(garnet_me_map_vk_error((int32_t)result, false), @"Failed to initialize VCN5 decoder session");
        return nil;
    }

    state->coded = extent;
    state->pixelBufferExtent = initialVisible;
    state->pixelFormat = pixel;
    state->cvPixelFormat = cvPixelFormat;
    state->format = (CMVideoFormatDescriptionRef)CFRetain(formatDescription);
    state->formatKey = (struct garnet_me_format_key){
        .codec = codecType,
        .width = (uint32_t)dims.width,
        .height = (uint32_t)dims.height,
        .bitDepth = state->video.bitDepth,
        .fullRange = fullRange,
    };

    pixelBufferManager.pixelBufferAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(cvPixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(initialVisible.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(initialVisible.height),
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(GARNET_ME_ROW_ALIGNMENT),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };

    _pixelBufferManager = pixelBufferManager;
    _state = state;
    return self;
}

- (BOOL)ensurePixelBufferExtent:(VkExtent2D)extent {
    if (!garnet_me_dimensions_valid((int32_t)extent.width, (int32_t)extent.height))
        return NO;
    if (_state->pixelBufferExtent.width == extent.width &&
        _state->pixelBufferExtent.height == extent.height)
        return YES;
    self.pixelBufferManager.pixelBufferAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(_state->cvPixelFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(extent.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(extent.height),
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @(GARNET_ME_ROW_ALIGNMENT),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    _state->pixelBufferExtent = extent;
    return YES;
}

- (void)dealloc {
    destroy_me_state(_state);
    _state = NULL;
}

- (BOOL)isReadyForMoreMediaData {
    if (!_state) return NO;
    pthread_mutex_lock(&_state->frameLock);
    const BOOL ready = !_state->poisoned;
    pthread_mutex_unlock(&_state->frameLock);
    return ready;
}

- (BOOL)contentHasInterframeDependencies {
    return YES;
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    if (!_state || !formatDescription) return NO;
    const CMVideoCodecType codec = CMFormatDescriptionGetMediaSubType(formatDescription);
    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (!garnet_me_dimensions_valid(dims.width, dims.height)) return NO;
    const struct garnet_me_format_key incoming = {
        .codec = codec,
        .width = (uint32_t)dims.width,
        .height = (uint32_t)dims.height,
        .bitDepth = _state->formatKey.bitDepth,
        .fullRange = _state->formatKey.fullRange,
    };
    return garnet_me_can_accept_format(&_state->formatKey, &incoming) &&
           CMFormatDescriptionEqual(_state->format, formatDescription);
}

- (void)decodeAV1Sample:(CMSampleBufferRef)sampleBuffer
                 format:(CMFormatDescriptionRef)format
            doNotOutput:(BOOL)doNotOutput
      completionHandler:(void (^)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable))completionHandler {
    struct garnet_me_state *state = _state;
    const struct garnet_video_device *device = &state->owner.handles;
    state->picture = (struct garnet_vt_surface_image){0};

    size_t sampleBytes = 0;
    struct garnet_vt_av1_tu_result summary = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    VkResult result = ensure_bitstream(state, garnet_vt_sample_length(sampleBuffer));
    if (result == VK_SUCCESS) result = garnet_vt_copy_av1_sample(sampleBuffer, &state->bitstream, &sampleBytes);
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->bitstream.mapping, sampleBytes,
                                          state->coded, &state->av1, &summary);
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        if (!garnet_me_dimensions_valid((int32_t)summary.sequenceExtent.width,
                                        (int32_t)summary.sequenceExtent.height)) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            result = garnet_vt_av1_resize_session(device, &state->profile, summary.sequencePayload,
                                                  summary.sequenceBytes, state->pixelFormat,
                                                  &state->av1Parameters, &state->video, state->slotImages,
                                                  state->av1Mirrors, &state->outputPool, &state->av1,
                                                  &state->coded, &state->initializedDpb);
        }
    } else if (result == VK_SUCCESS && summary.sequenceBytes) {
        result = garnet_vt_av1_replace_parameters(device, &state->video, &state->av1Parameters,
                                                  summary.sequencePayload, summary.sequenceBytes);
    }
    for (unsigned m = 0; result == VK_SUCCESS && m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) {
        if ((summary.mirrorAllocMask & (1u << m)) && !state->av1Mirrors[m].image) {
            result = garnet_vt_create_optimal_image(device, &state->profile.info, state->coded,
                                                    state->pixelFormat, true, &state->av1Mirrors[m]);
        }
    }
    struct garnet_vt_optimal_image *scratchOutput = NULL;
    if (result == VK_SUCCESS && summary.needsScratchOutput) {
        result = garnet_vt_output_pool_acquire(device, &state->outputPool, state->pixelFormat, state->coded,
                                               &state->profile.info, true, &scratchOutput);
    }

    const bool needOutputBuffer = summary.hasOutput && !doNotOutput;
    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && needOutputBuffer) {
        VkExtent2D outExtent = {0};
        if (!garnet_me_resolve_output_extent(summary.outputExtent.width, summary.outputExtent.height,
                                             state->coded.width, state->coded.height,
                                             &outExtent.width, &outExtent.height) ||
            ![self ensurePixelBufferExtent:outExtent]) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            NSError *allocErr = nil;
            buffer = [self.pixelBufferManager createPixelBufferAndReturnError:&allocErr];
            if (!buffer) {
                pthread_mutex_unlock(&state->frameLock);
                completionHandler(NULL, MEDecodeFrameNoStatus,
                                  allocErr ?: make_me_error(GARNET_ME_ERR_ALLOCATION, @"Pixel buffer allocation failed"));
                return;
            }
            if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface) ||
                surface.layout.width != outExtent.width || surface.layout.height != outExtent.height)
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }

    struct garnet_vt_av1_dpb pendingAv1 = {0};
    struct garnet_vt_av1_tu_result tuResult = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    bool submitted = false;

    if (result == VK_SUCCESS && (summary.decodeCount || needOutputBuffer)) {
        result = garnet_vt_begin_commands(device, &state->commands);
        if (result == VK_SUCCESS) {
            const VkCommandBuffer videoCmd = summary.decodeCount ? state->commands.video : VK_NULL_HANDLE;
            result = garnet_vt_record_av1_tu(device, &state->video, &state->av1Parameters, videoCmd,
                                             &state->bitstream, sampleBytes, state->coded, scratchOutput,
                                             state->av1Mirrors, state->slotImages, &state->av1,
                                             &pendingAv1, flush_video_step, state, &tuResult);
        }
        if (result == VK_SUCCESS && needOutputBuffer && tuResult.hasOutput) {
            VkExtent2D recordedExtent = {0};
            if (!garnet_me_resolve_output_extent(tuResult.outputExtent.width, tuResult.outputExtent.height,
                                                 state->coded.width, state->coded.height,
                                                 &recordedExtent.width, &recordedExtent.height) ||
                surface.layout.width != recordedExtent.width || surface.layout.height != recordedExtent.height) {
                result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            } else {
                downloadImg = tuResult.outputIsMirror ? &state->av1Mirrors[tuResult.outputMirrorIndex]
                            : tuResult.outputDpbSlot >= 0 ? &state->slotImages[tuResult.outputDpbSlot]
                            : scratchOutput;
                result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                            state->commands.transfer, downloadImg->layout, &state->picture);
            }
        }
        if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
        if (result == VK_SUCCESS && (tuResult.decodeCount || state->picture.frame.transfers.count)) {
            const VkCommandBuffer videoCmd = tuResult.decodeCount ? state->commands.video : VK_NULL_HANDLE;
            result = garnet_vt_submit_frame(device, &state->picture.frame, videoCmd, state->commands.timeline,
                                            state->commands.nextSignal);
            state->commands.nextSignal += (tuResult.decodeCount ? 1u : 0u) +
                                          (state->picture.frame.transfers.count ? 1u : 0u);
            submitted = true;
            if (result != VK_SUCCESS) state->poisoned = true;
        }
    } else if (result == VK_SUCCESS) {
        pendingAv1 = state->av1;
        tuResult = summary;
    }

    const VkResult retired = submitted
        ? garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull)
        : VK_SUCCESS;
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        state->quarantinedPixel = buffer;
    }

    const struct garnet_me_frame_outcome outcome =
        garnet_me_decide_frame_outcome((int32_t)result, (int32_t)retired, tuResult.hasOutput,
                                       doNotOutput ? true : false, state->poisoned);
    if (outcome.meError == GARNET_ME_OK) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        state->av1 = pendingAv1;
        if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (outcome.emitBuffer && buffer) apply_color_attachments(state, format, buffer);
    }

    pthread_mutex_unlock(&state->frameLock);
    NSError *err = outcome.meError == GARNET_ME_OK ? nil : make_me_error(outcome.meError, @"AV1 decode failed");
    const MEDecodeFrameStatus status = outcome.dropped ? MEDecodeFrameFrameDropped : MEDecodeFrameNoStatus;
    completionHandler(outcome.emitBuffer ? buffer : NULL, status, err);
    if (buffer && retired == VK_SUCCESS) CVPixelBufferRelease(buffer);
}

- (void)decodeVP9Sample:(CMSampleBufferRef)sampleBuffer
                 format:(CMFormatDescriptionRef)format
            doNotOutput:(BOOL)doNotOutput
      completionHandler:(void (^)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable))completionHandler {
    struct garnet_me_state *state = _state;
    const struct garnet_video_device *device = &state->owner.handles;
    state->picture = (struct garnet_vt_surface_image){0};

    const size_t rawLength = garnet_vt_sample_length(sampleBuffer);
    size_t sampleBytes = 0;
    struct garnet_vt_vp9_tu_result summary = { .outputSlot = -1 };
    VkResult result = ensure_vp9_sample_buffer(state, rawLength);
    if (result == VK_SUCCESS)
        result = garnet_vt_copy_vp9_sample(sampleBuffer, state->vp9Sample, state->vp9SampleCapacity, &sampleBytes);
    if (result == VK_SUCCESS) {
        result = garnet_vt_inspect_vp9_tu(state->vp9Sample, sampleBytes, state->coded, state->video.bitDepth,
                                          state->video.fullRange, &state->vp9, &summary);
    }
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        if (!garnet_me_dimensions_valid((int32_t)summary.maxFrameExtent.width,
                                        (int32_t)summary.maxFrameExtent.height)) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            result = garnet_vt_vp9_resize_session(device, &state->profile, summary.maxFrameExtent,
                                                  state->pixelFormat, &state->video, &state->dpb,
                                                  state->slotImages, &state->outputPool, &state->vp9,
                                                  &state->coded, &state->initializedDpb);
        }
    }
    if (result == VK_SUCCESS && summary.decodeCount)
        result = ensure_bitstream(state, sampleBytes + state->video.bitstreamSizeAlignment);
    for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1; ++s) {
        if ((summary.slotAllocMask & (1u << s)) && !state->slotImages[s].image) {
            result = garnet_vt_create_optimal_image(device, &state->profile.info, state->coded,
                                                    state->pixelFormat, true, &state->slotImages[s]);
        }
    }
    struct garnet_vt_optimal_image *scratchOutput = NULL;
    if (result == VK_SUCCESS && summary.needsScratchOutput) {
        result = garnet_vt_output_pool_acquire(device, &state->outputPool, state->pixelFormat, state->coded,
                                               &state->profile.info, true, &scratchOutput);
    }

    const bool needOutputBuffer = summary.hasOutput && !doNotOutput;
    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && needOutputBuffer) {
        VkExtent2D outExtent = {0};
        if (!garnet_me_resolve_output_extent(summary.outputExtent.width, summary.outputExtent.height,
                                             state->coded.width, state->coded.height,
                                             &outExtent.width, &outExtent.height) ||
            ![self ensurePixelBufferExtent:outExtent]) {
            result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        } else {
            NSError *allocErr = nil;
            buffer = [self.pixelBufferManager createPixelBufferAndReturnError:&allocErr];
            if (!buffer) {
                pthread_mutex_unlock(&state->frameLock);
                completionHandler(NULL, MEDecodeFrameNoStatus,
                                  allocErr ?: make_me_error(GARNET_ME_ERR_ALLOCATION, @"Pixel buffer allocation failed"));
                return;
            }
            if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface) ||
                surface.layout.width != outExtent.width || surface.layout.height != outExtent.height)
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
    }

    struct garnet_vt_vp9_dpb pendingVp9 = {0};
    struct garnet_vt_vp9_tu_result tuResult = { .outputSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    bool submitted = false;

    if (result == VK_SUCCESS && (summary.decodeCount || needOutputBuffer)) {
        result = garnet_vt_begin_commands(device, &state->commands);
        if (result == VK_SUCCESS && summary.decodeCount && !state->initializedDpb)
            result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
        if (result == VK_SUCCESS) {
            const VkCommandBuffer videoCmd = summary.decodeCount ? state->commands.video : VK_NULL_HANDLE;
            result = garnet_vt_record_vp9_tu(device, &state->video, videoCmd, &state->bitstream, state->vp9Sample,
                                             sampleBytes, state->coded, scratchOutput, state->slotImages,
                                             state->dpb.pictures, &state->vp9, &pendingVp9, flush_video_step, state,
                                             &tuResult);
        }
        if (result == VK_SUCCESS && needOutputBuffer && tuResult.hasOutput) {
            VkExtent2D recordedExtent = {0};
            if (!garnet_me_resolve_output_extent(tuResult.outputExtent.width, tuResult.outputExtent.height,
                                                 state->coded.width, state->coded.height,
                                                 &recordedExtent.width, &recordedExtent.height) ||
                surface.layout.width != recordedExtent.width || surface.layout.height != recordedExtent.height) {
                result = VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            } else {
                downloadImg = tuResult.outputSlot >= 0 ? &state->slotImages[tuResult.outputSlot] : scratchOutput;
                result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                            state->commands.transfer, downloadImg->layout, &state->picture);
            }
        }
        if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
        if (result == VK_SUCCESS && (tuResult.decodeCount || state->picture.frame.transfers.count)) {
            const VkCommandBuffer videoCmd = tuResult.decodeCount ? state->commands.video : VK_NULL_HANDLE;
            result = garnet_vt_submit_frame(device, &state->picture.frame, videoCmd, state->commands.timeline,
                                            state->commands.nextSignal);
            state->commands.nextSignal += (tuResult.decodeCount ? 1u : 0u) +
                                          (state->picture.frame.transfers.count ? 1u : 0u);
            submitted = true;
            if (result != VK_SUCCESS) state->poisoned = true;
        }
    } else if (result == VK_SUCCESS) {
        garnet_vt_vp9_dpb_copy(&pendingVp9, &state->vp9);
        tuResult = summary;
    }

    const VkResult retired = submitted
        ? garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull)
        : VK_SUCCESS;
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        state->quarantinedPixel = buffer;
    }

    const struct garnet_me_frame_outcome outcome =
        garnet_me_decide_frame_outcome((int32_t)result, (int32_t)retired, tuResult.hasOutput,
                                       doNotOutput ? true : false, state->poisoned);
    if (outcome.meError == GARNET_ME_OK) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);
        if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (outcome.emitBuffer && buffer) apply_color_attachments(state, format, buffer);
    }

    pthread_mutex_unlock(&state->frameLock);
    NSError *err = outcome.meError == GARNET_ME_OK ? nil : make_me_error(outcome.meError, @"VP9 decode failed");
    const MEDecodeFrameStatus status = outcome.dropped ? MEDecodeFrameFrameDropped : MEDecodeFrameNoStatus;
    completionHandler(outcome.emitBuffer ? buffer : NULL, status, err);
    if (buffer && retired == VK_SUCCESS) CVPixelBufferRelease(buffer);
}

- (void)decodeFrameFromSampleBuffer:(CMSampleBufferRef)sampleBuffer
                            options:(MEDecodeFrameOptions *)options
                  completionHandler:(void (^)(CVImageBufferRef _Nullable imageBuffer,
                                              MEDecodeFrameStatus decodeStatus,
                                              NSError * _Nullable error))completionHandler {
    if (!completionHandler) return;
    CMFormatDescriptionRef format = sampleBuffer ? CMSampleBufferGetFormatDescription(sampleBuffer) : NULL;
    if (!_state || !sampleBuffer || !format || !CMFormatDescriptionEqual(_state->format, format)) {
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INVALID_PARAM, @"Invalid sample buffer or format"));
        return;
    }
    const char *disabled = getenv("GARNET_NO_VT");
    if (disabled && strcmp(disabled, "1") == 0) {
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Garnet video disabled"));
        return;
    }

    pthread_mutex_lock(&_state->frameLock);
    if (_state->poisoned) {
        pthread_mutex_unlock(&_state->frameLock);
        completionHandler(NULL, MEDecodeFrameNoStatus, make_me_error(GARNET_ME_ERR_INTERNAL, @"Decoder session poisoned after GPU fault"));
        return;
    }

    const BOOL doNotOutput = options ? options.doNotOutputFrame : NO;
    if (_state->formatKey.codec == GARNET_ME_CODEC_AV1) {
        [self decodeAV1Sample:sampleBuffer format:format doNotOutput:doNotOutput completionHandler:completionHandler];
    } else {
        [self decodeVP9Sample:sampleBuffer format:format doNotOutput:doNotOutput completionHandler:completionHandler];
    }
}

@end

@interface GarnetMediaExtFactory : NSObject <MEVideoDecoderExtension>
@end

@implementation GarnetMediaExtFactory

- (instancetype)init {
    return [super init];
}

- (id<MEVideoDecoder> _Nullable)videoDecoderWithCodecType:(CMVideoCodecType)codecType
                                   videoFormatDescription:(CMVideoFormatDescriptionRef)videoFormatDescription
                               videoDecoderSpecifications:(NSDictionary<NSString *, id> *)videoDecoderSpecifications
                       extensionDecoderPixelBufferManager:(MEVideoDecoderPixelBufferManager *)extensionDecoderPixelBufferManager
                                                    error:(NSError *__autoreleasing _Nullable * _Nullable)error {
    (void)videoDecoderSpecifications;
    if (!videoFormatDescription || !extensionDecoderPixelBufferManager) {
        if (error) *error = make_me_error(GARNET_ME_ERR_INVALID_PARAM, @"Missing format description or pixel buffer manager");
        return nil;
    }
    return [[GarnetMediaExtDecoder alloc] initWithCodecType:codecType
                                          formatDescription:videoFormatDescription
                                         pixelBufferManager:extensionDecoderPixelBufferManager
                                                      error:error];
}

@end

int main(int argc, const char *argv[]) {
    return NSExtensionMain(argc, argv);
}
