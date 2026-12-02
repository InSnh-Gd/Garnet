#include "garnet_vt_device.h"
#include "garnet_vt_av1_encode.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_images.h"
#include "garnet_vt_iosurface.h"
#include "garnet_vt_rate.h"
#include "garnet_vt_reorder.h"
#include "garnet_vt_sample.h"
#include "spi/CMBaseObjectSPI.h"

#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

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
    VkVideoEncodeCapabilitiesKHR encodeCaps;
    struct garnet_vt_rate_control rate;
    struct garnet_vt_rate_control appliedRate;
    struct garnet_vt_h264_encode_state reference;
    struct garnet_vt_h265_encode_state hevcReference;
    struct garnet_vt_av1_encode_state av1Reference;
    struct garnet_vt_reorder_queue reorder;
    StdVideoEncodeH264ReferenceInfo h264Slots[GARNET_VT_REORDER_DPB_SLOTS];
    StdVideoEncodeH265ReferenceInfo hevcSlots[GARNET_VT_REORDER_DPB_SLOTS];
    StdVideoEncodeAV1ReferenceInfo av1Slots[GARNET_VT_REORDER_DPB_SLOTS];
    uint32_t dpbSlots;
    bool dpbInitialized;
    bool sessionInitialized;
    uint8_t *av1AltrefObu;
    size_t av1AltrefObuSize;
    size_t av1AltrefObuCap;
    struct garnet_vt_dpb_image dpb;
    struct garnet_vt_output_pool inputPool;
    struct garnet_vt_import_device imports;
    struct garnet_vt_surface_image picture;
    struct garnet_vt_bitstream bitstream;
    struct garnet_vt_commands commands;
    VkQueryPool feedback;
    VkExtent2D extent;
    VkExtent2D codedExtent;
    VkFormat inputFormat;
    CMTime frameDuration;
    CMTime lastKeyPts;
    uint32_t framesSinceKey;
    uint32_t maxKeyInterval;
    double maxKeyDurationSec;
    double quality;
    int64_t maxFrameDelayCount;
    int32_t minQp, maxQp;
    int32_t qp;
    FourCharCode codec;
    bool hasQuality;
    bool hasMaxFrameDelay;
    bool hasLastKeyPts;
    bool fullRange;
    bool emitting;
    bool padded;
    encoder_session output;
    CMVideoFormatDescriptionRef format;
    CFMutableDictionaryRef properties;
    CVPixelBufferRef stagingPixel;
    CVPixelBufferRef quarantinedPixel;
    pthread_mutex_t lock;
    pthread_cond_t emitCond;
    pthread_t emitThread;
    bool poisoned;
};

static bool query_encoder_capabilities(const struct garnet_video_device *device, FourCharCode codec,
                                       VkVideoCapabilitiesKHR *capsOut) {
    VkVideoEncodeH264CapabilitiesKHR avc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR };
    VkVideoEncodeH265CapabilitiesKHR hevc = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR };
    VkVideoEncodeAV1CapabilitiesKHR av1 = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR };
    VkVideoEncodeCapabilitiesKHR encode = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR,
        .pNext = codec == kCMVideoCodecType_AV1 ? (void *)&av1 : codec == kCMVideoCodecType_HEVC ? (void *)&hevc : (void *)&avc };
    VkVideoCapabilitiesKHR caps = { .sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, .pNext = &encode };
    struct garnet_vt_profile profile;
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR query = (PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    if (!query || garnet_vt_init_profile(&profile, codec, VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8,
                                         STD_VIDEO_H264_PROFILE_IDC_HIGH, false) != VK_SUCCESS ||
        query(device->physicalDevice, &profile.info, &caps) != VK_SUCCESS ||
        caps.maxDpbSlots < 2 || caps.maxActiveReferencePictures < 1)
        return false;
    if (capsOut) {
        caps.pNext = NULL;
        *capsOut = caps;
    }
    return true;
}

static struct encoder **encoder_storage(CMBaseObjectRef object) {
    return CMBaseObjectGetDerivedStorage(object);
}

static CFStringRef encoder_identifier(FourCharCode codec) {
    if (codec == kCMVideoCodecType_AV1) return CFSTR("org.garnet.vt.encoder.av1");
    return codec == kCMVideoCodecType_HEVC ? CFSTR("org.garnet.vt.encoder.hevc") : CFSTR("org.garnet.vt.encoder.avc");
}

static bool parse_expected_fps(CFTypeRef value, CMTime *out) {
    if (!value || !out || CFGetTypeID(value) != CFNumberGetTypeID()) return false;
    double fps = 0.0;
    int64_t durationValue = 0;
    int32_t timescale = 0;
    if (!CFNumberGetValue(value, kCFNumberDoubleType, &fps) ||
        !garnet_vt_fps_to_duration(fps, &durationValue, &timescale))
        return false;
    *out = CMTimeMake(durationValue, timescale);
    return true;
}

static bool parse_cf_profile_level(FourCharCode codec, uint32_t depth, CFTypeRef value,
                                   struct garnet_vt_profile_level *out) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    char text[64];
    if (!CFStringGetCString((CFStringRef)value, text, sizeof(text), kCFStringEncodingASCII)) return false;
    return garnet_vt_parse_profile_level(codec, depth, text, out);
}

static bool read_color_code_point(CFStringRef key, CFTypeRef value, uint8_t *codeOut) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    int32_t code = 0;
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries))
        code = CVColorPrimariesGetIntegerCodePointForString((CFStringRef)value);
    else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction))
        code = CVTransferFunctionGetIntegerCodePointForString((CFStringRef)value);
    else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix))
        code = CVYCbCrMatrixGetIntegerCodePointForString((CFStringRef)value);
    else
        return false;
    /* CoreVideo maps unrecognized strings to 2 (Unspecified); reject bogus tags fail-closed. */
    if (code <= 0 || code == 2 || code > 255) return false;
    if (codeOut) *codeOut = (uint8_t)code;
    return true;
}

static void release_pending_reorder(struct encoder *state) {
    for (uint32_t i = 0; i < state->reorder.pendingCount; ++i) {
        if (state->reorder.pending[i].image) {
            CVPixelBufferRelease((CVPixelBufferRef)state->reorder.pending[i].image);
            state->reorder.pending[i].image = NULL;
        }
    }
    state->reorder.pendingCount = 0;
    state->av1AltrefObuSize = 0;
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
    free(state->av1AltrefObu);
    state->av1AltrefObu = NULL;
    state->av1AltrefObuSize = 0;
    state->av1AltrefObuCap = 0;
    state->dpbInitialized = false;
    state->sessionInitialized = false;
}

static void finalize_encoder(CMBaseObjectRef object) {
    struct encoder *state = *encoder_storage(object);
    *encoder_storage(object) = NULL;
    if (!state || garnet_vt_retire_surface_image(&state->imports, &state->picture, 0) != VK_SUCCESS)
        return;
    release_pending_reorder(state);
    destroy_encode_resources(state);
    garnet_vt_import_purge(&state->imports);
    garnet_vt_close_device(&state->owner);
    if (state->stagingPixel) CVPixelBufferRelease(state->stagingPixel);
    if (state->quarantinedPixel) CVPixelBufferRelease(state->quarantinedPixel);
    CFRelease(state->properties);
    pthread_mutex_destroy(&state->imports.lock);
    pthread_cond_destroy(&state->emitCond);
    pthread_mutex_destroy(&state->lock);
    free(state);
}

static OSStatus start_encoder(CMBaseObjectRef object, encoder_session output, CMVideoDimensions dimensions) {
    struct encoder *state = *encoder_storage(object);
    if (!state || state->output || !output || dimensions.width <= 0 || dimensions.height <= 0)
        return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    VkVideoCapabilitiesKHR caps;
    const VkExtent2D extent = { (uint32_t)dimensions.width, (uint32_t)dimensions.height };
    VkExtent2D codedExtent = extent;
    if (!query_encoder_capabilities(&state->owner.handles, state->codec, &caps) ||
        !garnet_vt_encode_coded_extent(state->codec, extent, caps.minCodedExtent, caps.maxCodedExtent, &codedExtent))
        return kVTVideoEncoderNotAvailableNowErr;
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
    state->extent = extent;
    state->codedExtent = codedExtent;
    state->output = output;
    return noErr;
}

static void store_rate_property(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef value) {
    if (CFEqual(key, CFSTR("ConstantBitRate"))) {
        CFDictionaryRemoveValue(dict, kVTCompressionPropertyKey_AverageBitRate);
        CFDictionaryRemoveValue(dict, kVTCompressionPropertyKey_DataRateLimits);
    } else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate) ||
               CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        CFDictionaryRemoveValue(dict, CFSTR("ConstantBitRate"));
    }
    CFDictionarySetValue(dict, key, value);
}

static OSStatus set_encoder_property(CMBaseObjectRef object, CFStringRef key, CFTypeRef value) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !key || !value) return kVTParameterErr;
    if (CFEqual(key, kVTCompressionPropertyKey_EncoderID) ||
        CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder))
        return kVTPropertyReadOnlyErr;

    const bool isAvg = CFEqual(key, kVTCompressionPropertyKey_AverageBitRate);
    const bool isLimits = CFEqual(key, kVTCompressionPropertyKey_DataRateLimits);
    const bool isCbr = CFEqual(key, CFSTR("ConstantBitRate"));
    const bool isFps = CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate);
    const bool isMaxKey = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval);
    const bool isMaxKeyDur = CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration);
    const bool isQuality = CFEqual(key, kVTCompressionPropertyKey_Quality);
    const bool isRealTime = CFEqual(key, kVTCompressionPropertyKey_RealTime);
    const bool isReorder = CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering);
    const bool isProfile = CFEqual(key, kVTCompressionPropertyKey_ProfileLevel);
    const bool isLowLat = CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    const bool isMaxDelay = CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount);
    const bool isSpeed = CFEqual(key, CFSTR("PrioritizeEncodingSpeedOverQuality"));
    const bool isEntropy = CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode);
    const bool isColor = CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries) ||
                         CFEqual(key, kVTCompressionPropertyKey_TransferFunction) ||
                         CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix);

    if (isEntropy && state->codec != kCMVideoCodecType_H264) return kVTPropertyNotSupportedErr;
    if (!isAvg && !isLimits && !isCbr && !isFps && !isMaxKey && !isMaxKeyDur && !isQuality &&
        !isRealTime && !isReorder && !isProfile && !isLowLat && !isMaxDelay && !isSpeed &&
        !isEntropy && !isColor)
        return kVTPropertyNotSupportedErr;

    /* Validate AllowFrameReordering against supported B-frame codecs (H.264, HEVC, AV1). */
    if (isReorder) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;
        if (CFEqual(value, kCFBooleanTrue) && !garnet_vt_reorder_codec_supported(state->codec))
            return kVTParameterErr;
    }
    if ((isRealTime || isLowLat || isSpeed) && CFGetTypeID(value) != CFBooleanGetTypeID()) return kVTParameterErr;

    uint32_t maxKeyVal = 0;
    int64_t maxDelayVal = 0;
    double maxKeyDurVal = 0.0, qualityVal = 0.0;
    CMTime fpsDuration = kCMTimeInvalid;
    if (isAvg || isCbr) {
        int64_t bitrate = 0;
        if (!garnet_vt_read_exact_int64(value, &bitrate) || bitrate <= 0)
            return kVTParameterErr;
    } else if (isLimits) {
        if (!garnet_vt_validate_data_rate_limits(value, NULL, NULL)) return kVTParameterErr;
    } else if (isFps) {
        if (!parse_expected_fps(value, &fpsDuration)) return kVTParameterErr;
    } else if (isMaxKey) {
        int64_t interval = 0;
        if (!garnet_vt_read_exact_int64(value, &interval) || interval < 0 || interval > UINT32_MAX)
            return kVTParameterErr;
        maxKeyVal = (uint32_t)interval;
    } else if (isMaxDelay) {
        if (!garnet_vt_read_exact_int64(value, &maxDelayVal) || maxDelayVal < kVTUnlimitedFrameDelayCount)
            return kVTParameterErr;
    } else if (isMaxKeyDur) {
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &maxKeyDurVal) ||
            !isfinite(maxKeyDurVal) || maxKeyDurVal < 0.0)
            return kVTParameterErr;
    } else if (isQuality) {
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &qualityVal) ||
            !isfinite(qualityVal) || qualityVal < 0.0 || qualityVal > 1.0)
            return kVTParameterErr;
    } else if (isEntropy) {
        if (CFGetTypeID(value) != CFStringGetTypeID() ||
            (!CFEqual(value, kVTH264EntropyMode_CABAC) && !CFEqual(value, kVTH264EntropyMode_CAVLC)))
            return kVTParameterErr;
    } else if (isProfile) {
        struct garnet_vt_profile_level parsed;
        const bool ok8 = parse_cf_profile_level(state->codec, 8, value, &parsed);
        const bool ok10 = state->codec != kCMVideoCodecType_H264 &&
                          parse_cf_profile_level(state->codec, 10, value, &parsed);
        if (!ok8 && !ok10) return kVTParameterErr;
    } else if (isColor) {
        if (!read_color_code_point(key, value, NULL)) return kVTParameterErr;
    }

    pthread_mutex_lock(&state->lock);
    OSStatus status = noErr;
    if (!state->video.handle) {
        store_rate_property(state->properties, key, value);
        if (isMaxKey) state->maxKeyInterval = maxKeyVal;
        else if (isMaxKeyDur) state->maxKeyDurationSec = maxKeyDurVal;
        else if (isMaxDelay) {
            state->hasMaxFrameDelay = true;
            state->maxFrameDelayCount = maxDelayVal;
        } else if (isQuality) {
            state->hasQuality = true;
            state->quality = qualityVal;
        }
    } else if (isMaxKey) {
        CFDictionarySetValue(state->properties, key, value);
        state->maxKeyInterval = maxKeyVal;
    } else if (isMaxKeyDur) {
        CFDictionarySetValue(state->properties, key, value);
        state->maxKeyDurationSec = maxKeyDurVal;
    } else if (isQuality) {
        const int32_t nextQp = garnet_vt_quality_to_qp(qualityVal, state->minQp, state->maxQp);
        if (nextQp < 0) {
            status = kVTParameterErr;
        } else {
            CFDictionarySetValue(state->properties, key, value);
            state->hasQuality = true;
            state->quality = qualityVal;
            state->qp = nextQp;
        }
    } else if (isAvg || isLimits || isCbr || isFps) {
        CFMutableDictionaryRef candidate = CFDictionaryCreateMutableCopy(NULL, 0, state->properties);
        if (!candidate) {
            status = kVTAllocationFailedErr;
        } else {
            store_rate_property(candidate, key, value);
            const CMTime duration = isFps ? fpsDuration : state->frameDuration;
            struct garnet_vt_rate_control nextRate;
            bool reordering = false;
            if (garnet_vt_rate_from_properties(candidate, candidate, duration, &state->encodeCaps,
                                               &nextRate, &reordering) != VK_SUCCESS) {
                CFRelease(candidate);
                status = kVTParameterErr;
            } else {
                const bool modeChanged = nextRate.info.rateControlMode != state->appliedRate.info.rateControlMode;
                const bool needsUpdate = modeChanged ||
                    nextRate.info.rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
                CFRelease(state->properties);
                state->properties = candidate;
                state->frameDuration = duration;
                state->rate = nextRate;
                garnet_vt_rate_control_rebind(&state->rate);
                if (needsUpdate) {
                    state->rate.pendingUpdate = true;
                    state->rate.previousInfo = &state->appliedRate.info;
                }
            }
        }
    } else {
        status = kVTPropertyReadOnlyErr;
    }
    pthread_mutex_unlock(&state->lock);
    return status;
}

static OSStatus copy_encoder_property(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *out) {
    (void)allocator;
    struct encoder *state = *encoder_storage(object);
    if (!state || !key) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    CFTypeRef value = CFDictionaryGetValue(state->properties, key);
    if (CFEqual(key, kVTCompressionPropertyKey_EncoderID)) value = encoder_identifier(state->codec);
    else if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) value = kCFBooleanTrue;
    else if (!value && CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        const bool enabled = state->video.handle ? state->reorder.enabled
                                                 : garnet_vt_reorder_codec_supported(state->codec);
        value = enabled ? kCFBooleanTrue : kCFBooleanFalse;
    }
    if (value && out) *(CFTypeRef *)out = CFRetain(value);
    pthread_mutex_unlock(&state->lock);
    return value ? noErr : kVTPropertyNotSupportedErr;
}

static VkResult create_encode_session(struct encoder *state, VkFormat input, uint32_t depth, bool fullRange, CMTime duration) {
    const VkFormat nv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkFormat p010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    const bool rgb = input != nv12 && input != p010;
    const struct garnet_video_device *device = &state->owner.handles;
    if ((rgb && !device->encodeRgb) || (depth == 10 && !hevc && !av1)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const CFTypeRef profileLevel = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ProfileLevel);
    struct garnet_vt_profile_level parsedLevel = {
        .h264Profile = STD_VIDEO_H264_PROFILE_IDC_HIGH,
        .h264Level = STD_VIDEO_H264_LEVEL_IDC_INVALID,
        .h265Profile = depth == 10 ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN,
        .h265Level = STD_VIDEO_H265_LEVEL_IDC_INVALID,
        .av1Profile = STD_VIDEO_AV1_PROFILE_MAIN,
        .av1Level = STD_VIDEO_AV1_LEVEL_INVALID,
        .autoLevel = true,
    };
    if (profileLevel && !parse_cf_profile_level(state->codec, depth, profileLevel, &parsedLevel))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const StdVideoH264ProfileIdc profileId = av1 || hevc ? STD_VIDEO_H264_PROFILE_IDC_HIGH : parsedLevel.h264Profile;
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

    struct garnet_vt_encode_color color = {
        .fullRange = fullRange,
        .colorPrimaries = 2,
        .transferCharacteristics = 2,
        .matrixCoefficients = 2,
    };
    const CFTypeRef primariesVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ColorPrimaries);
    const CFTypeRef transferVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_TransferFunction);
    const CFTypeRef matrixVal = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_YCbCrMatrix);
    if (primariesVal) {
        if (!read_color_code_point(kVTCompressionPropertyKey_ColorPrimaries, primariesVal, &color.colorPrimaries))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        color.hasColorDescription = true;
    }
    if (transferVal) {
        if (!read_color_code_point(kVTCompressionPropertyKey_TransferFunction, transferVal, &color.transferCharacteristics))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        color.hasColorDescription = true;
    }
    if (matrixVal) {
        if (!read_color_code_point(kVTCompressionPropertyKey_YCbCrMatrix, matrixVal, &color.matrixCoefficients))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        color.hasColorDescription = true;
    }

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
    VkVideoEncodeRgbModelConversionFlagBitsVALVE rgbModel = VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    if (rgb && !garnet_vt_select_rgb_model(rgbCaps.rgbModels, &color.matrixCoefficients, &rgbModel))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    const VkVideoEncodeSessionRgbConversionCreateInfoVALVE conversion = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_RGB_CONVERSION_CREATE_INFO_VALVE,
        .rgbModel = rgbModel,
        .rgbRange = VK_VIDEO_ENCODE_RGB_RANGE_COMPRESSION_NARROW_RANGE_BIT_VALVE,
        .xChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE,
        .yChromaOffset = VK_VIDEO_ENCODE_RGB_CHROMA_OFFSET_COSITED_EVEN_BIT_VALVE };
    const VkExtent2D coded = (state->codedExtent.width && state->codedExtent.height) ? state->codedExtent : state->extent;
    if (av1) {
        const VkExtent2D align = av1Caps.codedPictureAlignment;
        if (!av1Caps.maxSingleReferenceCount || !(av1Caps.singleReferenceNameMask & 1u) || !av1Caps.maxOperatingPoints ||
            av1Caps.requiresGopRemainingFrames || av1Caps.maxQIndex > 255 || av1Caps.minQIndex > av1Caps.maxQIndex ||
            !align.width || !align.height) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->padded = coded.width % align.width || coded.height % align.height ||
                        coded.width != state->extent.width || coded.height != state->extent.height;
        state->minQp = (int32_t)av1Caps.minQIndex;
        state->maxQp = (int32_t)av1Caps.maxQIndex;
        state->qp = state->hasQuality ? garnet_vt_quality_to_qp(state->quality, state->minQp, state->maxQp)
                                      : (state->minQp > 128 ? state->minQp : state->maxQp < 128 ? state->maxQp : 128);
    } else {
        const int minQp = hevc ? h265.minQp : avc.minQp, maxQp = hevc ? h265.maxQp : avc.maxQp;
        if (!(hevc ? h265.maxPPictureL0ReferenceCount && h265.maxSliceSegmentCount : avc.maxPPictureL0ReferenceCount && avc.maxSliceCount) ||
            minQp < 0 || maxQp > 51 || minQp > maxQp) return VK_ERROR_FEATURE_NOT_PRESENT;
        state->minQp = minQp;
        state->maxQp = maxQp;
        state->qp = state->hasQuality ? garnet_vt_quality_to_qp(state->quality, state->minQp, state->maxQp)
                                      : (minQp > 24 ? minQp : maxQp < 24 ? maxQp : 24);
    }
    if (state->qp < 0) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    const CFTypeRef frameRate = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_ExpectedFrameRate);
    if (frameRate) {
        if (!parse_expected_fps(frameRate, &duration)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    } else if (!CMTIME_IS_NUMERIC(duration) || duration.value <= 0 || duration.timescale <= 0) {
        duration = CMTimeMake(1, 30);
    }
    bool reordering;
    result = garnet_vt_rate_from_properties(state->properties, state->properties, duration, &encode, &state->rate, &reordering);
    if (result != VK_SUCCESS) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    garnet_vt_rate_control_rebind(&state->rate);
    state->appliedRate = state->rate;
    garnet_vt_rate_control_rebind(&state->appliedRate);
    state->encodeCaps = encode;
    state->encodeCaps.pNext = NULL;
    state->frameDuration = duration;

    const bool allowReorder =
        garnet_vt_reorder_codec_supported(state->codec) &&
        reordering &&
        realTime != kCFBooleanTrue &&
        lowLatency != kCFBooleanTrue &&
        (!state->hasMaxFrameDelay || state->maxFrameDelayCount < 0 || state->maxFrameDelayCount >= 2) &&
        caps.maxDpbSlots >= 3u &&
        caps.maxActiveReferencePictures >= 2u &&
        (av1
            ? (av1Caps.maxBidirectionalCompoundReferenceCount >= 2u &&
               (av1Caps.bidirectionalCompoundReferenceNameMask & (1u | (1u << 6))) == (1u | (1u << 6)))
            : hevc
                ? (h265.maxBPictureL0ReferenceCount >= 1u &&
                   h265.maxL1ReferenceCount >= 1u)
                : (profileId != STD_VIDEO_H264_PROFILE_IDC_BASELINE &&
                   avc.maxBPictureL0ReferenceCount >= 1u &&
                   avc.maxL1ReferenceCount >= 1u));
    uint32_t maxB = 0u;
    if (allowReorder) {
        if (state->hasMaxFrameDelay && state->maxFrameDelayCount == 2) {
            maxB = 1u;
        } else if (!av1 && caps.maxDpbSlots >= GARNET_VT_REORDER_DPB_SLOTS &&
                   (!state->hasMaxFrameDelay || state->maxFrameDelayCount < 0 || state->maxFrameDelayCount >= 4) &&
                   (!hevc || h265.maxSubLayerCount >= 3u)) {
            maxB = GARNET_VT_REORDER_MAX_B;
        } else {
            maxB = 2u;
        }
    }
    if (!garnet_vt_reorder_init(&state->reorder, state->codec, maxB))
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t dpbSlots = garnet_vt_reorder_dpb_slots_for_max_b(state->reorder.maxBFrames);
    const uint32_t maxActiveRefs = state->reorder.enabled ? 2u : 1u;

    struct garnet_vt_h264_encoder parameters;
    struct garnet_vt_h265_encoder hevcParameters;
    struct garnet_vt_av1_encoder av1Parameters;
    const void *codecParameters;
    StdVideoAV1Level av1Level = av1Caps.maxLevel;
    if (av1) {
        if (!parsedLevel.autoLevel) {
            if (parsedLevel.av1Level > av1Caps.maxLevel) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            av1Level = parsedLevel.av1Level;
        }
        result = garnet_vt_av1_encode_parameters_ex(&av1Parameters, coded, depth, av1Level, &color);
        codecParameters = &av1Parameters.info;
    } else if (hevc) {
        StdVideoH265LevelIdc hevcLevel = h265.maxLevelIdc;
        if (!parsedLevel.autoLevel) {
            if (parsedLevel.h265Level > h265.maxLevelIdc) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            hevcLevel = parsedLevel.h265Level;
        }
        const uint8_t hevcMaxReorder = state->reorder.enabled
            ? (uint8_t)(state->reorder.maxBFrames >= 3u ? 2u : 1u)
            : 0u;
        const uint8_t hevcSubLayers = state->reorder.enabled
            ? (uint8_t)(state->reorder.maxBFrames >= 3u ? 3u : 2u)
            : 1u;
        result = garnet_vt_h265_encode_parameters_gop(&hevcParameters, coded, state->extent, depth, hevcLevel,
                                                      (uint8_t)dpbSlots, hevcMaxReorder, hevcSubLayers, &color);
        codecParameters = &hevcParameters.info;
    } else {
        StdVideoH264LevelIdc h264Level = avc.maxLevelIdc;
        if (!parsedLevel.autoLevel) {
            if (parsedLevel.h264Level > avc.maxLevelIdc) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
            h264Level = parsedLevel.h264Level;
        }
        const CFTypeRef entropy = CFDictionaryGetValue(state->properties, kVTCompressionPropertyKey_H264EntropyMode);
        const bool cabac = entropy ? CFEqual(entropy, kVTH264EntropyMode_CABAC)
                                   : (profileId != STD_VIDEO_H264_PROFILE_IDC_BASELINE);
        result = garnet_vt_h264_encode_parameters_cropped(&parameters, coded, state->extent, profileId, h264Level, cabac,
                                                          parsedLevel.h264Constrained,
                                                          state->reorder.enabled ? 2u : 1u, &color);
        codecParameters = &parameters.info;
    }
    if (result != VK_SUCCESS) return result;
    const VkFormat dpb = depth == 10 ? p010 : nv12;
    const VkVideoSessionCreateInfoKHR session = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .pNext = rgb ? &conversion : NULL, .queueFamilyIndex = device->videoFamily, .pVideoProfile = &state->profile.info,
        .maxCodedExtent = coded, .pictureFormat = input, .referencePictureFormat = dpb,
        .maxDpbSlots = dpbSlots, .maxActiveReferencePictures = maxActiveRefs };
    result = garnet_vt_create_session(device, &session, codecParameters, &state->video);
    if (result == VK_SUCCESS) {
        if (av1) result = garnet_vt_create_av1_encode_format(device, &state->video, state->extent, depth, av1Level, &state->format);
        else result = garnet_vt_create_h26x_encode_format(device, &state->video, 0, 0, 0, &state->format);
    }
    if (result == VK_SUCCESS) result = garnet_vt_create_commands(device, &state->commands);
    if (result == VK_SUCCESS) result = garnet_vt_create_dpb(device, &state->profile.info, coded, dpb, dpbSlots, true, &state->dpb);
    if (result == VK_SUCCESS)
        result = garnet_vt_create_bitstream(device, &state->video, &state->profile.info, 32u << 20, &state->bitstream);
    if (result == VK_SUCCESS) result = garnet_vt_create_encode_feedback(device, &state->profile.info, &state->feedback);
    if (result == VK_SUCCESS) {
        state->dpbSlots = dpbSlots;
        state->dpbInitialized = false;
        state->sessionInitialized = false;
        state->inputFormat = input;
        state->fullRange = fullRange;
    } else {
        destroy_encode_resources(state);
    }
    return result;
}

static OSStatus encode_error_status(VkResult result, bool malfunction) {
    if (malfunction) return kVTVideoEncoderMalfunctionErr;
    switch (result) {
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
    case VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR:
    case VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR:
    case VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR:
        return kVTParameterErr;
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return kVTAllocationFailedErr;
    default:
        return kVTVideoEncoderMalfunctionErr;
    }
}

static bool describe_encode_pixel(struct encoder *state, CVPixelBufferRef image, OSType pixel, VkFormat input,
                                  struct garnet_vt_surface *surface, CVPixelBufferRef *activePixelOut) {
    CVPixelBufferRef activePixel = image;
    IOSurfaceRef io = CVPixelBufferGetIOSurface(image);
    bool described = false;
    if (io) {
        described = garnet_vt_describe_iosurface(io, surface) &&
                    surface->layout.width == state->extent.width &&
                    surface->layout.height == state->extent.height &&
                    surface->layout.format == input;
    }
    if (!described) {
        described = garnet_vt_stage_pixel_buffer(image, &state->stagingPixel, state->extent.width,
                                                 state->extent.height, pixel, surface);
        activePixel = state->stagingPixel;
    }
    if (activePixelOut) *activePixelOut = activePixel;
    return described;
}

static bool store_av1_altref_obu(struct encoder *state, const uint8_t *payload, size_t bytes) {
    if (!payload || !bytes) return false;
    if (bytes > state->av1AltrefObuCap) {
        uint8_t *buf = realloc(state->av1AltrefObu, bytes);
        if (!buf) return false;
        state->av1AltrefObu = buf;
        state->av1AltrefObuCap = bytes;
    }
    memcpy(state->av1AltrefObu, payload, bytes);
    state->av1AltrefObuSize = bytes;
    return true;
}

/* Called with state->lock held, !state->emitting, !state->poisoned; returns with state->lock unlocked. */
static OSStatus run_reorder_jobs(CMBaseObjectRef object, struct encoder *state,
                                 struct garnet_vt_reorder_job *jobs, uint32_t jobCount) {
    const struct garnet_video_device *device = &state->owner.handles;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const encoder_session output = state->output;
    state->emitting = true;
    state->emitThread = pthread_self();
    CFRetain((CFTypeRef)object);

    OSStatus status = noErr;
    for (uint32_t i = 0; i < jobCount; ++i) {
        struct garnet_vt_reorder_job *job = &jobs[i];
        const CMTime jobPts = CMTimeMake(job->input.pts.value, job->input.pts.timescale);
        const CMTime jobDur = job->input.duration.timescale > 0
            ? CMTimeMake(job->input.duration.value, job->input.duration.timescale)
            : state->frameDuration;

        if (job->av1EmitShowExisting) {
            uint8_t obu[3];
            const size_t obuBytes = garnet_vt_av1_write_show_existing_obu(job->showExistingMapIdx, obu);
            const CMSampleTimingInfo timing = {
                .duration = jobDur,
                .presentationTimeStamp = jobPts,
                .decodeTimeStamp = kCMTimeInvalid,
            };
            CMSampleBufferRef sample = NULL;
            const VkResult sampleRes = garnet_vt_create_encoded_sample(state->format, obu, obuBytes, &timing, false, &sample);
            if (sampleRes != VK_SUCCESS || !sample) {
                state->poisoned = true;
                status = encode_error_status(sampleRes, true);
                break;
            }
            pthread_mutex_unlock(&state->lock);
            const OSStatus emitStatus = emit_encoded(output, (encoder_frame)job->input.frame, noErr, 0, sample);
            CFRelease(sample);
            pthread_mutex_lock(&state->lock);
            if (emitStatus) {
                state->poisoned = true;
                status = emitStatus;
                break;
            }
            ++state->framesSinceKey;
            continue;
        }

        CVPixelBufferRef jobPixel = (CVPixelBufferRef)job->input.image;
        if (!jobPixel) {
            state->poisoned = true;
            status = kVTVideoEncoderMalfunctionErr;
            break;
        }
        const OSType pixel = CVPixelBufferGetPixelFormatType(jobPixel);
        struct garnet_vt_surface surface;
        CVPixelBufferRef activePixel = NULL;
        if (!describe_encode_pixel(state, jobPixel, pixel, state->inputFormat, &surface, &activePixel)) {
            CVPixelBufferRelease(jobPixel);
            job->input.image = NULL;
            state->poisoned = true;
            status = kVTParameterErr;
            break;
        }

        VkResult result = garnet_vt_begin_commands(device, &state->commands);
        if (result == VK_SUCCESS && !state->dpbInitialized)
            result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
        if (result == VK_SUCCESS)
            result = garnet_vt_prepare_pooled_surface(device, &state->imports, &state->inputPool, &surface,
                                                      state->codedExtent, &state->profile.info,
                                                      state->commands.video, state->commands.transfer,
                                                      false, &state->picture);

        const bool pendingReset = state->rate.pendingUpdate &&
            (!state->rate.previousInfo ||
             state->rate.previousInfo->rateControlMode != state->rate.info.rateControlMode ||
             state->rate.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
        const struct garnet_vt_rate_control *jobRate =
            (pendingReset && job->picType != GARNET_VT_ENC_PIC_IDR) ? &state->appliedRate : &state->rate;

        StdVideoEncodeH264ReferenceInfo h264Out = {0};
        StdVideoEncodeH265ReferenceInfo hevcOut = {0};
        StdVideoEncodeAV1ReferenceInfo av1Out = {0};
        if (result == VK_SUCCESS) {
            PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)device->getDeviceProcAddr(device->device, "vkResetQueryPool");
            reset(device->device, state->feedback, 0, 1);
            if (av1) {
                const struct garnet_vt_av1_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .keyframe = job->picType == GARNET_VT_ENC_PIC_IDR,
                    .showFrame = !job->av1HiddenAltref,
                    .showableFrame = job->av1HiddenAltref,
                    .isReference = job->isReference,
                    .orderHint = (uint8_t)(job->displayOrder & 0xFFu),
                    .displayExtent = state->extent,
                    .padded = state->padded,
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->av1Slots,
                };
                result = garnet_vt_record_av1_encode_pic(device, &state->video, state->commands.video, &state->bitstream,
                                                         &state->picture.resource, state->dpb.pictures, &pic,
                                                         (uint32_t)state->qp, jobRate, state->feedback, &av1Out);
            } else if (hevc) {
                const StdVideoH265PictureType picType =
                    job->picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H265_PICTURE_TYPE_IDR :
                    job->picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H265_PICTURE_TYPE_B :
                    STD_VIDEO_H265_PICTURE_TYPE_P;
                const struct garnet_vt_h265_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .pictureType = picType,
                    .isReference = job->isReference,
                    .temporalId = job->temporalId,
                    .poc = (int32_t)job->displayOrder,
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->hevcSlots,
                };
                result = garnet_vt_record_h265_encode_pic(device, &state->video, state->commands.video, &state->bitstream,
                                                          &state->picture.resource, state->dpb.pictures, &pic,
                                                          state->qp, jobRate, state->feedback, &hevcOut);
            } else {
                const StdVideoH264PictureType picType =
                    job->picType == GARNET_VT_ENC_PIC_IDR ? STD_VIDEO_H264_PICTURE_TYPE_IDR :
                    job->picType == GARNET_VT_ENC_PIC_B ? STD_VIDEO_H264_PICTURE_TYPE_B :
                    STD_VIDEO_H264_PICTURE_TYPE_P;
                const struct garnet_vt_h264_encode_pic pic = {
                    .dpbSlotCount = state->dpbSlots,
                    .setupSlot = job->setupSlot,
                    .l0Slot = job->l0Slot,
                    .l1Slot = job->l1Slot,
                    .pictureType = picType,
                    .isReference = job->isReference,
                    .frameNum = job->h264FrameNum,
                    .poc = (int32_t)(job->displayOrder * 2u),
                    .idrId = job->h264IdrId,
                    .initialized = state->sessionInitialized,
                    .dpbRefs = state->h264Slots,
                };
                result = garnet_vt_record_h264_encode_pic(device, &state->video, state->commands.video, &state->bitstream,
                                                          &state->picture.resource, state->dpb.pictures, &pic,
                                                          state->qp, jobRate, state->feedback, &h264Out);
            }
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
        if (retired != VK_SUCCESS) {
            if (state->quarantinedPixel) CVPixelBufferRelease(state->quarantinedPixel);
            state->quarantinedPixel = CVPixelBufferRetain(activePixel);
            if (activePixel == state->stagingPixel) {
                CVPixelBufferRelease(state->stagingPixel);
                state->stagingPixel = NULL;
            }
        }
        CVPixelBufferRelease(jobPixel);
        job->input.image = NULL;

        if (result != VK_SUCCESS || retired != VK_SUCCESS) {
            if (submitted) state->poisoned = true;
            status = encode_error_status(result, submitted || state->poisoned);
            break;
        }

        state->dpbInitialized = true;
        state->sessionInitialized = true;
        if (av1) state->av1Slots[job->setupSlot] = av1Out;
        else if (hevc) state->hevcSlots[job->setupSlot] = hevcOut;
        else state->h264Slots[job->setupSlot] = h264Out;
        if (jobRate == &state->rate) {
            state->appliedRate = state->rate;
            state->appliedRate.pendingUpdate = false;
            state->appliedRate.previousInfo = NULL;
            garnet_vt_rate_control_rebind(&state->appliedRate);
            state->rate.pendingUpdate = false;
            state->rate.previousInfo = NULL;
        }

        const VkVideoEncodeInfoKHR region = { .dstBuffer = state->bitstream.buffer, .dstBufferRange = state->bitstream.bytes };
        const uint8_t *payload = NULL;
        size_t bytes = 0;
        result = garnet_vt_read_encode_feedback(device, state->feedback, &region, &state->bitstream, &payload, &bytes);
        if (result != VK_SUCCESS) {
            state->poisoned = true;
            status = encode_error_status(result, true);
            break;
        }

        if (job->av1HiddenAltref) {
            if (!store_av1_altref_obu(state, payload, bytes)) {
                state->poisoned = true;
                status = kVTAllocationFailedErr;
                break;
            }
            continue;
        }

        uint8_t *combined = NULL;
        const uint8_t *sampleBytesPtr = payload;
        size_t sampleBytesLen = bytes;
        if (av1 && state->av1AltrefObuSize > 0) {
            const uint8_t *tail = payload;
            size_t tailLen = bytes;
            /* Avoid embedding a second OBU_TEMPORAL_DELIMITER inside the same Temporal Unit. */
            if (tailLen >= 2 && tail[0] == 0x12u && tail[1] == 0x00u) {
                tail += 2;
                tailLen -= 2;
            }
            combined = malloc(state->av1AltrefObuSize + tailLen);
            if (!combined) {
                state->poisoned = true;
                status = kVTAllocationFailedErr;
                break;
            }
            memcpy(combined, state->av1AltrefObu, state->av1AltrefObuSize);
            memcpy(combined + state->av1AltrefObuSize, tail, tailLen);
            sampleBytesPtr = combined;
            sampleBytesLen = state->av1AltrefObuSize + tailLen;
            state->av1AltrefObuSize = 0;
        }

        const CMTime jobDts = av1 ? kCMTimeInvalid : CMTimeMake(job->dts.value, job->dts.timescale);
        const CMSampleTimingInfo timing = {
            .duration = jobDur,
            .presentationTimeStamp = jobPts,
            .decodeTimeStamp = jobDts,
        };
        const bool sync = (job->picType == GARNET_VT_ENC_PIC_IDR);
        CMSampleBufferRef sample = NULL;
        result = garnet_vt_create_encoded_sample(state->format, sampleBytesPtr, sampleBytesLen, &timing, sync, &sample);
        free(combined);
        if (result != VK_SUCCESS || !sample) {
            state->poisoned = true;
            status = encode_error_status(result, true);
            break;
        }

        pthread_mutex_unlock(&state->lock);
        const OSStatus emitStatus = emit_encoded(output, (encoder_frame)job->input.frame, noErr, 0, sample);
        CFRelease(sample);
        pthread_mutex_lock(&state->lock);
        if (emitStatus) {
            state->poisoned = true;
            status = emitStatus;
            break;
        }
        if (sync) {
            state->framesSinceKey = 1;
            state->lastKeyPts = jobPts;
            state->hasLastKeyPts = true;
        } else {
            ++state->framesSinceKey;
        }
    }

    for (uint32_t j = 0; j < jobCount; ++j) {
        if (jobs[j].input.image) {
            CVPixelBufferRelease((CVPixelBufferRef)jobs[j].input.image);
            jobs[j].input.image = NULL;
        }
    }
    if (state->poisoned) release_pending_reorder(state);
    state->emitting = false;
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);
    CFRelease((CFTypeRef)object);
    return status;
}

static OSStatus encode_frame(CMBaseObjectRef object, encoder_frame frame, CVImageBufferRef image, CMTime pts, CMTime duration,
                             CFDictionaryRef properties, VTEncodeInfoFlags *info) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !state->output || !frame || !image || !CMTIME_IS_NUMERIC(pts)) return kVTParameterErr;
    if (!garnet_vt_video_allowed()) return kVTVideoEncoderNotAvailableNowErr;
    const OSType pixel = CVPixelBufferGetPixelFormatType(image);
    uint32_t depth = 0;
    bool fullRange = false;
    const VkFormat input = garnet_vt_encode_surface_format_range(pixel, &depth, &fullRange);
    if (input == VK_FORMAT_UNDEFINED) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    while (state->emitting) {
        if (pthread_equal(state->emitThread, pthread_self())) {
            pthread_mutex_unlock(&state->lock);
            return kVTVideoEncoderMalfunctionErr;
        }
        pthread_cond_wait(&state->emitCond, &state->lock);
    }
    if (state->poisoned) {
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (CVPixelBufferGetWidth(image) != state->extent.width ||
        CVPixelBufferGetHeight(image) != state->extent.height) {
        pthread_mutex_unlock(&state->lock);
        return kVTParameterErr;
    }
    const struct garnet_video_device *device = &state->owner.handles;
    const bool hevc = state->codec == kCMVideoCodecType_HEVC;
    const bool av1 = state->codec == kCMVideoCodecType_AV1;
    VkResult result = VK_SUCCESS;
    if (!state->video.handle) result = create_encode_session(state, input, depth, fullRange, duration);
    else if (state->inputFormat != input || state->fullRange != fullRange) result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (result != VK_SUCCESS) {
        pthread_mutex_unlock(&state->lock);
        return encode_error_status(result, false);
    }

    const void *forceKeyProp = properties ? CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame) : NULL;
    if (state->reorder.enabled) {
        const bool pendingReset = state->rate.pendingUpdate &&
            (!state->rate.previousInfo ||
             state->rate.previousInfo->rateControlMode != state->rate.info.rateControlMode ||
             state->rate.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR);
        const double elapsedSec = state->hasLastKeyPts ? CMTimeGetSeconds(CMTimeSubtract(pts, state->lastKeyPts)) : 0.0;
        const bool keyframe = pendingReset || garnet_vt_encode_should_keyframe(
            forceKeyProp == kCFBooleanTrue, state->reorder.hasAnchor,
            state->framesSinceKey + state->reorder.pendingCount,
            elapsedSec, state->maxKeyInterval, state->maxKeyDurationSec);
        const struct garnet_vt_reorder_input item = {
            .frame = (void *)frame,
            .image = (void *)CVPixelBufferRetain(image),
            .pts = { .value = pts.value, .timescale = pts.timescale },
            .duration = {
                .value = CMTIME_IS_NUMERIC(duration) ? duration.value : state->frameDuration.value,
                .timescale = CMTIME_IS_NUMERIC(duration) && duration.timescale > 0
                    ? duration.timescale : state->frameDuration.timescale,
            },
            .forceKey = keyframe,
        };
        struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t jobCount = 0;
        if (!garnet_vt_reorder_push(&state->reorder, &item, jobs, &jobCount)) {
            CVPixelBufferRelease(image);
            pthread_mutex_unlock(&state->lock);
            return kVTParameterErr;
        }
        if (jobCount == 0) {
            if (info) *info = kVTEncodeInfo_Asynchronous;
            pthread_mutex_unlock(&state->lock);
            return noErr;
        }
        if (info) *info = 0;
        return run_reorder_jobs(object, state, jobs, jobCount);
    }

    struct garnet_vt_surface surface;
    CVPixelBufferRef activePixel = NULL;
    if (!describe_encode_pixel(state, image, pixel, input, &surface, &activePixel)) {
        pthread_mutex_unlock(&state->lock);
        return kVTParameterErr;
    }
    result = garnet_vt_begin_commands(device, &state->commands);
    if (result == VK_SUCCESS && !state->dpbInitialized)
        result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
    if (result == VK_SUCCESS)
        result = garnet_vt_prepare_pooled_surface(device, &state->imports, &state->inputPool, &surface,
                                                  state->codedExtent,
                                                  &state->profile.info, state->commands.video, state->commands.transfer,
                                                  false, &state->picture);
    struct garnet_vt_h264_encode_state pending;
    struct garnet_vt_h265_encode_state hevcPending;
    struct garnet_vt_av1_encode_state av1Pending;
    const bool hasPrior = av1 ? state->av1Reference.valid : hevc ? state->hevcReference.valid : state->reference.valid;
    const double elapsedSec = state->hasLastKeyPts ? CMTimeGetSeconds(CMTimeSubtract(pts, state->lastKeyPts)) : 0.0;
    const bool keyframe = garnet_vt_encode_should_keyframe(
        forceKeyProp == kCFBooleanTrue, hasPrior, state->framesSinceKey,
        elapsedSec, state->maxKeyInterval, state->maxKeyDurationSec);
    if (result == VK_SUCCESS) {
        PFN_vkResetQueryPool reset = (PFN_vkResetQueryPool)device->getDeviceProcAddr(device->device, "vkResetQueryPool");
        reset(device->device, state->feedback, 0, 1);
        if (av1)
            result = garnet_vt_record_av1_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->av1Reference, keyframe,
                state->padded, state->qp, &state->rate, state->feedback, &av1Pending);
        else if (hevc)
            result = garnet_vt_record_h265_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->hevcReference, keyframe,
                state->qp, &state->rate, state->feedback, &hevcPending);
        else
            result = garnet_vt_record_h264_encode(device, &state->video, state->commands.video, &state->bitstream,
                &state->picture.resource, state->dpb.pictures, &state->reference, keyframe,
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
    if (retired != VK_SUCCESS) {
        state->quarantinedPixel = CVPixelBufferRetain(activePixel);
        if (activePixel == state->stagingPixel) {
            CVPixelBufferRelease(state->stagingPixel);
            state->stagingPixel = NULL;
        }
    }
    CMSampleBufferRef sample = NULL;
    bool sync = false;
    if (result == VK_SUCCESS && retired == VK_SUCCESS) {
        /* GPU command buffer retired: commit applied rate before unlocking for emit_encoded re-entrancy. */
        state->dpbInitialized = true;
        state->sessionInitialized = true;
        state->appliedRate = state->rate;
        state->appliedRate.pendingUpdate = false;
        state->appliedRate.previousInfo = NULL;
        garnet_vt_rate_control_rebind(&state->appliedRate);
        state->rate.pendingUpdate = false;
        state->rate.previousInfo = NULL;
        const VkVideoEncodeInfoKHR region = { .dstBuffer = state->bitstream.buffer, .dstBufferRange = state->bitstream.bytes };
        const uint8_t *payload;
        size_t bytes;
        result = garnet_vt_read_encode_feedback(device, state->feedback, &region, &state->bitstream, &payload, &bytes);
        if (result == VK_SUCCESS) {
            const CMSampleTimingInfo timing = { .duration = duration, .presentationTimeStamp = pts, .decodeTimeStamp = kCMTimeInvalid };
            sync = av1 ? av1Pending.reference.frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY :
                hevc ? hevcPending.reference.PicOrderCntVal == 0 : pending.reference.FrameNum == 0;
            result = garnet_vt_create_encoded_sample(state->format, payload, bytes, &timing, sync, &sample);
        }
    }
    if (submitted && (result != VK_SUCCESS || retired != VK_SUCCESS)) state->poisoned = true;
    const bool poisoned = state->poisoned;
    const encoder_session output = state->output;
    state->emitting = sample != NULL;
    if (sample) {
        state->emitThread = pthread_self();
        CFRetain((CFTypeRef)object);
    }
    pthread_mutex_unlock(&state->lock);
    if (!sample) return encode_error_status(result, submitted || poisoned);
    if (info) *info = 0;
    const OSStatus status = emit_encoded(output, frame, noErr, 0, sample);
    CFRelease(sample);
    pthread_mutex_lock(&state->lock);
    if (status) {
        state->poisoned = true;
    } else {
        if (av1) state->av1Reference = av1Pending;
        else if (hevc) state->hevcReference = hevcPending;
        else state->reference = pending;
        if (sync) {
            state->framesSinceKey = 1;
            state->lastKeyPts = pts;
            state->hasLastKeyPts = true;
        } else {
            ++state->framesSinceKey;
        }
    }
    state->emitting = false;
    pthread_cond_broadcast(&state->emitCond);
    pthread_mutex_unlock(&state->lock);
    CFRelease((CFTypeRef)object);
    return status;
}

static OSStatus complete_encoder(CMBaseObjectRef object, CMTime time) {
    (void)time;
    struct encoder *state = *encoder_storage(object);
    if (!state) return kVTParameterErr;
    pthread_mutex_lock(&state->lock);
    while (state->emitting && !pthread_equal(state->emitThread, pthread_self()))
        pthread_cond_wait(&state->emitCond, &state->lock);
    if (state->poisoned) {
        pthread_mutex_unlock(&state->lock);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (state->reorder.enabled && state->reorder.pendingCount > 0 && !state->emitting) {
        struct garnet_vt_reorder_job jobs[GARNET_VT_REORDER_MAX_EMIT];
        uint32_t jobCount = 0;
        garnet_vt_reorder_flush(&state->reorder, jobs, &jobCount);
        if (jobCount > 0)
            return run_reorder_jobs(object, state, jobs, jobCount);
    }
    pthread_mutex_unlock(&state->lock);
    return noErr;
}

static OSStatus encoder_properties(CMBaseObjectRef object, CFDictionaryRef *properties) {
    struct encoder *state = *encoder_storage(object);
    if (!state || !properties) return kVTParameterErr;
    *properties = NULL;
    pthread_mutex_lock(&state->lock);
    const bool started = state->video.handle != VK_NULL_HANDLE;
    const bool isH264 = state->codec == kCMVideoCodecType_H264;
    pthread_mutex_unlock(&state->lock);
    const void *rwKey[] = { kVTPropertyReadWriteStatusKey };
    const void *rwVal[] = { kVTPropertyReadWriteStatus_ReadWrite };
    const void *roVal[] = { kVTPropertyReadWriteStatus_ReadOnly };
    CFDictionaryRef rwEntry = CFDictionaryCreate(NULL, rwKey, rwVal, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef roEntry = CFDictionaryCreate(NULL, rwKey, roVal, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    if (!rwEntry || !roEntry) {
        if (rwEntry) CFRelease(rwEntry);
        if (roEntry) CFRelease(roEntry);
        return kVTAllocationFailedErr;
    }
    CFDictionaryRef createEntry = started ? roEntry : rwEntry;
    const void *keys[] = {
        kVTCompressionPropertyKey_AverageBitRate,
        kVTCompressionPropertyKey_DataRateLimits,
        CFSTR("ConstantBitRate"),
        kVTCompressionPropertyKey_ExpectedFrameRate,
        kVTCompressionPropertyKey_MaxKeyFrameInterval,
        kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
        kVTCompressionPropertyKey_Quality,
        kVTCompressionPropertyKey_EncoderID,
        kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
        kVTCompressionPropertyKey_RealTime,
        kVTCompressionPropertyKey_AllowFrameReordering,
        kVTCompressionPropertyKey_ProfileLevel,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
        kVTCompressionPropertyKey_MaxFrameDelayCount,
        CFSTR("PrioritizeEncodingSpeedOverQuality"),
        kVTCompressionPropertyKey_ColorPrimaries,
        kVTCompressionPropertyKey_TransferFunction,
        kVTCompressionPropertyKey_YCbCrMatrix,
        kVTCompressionPropertyKey_H264EntropyMode,
    };
    const void *values[] = {
        rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry, rwEntry,
        roEntry, roEntry,
        createEntry, createEntry, createEntry, createEntry, createEntry, createEntry, createEntry, createEntry,
        createEntry, createEntry,
    };
    _Static_assert(sizeof(keys) / sizeof(keys[0]) == sizeof(values) / sizeof(values[0]),
                   "encoder property keys and values must stay aligned");
    const size_t total = sizeof(keys) / sizeof(keys[0]);
    const size_t count = isH264 ? total : total - 1u;
    *properties = CFDictionaryCreate(NULL, keys, values, (CFIndex)count, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    CFRelease(rwEntry);
    CFRelease(roEntry);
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
    return query_encoder_capabilities(device, codec, NULL);
}

static OSStatus create_encoder(FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *object) {
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_AV1) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoEncoderNotAvailableNowErr;
    struct encoder *state = calloc(1, sizeof(*state));
    if (!state) return kVTAllocationFailedErr;
    state->codec = codec;
    OSStatus status = kVTAllocationFailedErr;
    if (pthread_mutex_init(&state->lock, NULL)) goto release_state;
    if (pthread_cond_init(&state->emitCond, NULL)) goto release_lock;
    if (pthread_mutex_init(&state->imports.lock, NULL)) goto release_cond;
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
release_cond:
    pthread_cond_destroy(&state->emitCond);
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
    garnet_vt_ensure_rgba_pixel_format_description();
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
        const CFStringRef hardwareKey = (hardware && *hardware) ? *hardware : CFSTR("VTIsHardwareAccelerated");
        const CFStringRef *ratingSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_Rating");
        const CFStringRef ratingKey = (ratingSym && *ratingSym) ? *ratingSym : CFSTR("VTRating");
        const CFStringRef *lowLatSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoder_SupportsLowLatencyRateControl");
        const CFStringRef lowLatKey = (lowLatSym && *lowLatSym) ? *lowLatSym : CFSTR("SupportsLowLatencyRateControl");
        const CFStringRef *reorderSym = dlsym(RTLD_DEFAULT, "kVTVideoEncoderList_SupportsFrameReordering");
        const CFStringRef reorderKey = (reorderSym && *reorderSym) ? *reorderSym : CFSTR("SupportsFrameReordering");
        const bool distinctLowLatSpec = !CFEqual(lowLatKey, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
        status = kVTVideoEncoderNotAvailableNowErr;
        if (registerEncoder && encoder_class_id && emit_encoded && set_pixel_attributes) {
            const int score = 1000;
            CFNumberRef rating = CFNumberCreate(NULL, kCFNumberIntType, &score);
            const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_AV1 };
            const CFStringRef names[] = { CFSTR("Garnet H.264"), CFSTR("Garnet HEVC"), CFSTR("Garnet AV1") };
            for (size_t index = 0; index < sizeof(codecs) / sizeof(codecs[0]); ++index) {
                if (registered[index]) continue;
                const void *keys[7];
                const void *values[7];
                CFIndex count = 0;
                keys[count] = CFSTR("CMClassImplementationID"); values[count++] = encoder_identifier(codecs[index]);
                keys[count] = CFSTR("CMClassImplementationName"); values[count++] = names[index];
                keys[count] = ratingKey; values[count++] = rating;
                keys[count] = hardwareKey; values[count++] = kCFBooleanTrue;
                keys[count] = lowLatKey; values[count++] = kCFBooleanTrue;
                if (distinctLowLatSpec) {
                    keys[count] = kVTVideoEncoderSpecification_EnableLowLatencyRateControl;
                    values[count++] = kCFBooleanTrue;
                }
                keys[count] = reorderKey;
                values[count++] = garnet_vt_reorder_codec_supported(codecs[index]) ? kCFBooleanTrue : kCFBooleanFalse;
                CFDictionaryRef info = rating ? CFDictionaryCreate(NULL, keys, values, count, &kCFTypeDictionaryKeyCallBacks,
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
