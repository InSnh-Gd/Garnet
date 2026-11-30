#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_av1_parameters {
    VkVideoDecodeAV1SessionParametersCreateInfoKHR info;
    StdVideoAV1SequenceHeader sequence;
    StdVideoAV1ColorConfig color;
    StdVideoAV1TimingInfo timing;
    uint8_t sequencePayload[256];
    uint16_t sequenceBytes;
    bool decoderModel;
    uint8_t bufferRemovalTimeLengthMinus1;
    uint8_t framePresentationTimeLengthMinus1;
    uint8_t operatingPointsCntMinus1;
    uint32_t opDecoderModelMask;
    uint16_t operatingPointIdc[32];
};

VkResult garnet_vt_av1_config(struct garnet_vt_av1_parameters *parameters, const uint8_t *configuration, size_t bytes);
VkResult garnet_vt_av1_parse_sequence(struct garnet_vt_av1_parameters *parameters, const uint8_t *payload, size_t bytes);
void garnet_vt_av1_rebind_parameters(struct garnet_vt_av1_parameters *parameters);
VkResult garnet_vt_av1_replace_parameters(const struct garnet_video_device *device, struct garnet_vt_session *session,
                                          struct garnet_vt_av1_parameters *parameters, const uint8_t *payload, size_t bytes);
VkResult garnet_vt_av1_decode_session(const struct garnet_video_device *device,
                                     const struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session);
