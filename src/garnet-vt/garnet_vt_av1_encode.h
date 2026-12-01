#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_av1_encoder {
    VkVideoEncodeAV1SessionParametersCreateInfoKHR info;
    StdVideoAV1SequenceHeader sequence;
    StdVideoAV1ColorConfig color;
    StdVideoEncodeAV1OperatingPointInfo operatingPoint;
};

struct garnet_vt_av1_encode_state {
    StdVideoEncodeAV1ReferenceInfo reference;
    uint8_t slot;
    bool valid;
};

struct garnet_vt_av1_encode_pic {
    uint32_t dpbSlotCount;
    uint8_t setupSlot;
    int8_t l0Slot;
    int8_t l1Slot;
    bool keyframe;
    bool showFrame;
    bool showableFrame;
    bool isReference;
    uint8_t orderHint;
    VkExtent2D displayExtent;
    bool padded;
    bool initialized;
    const StdVideoEncodeAV1ReferenceInfo *dpbRefs;
};

VkResult garnet_vt_av1_encode_parameters(struct garnet_vt_av1_encoder *encoder, VkExtent2D extent,
                                         uint32_t depth, StdVideoAV1Level level);
VkResult garnet_vt_av1_encode_parameters_ex(struct garnet_vt_av1_encoder *encoder, VkExtent2D extent,
                                            uint32_t depth, StdVideoAV1Level level,
                                            const struct garnet_vt_encode_color *color);
VkResult garnet_vt_record_av1_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                    const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                    const struct garnet_vt_av1_encode_state *state, bool keyframe, bool padded, uint32_t qindex,
                                    const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                    struct garnet_vt_av1_encode_state *pending);
VkResult garnet_vt_record_av1_encode_pic(const struct garnet_video_device *device,
                                        const struct garnet_vt_session *session,
                                        VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                        const VkVideoPictureResourceInfoKHR *source,
                                        const VkVideoPictureResourceInfoKHR *slots,
                                        const struct garnet_vt_av1_encode_pic *pic, uint32_t qindex,
                                        const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                        StdVideoEncodeAV1ReferenceInfo *outRef);
