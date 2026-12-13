#pragma once

#include "garnet_vt_images.h"
#include "garnet_vt_session.h"

#define GARNET_VT_VP9_MAX_SUPERFRAME_FRAMES 8

struct garnet_vt_vp9_slice {
    size_t offset;
    size_t size;
};

struct garnet_vt_vp9_frame {
    VkExtent2D extent;
    int32_t slot;
    bool showExisting;
    uint8_t showExistingIdx;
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
    bool initialized;
};

struct garnet_vt_vp9_tu_result {
    uint32_t frameCount;
    uint32_t decodeCount;
    uint16_t slotAllocMask;
    uint16_t dpbWrittenMask;
    int8_t outputSlot;
    bool hasOutput;
    bool needsScratchOutput;
    VkExtent2D maxFrameExtent;
    VkExtent2D outputExtent;
    bool requiresSessionResize;
    bool keyReset;
};

typedef VkResult (*garnet_vt_vp9_flush_fn)(void *context);

VkResult garnet_vt_vp9_parse_superframe(const uint8_t *sample, size_t bytes,
                                        struct garnet_vt_vp9_slice frames[GARNET_VT_VP9_MAX_SUPERFRAME_FRAMES],
                                        uint32_t *countOut);
VkResult garnet_vt_vp9_frame_init(struct garnet_vt_vp9_frame *frame, const uint8_t *sample, size_t bytes,
                                 const struct garnet_vt_vp9_frame *previous, const struct garnet_vt_vp9_reference *references);
VkResult garnet_vt_inspect_vp9_tu(const uint8_t *sample, size_t bytes, VkExtent2D codedExtent, uint32_t bitDepth,
                                  bool fullRange, const struct garnet_vt_vp9_dpb *dpb,
                                  struct garnet_vt_vp9_tu_result *summary);
VkResult garnet_vt_vp9_resize_session(const struct garnet_video_device *device, const struct garnet_vt_profile *profile,
                                      VkExtent2D newExtent, VkFormat pixelFormat, struct garnet_vt_session *session,
                                      struct garnet_vt_dpb_image *dpb,
                                      struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                      struct garnet_vt_output_pool *outputPool, struct garnet_vt_vp9_dpb *vp9Dpb,
                                      VkExtent2D *codedOut, bool *initializedDpb);
VkResult garnet_vt_record_vp9_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                 const uint8_t *sample, size_t bytes, VkExtent2D codedExtent,
                                 struct garnet_vt_optimal_image *scratchOutput,
                                 struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                 const VkVideoPictureResourceInfoKHR dpbSlots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                 const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_dpb *pending,
                                 garnet_vt_vp9_flush_fn flushVideo, void *flushContext,
                                 struct garnet_vt_vp9_tu_result *resultOut);
VkResult garnet_vt_record_vp9(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream, size_t bytes,
                              const VkVideoPictureResourceInfoKHR *output,
                              const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                              const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_frame *pending);
void garnet_vt_vp9_dpb_copy(struct garnet_vt_vp9_dpb *dst, const struct garnet_vt_vp9_dpb *src);
void garnet_vt_commit_vp9(struct garnet_vt_vp9_dpb *dpb, const struct garnet_vt_vp9_frame *decoded);
void garnet_vt_vp9_dpb_clear_slot(struct garnet_vt_vp9_dpb *dpb, int32_t slot);
void garnet_vt_vp9_dpb_clear_mask(struct garnet_vt_vp9_dpb *dpb, uint16_t slotMask);
void garnet_vt_vp9_dpb_reset(struct garnet_vt_vp9_dpb *dpb);
bool garnet_vt_vp9_failure_mutates_dpb(const struct garnet_vt_vp9_tu_result *summary, bool inspected, bool partialFlushed);
