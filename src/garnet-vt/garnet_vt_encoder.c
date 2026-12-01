#include "garnet_vt_device.h"
#include "garnet_vt_av1_encode.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_images.h"
#include "garnet_vt_iosurface.h"
#include "garnet_vt_rate.h"
#include "garnet_vt_sample.h"
#include "spi/CMBaseObjectSPI.h"

#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <stdlib.h>

typedef struct OpaqueVTEncoderSession *encoder_session;
typedef struct OpaqueVTEncoderFrame *encoder_frame;
typedef OSStatus (*encoder_factory)(FourCharCode, CFAllocatorRef, CMBaseObjectRef *);
static CMBaseClassID (*encoder_class_id)(void);
static OSStatus (*emit_encoded)(encoder_session, encoder_frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
static OSStatus (*set_pixel_attributes)(encoder_session, CFDictionaryRef);

struct encoder {
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
    VkVideoEncodeUsageInfoKHR usage;
    VkVideoEncodeProfileRgbConversionInfoVALVE rgbProfile;
    struct garnet_vt_rate_control rate;
    struct garnet_vt_h264_encode_state reference;
    struct garnet_vt_h265_encode_state hevcReference;
    struct garnet_vt_av1_encode_state av1Reference;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_output_pool inputPool;
    struct garnet_vt_import_device imports;
    struct garnet_vt_surface_image picture;
    struct garnet_vt_bitstream bitstream;
    struct garnet_vt_commands commands;
    VkQueryPool feedback;
    VkExtent2D extent;
    VkFormat inputFormat;
    int32_t qp;
    FourCharCode codec;
    bool emitting;
    bool padded;
    encoder_session output;
    CMVideoFormatDescriptionRef format;
    CFMutableDictionaryRef properties;
    CVPixelBufferRef quarantinedPixel;
    pthread_mutex_t lock;
    bool poisoned;
};

static struct encoder **encoder_storage(CMBaseObjectRef object) {
    return CMBaseObjectGetDerivedStorage(object);
}

static CFStringRef encoder_identifier(FourCharCode codec) {
    if (codec == kCMVideoCodecType_AV1) return CFSTR("org.garnet.video.av1");
    return codec == kCMVideoCodecType_HEVC ? CFSTR("org.garnet.video.hevc") : CFSTR("org.garnet.video.h264");
}

static void destroy_encode_resources(struct encoder *state) {
    const struct garnet_video_device *device = &state->owner.handles;
    if (state->feedback) {
        PFN_vkDestroyQueryPool destroy = (PFN_vkDestroyQueryPool)device->getDeviceProcAddr(device->device, "vkDestroyQueryPool");
        destroy(device->device, state->feedback, NULL);
        state->feedback = VK_NULL_HANDLE;
    }
    garnet_vt_destroy_commands(device, &state->commands);
    garnet_vt_destroy_output_pool(device, &state->inputPool);
    garnet_vt_destroy_dpb(device, &state->dpb);
    garnet_vt_destroy_bitstream(device, &state->bitstream);
    garnet_vt_destroy_session(device, &state->video);
    if (state->format) CFRelease(state->format);
    state->format = NULL;
}

static void finalize_encoder(CMBaseObjectRef object) {
    struct encoder *state = *encoder_storage(object);
    *encoder_storage(object) = NULL;
    if (!state || garnet_vt_retire_surface_image(&state->imports, &state->picture, 0) != VK_SUCCESS)
        return;
    destroy_encode_resources(state);
    garnet_vt_import_purge(&state->imports);
    garnet_vt_close_device(&state->owner);
    if (state->quarantinedPixel) CVPixelBufferRelease(state->quarantinedPixel);
    CFRelease(state->properties);
    pthread_mutex_destroy(&state->imports.lock);
    pthread_mutex_destroy(&state->lock);
    free(state);
}

static OSStatus start_encoder(CMBaseObjectRef object, encoder_session output, CMVideoDimensions dimensions) {
    struct encoder *state = *encoder_storage(object);
    if (!state || state->output || !output || dimensions.width <= 0 || dimensions.height <= 0 ||
        dimensions.width > 4096 || dimensions.height > 4096 || ((dimensions.width | dimensions.height) & 1)) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    const int32_t alignment = 256;
    CFNumberRef pitch = CFNumberCreate(NULL, kCFNumberSInt32Type, &alignment);
    CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = { kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void *values[] = { pitch, surface };
    CFDictionaryRef attributes = pitch && surface ? CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks) : NULL;
    const OSStatus status = attributes ? set_pixel_attributes(output, attributes) : kVTAllocationFailedErr;
    if (attributes) CFRelease(attributes);
    if (surface) CFRelease(surface);
    if (pitch) CFRelease(pitch);
    if (status) return status;
    state->extent = (VkExtent2D){(uint32_t)dimensions.width, (uint32_t)dimensions.height};
    state->output = output;
    return noErr;
}

static OSStatus set_encoder_property(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
    struct encoder *state = *encoder_storage(object);
    if (!key || !value) return kVTParameterErr;
    if (!CFEqual(key, kVTCompressionPropertyKey_AverageBitRate) && !CFEqual(key, kVTCompressionPropertyKey_DataRateLimits) &&
        !CFEqual(key, kVTCompressionPropertyKey_RealTime) && !CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering) &&
        !CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate) && !CFEqual(key, kVTCompressionPropertyKey_ProfileLevel) &&
        !CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) return kVTPropertyNotSupportedErr;
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering) && !CFEqual(value, kCFBooleanFalse))
        return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    const OSStatus status = state->video.handle ? kVTPropertyReadOnlyErr : noErr;
    if (!status) CFDictionarySetValue(state->properties, key, value);
    pthread_mutex_unlock(&state->lock);
    return status;
}

static OSStatus copy_encoder_property(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
    (void)allocator;
    struct encoder *state = *encoder_storage(object);
    pthread_mutex_lock(&state->lock);
    CFTypeRef value = CFDictionaryGetValue(state->properties, key);
    if (CFEqual(key, kVTCompressionPropertyKey_EncoderID)) value = encoder_identifier(state->codec);
    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) value = kCFBooleanTrue;
    if (value) *(CFTypeRef *)out = CFRetain(value);
    pthread_mutex_unlock(&state->lock);
    return value ? noErr : kVTPropertyNotSupportedErr;
}

static VkResult create_encode_session(struct encoder *state, VkFormat input, uint32_t depth, CMTime duration) {
    const VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    const bool rgb = input != nv12 && input != p010;
    const struct garnet_video_device *device = &state->owner.handles;
    if ((rgb && !device->encodeRgb) || (depth == 10 && !hevc && !av1)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const CFTypeRef profileLevel = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ProfileLevel);
    StdVideoH264ProfileIdc profileId = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    if (av1) {
        if (profileLevel) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    } else if (hevc && profileLevel) {
        if (!CFEqual(profileLevel, depth == 10 ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel))
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    } else if (profileLevel) {
        if (CFEqual(profileLevel, kVTProfileLevel_H264_Baseline_AutoLevel)) profileId = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
        else if (CFEqual(profileLevel, kVTProfileLevel_H264_Main_AutoLevel)) profileId = STD_VIDEO_H264_PROFILE_IDC_MAIN;
        else if (!CFEqual(profileLevel, kVTProfileLevel_H264_High_AutoLevel)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    }
    VkResult result = garnet_vt_init_profile(&state->profile, state->codec, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                            VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, depth, profileId, false);
    if (result != VK_SUCCESS) return result;
    const CFTypeRef lowLatency = CFDictionaryGetValue(state->properties, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    const CFTypeRef realTime = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_RealTime);
    state->usage = (VkVideoEncodeUsageInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR,
        .pNext = state->profile.info.pNext,
        .tuningMode = lowLatency == kCFBooleanTrue ? VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR :
                      realTime == kCFBooleanTrue ? VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR : VK_VIDEO_ENCODE_TUNING_MODE_DEFAULT_KHR };
    state->profile.info.pNext = &state->usage;
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE };
    if (rgb) {
        state->rgbProfile = (VkVideoEncodeProfileRgbConversionInfoVALVE){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_PROFILE_RGB_CONVERSION_INFO_VALVE,
            .pNext = state->profile.info.pNext, .performEncodeRgbConversion = VK_TRUE };
        state->profile.info.pNext = &state->rgbProfile;
    }
    VkVideoEncodeH264CapabilitiesKHR avc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR h265 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1Caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = av1 ? (void *)&av1Caps : hevc ? (void *)&h265 : (void *)&avc };
    VkVideoEncodeRgbConversionCapabilitiesVALVE rgbCaps = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RGB_CONVERSION_CAPABILITIES_VALVE, .pNext = &encode };
    VkVideoCapabilitiesKHR caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR,
        .pNext = rgb ? (void *)&rgbCaps : (void *)&encode };
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    result = query ? query(device->physicalDevice, &state->profile.info, &caps) : VK_ERROR_FEATURE_NOT_PRESENT;
    if (result != VK_SUCCESS) return result;
    if (av1) {
        const VkExtent2D align = av1Caps.codedPictureAlignment;
        if (!av1Caps.maxSingleReferenceCount || !(av1Caps.singleReferenceNameMask & 1u) || !av1Caps.maxOperatingPoints ||
            av1Caps.requiresGopRemainingFrames || av1Caps.maxQIndex > 255 || av1Caps.minQIndex > av1Caps.maxQIndex ||
            !align.width || !align.height) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->padded = state->extent.width % align.width || state->extent.height % align.height;
        state->qp = av1Caps.minQIndex > 128 ? av1Caps.minQIndex : av1Caps.maxQIndex < 128 ? av1Caps.maxQIndex : 128;
    } else {
        const int minQp = hevc ? h265.minQp : avc.minQp, maxQp = hevc ? h265.maxQp : avc.maxQp;
        if (!(hevc ? h265.maxPPictureL0ReferenceCount && h265.maxSliceSegmentCount : avc.maxPPictureL0ReferenceCount && avc.maxSliceCount) ||
            minQp < 0 || maxQp > 51 || minQp > maxQp) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->qp = minQp > 24 ? minQp : maxQp < 24 ? maxQp : 24;
    }
    const CFTypeRef frameRate = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ExpectedFrameRate);
    if (!CMTIME_IS_NUMERIC(duration) || duration.value <= 0) {
        int32_t fps = 30;
        if (frameRate && (CFGetTypeID(frameRate) != CFNumberGetTypeID() ||
            !CFNumberGetValue(frameRate, kCFNumberSInt32Type, &fps) || fps <= 0)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        duration = CMTimeMake(1, fps);
    }
    bool reordering;
    result = garnet_vt_rate_from_properties(state->properties, state->properties, duration, &encode, &state->rate, &reordering);
    if (result != VK_SUCCESS) return result;
    struct garnet_vt_h264_encoder parameters;
    struct garnet_vt_h265_encoder hevcParameters;
    struct garnet_vt_av1_encoder av1Parameters;
    const void *codecParameters;
    if (av1) {
        result = garnet_vt_av1_encode_parameters(&av1Parameters, state->extent, depth, av1Caps.maxLevel);
        codecParameters = &av1Parameters.info;
    } else if (hevc) {
        result = garnet_vt_h265_encode_parameters(&hevcParameters, state->extent, depth, h265.maxLevelIdc);
        codecParameters = &hevcParameters.info;
    } else {
        result = garnet_vt_h264_encode_parameters(&parameters, state->extent, profileId, avc.maxLevelIdc);
        codecParameters = &parameters.info;
    }
    if (result != VK_SUCCESS) return result;
    const VkFormat dpb = depth == 10 ? p010 : nv12;
    const VkVideoSessionCreateInfoKHR session = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .pNext = rgb ? &conversion : NULL, .queueFamilyIndex = device->videoFamily, .pVideoProfile = &state->profile.info,
        .maxCodedExtent = state->extent, .pictureFormat = input, .referencePictureFormat = dpb,
        .maxDpbSlots = 2, .maxActiveReferencePictures = 1 };
    result = garnet_vt_create_session(device, &session, codecParameters, &state->video);
    if (result == VK_SUCCESS) {
        if (av1) result = garnet_vt_create_av1_encode_format(device, &state->video, state->extent, depth, av1Caps.maxLevel, &state->format);
        else result = garnet_vt_create_h26x_encode_format(device, &state->video, 0, 0, 0, &state->format);
    }
    if (result == VK_SUCCESS) result = garnet_vt_create_commands(device, &state->commands);
    if (result == VK_SUCCESS) result = garnet_vt_create_dpb(device, &state->profile.info, state->extent, dpb, 2, true, &state->dpb);
    if (result == VK_SUCCESS)
        result = garnet_vt_create_bitstream(device, &state->video, &state->profile.info, 32u << 20, &state->bitstream);
    if (result == VK_SUCCESS) result = garnet_vt_create_encode_feedback(device, &state->profile.info, &state->feedback);
    if (result == VK_SUCCESS) state->inputFormat = input;
    else destroy_encode_resources(state);
    return result;
}

static OSStatus encode_frame(CMBaseObjectRef object, encoder_frame frame, CVImageBufferRef image, CMTime pts, CMTime duration,
                             CFDictionaryRef properties, VTEncodeInfoFlags *info) {
    struct encoder *state = *encoder_storage(object);
    if (!state->output || !frame || !image || !CMTIME_IS_NUMERIC(pts)) return kVTParameterErr;
    if (!garnet_vt_video_allowed()) return kVTVideoEncoderNotAvailableNowErr;
    const OSType pixel = CVPixelBufferGetPixelFormatType(image);
    uint32_t depth;
    const VkFormat input = garnet_vt_encode_surface_format(pixel, &depth);
    if (input == VK_FORMAT_UNDEFINED) return kVTParameterErr;
    struct garnet_vt_surface surface;
    if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(image), &surface) || surface.layout.width != state->extent.width ||
        surface.layout.height != state->extent.height || surface.layout.format != input) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    if (state->poisoned || state->emitting) {
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    const struct garnet_video_device *device = &state->owner.handles;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    VkResult result = VK_SUCCESS;
    if (!state->video.handle) result = create_encode_session(state, input, depth, duration);
    else if (state->inputFormat != surface.layout.format) result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (result == VK_SUCCESS) result = garnet_vt_begin_commands(device, &state->commands);
    if (result == VK_SUCCESS && !state->av1Reference.valid && !state->hevcReference.valid && !state->reference.valid)
        result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
    if (result == VK_SUCCESS)
        result = garnet_vt_prepare_pooled_surface(device, &state->imports, &state->inputPool, &surface,
                                                  (VkExtent2D){surface.layout.width, surface.layout.height},
                                                  &state->profile.info, state->commands.video, state->commands.transfer,
                                                  false, &state->picture);
    struct garnet_vt_h264_encode_state pending;
    struct garnet_vt_h265_encode_state hevcPending;
    struct garnet_vt_av1_encode_state av1Pending;
    const void *forceKey = properties ? CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame) : NULL;
    if (result == VK_SUCCESS) {
        PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)device->getDeviceProcAddr(device->device, "vkResetQueryPool");
        reset(device->device, state->feedback, 0, 1);
        if (av1)
            result = garnet_vt_record_av1_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->av1Reference, forceKey == kCFBooleanTrue,
                state->padded, state->qp, &state->rate, state->feedback, &av1Pending);
        else if (hevc)
            result = garnet_vt_record_h265_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->hevcReference, forceKey == kCFBooleanTrue,
                state->qp, &state->rate, state->feedback, &hevcPending);
        else
            result = garnet_vt_record_h264_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->reference, forceKey == kCFBooleanTrue,
                state->qp, &state->rate, state->feedback, &pending);
    }
    if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
    bool submitted = false;
    if (result == VK_SUCCESS) {
        result = garnet_vt_submit_frame(device, &state->picture.frame, state->commands.video, state->commands.timeline,
                                        state->commands.nextSignal);
        state->commands.nextSignal += 2;
        submitted = true;
    }
    const VkResult retired = garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull);
    if (retired != VK_SUCCESS) state->quarantinedPixel = CVPixelBufferRetain(image);
    CMSampleBufferRef sample = NULL;
    if (result == VK_SUCCESS && retired == VK_SUCCESS) {
        const VkVideoEncodeInfoKHR region = { .dstBuffer = state->bitstream.buffer, .dstBufferRange = state->bitstream.bytes };
        const uint8_t *payload;
        size_t bytes;
        result = garnet_vt_read_encode_feedback(device, state->feedback, &region, &state->bitstream, &payload, &bytes);
        if (result == VK_SUCCESS) {
            const CMSampleTimingInfo timing = { .duration = duration, .presentationTimeStamp = pts, .decodeTimeStamp = kCMTimeInvalid };
            const bool sync = av1 ? av1Pending.reference.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY :
                hevc ? hevcPending.reference.PicOrderCntVal == 0 : pending.reference.FrameNum == 0;
            result = garnet_vt_create_encoded_sample(state->format, payload, bytes, &timing, sync, &sample);
        }
    }
    if (submitted && (result != VK_SUCCESS || retired != VK_SUCCESS)) state->poisoned = true;
    const encoder_session output = state->output;
    state->emitting = sample != NULL;
    if (sample) CFRetain((CFTypeRef)object);
    pthread_mutex_unlock(&state->lock);
    if (!sample) return result == VK_ERROR_FORMAT_NOT_SUPPORTED ? kVTParameterErr : kVTVideoEncoderMalfunctionErr;
    if (info) *info = 0;
    const OSStatus status = emit_encoded(output, frame, noErr, 0, sample);
    CFRelease(sample);
    pthread_mutex_lock(&state->lock);
    if (status) state->poisoned = true;
    else if (av1) state->av1Reference = av1Pending;
    else if (hevc) state->hevcReference = hevcPending;
    else state->reference = pending;
    state->emitting = false;
    pthread_mutex_unlock(&state->lock);
    CFRelease((CFTypeRef)object);
    return status;
}

static OSStatus complete_encoder(CMBaseObjectRef object, CMTime time) {
    (void)time;
    struct encoder *state = *encoder_storage(object);
    pthread_mutex_lock(&state->lock);
    const OSStatus status = state->poisoned ? kVTVideoEncoderMalfunctionErr : noErr;
    pthread_mutex_unlock(&state->lock);
    return status;
}

static OSStatus encoder_properties(CMBaseObjectRef object, CFDictionaryRef *properties) {
    (void)object;
    const void *keys[] = { kVTCompressionPropertyKey_AverageBitRate, kVTCompressionPropertyKey_DataRateLimits,
        kVTCompressionPropertyKey_RealTime, kVTCompressionPropertyKey_AllowFrameReordering, kVTCompressionPropertyKey_ExpectedFrameRate,
        kVTCompressionPropertyKey_ProfileLevel, kVTVideoEncoderSpecification_EnableLowLatencyRateControl };
    const void *entryKeys[] = { kVTPropertyReadWriteStatusKey };
    const void *entryValues[] = { kVTPropertyReadWriteStatus_ReadWrite };
    CFDictionaryRef entry = CFDictionaryCreate(NULL, entryKeys, entryValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    if (!entry) return kVTAllocationFailedErr;
    const void *values[] = { entry, entry, entry, entry, entry, entry, entry };
    *properties = CFDictionaryCreate(NULL, keys, values, sizeof(keys) / sizeof(keys[0]), &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    CFRelease(entry);
    return *properties ? noErr : kVTAllocationFailedErr;
}

#pragma pack(push, 4)
struct encoder_class {
    CMBaseClassVersion version;
    OSStatus (*start)(CMBaseObjectRef, encoder_session, CMVideoDimensions);
    OSStatus (*encode)(CMBaseObjectRef, encoder_frame, CVImageBufferRef, CMTime, CMTime, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*complete)(CMBaseObjectRef, CMTime);
    OSStatus (*properties)(CMBaseObjectRef, CFDictionaryRef *);
    void *reserved[8];
};
#pragma pack(pop)

_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    CMBaseClass value;
} baseClass = { .value = { .version = 1, .derivedStorageSize = sizeof(struct encoder *), .finalize = finalize_encoder,
                          .copyProperty = copy_encoder_property, .setProperty = set_encoder_property } };
_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    struct encoder_class value;
} encoderClass = { .value = {
    .version = 1, .start = start_encoder, .encode = encode_frame, .complete = complete_encoder, .properties = encoder_properties } };
static const struct { CMBaseVTable base; const struct encoder_class *encoder; } encoderTable = {
    .base.baseClass = &baseClass.value, .encoder = &encoderClass.value };

static bool supports_encoder(const struct garnet_video_device *device, FourCharCode codec) {
    VkVideoEncodeH264CapabilitiesKHR avc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR hevc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = codec == kCMVideoCodecType_AV1 ? (void *)&av1 : codec == kCMVideoCodecType_HEVC ? (void *)&hevc : (void *)&avc };
    VkVideoCapabilitiesKHR caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &encode };
    struct garnet_vt_profile profile;
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    return query && garnet_vt_init_profile(&profile, codec, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        8, STD_VIDEO_H264_PROFILE_IDC_HIGH, false) == VK_SUCCESS && query(device->physicalDevice, &profile.info, &caps) == VK_SUCCESS &&
        caps.maxDpbSlots >= 2 && caps.maxActiveReferencePictures >= 1;
}

static OSStatus create_encoder(FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *object) {
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_AV1) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    struct encoder *state = calloc(1, sizeof(*state));
    if (!state) return kVTAllocationFailedErr;
    state->codec = codec;
    OSStatus status = kVTAllocationFailedErr;
    if (pthread_mutex_init(&state->lock, NULL)) goto release_state;
    if (pthread_mutex_init(&state->imports.lock, NULL)) goto release_lock;
    state->properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!state->properties) goto release_import_lock;
    status = kVTVideoEncoderNotAvailableNowErr;
    if (garnet_vt_acquire_device(&state->owner, NULL, NULL, VK_QUEUE_VIDEO_ENCODE_BIT_KHR, true) != VK_SUCCESS) goto release_properties;
    const struct garnet_video_device *device = &state->owner.handles;
    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host };
    if (query) query(device->physicalDevice, &properties);
    if (supports_encoder(device, codec) && garnet_vt_import_size(1, host.minImportedHostPointerAlignment) &&
        device->getDeviceProcAddr(device->device, "vkDestroyQueryPool")) {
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
        status = CMDerivedObjectCreate(allocator, &encoderTable.base, encoder_class_id(), object);
        if (!status) {
            *encoder_storage(*object) = state;
            return noErr;
        }
    }
    garnet_vt_close_device(&state->owner);
release_properties:
    CFRelease(state->properties);
release_import_lock:
    pthread_mutex_destroy(&state->imports.lock);
release_lock:
    pthread_mutex_destroy(&state->lock);
release_state:
    free(state);
    return status;
}

__attribute__((visibility("default")))
OSStatus garnet_vt_register_encoders_v1(void) {
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    if (!garnet_vt_videotoolbox_loaded()) return noErr;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool registered[3];
    pthread_mutex_lock(&lock);
    OSStatus status = noErr;
    if (!registered[0] || !registered[1] || !registered[2]) {
        OSStatus (*registerEncoder)(FourCharCode, CFDictionaryRef, encoder_factory) =
            (OSStatus (*)(FourCharCode, CFDictionaryRef, encoder_factory))dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
        if (!encoder_class_id) encoder_class_id = (CMBaseClassID (*)(void))dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
        if (!emit_encoded) emit_encoded = (OSStatus (*)(encoder_session, encoder_frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef))
            dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
        if (!set_pixel_attributes)
            set_pixel_attributes = (OSStatus (*)(encoder_session, CFDictionaryRef))dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
        const CFStringRef *hardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_IsHardwareAccelerated");
        status = kVTVideoEncoderNotAvailableNowErr;
        if (registerEncoder && encoder_class_id && emit_encoded && set_pixel_attributes && hardware && *hardware) {
            const int score = 1000;
            const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), CFSTR("VTRating"), *hardware };
            CFNumberRef rating = CFNumberCreate(NULL, kCFNumberIntType, &score);
            const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_AV1 };
            const CFStringRef names[] = { CFSTR("Garnet H.264"), CFSTR("Garnet HEVC"), CFSTR("Garnet AV1") };
            for (size_t index = 0; index < sizeof(codecs) / sizeof(codecs[0]); ++index) {
                if (registered[index]) continue;
                const void *values[] = { encoder_identifier(codecs[index]), names[index], rating, kCFBooleanTrue };
                CFDictionaryRef info = rating ? CFDictionaryCreate(NULL, keys, values, sizeof(keys) / sizeof(keys[0]), &kCFTypeDictionaryKeyCallBacks,
                    &kCFTypeDictionaryValueCallBacks) : NULL;
                const OSStatus result = info ? registerEncoder(codecs[index], info, create_encoder) : kVTAllocationFailedErr;
                if (info) CFRelease(info);
                registered[index] = result == noErr;
                if (status) status = result;
            }
            if (rating) CFRelease(rating);
        }
    }
    pthread_mutex_unlock(&lock);
    return status;
}
