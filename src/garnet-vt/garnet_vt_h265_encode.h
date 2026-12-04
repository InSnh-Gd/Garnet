#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_h265_encoder {
    VkVideoEncodeH265SessionParametersCreateInfoKHR info;
    VkVideoEncodeH265SessionParametersAddInfoKHR add;
    StdVideoH265VideoParameterSet vps;
    StdVideoH265SequenceParameterSet sps;
    StdVideoH265SequenceParameterSetVui vui;
    StdVideoH265PictureParameterSet pps;
    StdVideoH265ProfileTierLevel profile;
    StdVideoH265DecPicBufMgr manager;
};

struct garnet_vt_h265_encode_state {
    StdVideoEncodeH265ReferenceInfo reference;
    uint8_t slot;
    bool valid;
};

struct garnet_vt_h265_encode_pic {
    uint32_t dpbSlotCount;
    uint8_t setupSlot;
    int8_t l0Slot;
    int8_t l1Slot;
    bool hasKeepPosRef;
    uint8_t keepPosRefSlot;
    StdVideoH265PictureType pictureType;
    bool isReference;
    uint8_t temporalId;
    int32_t poc;
    bool initialized;
    const StdVideoEncodeH265ReferenceInfo *dpbRefs;
};

VkResult garnet_vt_h265_encode_parameters(struct garnet_vt_h265_encoder *encoder, VkExtent2D extent,
                                          uint32_t depth, StdVideoH265LevelIdc level);
VkResult garnet_vt_h265_encode_parameters_ex(struct garnet_vt_h265_encoder *encoder, VkExtent2D extent,
                                             uint32_t depth, StdVideoH265LevelIdc level,
                                             const struct garnet_vt_encode_color *color);
VkResult garnet_vt_h265_encode_parameters_cropped(struct garnet_vt_h265_encoder *encoder,
                                                  VkExtent2D codedExtent, VkExtent2D displayExtent,
                                                  uint32_t depth, StdVideoH265LevelIdc level,
                                                  const struct garnet_vt_encode_color *color);
VkResult garnet_vt_h265_encode_parameters_gop(struct garnet_vt_h265_encoder *encoder,
                                              VkExtent2D codedExtent, VkExtent2D displayExtent,
                                              uint32_t depth, StdVideoH265LevelIdc level,
                                              uint8_t maxDecPicBuffering, uint8_t maxNumReorderPics,
                                              uint8_t maxSubLayers,
                                              const struct garnet_vt_encode_color *color);
VkResult garnet_vt_record_h265_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                     const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                     const struct garnet_vt_h265_encode_state *state, bool keyframe, int32_t qp,
                                     const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                     struct garnet_vt_h265_encode_state *pending);
VkResult garnet_vt_record_h265_encode_pic(const struct garnet_video_device *device,
                                         const struct garnet_vt_session *session,
                                         VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                         const VkVideoPictureResourceInfoKHR *source,
                                         const VkVideoPictureResourceInfoKHR *slots,
                                         const struct garnet_vt_h265_encode_pic *pic, int32_t qp,
                                         const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                         StdVideoEncodeH265ReferenceInfo *outRef);
