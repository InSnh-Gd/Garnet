#import <CoreMedia/CoreMedia.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../garnet-vt/garnet_vt_session.c"
#include "../../garnet-vt/garnet_vt_import.c"
#undef DeviceProc
#include "../../garnet-vt/garnet_vt_images.c"
#include "../../garnet-vt/garnet_vt_av1.c"
#include "../../garnet-vt/garnet_vt_av1_decode.c"
#include "../../garnet-vt/garnet_vt_h264.c"
#include "../../garnet-vt/garnet_vt_h265.c"
#include "../../garnet-vt/garnet_vt_nal.c"
#include "../../garnet-vt/garnet_vt_vp9.c"
#include "../../garnet-vt/garnet_vt_sample.c"

static const uint8_t encodedSps[] = {0x67, 0x64, 0x00, 0x0d, 0xac, 0xd9, 0x41, 0x41, 0x9f, 0x9f, 0x01, 0x10,
                                     0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x42, 0x99, 0x60};
static const uint8_t encodedPps[] = {0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};
static const uint8_t encodedAv1[] = {0x0a, 0x0b, 0x00, 0x00, 0x00, 0x04, 0x3c, 0xfe, 0xfc, 0xda, 0xf9, 0x40, 0x40};

static VKAPI_ATTR VkResult VKAPI_CALL encoded_sets(VkDevice device, const VkVideoEncodeSessionParametersGetInfoKHR *info,
        VkVideoEncodeSessionParametersFeedbackInfoKHR *feedback, size_t *size, void *output) {
    assert(device && info->videoSessionParameters);
    if (!info->pNext) {
        if (output) {
            assert(*size >= sizeof(encodedAv1));
            memcpy(output, encodedAv1, sizeof(encodedAv1));
        }
        *size = sizeof(encodedAv1);
        return VK_SUCCESS;
    }
    assert(feedback);
    const VkVideoEncodeH264SessionParametersGetInfoKHR *query = info->pNext;
    assert(query->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR &&
           query->writeStdSPS != query->writeStdPPS && query->stdSPSId == 2 && query->stdPPSId == 4);
    const uint8_t code[] = {0, 0, 0, 1};
    const uint8_t *data = query->writeStdSPS ? encodedSps : encodedPps;
    const size_t bytes = query->writeStdSPS ? sizeof(encodedSps) : sizeof(encodedPps);
    if (output) {
        assert(*size >= sizeof(code) + bytes);
        memcpy(output, code, sizeof(code));
        memcpy((uint8_t *)output + sizeof(code), data, bytes);
    }
    *size = sizeof(code) + bytes;
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_encode_proc(VkDevice device, const char *name) {
    assert(device);
    return !strcmp(name, "vkGetEncodedVideoSessionParametersKHR") ? (PFN_vkVoidFunction)encoded_sets : NULL;
}

static void test_sample(void) {
    CMVideoFormatDescriptionRef format = NULL;
    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)1, .getDeviceProcAddr = &mock_encode_proc };
    const struct garnet_vt_session encoder = { .operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)2 };
    assert(garnet_vt_create_h26x_encode_format(&device, &encoder, 0, 2, 4, &format) == VK_SUCCESS);
    const struct garnet_video_device noDevice = {0};
    struct garnet_vt_session session;
    struct garnet_vt_h264_parameters parsed;
    assert(garnet_vt_create_h264_decode_session(&noDevice, format, &parsed, &session) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!session.handle && parsed.info.pParametersAddInfo == &parsed.add && parsed.sps.frame_crop_bottom_offset == 6);

    uint8_t firstBlock[] = {0, 0};
    uint8_t nextBlock[] = {0, 2, 0x65, 0x88, 0, 0, 0, 2, 0x65, 0x99};
    CMBlockBufferRef data = NULL;
    assert(!CMBlockBufferCreateEmpty(NULL, 2, 0, &data));
    assert(!CMBlockBufferAppendMemoryBlock(data, firstBlock, sizeof(firstBlock), kCFAllocatorNull, NULL,
                                           0, sizeof(firstBlock), 0));
    assert(!CMBlockBufferAppendMemoryBlock(data, nextBlock, sizeof(nextBlock), kCFAllocatorNull, NULL,
                                           0, sizeof(nextBlock), 0));
    const size_t sampleSize = sizeof(firstBlock) + sizeof(nextBlock);
    CMSampleBufferRef sample = NULL;
    assert(!CMSampleBufferCreateReady(NULL, data, format, 1, 0, NULL, 1, &sampleSize, &sample));
    const uint8_t expected[] = {0, 0, 0, 1, 0x65, 0x88, 0, 0, 0, 1, 0x65, 0x99};
    uint8_t bitstream[sizeof(expected)];
    size_t bytesWritten;
    uint32_t offsets[2], slices;
    assert(garnet_vt_pack_h26x_sample(sample, bitstream, sizeof(bitstream), offsets, 2, &bytesWritten, &slices) == VK_SUCCESS);
    assert(bytesWritten == sizeof(expected) && slices == 2 && offsets[0] == 0 && offsets[1] == 6 &&
           !memcmp(bitstream, expected, sizeof(expected)));

    CMSampleBufferRef encoded = NULL;
    const CMSampleTimingInfo timing = { .duration = CMTimeMake(1, 30), .presentationTimeStamp = CMTimeMake(2, 30),
                                        .decodeTimeStamp = CMTimeMake(1, 30) };
    assert(garnet_vt_create_encoded_sample(format, expected, sizeof(expected), &timing, true, &encoded) == VK_SUCCESS);
    assert(!CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(encoded), timing.presentationTimeStamp) &&
           !CMTimeCompare(CMSampleBufferGetDecodeTimeStamp(encoded), timing.decodeTimeStamp));
    assert(garnet_vt_pack_h26x_sample(encoded, bitstream, sizeof(bitstream), offsets, 2, &bytesWritten, &slices) == VK_SUCCESS);
    assert(bytesWritten == sizeof(expected) && slices == 2 && !memcmp(bitstream, expected, sizeof(expected)));
    CFRelease(encoded);

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFMutableDictionaryRef attachment = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_CryptorSubsampleAuxiliaryData, kCFBooleanTrue);
    assert(garnet_vt_pack_h26x_sample(sample, bitstream, sizeof(bitstream), offsets, 2, &bytesWritten, &slices) != VK_SUCCESS);
    assert(!bytesWritten && !slices);
    CFRelease(sample);
    CFRelease(data);
    CFRelease(format);
}

static void test_hevc_format_with_sei(void) {
    const uint8_t vps[] = {0x40, 1, 0x0c, 1, 0xff, 0xff, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0x92, 0x80, 0x90};
    const uint8_t sps[] = {0x42, 1, 1, 2, 0x20, 0, 0, 3, 0, 0x90, 0, 0, 3, 0, 0, 3, 0, 0x1e, 0xa0, 0x10, 0x20, 0x61,
                           0x36, 0x59, 0x2a, 0x49, 0x32, 0xbc, 5, 0xa0, 0x20, 0, 0, 3, 0, 0x20, 0, 0, 3, 3, 0xc1};
    const uint8_t pps[] = {0x44, 1, 0xc1, 0x72, 0xb4, 0x22, 0x40};
    const uint8_t sei[] = {0x4e, 1, 0x93, 1, 0x12, 0x80};
    const uint8_t *nals[] = {vps, sps, pps, sei};
    const size_t sizes[] = {sizeof(vps), sizeof(sps), sizeof(pps), sizeof(sei)};
    CMVideoFormatDescriptionRef format = NULL;
    assert(!CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 4, nals, sizes, 4, NULL, &format));
    size_t count = 0;
    assert(!CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, &count, NULL) && count == 4);
    const struct garnet_video_device noDevice = {0};
    struct garnet_vt_h265_parameters parsed;
    struct garnet_vt_session session;
    assert(garnet_vt_create_h265_decode_session(&noDevice, format, &parsed, &session) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!session.handle && parsed.sps.pic_width_in_luma_samples == 128 && parsed.sps.bit_depth_luma_minus8 == 2);
    CFRelease(format);
}

static void test_av1_format(void) {
    const uint8_t configuration[] = {0x81, 0x00, 0x4c, 0x00, 0x0a, 0x0b, 0x00, 0x00, 0x00,
                                    0x04, 0x3c, 0xfe, 0xfc, 0xda, 0xf9, 0x40, 0x40};
    CFDataRef config = CFDataCreate(NULL, configuration, sizeof(configuration));
    assert(config);
    const void *atomKeys[] = {CFSTR("av1C")}, *atomValues[] = {config};
    CFDictionaryRef atoms = CFDictionaryCreate(NULL, atomKeys, atomValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    assert(atoms);
    const void *formatKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void *formatValues[] = {atoms};
    CFDictionaryRef extensions = CFDictionaryCreate(NULL, formatKeys, formatValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks);
    assert(extensions);
    CMVideoFormatDescriptionRef format = NULL;
    assert(!CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, 320, 192, extensions, &format));
    const struct garnet_video_device noDevice = {0};
    struct garnet_vt_av1_parameters params;
    struct garnet_vt_session session;
    assert(garnet_vt_create_av1_decode_session(&noDevice, format, &params, &session) == VK_ERROR_INITIALIZATION_FAILED);
    assert(!session.handle && params.color.BitDepth == 10 && params.info.pStdSequenceHeader == &params.sequence);
    CFRelease(format);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(config);

    const struct garnet_video_device device = { .device = (VkDevice)(uintptr_t)1, .getDeviceProcAddr = &mock_encode_proc };
    const struct garnet_vt_session encoder = { .operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)2 };
    const VkExtent2D extent = {320, 180};
    assert(garnet_vt_create_av1_encode_format(&device, &encoder, extent, 8, 0, &format) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    assert(!format && garnet_vt_create_av1_encode_format(&device, &encoder, extent, 10, 0, &format) == VK_SUCCESS);
    const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
    assert(dimensions.width == 320 && dimensions.height == 180);
    assert(garnet_vt_create_av1_decode_session(&noDevice, format, &params, &session) == VK_ERROR_INITIALIZATION_FAILED);
    assert(params.color.BitDepth == 10 && params.sequence.max_frame_height_minus_1 == 191);
    CFRelease(format);
}

static void test_vp9_sample(void) {
    uint8_t frame[] = {0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38, 0x24,
                       0x1c, 0x18, 0x4a, 0x00, 0x00, 0x30, 0x60, 0x00, 0x00, 0x67, 0x3f, 0xff,
                       0xff, 0x56, 0x45, 0x64, 0xee, 0xcc, 0x00};
    const size_t bytes = sizeof(frame);
    CMVideoFormatDescriptionRef format = NULL;
    CMBlockBufferRef data = NULL;
    CMSampleBufferRef sample = NULL;
    assert(!CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_VP9, 64, 64, NULL, &format));
    assert(!CMBlockBufferCreateWithMemoryBlock(NULL, frame, bytes, kCFAllocatorNull, NULL, 0, bytes, 0, &data));
    assert(!CMSampleBufferCreateReady(NULL, data, format, 1, 0, NULL, 1, &bytes, &sample));

    uint8_t staging[256];
    const struct garnet_video_device device = {0};
    const struct garnet_vt_session session = { .operation = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, .bitstreamSizeAlignment = 256 };
    const struct garnet_vt_bitstream bitstream = { .mapping = staging, .bytes = sizeof(staging), .buffer = (VkBuffer)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR picture = { .codedExtent = {64, 64}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots[9] = {picture};
    const struct garnet_vt_vp9_dpb dpb = {0};
    struct garnet_vt_vp9_frame pending;
    assert(garnet_vt_record_vp9_sample(&device, &session, NULL, &bitstream, sample, &picture, slots, &dpb, &pending) ==
           VK_ERROR_INITIALIZATION_FAILED);
    assert(!memcmp(staging, frame, bytes) && pending.picture.tilesOffset == 21 && pending.slot == -1);
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFMutableDictionaryRef attachment = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
    CFDictionarySetValue(attachment, kCMSampleAttachmentKey_CryptorSubsampleAuxiliaryData, kCFBooleanTrue);
    assert(garnet_vt_record_vp9_sample(&device, &session, NULL, &bitstream, sample, &picture, slots, &dpb, &pending) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    CFRelease(sample);
    CFRelease(data);
    CFRelease(format);
}

static void test_vp9_format(void) {
    const uint8_t configuration[] = {1, 0, 0, 0, 2, 31, 0xa2, 1, 1, 1, 0, 0};
    CFDataRef config = CFDataCreate(NULL, configuration, sizeof(configuration));
    assert(config);
    const void *atomKeys[] = {CFSTR("vpcC")}, *atomValues[] = {config};
    CFDictionaryRef atoms = CFDictionaryCreate(NULL, atomKeys, atomValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    assert(atoms);
    const void *formatKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
    const void *formatValues[] = {atoms};
    CFDictionaryRef extensions = CFDictionaryCreate(NULL, formatKeys, formatValues, 1, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks);
    assert(extensions);
    CMVideoFormatDescriptionRef format = NULL;
    assert(!CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_VP9, 320, 192, extensions, &format));
    struct garnet_vt_profile profile;
    VkExtent2D extent;
    bool fullRange;
    assert(garnet_vt_vp9_format(format, &profile, &extent, &fullRange) == VK_SUCCESS);
    assert(profile.codec.decodeVP9.stdProfile == STD_VIDEO_VP9_PROFILE_2 &&
           profile.info.lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR && extent.width == 320 &&
           extent.height == 192 && !fullRange);
    CFRelease(format);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(config);
}

int main(void) {
    test_sample();
    test_hevc_format_with_sei();
    test_av1_format();
    test_vp9_sample();
    test_vp9_format();
    puts("PASS CoreMedia sample packing and format translation");
    return 0;
}
