#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_h265_parameters {
    VkVideoDecodeH265SessionParametersCreateInfoKHR info;
    VkVideoDecodeH265SessionParametersAddInfoKHR add;
    StdVideoH265VideoParameterSet vps;
    StdVideoH265SequenceParameterSet sps;
    StdVideoH265PictureParameterSet pps;
    StdVideoH265ProfileTierLevel vpsProfile, spsProfile;
    StdVideoH265DecPicBufMgr vpsBuffering, spsBuffering;
    StdVideoH265ShortTermRefPicSet shortTerm[64];
    bool fullRange;
};

struct garnet_vt_h265_dpb {
    StdVideoDecodeH265ReferenceInfo references[16];
    int32_t previousPoc;
    uint16_t active;
    bool initialized;
};

VkResult garnet_vt_h265_parameters_init(struct garnet_vt_h265_parameters *parameters, const uint8_t *const nals[3],
                                       const size_t bytes[3]);
VkResult garnet_vt_h265_decode_session(const struct garnet_video_device *device,
                                      const struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session);
VkResult garnet_vt_record_h265(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t count, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                              struct garnet_vt_h265_dpb *pending);
