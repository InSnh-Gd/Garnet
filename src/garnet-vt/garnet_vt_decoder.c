#include "garnet_vt_device.h"
#include "garnet_vt_debug.h"
#include "garnet_vt_images.h"
#include "garnet_vt_iosurface.h"
#include "garnet_vt_sample.h"
#include "spi/VTVideoDecoderSPI.h"

#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(STD_VIDEO_VP9_NUM_REF_FRAMES == STD_VIDEO_AV1_NUM_REF_FRAMES, "VP9 and AV1 share 8 reference slots");

struct decoder {
    struct garnet_vt_device owner;
    struct garnet_vt_session video;
    struct garnet_vt_profile profile;
    struct garnet_vt_h264_parameters h264;
    struct garnet_vt_h264_dpb references;
    struct garnet_vt_h265_parameters h265;
    struct garnet_vt_h265_dpb hevc;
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
    FourCharCode codec;
    VkFormat pixelFormat;
    VTVideoDecoderSession output;
    CMVideoFormatDescriptionRef format;
    CFDictionaryRef aperture;
    CVPixelBufferPoolRef pixels;
    CVPixelBufferRef quarantinedPixel;
    pthread_mutex_t frameLock;
    bool initializedFrameLock, importLock, poisoned;
    bool initializedDpb;
    VkExtent2D coded;
    VkExtent2D pixelPoolExtent;
    uint32_t offsets[4096];
};

static struct decoder **decoder_storage(VTVideoDecoderRef object) {
    return CMBaseObjectGetDerivedStorage((CMBaseObjectRef)object);
}

static void close_decoder(struct decoder *state) {
    if (!state) return;
    const struct garnet_video_device *device = &state->owner.handles;
    if ((state->pendingStep.frame.timeline &&
         garnet_vt_retire_surface_image(&state->imports, &state->pendingStep, 0) != VK_SUCCESS) ||
        (state->picture.frame.timeline &&
         garnet_vt_retire_surface_image(&state->imports, &state->picture, 0) != VK_SUCCESS))
        return;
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
    if (state->pixels) CVPixelBufferPoolRelease(state->pixels);
    if (state->format) CFRelease(state->format);
    if (state->aperture) CFRelease(state->aperture);
    if (state->initializedFrameLock) pthread_mutex_destroy(&state->frameLock);
    free(state);
}

static CVReturn make_pixel_pool(VkExtent2D extent, OSType pixelFormat, CVPixelBufferPoolRef *pool) {
    const int32_t width = (int32_t)extent.width, height = (int32_t)extent.height;
    const int32_t pixel = (int32_t)pixelFormat, align = 256;
    const void *keys[] = { kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferBytesPerRowAlignmentKey, kCVPixelBufferIOSurfacePropertiesKey };
    const void *values[] = { CFNumberCreate(NULL, kCFNumberSInt32Type, &width), CFNumberCreate(NULL, kCFNumberSInt32Type, &height),
        CFNumberCreate(NULL, kCFNumberSInt32Type, &pixel), CFNumberCreate(NULL, kCFNumberSInt32Type, &align),
        CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) };
    const CFIndex count = sizeof(values) / sizeof(values[0]);
    bool available = true;
    for (CFIndex index = 0; index < count; ++index) available &= values[index] != NULL;
    CFDictionaryRef attributes = available ? CFDictionaryCreate(NULL, keys, values, count, &kCFTypeDictionaryKeyCallBacks,
                                                                 &kCFTypeDictionaryValueCallBacks) : NULL;
    const CVReturn status = attributes ? CVPixelBufferPoolCreate(NULL, NULL, attributes, pool) : kCVReturnAllocationFailed;
    if (attributes) CFRelease(attributes);
    for (CFIndex index = 0; index < count; ++index) if (values[index]) CFRelease(values[index]);
    return status;
}

static CFDictionaryRef make_clean_aperture(VkExtent2D extent, int32_t left, int32_t right, int32_t top, int32_t bottom) {
    const int32_t values[] = { (int32_t)extent.width - 2 * (left + right), (int32_t)extent.height - 2 * (top + bottom),
        left - right, top - bottom };
    const void *keys[] = { kCVImageBufferCleanApertureWidthKey, kCVImageBufferCleanApertureHeightKey,
        kCVImageBufferCleanApertureHorizontalOffsetKey, kCVImageBufferCleanApertureVerticalOffsetKey };
    CFMutableDictionaryRef aperture = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!aperture) return NULL;
    for (size_t index = 0; index < sizeof(values) / sizeof(values[0]); ++index) {
        CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt32Type, &values[index]);
        if (!value) {
            CFRelease(aperture);
            return NULL;
        }
        CFDictionarySetValue(aperture, keys[index], value);
        CFRelease(value);
    }
    return aperture;
}

static OSStatus start_decoder(VTVideoDecoderRef object, VTVideoDecoderSession output, CMVideoFormatDescriptionRef format) {
    VT_LOG("GARNET_VT start: enter\n");
    struct decoder **storage = decoder_storage(object);
    if (*storage || !output || !format) return kVTParameterErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    struct decoder *state = calloc(1, sizeof(*state));
    if (!state) return kVTAllocationFailedErr;
    VkResult result = garnet_vt_acquire_device(&state->owner, NULL, NULL, VK_QUEUE_VIDEO_DECODE_BIT_KHR, true);
    VT_LOG("GARNET_VT start: acquire=%d\n", (int)result);
    OSStatus status = kVTVideoDecoderNotAvailableNowErr;
    if (result != VK_SUCCESS) goto failed;
    const struct garnet_video_device *device = &state->owner.handles;
    status = kVTVideoDecoderUnsupportedDataFormatErr;
    state->codec = CMFormatDescriptionGetMediaSubType(format);
    VkExtent2D extent;
    VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    uint32_t layers;
    bool fullRange;
    VkExtent2D initialVisible = {0};
    if (state->codec == kCMVideoCodecType_H264) {
        result = garnet_vt_create_h264_decode_session(device, format, &state->h264, &state->video);
        VT_LOG("GARNET_VT start: h264 session=%d\n", (int)result);
        if (result != VK_SUCCESS) goto failed;
        const uint32_t spsCount = state->h264.spsCount ? state->h264.spsCount : 1u;
        StdVideoH264ProfileIdc profileIdc = state->h264.spsList[0].profile_idc;
        extent = (VkExtent2D){0, 0};
        layers = 2u;
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        const StdVideoH264SequenceParameterSet *matchedSps = NULL;
        for (uint32_t i = 0; i < spsCount; ++i) {
            const StdVideoH264SequenceParameterSet *cur = &state->h264.spsList[i];
            if (cur->profile_idc > profileIdc) profileIdc = cur->profile_idc;
            const uint32_t cw = (cur->pic_width_in_mbs_minus1 + 1u) * 16u;
            const uint32_t ch = (cur->pic_height_in_map_units_minus1 + 1u) * 16u;
            if (cw > extent.width) extent.width = cw;
            if (ch > extent.height) extent.height = ch;
            const uint32_t dpbSlots = cur->max_num_ref_frames + 1u;
            if (dpbSlots > layers) layers = dpbSlots;
            const uint32_t vw = cw - 2u * (cur->frame_crop_left_offset + cur->frame_crop_right_offset);
            const uint32_t vh = ch - 2u * (cur->frame_crop_top_offset + cur->frame_crop_bottom_offset);
            if (!matchedSps && dimensions.width >= (int32_t)vw && dimensions.width <= (int32_t)cw &&
                dimensions.height >= (int32_t)vh && dimensions.height <= (int32_t)ch)
                matchedSps = cur;
        }
        if (layers > 17u) layers = 17u;
        if (!matchedSps) goto failed;
        result = garnet_vt_init_profile(&state->profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                       VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, profileIdc, false);
        if (result != VK_SUCCESS) goto failed;
        const VkExtent2D matchedCoded = {
            (matchedSps->pic_width_in_mbs_minus1 + 1u) * 16u,
            (matchedSps->pic_height_in_map_units_minus1 + 1u) * 16u,
        };
        const uint32_t visibleWidth = matchedCoded.width - 2u * (matchedSps->frame_crop_left_offset + matchedSps->frame_crop_right_offset);
        const uint32_t visibleHeight = matchedCoded.height - 2u * (matchedSps->frame_crop_top_offset + matchedSps->frame_crop_bottom_offset);
        if (visibleWidth != matchedCoded.width || visibleHeight != matchedCoded.height) {
            state->aperture = make_clean_aperture(matchedCoded, matchedSps->frame_crop_left_offset, matchedSps->frame_crop_right_offset,
                                                  matchedSps->frame_crop_top_offset, matchedSps->frame_crop_bottom_offset);
            if (!state->aperture) {
                status = kVTAllocationFailedErr;
                goto failed;
            }
        } else if (matchedCoded.width != extent.width || matchedCoded.height != extent.height) {
            initialVisible = matchedCoded;
        }
        fullRange = state->h264.vui.flags.video_full_range_flag;
    } else if (state->codec == kCMVideoCodecType_HEVC) {
        result = garnet_vt_create_h265_decode_session(device, format, &state->h265, &state->video);
        if (result != VK_SUCCESS) goto failed;
        const uint32_t spsCount = state->h265.spsCount ? state->h265.spsCount : 1u;
        extent = (VkExtent2D){0, 0};
        layers = 2u;
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        const StdVideoH265SequenceParameterSet *matchedSps = NULL;
        for (uint32_t i = 0; i < spsCount; ++i) {
            const StdVideoH265SequenceParameterSet *cur = &state->h265.spsList[i];
            const uint32_t cw = cur->pic_width_in_luma_samples;
            const uint32_t ch = cur->pic_height_in_luma_samples;
            if (cw > extent.width) extent.width = cw;
            if (ch > extent.height) extent.height = ch;
            const uint32_t dpbSlots = 1u + state->h265.spsBufferings[i].max_dec_pic_buffering_minus1[cur->sps_max_sub_layers_minus1];
            if (dpbSlots > layers) layers = dpbSlots;
            const uint32_t vw = cw - 2u * (cur->conf_win_left_offset + cur->conf_win_right_offset);
            const uint32_t vh = ch - 2u * (cur->conf_win_top_offset + cur->conf_win_bottom_offset);
            if (!matchedSps && dimensions.width >= (int32_t)vw && dimensions.width <= (int32_t)cw &&
                dimensions.height >= (int32_t)vh && dimensions.height <= (int32_t)ch)
                matchedSps = cur;
        }
        if (layers > 17u) layers = 17u;
        if (!matchedSps) goto failed;
        result = garnet_vt_init_profile(&state->profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                                       state->video.bitDepth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        if (result != VK_SUCCESS) goto failed;
        const VkExtent2D matchedCoded = { matchedSps->pic_width_in_luma_samples, matchedSps->pic_height_in_luma_samples };
        const uint32_t visibleWidth = matchedCoded.width - 2u * (matchedSps->conf_win_left_offset + matchedSps->conf_win_right_offset);
        const uint32_t visibleHeight = matchedCoded.height - 2u * (matchedSps->conf_win_top_offset + matchedSps->conf_win_bottom_offset);
        if (visibleWidth != matchedCoded.width || visibleHeight != matchedCoded.height) {
            state->aperture = make_clean_aperture(matchedCoded, matchedSps->conf_win_left_offset, matchedSps->conf_win_right_offset,
                                                  matchedSps->conf_win_top_offset, matchedSps->conf_win_bottom_offset);
            if (!state->aperture) {
                status = kVTAllocationFailedErr;
                goto failed;
            }
        } else if (matchedCoded.width != extent.width || matchedCoded.height != extent.height) {
            initialVisible = matchedCoded;
        }
        if (state->video.bitDepth == 10) pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        fullRange = state->video.fullRange;
    } else if (state->codec == kCMVideoCodecType_AV1) {
        result = garnet_vt_create_av1_decode_session(device, format, &state->av1Parameters, &state->video);
        if (result != VK_SUCCESS) goto failed;
        const StdVideoAV1SequenceHeader *sequence = &state->av1Parameters.sequence;
        extent = (VkExtent2D){sequence->max_frame_width_minus_1 + 1u, sequence->max_frame_height_minus_1 + 1u};
        const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
        if (dimensions.width <= 0 || dimensions.height <= 0 ||
            dimensions.width > (int32_t)extent.width || dimensions.height > (int32_t)extent.height) goto failed;
        initialVisible = (VkExtent2D){ (uint32_t)dimensions.width, (uint32_t)dimensions.height };
        result = garnet_vt_init_profile(&state->profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                                       state->video.bitDepth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
        if (result != VK_SUCCESS) goto failed;
        state->profile.codec.decodeAV1.filmGrainSupport = sequence->flags.film_grain_params_present;
        if (state->video.bitDepth == 10) pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        layers = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
        fullRange = state->video.fullRange;
    } else if (state->codec == kCMVideoCodecType_VP9) {
        result = garnet_vt_vp9_format(format, &state->profile, &extent, &fullRange);
        if (result != VK_SUCCESS) goto failed;
        if (state->profile.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)
            pixel = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        layers = STD_VIDEO_VP9_NUM_REF_FRAMES + 1;
        const VkVideoSessionCreateInfoKHR session = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
            .queueFamilyIndex = device->videoFamily, .pVideoProfile = &state->profile.info, .maxCodedExtent = extent,
            .pictureFormat = pixel, .referencePictureFormat = pixel, .maxDpbSlots = layers,
            .maxActiveReferencePictures = VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR };
        result = garnet_vt_create_session(device, &session, NULL, &state->video);
        if (result != VK_SUCCESS) goto failed;
        state->video.bitDepth = pixel == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ? 8 : 10;
        state->video.fullRange = fullRange;
    } else {
        goto failed;
    }
    state->coded = extent;
    state->pixelFormat = pixel;
    VkExtent2D visible = initialVisible.width && initialVisible.height ? initialVisible : extent;
    if (state->aperture) {
        int32_t width = 0, height = 0;
        const CFNumberRef widthValue = CFDictionaryGetValue(state->aperture, kCVImageBufferCleanApertureWidthKey);
        const CFNumberRef heightValue = CFDictionaryGetValue(state->aperture, kCVImageBufferCleanApertureHeightKey);
        if (!widthValue || !heightValue || !CFNumberGetValue(widthValue, kCFNumberSInt32Type, &width) ||
            !CFNumberGetValue(heightValue, kCFNumberSInt32Type, &height) || width <= 0 || height <= 0) goto failed;
        visible = (VkExtent2D){ (uint32_t)width, (uint32_t)height };
    }

    PFN_vkGetPhysicalDeviceProperties2 query = (PFN_vkGetPhysicalDeviceProperties2)
        device->getInstanceProcAddr(device->instance, "vkGetPhysicalDeviceProperties2");
    if (!query) goto failed;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &host };
    query(device->physicalDevice, &properties);
    VT_LOG("GARNET_VT start: host alignment=%llu\n", (unsigned long long)host.minImportedHostPointerAlignment);
    if (!garnet_vt_import_size(1, host.minImportedHostPointerAlignment)) goto failed;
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
    status = kVTAllocationFailedErr;
    if (pthread_mutex_init(&state->frameLock, NULL)) goto failed;
    state->initializedFrameLock = true;
    if (pthread_mutex_init(&state->imports.lock, NULL)) goto failed;
    state->importLock = true;
    result = garnet_vt_create_commands(device, &state->commands);
    VT_LOG("GARNET_VT start: commands=%d\n", (int)result);
    if (result == VK_SUCCESS) {
        if (state->codec == kCMVideoCodecType_AV1) {
            for (unsigned s = 0; result == VK_SUCCESS && s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
                result = garnet_vt_create_optimal_image(device, &state->profile.info, extent, pixel, true, &state->slotImages[s]);
        } else {
            result = garnet_vt_create_dpb(device, &state->profile.info, extent, pixel, layers, false, &state->dpb);
        }
    }
    VT_LOG("GARNET_VT start: dpb=%d extent=%ux%u pixel=%d layers=%u\n", (int)result, extent.width, extent.height, (int)pixel, layers);
    const OSType pixelFormat = pixel == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ?
        (fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) :
        (fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    if (result != VK_SUCCESS || make_pixel_pool(visible, pixelFormat, &state->pixels) != kCVReturnSuccess) goto failed;
    state->pixelPoolExtent = visible;
    state->format = (CMVideoFormatDescriptionRef)CFRetain(format);
    state->output = output;
    *storage = state;
    VT_LOG("GARNET_VT start: ok\n");
    return noErr;

failed:
    VT_LOG("GARNET_VT start: failed status=%d result=%d\n", (int)status, (int)result);
    close_decoder(state);
    return status;
}

static void apply_color_attachments(const struct decoder *state, CMFormatDescriptionRef format, CVPixelBufferRef buffer) {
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
    bool hasAttachment[3] = { false, false, false };
    for (size_t index = 0; index < sizeof(attachments) / sizeof(attachments[0]); ++index) {
        CFTypeRef value = CMFormatDescriptionGetExtension(format, attachments[index].source);
        if (!value && attachments[index].source != attachments[index].target)
            value = CMFormatDescriptionGetExtension(format, attachments[index].target);
        if (value) {
            CVBufferSetAttachment(buffer, attachments[index].target, value, kCVAttachmentMode_ShouldPropagate);
            if (index < 3) hasAttachment[index] = true;
        } else {
            CVBufferRemoveAttachment(buffer, attachments[index].target);
        }
    }
    if (state->codec == kCMVideoCodecType_AV1 && state->av1Parameters.color.flags.color_description_present_flag) {
        const StdVideoAV1ColorConfig *color = &state->av1Parameters.color;
        if (!hasAttachment[0] && color->color_primaries != STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED) {
            CFStringRef primaries = CVColorPrimariesGetStringForIntegerCodePoint((int32_t)color->color_primaries);
            if (primaries) CVBufferSetAttachment(buffer, kCVImageBufferColorPrimariesKey, primaries, kCVAttachmentMode_ShouldPropagate);
        }
        if (!hasAttachment[1] && color->transfer_characteristics != STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED) {
            CFStringRef transfer = CVTransferFunctionGetStringForIntegerCodePoint((int32_t)color->transfer_characteristics);
            if (transfer) CVBufferSetAttachment(buffer, kCVImageBufferTransferFunctionKey, transfer, kCVAttachmentMode_ShouldPropagate);
        }
        if (!hasAttachment[2] && color->matrix_coefficients != STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED) {
            CFStringRef matrix = CVYCbCrMatrixGetStringForIntegerCodePoint((int32_t)color->matrix_coefficients);
            if (matrix) CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, matrix, kCVAttachmentMode_ShouldPropagate);
        }
    }
}

static VkResult ensure_bitstream(struct decoder *state, size_t bytes) {
    const struct garnet_video_device *device = &state->owner.handles;
    if (!bytes || bytes > (32u << 20)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes * 2 > state->bitstream.bytes) {
        garnet_vt_destroy_bitstream(device, &state->bitstream);
        const VkResult result = garnet_vt_create_bitstream(device, &state->video, &state->profile.info, bytes * 2, &state->bitstream);
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}

static VkResult begin_frame(struct decoder *state, size_t bytes) {
    const VkResult result = ensure_bitstream(state, bytes);
    return result == VK_SUCCESS ? garnet_vt_begin_commands(&state->owner.handles, &state->commands) : result;
}

static VkResult flush_video_step(void *context) {
    struct decoder *state = context;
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

static VkResult ensure_vp9_sample_buffer(struct decoder *state, size_t bytes) {
    if (!bytes || bytes > (32u << 20)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (bytes <= state->vp9SampleCapacity) return VK_SUCCESS;
    uint8_t *grown = realloc(state->vp9Sample, bytes);
    if (!grown) return VK_ERROR_OUT_OF_HOST_MEMORY;
    state->vp9Sample = grown;
    state->vp9SampleCapacity = bytes;
    return VK_SUCCESS;
}

static CVReturn ensure_pixel_pool(struct decoder *state, VkExtent2D extent) {
    if (!extent.width || !extent.height || extent.width > 8192 || extent.height > 4352)
        return kCVReturnInvalidSize;
    if (state->pixels && state->pixelPoolExtent.width == extent.width &&
        state->pixelPoolExtent.height == extent.height)
        return kCVReturnSuccess;
    const OSType pixelFormat = state->pixelFormat == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM ?
        (state->video.fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) :
        (state->video.fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
    CVPixelBufferPoolRef next = NULL;
    const CVReturn status = make_pixel_pool(extent, pixelFormat, &next);
    if (status != kCVReturnSuccess) return status;
    if (state->pixels) CVPixelBufferPoolRelease(state->pixels);
    state->pixels = next;
    state->pixelPoolExtent = extent;
    return kCVReturnSuccess;
}

static OSStatus decode_vp9_frame(struct decoder *state, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                                 CMFormatDescriptionRef format, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    const struct garnet_video_device *device = &state->owner.handles;
    state->picture = (struct garnet_vt_surface_image){0};
    const size_t rawLength = garnet_vt_sample_length(sample);
    size_t sampleBytes = 0;
    struct garnet_vt_vp9_tu_result summary = { .outputSlot = -1 };
    VkResult result = ensure_vp9_sample_buffer(state, rawLength);
    if (result == VK_SUCCESS)
        result = garnet_vt_copy_vp9_sample(sample, state->vp9Sample, state->vp9SampleCapacity, &sampleBytes);
    if (result == VK_SUCCESS)
        result = garnet_vt_inspect_vp9_tu(state->vp9Sample, sampleBytes, state->coded, state->video.bitDepth,
                                          state->video.fullRange, &state->vp9, &summary);
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        result = garnet_vt_vp9_resize_session(device, &state->profile, summary.maxFrameExtent,
                                              state->pixelFormat, &state->video, &state->dpb,
                                              state->slotImages, &state->outputPool, &state->vp9,
                                              &state->coded, &state->initializedDpb);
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

    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && summary.hasOutput) {
        const VkExtent2D outExtent = summary.outputExtent.width && summary.outputExtent.height ? summary.outputExtent : state->coded;
        if (ensure_pixel_pool(state, outExtent) != kCVReturnSuccess ||
            CVPixelBufferPoolCreatePixelBuffer(NULL, state->pixels, &buffer) != kCVReturnSuccess) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTAllocationFailedErr, 0, NULL);
        }
        if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface))
            result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    struct garnet_vt_vp9_dpb pendingVp9 = {0};
    struct garnet_vt_vp9_tu_result tuResult = { .outputSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    if (result == VK_SUCCESS) result = garnet_vt_begin_commands(device, &state->commands);
    if (result == VK_SUCCESS && summary.decodeCount && !state->initializedDpb)
        result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
    if (result == VK_SUCCESS) {
        const VkCommandBuffer videoCmd = summary.decodeCount ? state->commands.video : VK_NULL_HANDLE;
        result = garnet_vt_record_vp9_tu(device, &state->video, videoCmd, &state->bitstream, state->vp9Sample,
                                         sampleBytes, state->coded, scratchOutput, state->slotImages,
                                         state->dpb.pictures, &state->vp9, &pendingVp9, flush_video_step, state,
                                         &tuResult);
    }
    if (result == VK_SUCCESS && tuResult.hasOutput) {
        downloadImg = tuResult.outputSlot >= 0 ? &state->slotImages[tuResult.outputSlot] : scratchOutput;
        result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                    state->commands.transfer, downloadImg->layout, &state->picture);
    }
    if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
    if (result == VK_SUCCESS) {
        const VkCommandBuffer videoCmd = tuResult.decodeCount ? state->commands.video : VK_NULL_HANDLE;
        result = garnet_vt_submit_frame(device, &state->picture.frame, videoCmd, state->commands.timeline,
                                        state->commands.nextSignal);
        state->commands.nextSignal += (tuResult.decodeCount ? 1u : 0u) + (tuResult.hasOutput ? 1u : 0u);
        if (result != VK_SUCCESS) state->poisoned = true;
    }
    const VkResult retired = garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull);
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        state->quarantinedPixel = buffer;
    }
    OSStatus status = kVTVideoDecoderMalfunctionErr;
    if (result == VK_SUCCESS && retired == VK_SUCCESS) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        garnet_vt_vp9_dpb_copy(&state->vp9, &pendingVp9);
        if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (buffer) apply_color_attachments(state, format, buffer);
        status = noErr;
    } else if (!state->poisoned && (result == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR || result == VK_INCOMPLETE)) {
        status = kVTVideoDecoderBadDataErr;
    }
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    const bool drop = !status && (!tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0);
    const VTDecodeInfoFlags emittedFlags = drop ? kVTDecodeInfo_FrameDropped : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emittedFlags,
                                                              status || drop ? NULL : buffer);
    if (buffer && retired == VK_SUCCESS) CVPixelBufferRelease(buffer);
    return emitted;
}

static OSStatus decode_av1_frame(struct decoder *state, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                                 CMFormatDescriptionRef format, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    const struct garnet_video_device *device = &state->owner.handles;
    state->picture = (struct garnet_vt_surface_image){0};
    size_t sampleBytes = 0;
    struct garnet_vt_av1_tu_result summary = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    VkResult result = ensure_bitstream(state, garnet_vt_sample_length(sample));
    if (result == VK_SUCCESS) result = garnet_vt_copy_av1_sample(sample, &state->bitstream, &sampleBytes);
    if (result == VK_SUCCESS)
        result = garnet_vt_inspect_av1_tu(&state->av1Parameters, state->bitstream.mapping, sampleBytes,
                                          state->coded, &state->av1, &summary);
    if (result == VK_SUCCESS && summary.requiresSessionResize) {
        result = garnet_vt_av1_resize_session(device, &state->profile, summary.sequencePayload,
                                              summary.sequenceBytes, state->pixelFormat,
                                              &state->av1Parameters, &state->video, state->slotImages,
                                              state->av1Mirrors, &state->outputPool, &state->av1,
                                              &state->coded, &state->initializedDpb);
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

    CVPixelBufferRef buffer = NULL;
    struct garnet_vt_surface surface = {0};
    if (result == VK_SUCCESS && summary.hasOutput) {
        const VkExtent2D outExtent = summary.outputExtent.width && summary.outputExtent.height ? summary.outputExtent : state->coded;
        if (ensure_pixel_pool(state, outExtent) != kCVReturnSuccess ||
            CVPixelBufferPoolCreatePixelBuffer(NULL, state->pixels, &buffer) != kCVReturnSuccess) {
            const VTVideoDecoderSession output = state->output;
            pthread_mutex_unlock(&state->frameLock);
            if (info) *info = 0;
            return VTDecoderSessionEmitDecodedFrame(output, frame, kVTAllocationFailedErr, 0, NULL);
        }
        if (!garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface))
            result = VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    struct garnet_vt_av1_dpb pendingAv1 = {0};
    struct garnet_vt_av1_tu_result tuResult = { .outputMirrorIndex = -1, .outputDpbSlot = -1 };
    struct garnet_vt_optimal_image *downloadImg = NULL;
    if (result == VK_SUCCESS) result = garnet_vt_begin_commands(device, &state->commands);
    if (result == VK_SUCCESS) {
        const VkCommandBuffer videoCmd = summary.decodeCount ? state->commands.video : VK_NULL_HANDLE;
        result = garnet_vt_record_av1_tu(device, &state->video, &state->av1Parameters, videoCmd,
                                         &state->bitstream, sampleBytes, state->coded, scratchOutput,
                                         state->av1Mirrors, state->slotImages, &state->av1,
                                         &pendingAv1, flush_video_step, state, &tuResult);
    }
    if (result == VK_SUCCESS && tuResult.hasOutput) {
        downloadImg = tuResult.outputIsMirror ? &state->av1Mirrors[tuResult.outputMirrorIndex]
                    : tuResult.outputDpbSlot >= 0 ? &state->slotImages[tuResult.outputDpbSlot]
                    : scratchOutput;
        result = garnet_vt_prepare_optimal_download(device, &state->imports, downloadImg, &surface,
                                                    state->commands.transfer, downloadImg->layout, &state->picture);
    }
    if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
    if (result == VK_SUCCESS) {
        const VkCommandBuffer videoCmd = tuResult.decodeCount ? state->commands.video : VK_NULL_HANDLE;
        result = garnet_vt_submit_frame(device, &state->picture.frame, videoCmd, state->commands.timeline,
                                        state->commands.nextSignal);
        state->commands.nextSignal += (tuResult.decodeCount ? 1u : 0u) + (tuResult.hasOutput ? 1u : 0u);
        if (result != VK_SUCCESS) state->poisoned = true;
    }
    const VkResult retired = garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull);
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        state->quarantinedPixel = buffer;
    }
    OSStatus status = kVTVideoDecoderMalfunctionErr;
    if (result == VK_SUCCESS && retired == VK_SUCCESS) {
        if (tuResult.decodeCount) state->initializedDpb = true;
        state->av1 = pendingAv1;
        if (downloadImg) downloadImg->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        if (buffer) apply_color_attachments(state, format, buffer);
        status = noErr;
    } else if (!state->poisoned && (result == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR || result == VK_INCOMPLETE)) {
        status = kVTVideoDecoderBadDataErr;
    }
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    const bool drop = !status && (!tuResult.hasOutput || (flags & kVTDecodeFrame_DoNotOutputFrame) != 0);
    const VTDecodeInfoFlags emittedFlags = drop ? kVTDecodeInfo_FrameDropped : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emittedFlags,
                                                              status || drop ? NULL : buffer);
    if (buffer && retired == VK_SUCCESS) CVPixelBufferRelease(buffer);
    return emitted;
}

static OSStatus decode_frame(VTVideoDecoderRef object, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                             VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
    VT_LOG("GARNET_VT decode: enter\n");
    struct decoder *state = *decoder_storage(object);
    CMFormatDescriptionRef format = sample ? CMSampleBufferGetFormatDescription(sample) : NULL;
    if (!state || !frame || !format || !CMFormatDescriptionEqual(state->format, format))
        return kVTVideoDecoderBadDataErr;
    if (!garnet_vt_video_allowed()) {
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(state->output, frame, kVTVideoDecoderNotAvailableNowErr, 0, NULL);
    }
    pthread_mutex_lock(&state->frameLock);
    if (state->poisoned) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTVideoDecoderNotAvailableNowErr, 0, NULL);
    }
    if (state->codec == kCMVideoCodecType_AV1)
        return decode_av1_frame(state, frame, sample, format, flags, info);
    if (state->codec == kCMVideoCodecType_VP9)
        return decode_vp9_frame(state, frame, sample, format, flags, info);
    const struct garnet_video_device *device = &state->owner.handles;
    CVPixelBufferRef buffer = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(NULL, state->pixels, &buffer) != kCVReturnSuccess) {
        const VTVideoDecoderSession output = state->output;
        pthread_mutex_unlock(&state->frameLock);
        if (info) *info = 0;
        return VTDecoderSessionEmitDecodedFrame(output, frame, kVTAllocationFailedErr, 0, NULL);
    }
    struct garnet_vt_surface surface;
    VkResult result = garnet_vt_describe_iosurface(CVPixelBufferGetIOSurface(buffer), &surface) ?
        begin_frame(state, garnet_vt_sample_length(sample)) : VK_ERROR_FORMAT_NOT_SUPPORTED;
    VT_LOG("GARNET_VT decode: describe/begin=%d\n", (int)result);
    VT_LOG("GARNET_VT decode: surface id=%u base=%#llx bytes=%llu %ux%u pitch=%llu\n", surface.id,
            (unsigned long long)surface.base, (unsigned long long)surface.layout.bytes, surface.layout.width,
            surface.layout.height, (unsigned long long)surface.layout.pitch[0]);
    if (result == VK_SUCCESS && !state->initializedDpb)
        result = garnet_vt_record_dpb(device, &state->dpb, state->commands.video);
    VT_LOG("GARNET_VT decode: dpb=%d\n", (int)result);
    if (result == VK_SUCCESS)
        result = garnet_vt_prepare_pooled_surface(device, &state->imports, &state->outputPool, &surface, state->coded,
                                                  &state->profile.info, state->commands.video, state->commands.transfer,
                                                  true, &state->picture);
    VT_LOG("GARNET_VT decode: import=%d\n", (int)result);
    struct garnet_vt_h264_dpb pending;
    struct garnet_vt_h265_dpb pendingHevc;
    if (result == VK_SUCCESS) {
        if (state->codec == kCMVideoCodecType_H264)
            result = garnet_vt_record_h264_sample(device, &state->video, &state->h264, state->commands.video, &state->bitstream,
                                                 sample, state->offsets, sizeof(state->offsets) / sizeof(state->offsets[0]),
                                                 &state->picture.resource, state->dpb.pictures, &state->references, &pending);
        else
            result = garnet_vt_record_h265_sample(device, &state->video, &state->h265, state->commands.video, &state->bitstream,
                                                sample, state->offsets, sizeof(state->offsets) / sizeof(state->offsets[0]),
                                                &state->picture.resource, state->dpb.pictures, &state->hevc, &pendingHevc);
    }
    if (result == VK_SUCCESS) result = garnet_vt_end_commands(device, &state->commands);
    VT_LOG("GARNET_VT decode: record/end=%d\n", (int)result);
    if (result == VK_SUCCESS) {
        result = garnet_vt_submit_frame(device, &state->picture.frame, state->commands.video, state->commands.timeline,
                                        state->commands.nextSignal);
        state->commands.nextSignal += 2;
        if (result != VK_SUCCESS) state->poisoned = true;
    }
    const VkResult retired = garnet_vt_retire_surface_image(&state->imports, &state->picture, 2000000000ull);
    VT_LOG("GARNET_VT decode: submit=%d retire=%d\n", (int)result, (int)retired);
    if (retired != VK_SUCCESS) {
        state->poisoned = true;
        state->quarantinedPixel = buffer;
    }
    OSStatus status = kVTVideoDecoderMalfunctionErr;
    if (result == VK_SUCCESS && retired == VK_SUCCESS) {
        state->initializedDpb = true;
        if (state->codec == kCMVideoCodecType_H264) state->references = pending;
        else state->hevc = pendingHevc;
        apply_color_attachments(state, format, buffer);
        status = noErr;
    } else if (!state->poisoned && (result == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR || result == VK_INCOMPLETE)) {
        status = kVTVideoDecoderBadDataErr;
    }
    const VTVideoDecoderSession output = state->output;
    pthread_mutex_unlock(&state->frameLock);
    VT_LOG("GARNET_VT decode: result=%d retired=%d\n", (int)result, (int)retired);
    const bool drop = !status && (flags & kVTDecodeFrame_DoNotOutputFrame) != 0;
    const VTDecodeInfoFlags emittedFlags = drop ? kVTDecodeInfo_FrameDropped : 0;
    if (info) *info = emittedFlags;
    const OSStatus emitted = VTDecoderSessionEmitDecodedFrame(output, frame, status, emittedFlags,
                                                              status || drop ? NULL : buffer);
    if (retired == VK_SUCCESS) CVPixelBufferRelease(buffer);
    return emitted;
}

static void finalize_decoder(CMBaseObjectRef object) {
    struct decoder **storage = CMBaseObjectGetDerivedStorage(object);
    close_decoder(*storage);
    *storage = NULL;
}

static OSStatus copy_decoder_property(CMBaseObjectRef object, CFStringRef key, CFAllocatorRef allocator, void *value) {
    (void)allocator;
    if (!key) return kVTParameterErr;
    if (!CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder))
        return kVTPropertyNotSupportedErr;
    struct decoder *state = *decoder_storage((VTVideoDecoderRef)object);
    if (!state) return kVTPropertyNotSupportedErr;
    if (value) *(CFTypeRef *)value = CFRetain(kCFBooleanTrue);
    return noErr;
}

static OSStatus decoder_properties(VTVideoDecoderRef object, CFDictionaryRef *properties) {
    (void)object;
    if (!properties) return kVTParameterErr;
    const void *entryKeys[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
    const void *entryValues[] = { kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly };
    CFDictionaryRef entry = CFDictionaryCreate(NULL, entryKeys, entryValues, 2, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    if (!entry) return kVTAllocationFailedErr;
    const void *keys[] = { kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder };
    const void *values[] = { entry };
    *properties = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
    CFRelease(entry);
    return *properties ? noErr : kVTAllocationFailedErr;
}

_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    CMBaseClass value;
} baseClass = { .value = { .version = 1, .derivedStorageSize = sizeof(struct decoder *), .finalize = finalize_decoder,
                          .copyProperty = copy_decoder_property } };
_Alignas(8) static const struct {
#if !COREMEDIA_CMBASECLASS_VERSION_IS_POINTER_ALIGNED
    uint32_t padding;
#endif
    VTVideoDecoderClass value;
} decoderClass = { .value = { .version = 1, .startSession = start_decoder, .decodeFrame = decode_frame,
                             .copySupportedPropertyDictionary = decoder_properties } };
static const VTVideoDecoderVTable decoderTable = { .base.baseClass = &baseClass.value, .videoDecoderClass = &decoderClass.value };

static OSStatus create_decoder(FourCharCode codec, CFAllocatorRef allocator, VTVideoDecoderRef *object) {
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_VP9 && codec != kCMVideoCodecType_AV1)
        return kVTVideoDecoderUnsupportedDataFormatErr;
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    CMBaseObjectRef instance = NULL;
    const OSStatus status = CMDerivedObjectCreate(allocator, &decoderTable.base, VTVideoDecoderGetClassID(), &instance);
    if (!status) {
        *object = (VTVideoDecoderRef)instance;
        *decoder_storage(*object) = NULL;
    }
    return status;
}

static atomic_bool vt_add_image_installed;
static atomic_bool vt_decoders_registered;
static atomic_bool vt_dyld_pending;
static atomic_bool vt_dyld_inflight;

static void vt_register_async_work(void *context) {
    (void)context;
    for (;;) {
        atomic_store_explicit(&vt_dyld_pending, false, memory_order_release);
        if (garnet_vt_videotoolbox_loaded()) {
            garnet_vt_register_decoders_v1();
            garnet_vt_register_encoders_v1();
            if (atomic_load_explicit(&vt_decoders_registered, memory_order_acquire)) {
                atomic_store_explicit(&vt_dyld_inflight, false, memory_order_release);
                return;
            }
        }
        atomic_store_explicit(&vt_dyld_inflight, false, memory_order_release);
        if (!atomic_load_explicit(&vt_dyld_pending, memory_order_acquire)) return;
        if (atomic_exchange_explicit(&vt_dyld_inflight, true, memory_order_acq_rel)) return;
    }
}

/* Runs under dyld's image lock: only set atomic flags and dispatch off the lock. */
static void on_dyld_add_image(const struct mach_header *header, intptr_t slide) {
    (void)header;
    (void)slide;
    if (atomic_load_explicit(&vt_decoders_registered, memory_order_acquire)) return;
    atomic_store_explicit(&vt_dyld_pending, true, memory_order_release);
    if (!atomic_exchange_explicit(&vt_dyld_inflight, true, memory_order_acq_rel))
        dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), NULL, vt_register_async_work);
}

__attribute__((visibility("default")))
OSStatus garnet_vt_register_decoders_v1(void) {
    if (!garnet_vt_video_allowed_refresh()) return kVTVideoDecoderNotAvailableNowErr;
    if (!garnet_vt_videotoolbox_loaded()) {
        if (!atomic_exchange_explicit(&vt_add_image_installed, true, memory_order_acq_rel))
            _dyld_register_func_for_add_image(on_dyld_add_image);
        return noErr;
    }
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static bool registered[4];
    OSStatus status = noErr;
    pthread_mutex_lock(&lock);
    if (!registered[0] || !registered[1] || !registered[2] || !registered[3]) {
        OSStatus (*registerDecoder)(FourCharCode, CFDictionaryRef, VTVideoDecoderFunction_CreateInstance) =
            (OSStatus (*)(FourCharCode, CFDictionaryRef, VTVideoDecoderFunction_CreateInstance))
                dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
        void (*registerSupplemental)(FourCharCode) =
            (void (*)(FourCharCode))dlsym(RTLD_DEFAULT, "VTRegisterSupplementalVideoDecoderIfAvailable");
        const CFStringRef *hardware = dlsym(RTLD_DEFAULT, "kVTVideoDecoder_IsHardwareAccelerated");
        const CFStringRef hardwareKey = (hardware && *hardware) ? *hardware : CFSTR("VTIsHardwareAccelerated");
        const CFStringRef *ratingSym = dlsym(RTLD_DEFAULT, "kVTVideoDecoder_Rating");
        const CFStringRef ratingKey = (ratingSym && *ratingSym) ? *ratingSym : CFSTR("VTRating");
        // VideoToolbox refuses 'vp09' with -12906 unless the supplemental decoder codec type is
        // unlocked first; registering Garnet afterwards with VTRating 1000 puts hardware decode ahead of it.
        if (registerSupplemental && !registered[2]) registerSupplemental(kCMVideoCodecType_VP9);
        // The built-in decoder otherwise wins for avc1/hvc1. VTRating 1000 was measured to put the
        // registered decoder ahead of it while the legacy registration API stayed ignored.
        const int score = 1000;
        CFNumberRef rating = CFNumberCreate(NULL, kCFNumberIntType, &score);
        const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC, kCMVideoCodecType_VP9, kCMVideoCodecType_AV1 };
        const CFStringRef ids[] = {
            CFSTR("org.garnet.vt.decoder.avc"),
            CFSTR("org.garnet.vt.decoder.hevc"),
            CFSTR("org.garnet.vt.decoder.vp9"),
            CFSTR("org.garnet.vt.decoder.av1"),
        };
        const CFStringRef names[] = { CFSTR("Garnet H.264"), CFSTR("Garnet HEVC"), CFSTR("Garnet VP9"), CFSTR("Garnet AV1") };
        for (size_t index = 0; index < sizeof(codecs) / sizeof(codecs[0]); ++index) {
            if (registered[index]) continue;
            CFDictionaryRef info = NULL;
            if (registerDecoder && rating) {
                const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), ratingKey, hardwareKey };
                const void *values[] = { ids[index], names[index], rating, kCFBooleanTrue };
                info = CFDictionaryCreate(NULL, keys, values, sizeof(keys) / sizeof(keys[0]),
                                          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            }
            const OSStatus result = info ? registerDecoder(codecs[index], info, create_decoder)
                                         : VTRegisterVideoDecoder(codecs[index], create_decoder);
            if (info) CFRelease(info);
            registered[index] = result == noErr;
            if (!status) status = result;
        }
        if (rating) CFRelease(rating);
    }
    if (registered[0] && registered[1] && registered[2] && registered[3])
        atomic_store_explicit(&vt_decoders_registered, true, memory_order_release);
    pthread_mutex_unlock(&lock);
    return status;
}

__attribute__((constructor)) static void register_inserted_bridge(void) {
    const char *list = getenv("DYLD_INSERT_LIBRARIES");
    Dl_info ownImage;
    if (!list || !dladdr((const void *)&garnet_vt_register_decoders_v1, &ownImage) || !ownImage.dli_fname) return;
    const size_t bytes = strlen(ownImage.dli_fname);
    for (const char *entry = list; entry; ) {
        const char *next = strchr(entry, ':');
        const size_t length = next ? (size_t)(next - entry) : strlen(entry);
        if (length == bytes && !memcmp(entry, ownImage.dli_fname, bytes)) {
            garnet_vt_register_decoders_v1();
            garnet_vt_register_encoders_v1();
            return;
        }
        entry = next ? next + 1 : NULL;
    }
}
