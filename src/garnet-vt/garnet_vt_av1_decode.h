#pragma once

#include "garnet_vt_av1.h"
#include "garnet_vt_images.h"

struct garnet_vt_av1_reference {
    StdVideoDecodeAV1ReferenceInfo info;
    StdVideoAV1LoopFilter filter;
    StdVideoAV1Segmentation segmentation;
    StdVideoAV1GlobalMotion globalMotion;
    StdVideoAV1FilmGrain grain;
    uint32_t frameId;
    uint32_t upscaledWidth, height;
    bool valid, applyGrain;
};

struct garnet_vt_av1_dpb {
    struct garnet_vt_av1_reference slots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    uint8_t map[STD_VIDEO_AV1_NUM_REF_FRAMES];
    uint8_t mirrorMap[STD_VIDEO_AV1_NUM_REF_FRAMES];
    bool initialized;
};

struct garnet_vt_av1_tu_result {
    uint32_t frameCount;
    uint32_t decodeCount;
    const uint8_t *sequencePayload;
    uint16_t sequenceBytes;
    uint16_t dpbWrittenMask;
    uint8_t mirrorAllocMask;
    uint8_t mirrorWrittenMask;
    bool needsScratchOutput;
    bool hasOutput;
    bool outputIsMirror;
    int8_t outputMirrorIndex;
    int8_t outputDpbSlot;
    bool outputWasWritten;
    VkExtent2D sequenceExtent;
    VkExtent2D outputExtent;
    bool requiresSessionResize;
    bool keyReset;
};

typedef VkResult (*garnet_vt_av1_flush_fn)(void *context);

void garnet_vt_av1_dpb_clear_slot(struct garnet_vt_av1_dpb *dpb, int32_t slot);
void garnet_vt_av1_dpb_clear_mask(struct garnet_vt_av1_dpb *dpb, uint16_t slotMask);

VkResult garnet_vt_inspect_av1_tu(const struct garnet_vt_av1_parameters *parameters, const uint8_t *sample, size_t bytes,
                                  VkExtent2D codedExtent, const struct garnet_vt_av1_dpb *state,
                                  struct garnet_vt_av1_tu_result *summary);

VkResult garnet_vt_av1_resize_session(const struct garnet_video_device *device, struct garnet_vt_profile *profile,
                                      const uint8_t *sequencePayload, size_t sequenceBytes, VkFormat pixelFormat,
                                      struct garnet_vt_av1_parameters *parameters, struct garnet_vt_session *session,
                                      struct garnet_vt_optimal_image slotImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                                      struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                      struct garnet_vt_output_pool *outputPool, struct garnet_vt_av1_dpb *dpb,
                                      VkExtent2D *codedOut, bool *initializedDpb);

VkResult garnet_vt_record_av1_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                 const struct garnet_vt_bitstream *bitstream, size_t bytes, VkExtent2D codedExtent,
                                 struct garnet_vt_optimal_image *scratchOutput,
                                 struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES],
                                 struct garnet_vt_optimal_image dpbImages[STD_VIDEO_AV1_NUM_REF_FRAMES + 1],
                                 const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending,
                                 garnet_vt_av1_flush_fn flushVideo, void *flushContext,
                                 struct garnet_vt_av1_tu_result *resultOut);

VkResult garnet_vt_record_av1_decode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                     const struct garnet_vt_bitstream *bitstream, size_t bytes,
                                     const VkVideoPictureResourceInfoKHR *destination, const VkVideoPictureResourceInfoKHR *slots,
                                     const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending);
