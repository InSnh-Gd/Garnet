#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_h264_encoder {
    VkVideoEncodeH264SessionParametersCreateInfoKHR info;
    VkVideoEncodeH264SessionParametersAddInfoKHR add;
    StdVideoH264SequenceParameterSet sps;
    StdVideoH264SequenceParameterSetVui vui;
    StdVideoH264PictureParameterSet pps;
};

struct garnet_vt_h264_encode_state {
    StdVideoEncodeH264ReferenceInfo reference;
    uint16_t idrId;
    uint8_t slot;
    bool valid;
};

struct garnet_vt_h264_encode_pic {
    uint32_t dpbSlotCount;
    uint8_t setupSlot;
    int8_t l0Slot;
    int8_t l1Slot;
    StdVideoH264PictureType pictureType;
    bool isReference;
    uint32_t frameNum;
    int32_t poc;
    uint16_t idrId;
    uint32_t unmarkCount;
    uint32_t unmarkFrameNums[2];
    bool initialized;
    const StdVideoEncodeH264ReferenceInfo *dpbRefs;
};

VkResult garnet_vt_h264_encode_parameters(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                          StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level);
VkResult garnet_vt_h264_encode_parameters_ex(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                             StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level,
                                             bool cabac, bool constrained,
                                             const struct garnet_vt_encode_color *color);
VkResult garnet_vt_h264_encode_parameters_cropped(struct garnet_vt_h264_encoder *encoder, VkExtent2D codedExtent,
                                                  VkExtent2D displayExtent, StdVideoH264ProfileIdc profile,
                                                  StdVideoH264LevelIdc level, bool cabac, bool constrained,
                                                  uint8_t maxNumRefFrames,
                                                  const struct garnet_vt_encode_color *color);
VkResult garnet_vt_record_h264_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                     const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                     const struct garnet_vt_h264_encode_state *state, bool keyframe, int32_t qp,
                                     const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                     struct garnet_vt_h264_encode_state *pending);
VkResult garnet_vt_record_h264_encode_pic(const struct garnet_video_device *device,
                                         const struct garnet_vt_session *session,
                                         VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                         const VkVideoPictureResourceInfoKHR *source,
                                         const VkVideoPictureResourceInfoKHR *slots,
                                         const struct garnet_vt_h264_encode_pic *pic, int32_t qp,
                                         const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                         StdVideoEncodeH264ReferenceInfo *outRef);
