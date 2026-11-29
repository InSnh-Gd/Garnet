#pragma once

#include "garnet_vt_session.h"

struct garnet_vt_vp9_frame {
    VkExtent2D extent;
    int32_t slot;
    VkVideoDecodeVP9PictureInfoKHR picture;
    StdVideoDecodeVP9PictureInfo std;
    StdVideoVP9ColorConfig color;
    StdVideoVP9LoopFilter filter;
    StdVideoVP9Segmentation segmentation;
};

struct garnet_vt_vp9_reference {
    VkExtent2D extent;
    int32_t slot;
};

struct garnet_vt_vp9_dpb {
    struct garnet_vt_vp9_frame previous;
    struct garnet_vt_vp9_reference references[STD_VIDEO_VP9_NUM_REF_FRAMES];
};

VkResult garnet_vt_vp9_frame_init(struct garnet_vt_vp9_frame *frame, const uint8_t *sample, size_t bytes,
                                 const struct garnet_vt_vp9_frame *previous, const struct garnet_vt_vp9_reference *references);
VkResult garnet_vt_record_vp9(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream, size_t bytes,
                              const VkVideoPictureResourceInfoKHR *output,
                              const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                              const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_frame *pending);
void garnet_vt_commit_vp9(struct garnet_vt_vp9_dpb *dpb, const struct garnet_vt_vp9_frame *decoded);
