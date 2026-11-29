#pragma once

#include "garnet_vt_av1.h"

struct garnet_vt_av1_reference {
    StdVideoDecodeAV1ReferenceInfo info;
    StdVideoAV1LoopFilter filter;
    StdVideoAV1Segmentation segmentation;
    StdVideoAV1FilmGrain grain;
    bool valid, applyGrain;
};

struct garnet_vt_av1_dpb {
    struct garnet_vt_av1_reference slots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    uint8_t map[STD_VIDEO_AV1_NUM_REF_FRAMES];
    bool initialized;
};

VkResult garnet_vt_record_av1_decode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                    const struct garnet_vt_bitstream *bitstream, size_t bytes,
                                    const VkVideoPictureResourceInfoKHR *destination, const VkVideoPictureResourceInfoKHR *slots,
                                    const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending);
