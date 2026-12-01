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

VkResult garnet_vt_h264_encode_parameters(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                          StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level);
VkResult garnet_vt_h264_encode_parameters_ex(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                             StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level,
                                             bool cabac, bool constrained,
                                             const struct garnet_vt_encode_color *color);
VkResult garnet_vt_record_h264_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                     const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                     const struct garnet_vt_h264_encode_state *state, bool keyframe, int32_t qp,
                                     const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                     struct garnet_vt_h264_encode_state *pending);
