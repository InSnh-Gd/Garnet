#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "garnet_video_device.h"

struct garnet_vt_profile {
    VkVideoProfileInfoKHR info;
    union {
        VkVideoDecodeH264ProfileInfoKHR decodeH264;
        VkVideoDecodeH265ProfileInfoKHR decodeH265;
        VkVideoDecodeAV1ProfileInfoKHR decodeAV1;
        VkVideoDecodeVP9ProfileInfoKHR decodeVP9;
        VkVideoEncodeH264ProfileInfoKHR encodeH264;
        VkVideoEncodeH265ProfileInfoKHR encodeH265;
        VkVideoEncodeAV1ProfileInfoKHR encodeAV1;
    } codec;
};

VkResult garnet_vt_init_profile(struct garnet_vt_profile *profile, uint32_t fourcc, VkQueueFlagBits direction,
                               VkVideoChromaSubsamplingFlagsKHR chroma, uint32_t bitDepth,
                               StdVideoH264ProfileIdc avcProfile, bool protectedContent);

struct garnet_vt_rate_request {
    uint64_t averageBitrate, maximumBitrate;
    uint32_t peakWindowMs;
    struct { uint32_t numerator, denominator; } frameRate;
    bool realTime, lowLatency;
};

struct garnet_vt_rate_control {
    VkVideoEncodeRateControlInfoKHR info;
    VkVideoEncodeRateControlLayerInfoKHR layer;
};

VkResult garnet_vt_init_rate_control(struct garnet_vt_rate_control *control, const struct garnet_vt_rate_request *request,
                                    const VkVideoEncodeCapabilitiesKHR *capabilities);

struct garnet_vt_session {
    VkVideoSessionKHR handle;
    VkVideoSessionParametersKHR parameters;
    VkBindVideoSessionMemoryInfoKHR *bindings;
    uint32_t bindingCount;
    VkVideoCodecOperationFlagBitsKHR operation;
    uint8_t bitDepth;
    bool fullRange;
    VkDeviceSize bitstreamOffsetAlignment, bitstreamSizeAlignment;
};

struct garnet_vt_bitstream {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapping;
    VkDeviceSize bytes;
};

struct garnet_vt_commands {
    VkCommandPool videoPool, transferPool;
    VkCommandBuffer video, transfer;
    VkSemaphore timeline;
    uint64_t nextSignal;
};

VkResult garnet_vt_create_commands(const struct garnet_video_device *device, struct garnet_vt_commands *commands);
VkResult garnet_vt_begin_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands);
VkResult garnet_vt_end_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands);
VkResult garnet_vt_begin_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                           bool video, bool transfer);
VkResult garnet_vt_end_selected_commands(const struct garnet_video_device *device, const struct garnet_vt_commands *commands,
                                         bool video, bool transfer);
void garnet_vt_destroy_commands(const struct garnet_video_device *device, struct garnet_vt_commands *commands);

VkResult garnet_vt_create_session(const struct garnet_video_device *device, const VkVideoSessionCreateInfoKHR *info,
                                 const void *codecParameters, struct garnet_vt_session *session);
void garnet_vt_destroy_session(const struct garnet_video_device *device, struct garnet_vt_session *session);
VkResult garnet_vt_create_bitstream(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    const VkVideoProfileInfoKHR *profile, size_t bytes, struct garnet_vt_bitstream *bitstream);
void garnet_vt_destroy_bitstream(const struct garnet_video_device *device, struct garnet_vt_bitstream *bitstream);
VkResult garnet_vt_create_encode_feedback(const struct garnet_video_device *device,
                                          const VkVideoProfileInfoKHR *profile, VkQueryPool *pool);
VkResult garnet_vt_read_encode_feedback(const struct garnet_video_device *device, VkQueryPool pool,
                                        const VkVideoEncodeInfoKHR *encode, const struct garnet_vt_bitstream *bitstream,
                                        const uint8_t **payload, size_t *bytes);
VkResult garnet_vt_record_picture(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 VkCommandBuffer commands, const VkVideoBeginCodingInfoKHR *begin,
                                 const VkVideoCodingControlInfoKHR *control, const void *picture, VkQueryPool feedback);
