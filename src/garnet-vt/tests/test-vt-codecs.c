#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_vt_av1.h"
#include "garnet_vt_av1_decode.h"
#include "garnet_vt_av1_encode.h"
#include "garnet_vt_h264.h"
#include "garnet_vt_h264_encode.h"
#include "garnet_vt_h265.h"
#include "garnet_vt_h265_encode.h"
#include "garnet_vt_images.h"
#include "garnet_vt_session.h"
#include "garnet_vt_surface_layout.h"
#include "garnet_vt_vp9.h"

/* ---------- Bitstream writer helpers ---------- */

struct bit_writer {
    uint8_t data[1024];
    size_t bits;
};

static void bw_put(struct bit_writer *w, uint32_t value, unsigned count) {
    assert(w->bits + count <= sizeof(w->data) * 8);
    for (unsigned i = 0; i < count; ++i) {
        const unsigned bit = (value >> (count - 1u - i)) & 1u;
        const size_t pos = w->bits++;
        if (bit) w->data[pos >> 3] |= (uint8_t)(1u << (7u - (pos & 7u)));
    }
}

static void bw_ue(struct bit_writer *w, uint32_t value) {
    const uint32_t codeNum = value + 1u;
    unsigned bits = 0;
    for (uint32_t v = codeNum; v; v >>= 1) ++bits;
    bw_put(w, 0, bits - 1u);
    bw_put(w, codeNum, bits);
}

static void bw_se(struct bit_writer *w, int32_t value) {
    const uint32_t mapped = value <= 0 ? (uint32_t)(-2 * value) : (uint32_t)(2 * value - 1);
    bw_ue(w, mapped);
}

static void bw_rbsp_trailing(struct bit_writer *w) {
    bw_put(w, 1, 1);
    while (w->bits & 7u) bw_put(w, 0, 1);
}

static size_t rbsp_to_ebsp(const uint8_t *rbsp, size_t rbspBytes, uint8_t *ebsp, size_t cap,
                           const uint8_t *header, size_t headerBytes) {
    size_t out = 0;
    assert(headerBytes <= cap);
    memcpy(ebsp, header, headerBytes);
    out += headerBytes;
    unsigned zeros = 0;
    for (size_t i = 0; i < rbspBytes; ++i) {
        if (zeros == 2 && rbsp[i] <= 3) {
            assert(out < cap);
            ebsp[out++] = 3;
            zeros = 0;
        }
        assert(out < cap);
        ebsp[out++] = rbsp[i];
        zeros = rbsp[i] == 0 ? zeros + 1u : 0;
    }
    return out;
}

/* ---------- Shared Vulkan Mock Fixture ---------- */

static struct {
    uint64_t nextHandle;
    unsigned liveSessions, liveParams, liveMemories, liveImages, liveViews;
    unsigned createImageCalls, failCreateImageAt;
    unsigned createSessionCalls, failCreateSessionAt;
    VkExtent2D lastSessionExtent;
    uint32_t lastSessionDpbSlots;
    unsigned beginCount, controlCount, decodeCount, encodeCount, endCount;
    VkVideoCodingControlFlagsKHR lastControlFlags;
    const void *lastBeginPNext;
    const void *lastControlPNext;
    VkExtent2D lastDstExtent;
    VkExtent2D lastSetupExtent;
    VkExtent2D lastRefExtents[16];
    int32_t lastRefSlots[16];
    uint32_t lastRefCount;
    StdVideoDecodeH264PictureInfo lastH264Pic;
    StdVideoDecodeH265PictureInfo lastH265Pic;
    StdVideoDecodeH265ReferenceInfo lastH265RefInfos[16];
    bool hasLastH264Pic, hasLastH265Pic;
    VkResult submitResult;
    VkResult waitResult;
    uint64_t lastWaitTimeout;
    unsigned waitCalls;
} mock;

static void mock_reset(void) {
    memset(&mock, 0, sizeof(mock));
    mock.nextHandle = 100;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_get_video_caps(VkPhysicalDevice pd, const VkVideoProfileInfoKHR *profile,
                                                          VkVideoCapabilitiesKHR *caps) {
    (void)pd;
    caps->minBitstreamBufferOffsetAlignment = 128;
    caps->minBitstreamBufferSizeAlignment = 256;
    caps->pictureAccessGranularity = (VkExtent2D){16, 16};
    caps->minCodedExtent = (VkExtent2D){16, 16};
    caps->maxCodedExtent = (VkExtent2D){8192, 4352};
    caps->maxDpbSlots = 17;
    caps->maxActiveReferencePictures = 16;
    for (VkBaseOutStructure *n = caps->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR) {
            ((VkVideoDecodeCapabilitiesKHR *)n)->flags = VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR) {
            VkVideoEncodeCapabilitiesKHR *e = (VkVideoEncodeCapabilitiesKHR *)n;
            e->rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                                  VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                                  VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
            e->maxRateControlLayers = 1;
            e->maxBitrate = 100000000;
        }
    }
    (void)profile;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_get_video_formats(VkPhysicalDevice pd,
                                                             const VkPhysicalDeviceVideoFormatInfoKHR *info,
                                                             uint32_t *count, VkVideoFormatPropertiesKHR *props) {
    (void)pd;
    (void)info;
    const VkFormat fmts[] = {
        VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
    };
    if (!props) {
        *count = 2;
        return VK_SUCCESS;
    }
    for (uint32_t i = 0; i < *count && i < 2; ++i) props[i].format = fmts[i];
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_get_mem_props(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *props) {
    (void)pd;
    *props = (VkPhysicalDeviceMemoryProperties){
        .memoryTypeCount = 1,
        .memoryTypes = {{ .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT }},
    };
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_session(VkDevice dev, const VkVideoSessionCreateInfoKHR *info,
                                                         const VkAllocationCallbacks *alloc, VkVideoSessionKHR *out) {
    (void)dev;
    (void)alloc;
    ++mock.createSessionCalls;
    if (mock.failCreateSessionAt && mock.createSessionCalls == mock.failCreateSessionAt)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    mock.lastSessionExtent = info->maxCodedExtent;
    mock.lastSessionDpbSlots = info->maxDpbSlots;
    *out = (VkVideoSessionKHR)(uintptr_t)(++mock.nextHandle);
    ++mock.liveSessions;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_session(VkDevice dev, VkVideoSessionKHR s, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (s) {
        assert(mock.liveSessions > 0);
        --mock.liveSessions;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_session_mem_reqs(VkDevice dev, VkVideoSessionKHR s, uint32_t *count,
                                                            VkVideoSessionMemoryRequirementsKHR *reqs) {
    (void)dev;
    (void)s;
    if (!reqs) {
        *count = 1;
        return VK_SUCCESS;
    }
    reqs[0].memoryBindIndex = 0;
    reqs[0].memoryRequirements.size = 4096;
    reqs[0].memoryRequirements.memoryTypeBits = 1;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bind_session_mem(VkDevice dev, VkVideoSessionKHR s, uint32_t count,
                                                            const VkBindVideoSessionMemoryInfoKHR *infos) {
    (void)dev;
    (void)s;
    (void)count;
    (void)infos;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_params(VkDevice dev, const VkVideoSessionParametersCreateInfoKHR *info,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkVideoSessionParametersKHR *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    *out = (VkVideoSessionParametersKHR)(uintptr_t)(++mock.nextHandle);
    ++mock.liveParams;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_params(VkDevice dev, VkVideoSessionParametersKHR p,
                                                      const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (p) {
        assert(mock.liveParams > 0);
        --mock.liveParams;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *info,
                                                     const VkAllocationCallbacks *alloc, VkDeviceMemory *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    *out = (VkDeviceMemory)(uintptr_t)(++mock.nextHandle);
    ++mock.liveMemories;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_free_mem(VkDevice dev, VkDeviceMemory m, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (m) {
        assert(mock.liveMemories > 0);
        --mock.liveMemories;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_image(VkDevice dev, const VkImageCreateInfo *info,
                                                        const VkAllocationCallbacks *alloc, VkImage *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    ++mock.createImageCalls;
    if (mock.failCreateImageAt && mock.createImageCalls == mock.failCreateImageAt)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = (VkImage)(uintptr_t)(++mock.nextHandle);
    ++mock.liveImages;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_image(VkDevice dev, VkImage img, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (img) {
        assert(mock.liveImages > 0);
        --mock.liveImages;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_img_mem_reqs(VkDevice dev, const VkImageMemoryRequirementsInfo2 *info,
                                                    VkMemoryRequirements2 *reqs) {
    (void)dev;
    (void)info;
    reqs->memoryRequirements.size = 4096;
    reqs->memoryRequirements.memoryTypeBits = 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_bind_image(VkDevice dev, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    (void)dev;
    (void)img;
    (void)mem;
    (void)off;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_create_view(VkDevice dev, const VkImageViewCreateInfo *info,
                                                       const VkAllocationCallbacks *alloc, VkImageView *out) {
    (void)dev;
    (void)info;
    (void)alloc;
    *out = (VkImageView)(uintptr_t)(++mock.nextHandle);
    ++mock.liveViews;
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL mock_destroy_view(VkDevice dev, VkImageView v, const VkAllocationCallbacks *alloc) {
    (void)dev;
    (void)alloc;
    if (v) {
        assert(mock.liveViews > 0);
        --mock.liveViews;
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_barrier2(VkCommandBuffer cmd, const VkDependencyInfo *dep) {
    (void)cmd;
    (void)dep;
}

static VKAPI_ATTR void VKAPI_CALL mock_begin_coding(VkCommandBuffer cmd, const VkVideoBeginCodingInfoKHR *info) {
    (void)cmd;
    ++mock.beginCount;
    mock.lastBeginPNext = info->pNext;
}

static VKAPI_ATTR void VKAPI_CALL mock_control_coding(VkCommandBuffer cmd, const VkVideoCodingControlInfoKHR *info) {
    (void)cmd;
    ++mock.controlCount;
    mock.lastControlFlags = info->flags;
    mock.lastControlPNext = info->pNext;
}

static VKAPI_ATTR void VKAPI_CALL mock_decode_video(VkCommandBuffer cmd, const VkVideoDecodeInfoKHR *info) {
    (void)cmd;
    ++mock.decodeCount;
    mock.lastDstExtent = info->dstPictureResource.codedExtent;
    if (info->pSetupReferenceSlot && info->pSetupReferenceSlot->pPictureResource)
        mock.lastSetupExtent = info->pSetupReferenceSlot->pPictureResource->codedExtent;
    mock.lastRefCount = info->referenceSlotCount;
    for (uint32_t i = 0; i < info->referenceSlotCount && i < 16; ++i) {
        mock.lastRefSlots[i] = info->pReferenceSlots[i].slotIndex;
        mock.lastRefExtents[i] = info->pReferenceSlots[i].pPictureResource->codedExtent;
        for (const VkBaseInStructure *n = info->pReferenceSlots[i].pNext; n; n = n->pNext) {
            if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR) {
                const VkVideoDecodeH265DpbSlotInfoKHR *slot = (const void *)n;
                if (slot->pStdReferenceInfo) mock.lastH265RefInfos[i] = *slot->pStdReferenceInfo;
            }
        }
    }
    for (const VkBaseInStructure *n = info->pNext; n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR) {
            const VkVideoDecodeH264PictureInfoKHR *p = (const void *)n;
            mock.lastH264Pic = *p->pStdPictureInfo;
            mock.hasLastH264Pic = true;
        } else if (n->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR) {
            const VkVideoDecodeH265PictureInfoKHR *p = (const void *)n;
            mock.lastH265Pic = *p->pStdPictureInfo;
            mock.hasLastH265Pic = true;
        }
    }
}

static VKAPI_ATTR void VKAPI_CALL mock_encode_video(VkCommandBuffer cmd, const VkVideoEncodeInfoKHR *info) {
    (void)cmd;
    (void)info;
    ++mock.encodeCount;
}

static VKAPI_ATTR void VKAPI_CALL mock_begin_query(VkCommandBuffer cmd, VkQueryPool qp, uint32_t q, VkQueryControlFlags f) {
    (void)cmd; (void)qp; (void)q; (void)f;
}

static VKAPI_ATTR void VKAPI_CALL mock_end_query(VkCommandBuffer cmd, VkQueryPool qp, uint32_t q) {
    (void)cmd; (void)qp; (void)q;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_wait_semaphores(VkDevice dev, const VkSemaphoreWaitInfo *info,
                                                            uint64_t timeout) {
    (void)dev;
    (void)info;
    ++mock.waitCalls;
    mock.lastWaitTimeout = timeout;
    return mock.waitResult;
}

static VKAPI_ATTR VkResult VKAPI_CALL mock_queue_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits,
                                                        VkFence fence) {
    (void)queue;
    (void)count;
    (void)submits;
    (void)fence;
    return mock.submitResult;
}

static VKAPI_ATTR void VKAPI_CALL mock_end_coding(VkCommandBuffer cmd, const VkVideoEndCodingInfoKHR *info) {
    (void)cmd;
    (void)info;
    ++mock.endCount;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_inst_proc(VkInstance inst, const char *name) {
    (void)inst;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoCapabilitiesKHR")) return (PFN_vkVoidFunction)mock_get_video_caps;
    if (!strcmp(name, "vkGetPhysicalDeviceVideoFormatPropertiesKHR")) return (PFN_vkVoidFunction)mock_get_video_formats;
    if (!strcmp(name, "vkGetPhysicalDeviceMemoryProperties")) return (PFN_vkVoidFunction)mock_get_mem_props;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_dev_proc(VkDevice dev, const char *name) {
    (void)dev;
    if (!strcmp(name, "vkCreateVideoSessionKHR")) return (PFN_vkVoidFunction)mock_create_session;
    if (!strcmp(name, "vkDestroyVideoSessionKHR")) return (PFN_vkVoidFunction)mock_destroy_session;
    if (!strcmp(name, "vkGetVideoSessionMemoryRequirementsKHR")) return (PFN_vkVoidFunction)mock_session_mem_reqs;
    if (!strcmp(name, "vkBindVideoSessionMemoryKHR")) return (PFN_vkVoidFunction)mock_bind_session_mem;
    if (!strcmp(name, "vkCreateVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mock_create_params;
    if (!strcmp(name, "vkDestroyVideoSessionParametersKHR")) return (PFN_vkVoidFunction)mock_destroy_params;
    if (!strcmp(name, "vkAllocateMemory")) return (PFN_vkVoidFunction)mock_alloc_mem;
    if (!strcmp(name, "vkFreeMemory")) return (PFN_vkVoidFunction)mock_free_mem;
    if (!strcmp(name, "vkCreateImage")) return (PFN_vkVoidFunction)mock_create_image;
    if (!strcmp(name, "vkDestroyImage")) return (PFN_vkVoidFunction)mock_destroy_image;
    if (!strcmp(name, "vkGetImageMemoryRequirements2")) return (PFN_vkVoidFunction)mock_img_mem_reqs;
    if (!strcmp(name, "vkBindImageMemory")) return (PFN_vkVoidFunction)mock_bind_image;
    if (!strcmp(name, "vkCreateImageView")) return (PFN_vkVoidFunction)mock_create_view;
    if (!strcmp(name, "vkDestroyImageView")) return (PFN_vkVoidFunction)mock_destroy_view;
    if (!strcmp(name, "vkCmdPipelineBarrier2")) return (PFN_vkVoidFunction)mock_barrier2;
    if (!strcmp(name, "vkCmdBeginVideoCodingKHR")) return (PFN_vkVoidFunction)mock_begin_coding;
    if (!strcmp(name, "vkCmdControlVideoCodingKHR")) return (PFN_vkVoidFunction)mock_control_coding;
    if (!strcmp(name, "vkCmdDecodeVideoKHR")) return (PFN_vkVoidFunction)mock_decode_video;
    if (!strcmp(name, "vkCmdEncodeVideoKHR")) return (PFN_vkVoidFunction)mock_encode_video;
    if (!strcmp(name, "vkCmdBeginQuery")) return (PFN_vkVoidFunction)mock_begin_query;
    if (!strcmp(name, "vkCmdEndQuery")) return (PFN_vkVoidFunction)mock_end_query;
    if (!strcmp(name, "vkCmdEndVideoCodingKHR")) return (PFN_vkVoidFunction)mock_end_coding;
    if (!strcmp(name, "vkWaitSemaphores")) return (PFN_vkVoidFunction)mock_wait_semaphores;
    return NULL;
}

static struct garnet_video_device make_mock_device(void) {
    return (struct garnet_video_device){
        .instance = (VkInstance)(uintptr_t)1,
        .physicalDevice = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)3,
        .videoQueue = (VkQueue)(uintptr_t)4,
        .graphicsQueue = (VkQueue)(uintptr_t)5,
        .videoFamily = 1,
        .graphicsFamily = 0,
        .submit = mock_queue_submit,
        .getInstanceProcAddr = mock_inst_proc,
        .getDeviceProcAddr = mock_dev_proc,
    };
}

/* ---------- 1. H.264 VUI HRD, Scaling Lists, Multi-SPS/PPS ---------- */

static void write_h264_hrd(struct bit_writer *w, uint32_t cpbCntMinus1) {
    bw_ue(w, cpbCntMinus1);
    bw_put(w, 4, 4); /* bit_rate_scale */
    bw_put(w, 3, 4); /* cpb_size_scale */
    for (uint32_t i = 0; i <= cpbCntMinus1; ++i) {
        bw_ue(w, 1000u + i); /* bit_rate_value_minus1 */
        bw_ue(w, 2000u + i); /* cpb_size_value_minus1 */
        bw_put(w, i & 1u, 1); /* cbr_flag */
    }
    bw_put(w, 23, 5); /* initial_cpb_removal_delay_length_minus1 */
    bw_put(w, 23, 5); /* cpb_removal_delay_length_minus1 */
    bw_put(w, 23, 5); /* dpb_output_delay_length_minus1 */
    bw_put(w, 24, 5); /* time_offset_length */
}

static size_t build_h264_sps(uint8_t *out, size_t cap, uint32_t spsId, uint32_t widthMbs, uint32_t heightMbs,
                             uint32_t maxRefs, bool withScaling, bool withHrd) {
    struct bit_writer w = {0};
    bw_put(&w, 100, 8); /* High profile */
    bw_put(&w, 0, 8);   /* constraint flags */
    bw_put(&w, 40, 8);  /* level 4.0 */
    bw_ue(&w, spsId);
    bw_ue(&w, 1); /* chroma_format_idc = 4:2:0 */
    bw_ue(&w, 0); /* bit_depth_luma_minus8 */
    bw_ue(&w, 0); /* bit_depth_chroma_minus8 */
    bw_put(&w, 0, 1); /* qpprime_y_zero_transform_bypass_flag */
    bw_put(&w, withScaling ? 1 : 0, 1); /* seq_scaling_matrix_present_flag */
    if (withScaling) {
        /* List 0 (4x4 Intra): custom [10, 12, 12, ...], delta = +2, +2, 0..0 */
        bw_put(&w, 1, 1);
        bw_se(&w, 2);  /* 8 + 2 = 10 */
        bw_se(&w, 2);  /* 10 + 2 = 12 */
        for (int j = 2; j < 16; ++j) bw_se(&w, 0);
        /* List 1 (4x4 Intra): absent -> Rule A copies List 0 */
        bw_put(&w, 0, 1);
        /* List 2 (4x4 Intra): absent -> Rule A copies List 1 (= List 0) */
        bw_put(&w, 0, 1);
        /* List 3 (4x4 Inter): present with useDefault (delta = -8 -> 0 at j=0) */
        bw_put(&w, 1, 1);
        bw_se(&w, -8);
        /* List 4 (4x4 Inter): absent -> Rule A copies List 3 (Default_4x4_Inter) */
        bw_put(&w, 0, 1);
        /* List 5 (4x4 Inter): absent -> Rule A copies List 4 */
        bw_put(&w, 0, 1);
        /* List 6 (8x8 Intra): custom [20, 21, 21, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 12); /* 8 + 12 = 20 */
        bw_se(&w, 1);  /* 20 + 1 = 21 */
        for (int j = 2; j < 64; ++j) bw_se(&w, 0);
        /* List 7 (8x8 Inter): absent -> Rule A uses Default_8x8_Inter */
        bw_put(&w, 0, 1);
    }
    bw_ue(&w, 0); /* log2_max_frame_num_minus4 */
    bw_ue(&w, 0); /* pic_order_cnt_type */
    bw_ue(&w, 0); /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_ue(&w, maxRefs);
    bw_put(&w, 0, 1); /* gaps_in_frame_num_value_allowed_flag */
    bw_ue(&w, widthMbs - 1u);
    bw_ue(&w, heightMbs - 1u);
    bw_put(&w, 1, 1); /* frame_mbs_only_flag */
    bw_put(&w, 1, 1); /* direct_8x8_inference_flag */
    bw_put(&w, 0, 1); /* frame_cropping_flag */
    bw_put(&w, withHrd ? 1 : 0, 1); /* vui_parameters_present_flag */
    if (withHrd) {
        bw_put(&w, 0, 1); /* aspect_ratio_info_present_flag */
        bw_put(&w, 0, 1); /* overscan_info_present_flag */
        bw_put(&w, 1, 1); /* video_signal_type_present_flag */
        bw_put(&w, 5, 3); /* video_format = Unspecified */
        bw_put(&w, 1, 1); /* video_full_range_flag = 1 */
        bw_put(&w, 1, 1); /* colour_description_present_flag */
        bw_put(&w, 1, 8); /* colour_primaries = BT.709 */
        bw_put(&w, 1, 8); /* transfer_characteristics = BT.709 */
        bw_put(&w, 1, 8); /* matrix_coefficients = BT.709 */
        bw_put(&w, 0, 1); /* chroma_loc_info_present_flag */
        bw_put(&w, 1, 1); /* timing_info_present_flag */
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 1, 1); /* fixed_frame_rate_flag */
        bw_put(&w, 1, 1); /* nal_hrd_parameters_present_flag */
        write_h264_hrd(&w, 1);
        bw_put(&w, 1, 1); /* vcl_hrd_parameters_present_flag */
        write_h264_hrd(&w, 0);
        bw_put(&w, 1, 1); /* low_delay_hrd_flag */
        bw_put(&w, 1, 1); /* pic_struct_present_flag */
        bw_put(&w, 1, 1); /* bitstream_restriction_flag */
        bw_put(&w, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
        bw_ue(&w, 0); /* max_bytes_per_pic_denom */
        bw_ue(&w, 0); /* max_bits_per_mb_denom */
        bw_ue(&w, 11); /* log2_max_mv_length_horizontal */
        bw_ue(&w, 11); /* log2_max_mv_length_vertical */
        bw_ue(&w, 2); /* max_num_reorder_frames */
        bw_ue(&w, 4); /* max_dec_frame_buffering */
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x67;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static size_t build_h264_pps(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t spsId, bool withScaling) {
    struct bit_writer w = {0};
    bw_ue(&w, ppsId);
    bw_ue(&w, spsId);
    bw_put(&w, 1, 1); /* entropy_coding_mode_flag (CABAC) */
    bw_put(&w, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
    bw_ue(&w, 0); /* num_slice_groups_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l0_default_active_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l1_default_active_minus1 */
    bw_put(&w, 0, 1); /* weighted_pred_flag */
    bw_put(&w, 0, 2); /* weighted_bipred_idc */
    bw_se(&w, 0); /* pic_init_qp_minus26 */
    bw_se(&w, 0); /* pic_init_qs_minus26 */
    bw_se(&w, 0); /* chroma_qp_index_offset */
    bw_put(&w, 1, 1); /* deblocking_filter_control_present_flag */
    bw_put(&w, 0, 1); /* constrained_intra_pred_flag */
    bw_put(&w, 0, 1); /* redundant_pic_cnt_present_flag */
    if (withScaling) {
        bw_put(&w, 1, 1); /* transform_8x8_mode_flag */
        bw_put(&w, 1, 1); /* pic_scaling_matrix_present_flag */
        /* List 0 absent -> Rule B copies SPS List 0 ([10, 12, ...]) */
        bw_put(&w, 0, 1);
        /* List 1 present -> custom [30, 30, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 22);
        for (int j = 1; j < 16; ++j) bw_se(&w, 0);
        /* Lists 2..5 absent */
        for (int i = 2; i < 6; ++i) bw_put(&w, 0, 1);
        /* List 6 (8x8 Intra) absent -> Rule B copies SPS List 6 ([20, 21, ...]) */
        bw_put(&w, 0, 1);
        /* List 7 (8x8 Inter) present -> custom [40, 40, ...] */
        bw_put(&w, 1, 1);
        bw_se(&w, 32);
        for (int j = 1; j < 64; ++j) bw_se(&w, 0);
        bw_se(&w, 0); /* second_chroma_qp_index_offset */
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x68;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static size_t build_h264_idr_slice(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t idrPicId) {
    struct bit_writer w = {0};
    bw_ue(&w, 0); /* first_mb_in_slice */
    bw_ue(&w, 7); /* slice_type = I (7) */
    bw_ue(&w, ppsId);
    bw_put(&w, 0, 4); /* frame_num */
    bw_ue(&w, idrPicId);
    bw_put(&w, 0, 4); /* pic_order_cnt_lsb */
    bw_put(&w, 0, 1); /* no_output_of_prior_pics_flag */
    bw_put(&w, 0, 1); /* long_term_reference_flag */
    bw_se(&w, 0); /* slice_qp_delta */
    bw_rbsp_trailing(&w);
    const uint8_t hdr = 0x65;
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, &hdr, 1);
}

static void test_h264_vui_hrd_and_scaling(void) {
    uint8_t sps[512], pps[512];
    const size_t spsLen = build_h264_sps(sps, sizeof(sps), 0, 40, 23, 2, true, true);
    const size_t ppsLen = build_h264_pps(pps, sizeof(pps), 0, 0, true);

    struct garnet_vt_h264_parameters params;
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen, pps, ppsLen) == VK_SUCCESS);

    /* VUI HRD + bitstream_restriction parsed accurately */
    assert(params.sps.flags.vui_parameters_present_flag == 1);
    assert(params.vui.flags.video_full_range_flag == 1);
    assert(params.vui.flags.bitstream_restriction_flag == 1);
    assert(params.vui.max_num_reorder_frames == 2);
    assert(params.vui.max_dec_frame_buffering == 4);

    /* SPS scaling lists + Rule A fallbacks */
    assert(params.sps.flags.seq_scaling_matrix_present_flag == 1);
    assert(params.sps.pScalingLists != NULL);
    assert(params.sps.pScalingLists->ScalingList4x4[0][0] == 10);
    assert(params.sps.pScalingLists->ScalingList4x4[0][1] == 12);
    assert(params.sps.pScalingLists->ScalingList4x4[1][0] == 10); /* Rule A: copy list 0 */
    assert(params.sps.pScalingLists->ScalingList4x4[3][0] == 10); /* Table 7-3 Default_4x4_Inter[0] == 10 */
    assert(params.sps.pScalingLists->ScalingList4x4[3][15] == 34); /* Table 7-3 Default_4x4_Inter[15] == 34 */
    assert(params.sps.pScalingLists->ScalingList4x4[4][15] == 34); /* Rule A: copy list 3 */
    assert(params.sps.pScalingLists->ScalingList8x8[0][0] == 20);
    assert(params.sps.pScalingLists->ScalingList8x8[0][1] == 21);
    assert(params.sps.pScalingLists->ScalingList8x8[1][0] == 9);  /* Table 7-4 Default_8x8_Inter[0] == 9 */

    /* PPS scaling lists + Rule B fallbacks */
    assert(params.pps.flags.pic_scaling_matrix_present_flag == 1);
    assert(params.pps.pScalingLists != NULL);
    assert(params.pps.pScalingLists->ScalingList4x4[0][0] == 10); /* Rule B: from SPS list 0 */
    assert(params.pps.pScalingLists->ScalingList4x4[1][0] == 30); /* Custom PPS list 1 */
    assert(params.pps.pScalingLists->ScalingList4x4[2][0] == 30); /* Rule B: copy PPS list 1 */
    assert(params.pps.pScalingLists->ScalingList8x8[0][0] == 20); /* Rule B: from SPS list 6 */
    assert(params.pps.pScalingLists->ScalingList8x8[1][0] == 40); /* Custom PPS list 7 */

    /* Truncated HRD SPS fails closed */
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen - 6, pps, ppsLen) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    /* Truncated PPS scaling list fails closed */
    assert(garnet_vt_h264_parameters_init(&params, sps, spsLen, pps, ppsLen - 4) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static void test_h264_multi_sps_pps(void) {
    uint8_t sps0[256], sps3[256], pps1[256], pps5[256], ppsBad[256];
    const size_t sps0Len = build_h264_sps(sps0, sizeof(sps0), 0, 40, 23, 2, false, false);
    const size_t sps3Len = build_h264_sps(sps3, sizeof(sps3), 3, 80, 45, 4, false, false);
    const size_t pps1Len = build_h264_pps(pps1, sizeof(pps1), 1, 0, false);
    const size_t pps5Len = build_h264_pps(pps5, sizeof(pps5), 5, 3, false);
    const size_t ppsBadLen = build_h264_pps(ppsBad, sizeof(ppsBad), 6, 9, false);

    const uint8_t *spsNals[] = { sps0, sps3 };
    const size_t spsSizes[] = { sps0Len, sps3Len };
    const uint8_t *ppsNals[] = { pps1, pps5 };
    const size_t ppsSizes[] = { pps1Len, pps5Len };

    struct garnet_vt_h264_parameters params;
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) == VK_SUCCESS);
    assert(params.spsCount == 2 && params.ppsCount == 2);
    assert(garnet_vt_h264_find_sps(&params, 3) != NULL &&
           garnet_vt_h264_find_sps(&params, 3)->pic_width_in_mbs_minus1 == 79);
    assert(garnet_vt_h264_find_pps(&params, 5) != NULL &&
           garnet_vt_h264_find_pps(&params, 5)->seq_parameter_set_id == 3);
    assert(garnet_vt_h264_find_sps(&params, 9) == NULL);

    /* Duplicate SPS ID rejected fail-closed */
    const uint8_t *dupSps[] = { sps0, sps0 };
    const size_t dupSpsSizes[] = { sps0Len, sps0Len };
    assert(garnet_vt_h264_parameters_init_many(&params, dupSps, dupSpsSizes, 2, ppsNals, ppsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    /* PPS referencing missing SPS rejected fail-closed */
    const uint8_t *badPps[] = { ppsBad };
    const size_t badPpsSizes[] = { ppsBadLen };
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, badPps, badPpsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Session takes max extent (1280x720) and max DPB slots (4+1=5) across SPSes */
    assert(garnet_vt_h264_parameters_init_many(&params, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) == VK_SUCCESS);
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_session session;
    assert(garnet_vt_h264_decode_session(&dev, &params, &session) == VK_SUCCESS);
    assert(mock.lastSessionExtent.width == 1280 && mock.lastSessionExtent.height == 720 &&
           mock.lastSessionDpbSlots == 5);

    /* Decode slice selecting pps_id=5 -> sps_id=3 */
    uint8_t slice[256] = {0};
    slice[0] = 0; slice[1] = 0; slice[2] = 0; slice[3] = 1;
    const size_t nalLen = build_h264_idr_slice(slice + 4, sizeof(slice) - 4, 5, 1);
    uint8_t bsBuf[512] = {0};
    memcpy(bsBuf, slice, 4 + nalLen);
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    const VkVideoPictureResourceInfoKHR dst = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1280, 720}, .imageViewBinding = (VkImageView)(uintptr_t)10 };
    VkVideoPictureResourceInfoKHR slots[17];
    for (int i = 0; i < 17; ++i) slots[i] = dst;
    struct garnet_vt_h264_dpb dpb = {0}, next = {0};
    const uint32_t offset = 0;
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, 4 + nalLen,
                                 &offset, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.hasLastH264Pic && mock.lastH264Pic.seq_parameter_set_id == 3 &&
           mock.lastH264Pic.pic_parameter_set_id == 5);

    /* Slice referencing unknown PPS ID fails closed */
    const size_t badNalLen = build_h264_idr_slice(slice + 4, sizeof(slice) - 4, 7, 2);
    memcpy(bsBuf, slice, 4 + badNalLen);
    assert(garnet_vt_record_h264(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)11, &bs, 4 + badNalLen,
                                 &offset, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveMemories);
}

/* ---------- 2. HEVC HRD, Scaling Lists, LTR, Multi-VPS/SPS/PPS ---------- */

static void write_hevc_ptl(struct bit_writer *w, uint32_t profileIdc) {
    bw_put(w, 0, 2); /* general_profile_space */
    bw_put(w, 0, 1); /* general_tier_flag */
    bw_put(w, profileIdc, 5);
    bw_put(w, 1u << (31u - profileIdc), 32); /* compatibility flags */
    bw_put(w, 1, 1); /* progressive */
    bw_put(w, 0, 1); /* interlaced */
    bw_put(w, 1, 1); /* non_packed */
    bw_put(w, 1, 1); /* frame_only */
    bw_put(w, 0, 32);
    bw_put(w, 0, 12); /* 44 reserved zero bits */
    bw_put(w, 120, 8); /* level 4.0 */
}

static void write_hevc_hrd(struct bit_writer *w, bool commonInfPresent, uint32_t maxSubLayersMinus1) {
    bool nalPresent = false, vclPresent = false, subPic = false;
    if (commonInfPresent) {
        nalPresent = true;
        vclPresent = true;
        subPic = true;
        bw_put(w, 1, 1); /* nal_hrd_parameters_present_flag */
        bw_put(w, 1, 1); /* vcl_hrd_parameters_present_flag */
        bw_put(w, 1, 1); /* sub_pic_hrd_params_present_flag */
        bw_put(w, 1, 8); /* tick_divisor_minus2 */
        bw_put(w, 4, 5); /* du_cpb_removal_delay_increment_length_minus1 */
        bw_put(w, 0, 1); /* sub_pic_cpb_params_in_pic_timing_sei_flag */
        bw_put(w, 4, 5); /* dpb_output_delay_du_length_minus1 */
        bw_put(w, 2, 4); /* bit_rate_scale */
        bw_put(w, 3, 4); /* cpb_size_scale */
        bw_put(w, 1, 4); /* cpb_size_du_scale */
        bw_put(w, 23, 5); /* initial_cpb_removal_delay_length_minus1 */
        bw_put(w, 23, 5); /* au_cpb_removal_delay_length_minus1 */
        bw_put(w, 23, 5); /* dpb_output_delay_length_minus1 */
    }
    for (uint32_t i = 0; i <= maxSubLayersMinus1; ++i) {
        bw_put(w, 1, 1); /* fixed_pic_rate_general_flag */
        bw_ue(w, 0);     /* elemental_duration_in_tc_minus1 */
        bw_ue(w, 1);     /* cpb_cnt_minus1 = 1 (2 entries) */
        for (int which = 0; which < 2; ++which) {
            if ((which == 0 && !nalPresent) || (which == 1 && !vclPresent)) continue;
            for (int c = 0; c <= 1; ++c) {
                bw_ue(w, 500u + (uint32_t)c);
                bw_ue(w, 1000u + (uint32_t)c);
                if (subPic) {
                    bw_ue(w, 250u + (uint32_t)c);
                    bw_ue(w, 500u + (uint32_t)c);
                }
                bw_put(w, 0, 1); /* cbr_flag */
            }
        }
    }
}

static size_t build_hevc_vps(uint8_t *out, size_t cap, uint32_t vpsId, bool withHrd) {
    struct bit_writer w = {0};
    bw_put(&w, vpsId, 4);
    bw_put(&w, 3, 2); /* base_layer_internal + available */
    bw_put(&w, 0, 6); /* max_layers_minus1 */
    bw_put(&w, 0, 3); /* max_sub_layers_minus1 */
    bw_put(&w, 1, 1); /* temporal_id_nesting */
    bw_put(&w, 0xffff, 16);
    write_hevc_ptl(&w, 1);
    bw_put(&w, 0, 1); /* sub_layer_ordering_info_present */
    bw_ue(&w, 3); /* max_dec_pic_buffering_minus1 */
    bw_ue(&w, 0); /* max_num_reorder_pics */
    bw_ue(&w, 0); /* max_latency_increase_plus1 */
    bw_put(&w, 0, 6); /* max_layer_id */
    bw_ue(&w, 0); /* num_layer_sets_minus1 */
    bw_put(&w, withHrd ? 1 : 0, 1); /* vps_timing_info_present_flag */
    if (withHrd) {
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 0, 1); /* vps_poc_proportional_to_timing_flag */
        bw_ue(&w, 1); /* vps_num_hrd_parameters */
        bw_ue(&w, 0); /* hrd_layer_set_idx[0] */
        write_hevc_hrd(&w, true, 0);
    }
    bw_put(&w, 0, 1); /* vps_extension_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (32u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static void write_hevc_scaling_data(struct bit_writer *w, bool badZeroCoef, bool isPps) {
    for (unsigned sizeId = 0; sizeId < 4; ++sizeId) {
        const unsigned step = sizeId == 3 ? 3 : 1;
        for (unsigned matrixId = 0; matrixId < 6; matrixId += step) {
            if (sizeId == 0 && matrixId == 0) {
                bw_put(w, 1, 1); /* pred_mode = explicit */
                bw_se(w, badZeroCoef ? -8 : (isPps ? 17 : 12)); /* 8 + 12 = 20 (or 8 + 17 = 25, or 8 - 8 = 0) */
                for (int i = 1; i < 16; ++i) bw_se(w, 0);
            } else if (sizeId == 0 && matrixId == 1) {
                bw_put(w, 0, 1); /* pred_mode = copy */
                bw_ue(w, 1);     /* delta = 1 -> copy matrix 0 */
            } else if (sizeId == 2 && matrixId == 0) {
                bw_put(w, 1, 1);
                bw_se(w, 12); /* dc_coef_minus8 = 12 -> DC = 20 */
                bw_se(w, 3);  /* first coef = 8 + 3 = 11 */
                for (int i = 1; i < 64; ++i) bw_se(w, 0);
            } else if (sizeId == 3 && matrixId == 3) {
                bw_put(w, 1, 1);
                bw_se(w, 24); /* dc_coef_minus8 = 24 -> DC = 32 */
                bw_se(w, 7);  /* first coef = 8 + 7 = 15 */
                for (int i = 1; i < 64; ++i) bw_se(w, 0);
            } else {
                bw_put(w, 0, 1); /* pred_mode = copy */
                bw_ue(w, 0);     /* delta = 0 -> default */
            }
        }
    }
}

static size_t build_hevc_sps(uint8_t *out, size_t cap, uint32_t vpsId, uint32_t spsId, uint32_t width, uint32_t height,
                             uint32_t bitDepth, bool withScaling, bool badZeroCoef, bool withLtr, bool withVuiHrd) {
    struct bit_writer w = {0};
    bw_put(&w, vpsId, 4);
    bw_put(&w, 0, 3); /* max_sub_layers_minus1 */
    bw_put(&w, 1, 1); /* temporal_id_nesting */
    write_hevc_ptl(&w, bitDepth == 10 ? 2 : 1);
    bw_ue(&w, spsId);
    bw_ue(&w, 1); /* chroma_format_idc = 4:2:0 */
    bw_ue(&w, width);
    bw_ue(&w, height);
    bw_put(&w, 0, 1); /* conformance_window_flag */
    bw_ue(&w, bitDepth - 8u);
    bw_ue(&w, bitDepth - 8u);
    bw_ue(&w, 4); /* log2_max_pic_order_cnt_lsb_minus4 -> MaxPicOrderCntLsb = 256 */
    bw_put(&w, 0, 1); /* sub_layer_ordering_info_present */
    bw_ue(&w, 3); /* max_dec_pic_buffering_minus1 */
    bw_ue(&w, 0);
    bw_ue(&w, 0);
    bw_ue(&w, 0); /* log2_min_luma_coding_block_size_minus3 */
    bw_ue(&w, 3); /* log2_diff_max_min_luma_coding_block_size */
    bw_ue(&w, 0); /* log2_min_luma_transform_block_size_minus2 */
    bw_ue(&w, 3); /* log2_diff_max_min_luma_transform_block_size */
    bw_ue(&w, 2); /* max_transform_hierarchy_depth_inter */
    bw_ue(&w, 2); /* max_transform_hierarchy_depth_intra */
    bw_put(&w, withScaling ? 1 : 0, 1); /* scaling_list_enabled_flag */
    if (withScaling) {
        bw_put(&w, 1, 1); /* sps_scaling_list_data_present_flag */
        write_hevc_scaling_data(&w, badZeroCoef, false);
    }
    bw_put(&w, 1, 1); /* amp_enabled_flag */
    bw_put(&w, 0, 1); /* sample_adaptive_offset_enabled_flag */
    bw_put(&w, 0, 1); /* pcm_enabled_flag */
    bw_ue(&w, 1); /* num_short_term_ref_pic_sets = 1 */
    /* ST RPS[0]: 1 negative pic (-1, used=1) */
    bw_ue(&w, 1); /* num_negative_pics */
    bw_ue(&w, 0); /* num_positive_pics */
    bw_ue(&w, 0); /* delta_poc_s0_minus1[0] = 0 -> -1 */
    bw_put(&w, 1, 1); /* used_by_curr_pic_s0_flag[0] = 1 */
    bw_put(&w, withLtr ? 1 : 0, 1); /* long_term_ref_pics_present_flag */
    if (withLtr) {
        bw_ue(&w, 2); /* num_long_term_ref_pics_sps = 2 */
        bw_put(&w, 0, 8);  /* lt_ref_pic_poc_lsb_sps[0] = 0 */
        bw_put(&w, 1, 1);  /* used_by_curr_pic_lt_sps_flag[0] = 1 */
        bw_put(&w, 10, 8); /* lt_ref_pic_poc_lsb_sps[1] = 10 */
        bw_put(&w, 0, 1);  /* used_by_curr_pic_lt_sps_flag[1] = 0 */
    }
    bw_put(&w, 0, 1); /* sps_temporal_mvp_enabled_flag */
    bw_put(&w, 1, 1); /* strong_intra_smoothing_enabled_flag */
    bw_put(&w, withVuiHrd ? 1 : 0, 1); /* vui_parameters_present_flag */
    if (withVuiHrd) {
        bw_put(&w, 0, 1); /* aspect_ratio */
        bw_put(&w, 0, 1); /* overscan */
        bw_put(&w, 1, 1); /* video_signal_type_present_flag */
        bw_put(&w, 5, 3); /* video_format */
        bw_put(&w, 1, 1); /* video_full_range_flag = 1 */
        bw_put(&w, 0, 1); /* colour_description_present_flag */
        bw_put(&w, 0, 1); /* chroma_loc */
        bw_put(&w, 0, 1); /* neutral_chroma */
        bw_put(&w, 0, 1); /* field_seq */
        bw_put(&w, 0, 1); /* frame_field_info */
        bw_put(&w, 0, 1); /* default_display_window */
        bw_put(&w, 1, 1); /* vui_timing_info_present_flag */
        bw_put(&w, 1001, 32);
        bw_put(&w, 60000, 32);
        bw_put(&w, 0, 1); /* vui_poc_proportional_to_timing_flag */
        bw_put(&w, 1, 1); /* vui_hrd_parameters_present_flag */
        write_hevc_hrd(&w, true, 0);
        bw_put(&w, 1, 1); /* bitstream_restriction_flag */
        bw_put(&w, 0, 1); /* tiles_fixed_structure_flag */
        bw_put(&w, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
        bw_put(&w, 0, 1); /* restricted_ref_pic_lists_flag */
        bw_ue(&w, 0); /* min_spatial_segmentation_idc */
        bw_ue(&w, 0);
        bw_ue(&w, 0);
        bw_ue(&w, 11);
        bw_ue(&w, 11);
    }
    bw_put(&w, 0, 1); /* sps_extension_present_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (33u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static size_t build_hevc_pps(uint8_t *out, size_t cap, uint32_t ppsId, uint32_t spsId, bool withScaling) {
    struct bit_writer w = {0};
    bw_ue(&w, ppsId);
    bw_ue(&w, spsId);
    bw_put(&w, 0, 1); /* dependent_slice_segments_enabled_flag */
    bw_put(&w, 0, 1); /* output_flag_present_flag */
    bw_put(&w, 0, 3); /* num_extra_slice_header_bits */
    bw_put(&w, 0, 1); /* sign_data_hiding_enabled_flag */
    bw_put(&w, 0, 1); /* cabac_init_present_flag */
    bw_ue(&w, 0); /* num_ref_idx_l0_default_active_minus1 */
    bw_ue(&w, 0); /* num_ref_idx_l1_default_active_minus1 */
    bw_se(&w, 0); /* init_qp_minus26 */
    bw_put(&w, 0, 1); /* constrained_intra_pred_flag */
    bw_put(&w, 0, 1); /* transform_skip_enabled_flag */
    bw_put(&w, 0, 1); /* cu_qp_delta_enabled_flag */
    bw_se(&w, 0); /* pps_cb_qp_offset */
    bw_se(&w, 0); /* pps_cr_qp_offset */
    bw_put(&w, 0, 1); /* pps_slice_chroma_qp_offsets_present_flag */
    bw_put(&w, 0, 1); /* weighted_pred_flag */
    bw_put(&w, 0, 1); /* weighted_bipred_flag */
    bw_put(&w, 0, 1); /* transquant_bypass_enabled_flag */
    bw_put(&w, 0, 1); /* tiles_enabled_flag */
    bw_put(&w, 0, 1); /* entropy_coding_sync_enabled_flag */
    bw_put(&w, 1, 1); /* pps_loop_filter_across_slices_enabled_flag */
    bw_put(&w, 0, 1); /* deblocking_filter_control_present_flag */
    bw_put(&w, withScaling ? 1 : 0, 1); /* pps_scaling_list_data_present_flag */
    if (withScaling) write_hevc_scaling_data(&w, false, true);
    bw_put(&w, 0, 1); /* lists_modification_present_flag */
    bw_ue(&w, 0); /* log2_parallel_merge_level_minus2 */
    bw_put(&w, 0, 1); /* slice_segment_header_extension_present_flag */
    bw_put(&w, 0, 1); /* pps_extension_present_flag */
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (34u << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static size_t build_hevc_slice(uint8_t *out, size_t cap, uint8_t nalType, uint32_t ppsId, uint32_t sliceType,
                               uint32_t pocLsb, bool useStRps0, bool hasLtrFields, uint32_t numLtSps,
                               uint32_t ltSpsIdx0, uint32_t numLtPics, uint32_t ltPicPocLsb0,
                               bool ltPicUsed0, bool ltPicMsbPresent0, uint32_t ltPicMsbCycle0) {
    struct bit_writer w = {0};
    bw_put(&w, 1, 1); /* first_slice_segment_in_pic_flag */
    if (nalType >= 16 && nalType <= 23) bw_put(&w, 0, 1); /* no_output_of_prior_pics_flag */
    bw_ue(&w, ppsId);
    bw_ue(&w, sliceType); /* 2=I, 1=P */
    if (nalType != 19 && nalType != 20) {
        bw_put(&w, pocLsb, 8);
        if (useStRps0) {
            bw_put(&w, 1, 1); /* short_term_ref_pic_set_sps_flag = 1 (uses ST RPS[0], num_st=1 so 0 idx bits) */
        } else {
            bw_put(&w, 0, 1); /* short_term_ref_pic_set_sps_flag = 0 -> inline empty ST RPS */
            bw_put(&w, 0, 1); /* inter_ref_pic_set_prediction_flag = 0 */
            bw_ue(&w, 0);     /* num_negative_pics = 0 */
            bw_ue(&w, 0);     /* num_positive_pics = 0 */
        }
        if (hasLtrFields) {
            bw_ue(&w, numLtSps);
            bw_ue(&w, numLtPics);
            for (uint32_t i = 0; i < numLtSps; ++i) {
                bw_put(&w, ltSpsIdx0, 1); /* log2(2)=1 bit for 2 SPS LTRs */
                bw_put(&w, 0, 1); /* delta_poc_msb_present_flag */
            }
            for (uint32_t i = 0; i < numLtPics; ++i) {
                bw_put(&w, ltPicPocLsb0, 8);
                bw_put(&w, ltPicUsed0 ? 1 : 0, 1);
                bw_put(&w, ltPicMsbPresent0 ? 1 : 0, 1);
                if (ltPicMsbPresent0) bw_ue(&w, ltPicMsbCycle0);
            }
        }
    }
    bw_rbsp_trailing(&w);
    const uint8_t hdr[2] = { (uint8_t)(nalType << 1), 1 };
    return rbsp_to_ebsp(w.data, w.bits / 8, out, cap, hdr, 2);
}

static void test_hevc_hrd_and_scaling(void) {
    uint8_t vps[512], sps[512], pps[512], spsBad[512], spsNoScale[512];
    const size_t vpsLen = build_hevc_vps(vps, sizeof(vps), 0, true);
    const size_t spsLen = build_hevc_sps(sps, sizeof(sps), 0, 0, 640, 360, 8, true, false, false, true);
    const size_t ppsLen = build_hevc_pps(pps, sizeof(pps), 0, 0, true);
    const size_t spsBadLen = build_hevc_sps(spsBad, sizeof(spsBad), 0, 0, 640, 360, 8, true, true, false, false);
    const size_t spsNoScaleLen = build_hevc_sps(spsNoScale, sizeof(spsNoScale), 0, 0, 640, 360, 8, false, false, false, false);

    const uint8_t *nals[3] = { vps, sps, pps };
    const size_t sizes[3] = { vpsLen, spsLen, ppsLen };
    struct garnet_vt_h265_parameters params;
    assert(garnet_vt_h265_parameters_init(&params, nals, sizes) == VK_SUCCESS);
    assert(params.fullRange);
    assert(params.sps.flags.scaling_list_enabled_flag == 1);
    assert(params.sps.flags.sps_scaling_list_data_present_flag == 1);
    assert(params.sps.pScalingLists != NULL);
    assert(params.sps.pScalingLists->ScalingList4x4[0][0] == 20);
    assert(params.sps.pScalingLists->ScalingList4x4[1][0] == 20); /* delta=1 copied matrix 0 */
    assert(params.sps.pScalingLists->ScalingList4x4[2][0] == 16); /* default 4x4 = 16 */
    assert(params.sps.pScalingLists->ScalingListDCCoef16x16[0] == 20);
    assert(params.sps.pScalingLists->ScalingList16x16[0][0] == 23); /* nextCoef starts at dc_coef (20) + 3 = 23 */
    assert(params.sps.pScalingLists->ScalingListDCCoef32x32[0] == 16); /* default DC */
    assert(params.sps.pScalingLists->ScalingList32x32[0][0] == 16);    /* Table 7-6 Default 8x8 Intra[0] */
    assert(params.sps.pScalingLists->ScalingListDCCoef32x32[1] == 32); /* matrixId=3 -> slot 1 */
    assert(params.sps.pScalingLists->ScalingList32x32[1][0] == 39);    /* nextCoef starts at dc_coef (32) + 7 = 39 */
    assert(params.pps.flags.pps_scaling_list_data_present_flag == 1);
    assert(params.pps.pScalingLists != NULL);
    assert(params.pps.pScalingLists->ScalingList4x4[0][0] == 25);

    /* Zero scaling coef (out of 1..255) rejected fail-closed */
    const uint8_t *badZero[3] = { vps, spsBad, pps };
    const size_t badZeroSz[3] = { vpsLen, spsBadLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, badZero, badZeroSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* PPS scaling list when SPS has scaling_list_enabled_flag==0 rejected fail-closed */
    const uint8_t *badPpsScale[3] = { vps, spsNoScale, pps };
    const size_t badPpsScaleSz[3] = { vpsLen, spsNoScaleLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, badPpsScale, badPpsScaleSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Truncated VPS HRD and SPS VUI HRD fail closed */
    const size_t truncVpsSz[3] = { vpsLen - 5, spsLen, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, nals, truncVpsSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
    const size_t truncSpsSz[3] = { vpsLen, spsLen - 5, ppsLen };
    assert(garnet_vt_h265_parameters_init(&params, nals, truncSpsSz) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);
}

static void test_hevc_ltr_and_multi_param_sets(void) {
    uint8_t vps0[256], vps1[256], sps0[256], sps2[256], sps10[256], pps0[256], pps4[256];
    const size_t vps0Len = build_hevc_vps(vps0, sizeof(vps0), 0, false);
    const size_t vps1Len = build_hevc_vps(vps1, sizeof(vps1), 1, false);
    const size_t sps0Len = build_hevc_sps(sps0, sizeof(sps0), 0, 0, 640, 360, 8, false, false, true, false);
    const size_t sps2Len = build_hevc_sps(sps2, sizeof(sps2), 1, 2, 1920, 1080, 8, false, false, true, false);
    const size_t sps10Len = build_hevc_sps(sps10, sizeof(sps10), 1, 3, 1920, 1080, 10, false, false, false, false);
    const size_t pps0Len = build_hevc_pps(pps0, sizeof(pps0), 0, 0, false);
    const size_t pps4Len = build_hevc_pps(pps4, sizeof(pps4), 4, 2, false);

    const uint8_t *vpsNals[] = { vps0, vps1 };
    const size_t vpsSizes[] = { vps0Len, vps1Len };
    const uint8_t *spsNals[] = { sps0, sps2 };
    const size_t spsSizes[] = { sps0Len, sps2Len };
    const uint8_t *ppsNals[] = { pps0, pps4 };
    const size_t ppsSizes[] = { pps0Len, pps4Len };

    /* Mixed bit depth across SPSes rejected fail-closed */
    struct garnet_vt_h265_parameters params;
    const uint8_t *mixSps[] = { sps0, sps10 };
    const size_t mixSpsSz[] = { sps0Len, sps10Len };
    assert(garnet_vt_h265_parameters_init_many(&params, vpsNals, vpsSizes, 2, mixSps, mixSpsSz, 2, ppsNals, ppsSizes, 1) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Multi VPS/SPS/PPS with LTR */
    assert(garnet_vt_h265_parameters_init_many(&params, vpsNals, vpsSizes, 2, spsNals, spsSizes, 2, ppsNals, ppsSizes, 2) ==
           VK_SUCCESS);
    assert(params.vpsCount == 2 && params.spsCount == 2 && params.ppsCount == 2);
    const StdVideoH265SequenceParameterSet *foundSps2 = garnet_vt_h265_find_sps(&params, 2);
    assert(foundSps2 && foundSps2->flags.long_term_ref_pics_present_flag == 1 && foundSps2->pLongTermRefPicsSps != NULL);
    assert(foundSps2->num_long_term_ref_pics_sps == 2 &&
           foundSps2->pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[0] == 0 &&
           foundSps2->pLongTermRefPicsSps->lt_ref_pic_poc_lsb_sps[1] == 10 &&
           foundSps2->pLongTermRefPicsSps->used_by_curr_pic_lt_sps_flag == 1);

    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_session session;
    assert(garnet_vt_h265_decode_session(&dev, &params, &session) == VK_SUCCESS);
    assert(mock.lastSessionExtent.width == 1920 && mock.lastSessionExtent.height == 1080);

    uint8_t bsBuf[512] = {0};
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    const VkVideoPictureResourceInfoKHR dst = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)10 };
    VkVideoPictureResourceInfoKHR slots[16];
    for (int i = 0; i < 16; ++i) slots[i] = dst;
    struct garnet_vt_h265_dpb dpb = {0}, next = {0};
    const uint32_t off = 0;

    /* Frame 0: IDR (POC=0) on pps_id=4 -> sps_id=2 -> vps_id=1 -> slot 0 */
    bsBuf[0] = 0; bsBuf[1] = 0; bsBuf[2] = 0; bsBuf[3] = 1;
    size_t len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 19, 4, 2, 0, false, false, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.hasLastH265Pic && mock.lastH265Pic.sps_video_parameter_set_id == 1 &&
           mock.lastH265Pic.pps_seq_parameter_set_id == 2 && mock.lastH265Pic.pps_pic_parameter_set_id == 4);
    dpb = next;

    /* Frame 1: P-slice (POC=1, ST ref to POC=0) -> slot 1 */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 1, true, true, 0, 0, 0, 0, false, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    dpb = next;

    /* Frame 2: P-slice (POC=2, LT-only: SPS LTR idx 0 (POC=0, slot 0) + inline LT (POC=1, slot 1, msb_present=1, cycle=0)) */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, false, true, 1, 0, 1, 1, true, true, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_SUCCESS);
    assert(mock.lastH265Pic.RefPicSetStCurrBefore[0] == 255);
    assert(mock.lastH265Pic.RefPicSetLtCurr[0] == 0 && mock.lastH265Pic.RefPicSetLtCurr[1] == 1 &&
           mock.lastH265Pic.RefPicSetLtCurr[2] == 255);
    assert(mock.lastRefCount == 2);
    assert(mock.lastH265RefInfos[0].flags.used_for_long_term_reference == 1);
    assert(mock.lastH265RefInfos[1].flags.used_for_long_term_reference == 1);

    /* Collision: referencing slot 1 in BOTH ST (POC 2-1=1) and LT (POC=1) fails closed */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, true, true, 0, 0, 1, 1, true, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Missing LT POC (POC=99) fails closed */
    len = build_hevc_slice(bsBuf + 4, sizeof(bsBuf) - 4, 1, 4, 1, 2, false, true, 0, 0, 1, 99, true, false, 0);
    assert(garnet_vt_record_h265(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, 4 + len,
                                 &off, 1, &dst, slots, &dpb, &next) == VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveMemories);
}

/* ---------- 3. VP9 Dynamic Resolution Change ---------- */

static size_t build_vp9_frame(uint8_t *out, size_t cap, bool keyFrame, uint32_t width, uint32_t height,
                              bool showFrame, uint8_t refreshMask, uint8_t ref0, uint8_t ref1, uint8_t ref2) {
    struct bit_writer w = {0};
    bw_put(&w, 2, 2); /* frame_marker = 2 */
    bw_put(&w, 0, 1); /* profile_low_bit */
    bw_put(&w, 0, 1); /* profile_high_bit -> Profile 0 */
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, keyFrame ? 0 : 1, 1);
    bw_put(&w, showFrame ? 1 : 0, 1);
    bw_put(&w, 0, 1); /* error_resilient_mode */
    if (keyFrame) {
        bw_put(&w, 0x498342, 24);
        bw_put(&w, 1, 3); /* BT_601 */
        bw_put(&w, 0, 1); /* color_range = studio */
        bw_put(&w, width - 1u, 16);
        bw_put(&w, height - 1u, 16);
        bw_put(&w, 0, 1); /* render_and_frame_size_different */
    } else {
        bw_put(&w, 0, 2); /* reset_frame_context */
        bw_put(&w, refreshMask, 8);
        bw_put(&w, ref0, 3); bw_put(&w, 0, 1);
        bw_put(&w, ref1, 3); bw_put(&w, 0, 1);
        bw_put(&w, ref2, 3); bw_put(&w, 0, 1);
        /* frame_size_with_refs: none found -> explicit width/height */
        bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1);
        bw_put(&w, width - 1u, 16);
        bw_put(&w, height - 1u, 16);
        bw_put(&w, 0, 1); /* render_and_frame_size_different */
        bw_put(&w, 0, 1); /* allow_high_precision_mv */
        bw_put(&w, 1, 1); /* switchable filter */
    }
    bw_put(&w, 0, 1); /* refresh_frame_context */
    bw_put(&w, 1, 1); /* frame_parallel_decoding_mode */
    bw_put(&w, 0, 2); /* frame_context_idx */
    bw_put(&w, 0, 6); /* loop_filter_level */
    bw_put(&w, 0, 3); /* loop_filter_sharpness */
    bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
    bw_put(&w, 100, 8); /* base_q_idx */
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); /* delta_q */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    /* tile_cols_log2: stop immediately at minimum (0) */
    const unsigned sbCols = (width + 63u) / 64u;
    unsigned minC = 0, maxC = 0;
    while ((64u << minC) < sbCols) ++minC;
    while ((sbCols >> (maxC + 1u)) >= 4u) ++maxC;
    if (minC < maxC) bw_put(&w, 0, 1);
    bw_put(&w, 0, 1); /* tile_rows_log2 = 0 */
    bw_put(&w, 2, 16); /* header_size_in_bytes = 2 */
    while (w.bits & 7u) bw_put(&w, 0, 1);
    bw_put(&w, 0xaa, 8); bw_put(&w, 0xbb, 8); /* 2 compressed header bytes */
    bw_put(&w, 0xcc, 8); /* 1 tile byte */
    const size_t bytes = w.bits / 8;
    assert(bytes <= cap);
    memcpy(out, w.data, bytes);
    return bytes;
}

static void test_vp9_dynamic_resize(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'vp09', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_INVALID, false) ==
           VK_SUCCESS);

    VkExtent2D coded = {640, 360};
    const VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    const VkVideoSessionCreateInfoKHR sinfo = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = dev.videoFamily, .pVideoProfile = &profile.info,
        .maxCodedExtent = coded, .pictureFormat = pixel, .referencePictureFormat = pixel,
        .maxDpbSlots = STD_VIDEO_VP9_NUM_REF_FRAMES + 1, .maxActiveReferencePictures = 3,
    };
    struct garnet_vt_session session = {0};
    assert(garnet_vt_create_session(&dev, &sinfo, NULL, &session) == VK_SUCCESS);
    session.bitDepth = 8;
    struct garnet_vt_dpb_image dpbImg = {0};
    assert(garnet_vt_create_dpb(&dev, &profile.info, coded, pixel, STD_VIDEO_VP9_NUM_REF_FRAMES + 1, false, &dpbImg) == VK_SUCCESS);
    struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1] = {0};
    struct garnet_vt_output_pool outputPool = {0};
    struct garnet_vt_vp9_dpb vp9Dpb = {0}, pending = {0};
    bool initializedDpb = true;

    /* Keyframe upscales from 640x360 -> 1280x720 */
    uint8_t kf1280[128];
    const size_t kf1280Len = build_vp9_frame(kf1280, sizeof(kf1280), true, 1280, 720, true, 0xff, 0, 0, 0);
    struct garnet_vt_vp9_tu_result summary = {0};
    assert(garnet_vt_inspect_vp9_tu(kf1280, kf1280Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.keyReset &&
           summary.maxFrameExtent.width == 1280 && summary.maxFrameExtent.height == 720 &&
           summary.outputExtent.width == 1280 && summary.outputExtent.height == 720);

    /* OOM during DPB creation rolls back cleanly with zero leaks */
    const VkVideoSessionKHR oldSession = session.handle;
    const VkImage oldDpb = dpbImg.image;
    const unsigned oldMem = mock.liveMemories;
    mock.createImageCalls = 0;
    mock.failCreateImageAt = 1;
    assert(garnet_vt_vp9_resize_session(&dev, &profile, summary.maxFrameExtent, pixel, &session, &dpbImg,
                                        slotImages, &outputPool, &vp9Dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == oldSession && dpbImg.image == oldDpb && coded.width == 640 &&
           initializedDpb && mock.liveMemories == oldMem && mock.liveSessions == 1);
    mock.failCreateImageAt = 0;

    /* Resize succeeds atomically */
    assert(garnet_vt_vp9_resize_session(&dev, &profile, summary.maxFrameExtent, pixel, &session, &dpbImg,
                                        slotImages, &outputPool, &vp9Dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle != oldSession && dpbImg.image != oldDpb && coded.width == 1280 && coded.height == 720 &&
           !initializedDpb && mock.liveSessions == 1 && mock.liveImages == 1);

    /* Allocate slot 0 and 1 at 1280x720, decode keyframe 1280x720 */
    assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slotImages[0]) == VK_SUCCESS);
    assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slotImages[1]) == VK_SUCCESS);
    uint8_t bsBuf[512] = {0};
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    struct garnet_vt_vp9_tu_result rec = {0};
    assert(garnet_vt_record_vp9_tu(&dev, &session, (VkCommandBuffer)(uintptr_t)12, &bs, kf1280, kf1280Len,
                                   coded, NULL, slotImages, dpbImg.pictures, &vp9Dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 1280 && mock.lastDstExtent.height == 720);
    garnet_vt_vp9_dpb_copy(&vp9Dpb, &pending);

    /* Inter-frame dynamic downscale (640x360 <= 1280x720) without session recreate */
    uint8_t inter640[128];
    const size_t inter640Len = build_vp9_frame(inter640, sizeof(inter640), false, 640, 360, true, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter640, inter640Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(!summary.requiresSessionResize && !summary.keyReset &&
           summary.outputExtent.width == 640 && summary.outputExtent.height == 360);
    assert(garnet_vt_record_vp9_tu(&dev, &session, (VkCommandBuffer)(uintptr_t)12, &bs, inter640, inter640Len,
                                   coded, NULL, slotImages, dpbImg.pictures, &vp9Dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 640 && mock.lastDstExtent.height == 360 &&
           mock.lastSetupExtent.width == 640 && mock.lastSetupExtent.height == 360 &&
           mock.lastRefCount == 1 && mock.lastRefExtents[0].width == 1280 && mock.lastRefExtents[0].height == 720);

    /* Non-keyframe growth > codedExtent (1920x1080 > 1280x720) fails closed */
    uint8_t inter1920[128];
    const size_t inter1920Len = build_vp9_frame(inter1920, sizeof(inter1920), false, 1920, 1080, true, 1, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(inter1920, inter1920Len, coded, 8, false, &vp9Dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* Oversized keyframe > 8192x4352 fails closed */
    uint8_t kfHuge[128];
    const size_t kfHugeLen = build_vp9_frame(kfHuge, sizeof(kfHuge), true, 8200, 4352, true, 0xff, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(kfHuge, kfHugeLen, coded, 8, false, &vp9Dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* Keyframe downscale 1280x720 -> 640x360 requests resize */
    uint8_t kf640[128];
    const size_t kf640Len = build_vp9_frame(kf640, sizeof(kf640), true, 640, 360, true, 0xff, 0, 0, 0);
    assert(garnet_vt_inspect_vp9_tu(kf640, kf640Len, coded, 8, false, &vp9Dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.maxFrameExtent.width == 640 && summary.maxFrameExtent.height == 360);

    for (unsigned s = 0; s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1; ++s) garnet_vt_destroy_optimal_image(&dev, &slotImages[s]);
    garnet_vt_destroy_output_pool(&dev, &outputPool);
    garnet_vt_destroy_dpb(&dev, &dpbImg);
    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveImages && !mock.liveViews && !mock.liveMemories);
}

/* ---------- 4. AV1 Dynamic Resolution Change ---------- */

static size_t build_av1_seq_obu(uint8_t *out, size_t cap, uint32_t width, uint32_t height, uint8_t *payloadOut, size_t *payloadLenOut) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 3); /* Main profile */
    bw_put(&w, 0, 1); /* still_picture */
    bw_put(&w, 0, 1); /* reduced_still_picture_header */
    bw_put(&w, 0, 1); /* timing_info_present_flag */
    bw_put(&w, 0, 1); /* initial_display_delay_present_flag */
    bw_put(&w, 0, 5); /* operating_points_cnt_minus_1 */
    bw_put(&w, 0, 12); /* operating_point_idc[0] */
    bw_put(&w, 8, 5); /* seq_level_idx = 4.0 (8) */
    bw_put(&w, 0, 1); /* seq_tier = 0 */
    bw_put(&w, 13, 4); /* frame_width_bits_minus_1 = 13 (14 bits, up to 16384) */
    bw_put(&w, 12, 4); /* frame_height_bits_minus_1 = 12 (13 bits, up to 8192) */
    bw_put(&w, width - 1u, 14);
    bw_put(&w, height - 1u, 13);
    bw_put(&w, 0, 1); /* frame_id_numbers_present_flag */
    bw_put(&w, 0, 1); /* use_128x128_superblock */
    bw_put(&w, 0, 1); /* enable_filter_intra */
    bw_put(&w, 0, 1); /* enable_intra_edge_filter */
    bw_put(&w, 0, 1); /* enable_interintra_compound */
    bw_put(&w, 0, 1); /* enable_masked_compound */
    bw_put(&w, 0, 1); /* enable_warped_motion */
    bw_put(&w, 0, 1); /* enable_dual_filter */
    bw_put(&w, 1, 1); /* enable_order_hint */
    bw_put(&w, 0, 1); /* enable_jnt_comp */
    bw_put(&w, 0, 1); /* enable_ref_frame_mvs */
    bw_put(&w, 1, 1); /* seq_choose_screen_content_tools */
    bw_put(&w, 1, 1); /* seq_choose_integer_mv */
    bw_put(&w, 7, 3); /* order_hint_bits_minus_1 = 7 */
    bw_put(&w, 0, 1); /* enable_superres */
    bw_put(&w, 0, 1); /* enable_cdef */
    bw_put(&w, 0, 1); /* enable_restoration */
    bw_put(&w, 0, 1); /* high_bitdepth = 0 (8-bit) */
    bw_put(&w, 0, 1); /* mono_chrome = 0 */
    bw_put(&w, 0, 1); /* color_description_present_flag = 0 */
    bw_put(&w, 0, 1); /* color_range = 0 */
    bw_put(&w, 0, 2); /* chroma_sample_position = 0 */
    bw_put(&w, 0, 1); /* separate_uv_delta_q = 0 */
    bw_put(&w, 0, 1); /* film_grain_params_present = 0 */
    bw_rbsp_trailing(&w);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (1u << 3) | 0x02u; /* OBU_SEQUENCE_HEADER + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    if (payloadOut) memcpy(payloadOut, w.data, pLen);
    if (payloadLenOut) *payloadLenOut = pLen;
    return pLen + 2;
}

static size_t build_av1_frame_obu(uint8_t *out, size_t cap, bool keyFrame, uint8_t orderHint,
                                  bool overrideSize, uint32_t width, uint32_t height) {
    struct bit_writer w = {0};
    bw_put(&w, 0, 1); /* show_existing_frame = 0 */
    bw_put(&w, keyFrame ? 0 : 1, 2); /* KEY or INTER */
    bw_put(&w, 1, 1); /* show_frame = 1 */
    if (!keyFrame) bw_put(&w, 1, 1); /* error_resilient_mode = 1 (avoids ref_size lookup & primary_ref) */
    bw_put(&w, 0, 1); /* disable_cdf_update */
    bw_put(&w, 0, 1); /* allow_screen_content_tools */
    bw_put(&w, overrideSize ? 1 : 0, 1); /* frame_size_override_flag */
    bw_put(&w, orderHint, 8);
    if (!keyFrame) {
        bw_put(&w, 1, 8); /* refresh_frame_flags = 1 */
        for (int i = 0; i < 8; ++i) bw_put(&w, 0, 8); /* saved ref order_hints (all 0) */
        bw_put(&w, 0, 1); /* frame_refs_short_signaling = 0 */
        for (int r = 0; r < 7; ++r) bw_put(&w, 0, 3); /* all 7 refs -> logical 0 */
    }
    if (overrideSize) {
        bw_put(&w, width - 1u, 14);
        bw_put(&w, height - 1u, 13);
    }
    bw_put(&w, 0, 1); /* render_and_frame_size_different */
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* allow_high_precision_mv */
        bw_put(&w, 1, 1); /* is_filter_switchable */
        bw_put(&w, 0, 1); /* is_motion_mode_switchable */
    }
    bw_put(&w, 0, 1); /* disable_frame_end_update_cdf */
    /* tiles: uniform = 1, 1x1 */
    bw_put(&w, 1, 1);
    const unsigned across = (width + 63u) / 64u, down = (height + 63u) / 64u;
    if (across > 1) bw_put(&w, 0, 1);
    if (down > 1) bw_put(&w, 0, 1);
    /* quant */
    bw_put(&w, 100, 8);
    bw_put(&w, 0, 1); bw_put(&w, 0, 1); bw_put(&w, 0, 1); /* deltas */
    bw_put(&w, 0, 1); /* using_qmatrix */
    bw_put(&w, 0, 1); /* segmentation_enabled */
    bw_put(&w, 0, 1); /* delta_q_present */
    /* loop filter */
    bw_put(&w, 0, 6); bw_put(&w, 0, 6); /* level 0, 1 */
    bw_put(&w, 0, 3); /* sharpness */
    bw_put(&w, 0, 1); /* loop_filter_delta_enabled */
    bw_put(&w, 0, 1); /* tx_mode = largest */
    if (!keyFrame) {
        bw_put(&w, 0, 1); /* reference_select = 0 */
    }
    bw_put(&w, 0, 1); /* reduced_tx_set */
    if (!keyFrame) {
        for (int r = 0; r < 7; ++r) bw_put(&w, 0, 1); /* global motion: all identity */
    }
    while (w.bits & 7u) bw_put(&w, 0, 1);
    /* append 2 tile bytes */
    bw_put(&w, 0xaa, 8);
    bw_put(&w, 0xbb, 8);
    const size_t pLen = w.bits / 8;
    assert(pLen < 128 && pLen + 2 <= cap);
    out[0] = (6u << 3) | 0x02u; /* OBU_FRAME + has_size */
    out[1] = (uint8_t)pLen;
    memcpy(out + 2, w.data, pLen);
    return pLen + 2;
}

static void test_av1_dynamic_resize(void) {
    mock_reset();
    const struct garnet_video_device dev = make_mock_device();
    uint8_t seq640Obu[64], seq640Payload[64];
    size_t seq640PLen = 0;
    build_av1_seq_obu(seq640Obu, sizeof(seq640Obu), 640, 360, seq640Payload, &seq640PLen);

    struct garnet_vt_av1_parameters params;
    assert(garnet_vt_av1_parse_sequence(&params, seq640Payload, seq640PLen) == VK_SUCCESS);
    struct garnet_vt_profile profile;
    assert(garnet_vt_init_profile(&profile, 'av01', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                  VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, STD_VIDEO_H264_PROFILE_IDC_INVALID, false) ==
           VK_SUCCESS);
    struct garnet_vt_session session = {0};
    assert(garnet_vt_av1_decode_session(&dev, &params, &session) == VK_SUCCESS);
    VkExtent2D coded = {640, 360};
    const VkFormat pixel = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    struct garnet_vt_optimal_image slots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1] = {0};
    struct garnet_vt_optimal_image mirrors[STD_VIDEO_AV1_NUM_REF_FRAMES] = {0};
    struct garnet_vt_output_pool outputPool = {0};
    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s)
        assert(garnet_vt_create_optimal_image(&dev, &profile.info, coded, pixel, true, &slots[s]) == VK_SUCCESS);
    struct garnet_vt_av1_dpb dpb = {0}, pending = {0};
    bool initializedDpb = true;

    /* In-band OBU_SEQUENCE_HEADER upscaling 640x360 -> 1280x720 + KEY frame */
    uint8_t tu[256], seq1280Payload[64];
    size_t seq1280PLen = 0;
    size_t n = build_av1_seq_obu(tu, sizeof(tu), 1280, 720, seq1280Payload, &seq1280PLen);
    n += build_av1_frame_obu(tu + n, sizeof(tu) - n, true, 0, false, 1280, 720);
    struct garnet_vt_av1_tu_result summary = {0};
    assert(garnet_vt_inspect_av1_tu(&params, tu, n, coded, &dpb, &summary) == VK_SUCCESS);
    assert(summary.requiresSessionResize && summary.keyReset &&
           summary.sequenceExtent.width == 1280 && summary.sequenceExtent.height == 720 &&
           summary.outputExtent.width == 1280 && summary.outputExtent.height == 720);

    /* Resizing sequence header followed by INTER (non-keyframe) rejected fail-closed */
    uint8_t badInterTu[256];
    size_t badN = build_av1_seq_obu(badInterTu, sizeof(badInterTu), 1280, 720, NULL, NULL);
    badN += build_av1_frame_obu(badInterTu + badN, sizeof(badInterTu) - badN, false, 1, false, 1280, 720);
    assert(garnet_vt_inspect_av1_tu(&params, badInterTu, badN, coded, &dpb, &summary) ==
           VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR);

    /* Sequence header > 8192x4352 rejected fail-closed */
    uint8_t hugeTu[256];
    size_t hugeN = build_av1_seq_obu(hugeTu, sizeof(hugeTu), 8200, 4352, NULL, NULL);
    hugeN += build_av1_frame_obu(hugeTu + hugeN, sizeof(hugeTu) - hugeN, true, 0, false, 8200, 4352);
    assert(garnet_vt_inspect_av1_tu(&params, hugeTu, hugeN, coded, &dpb, &summary) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);

    /* OOM on slot image #4 during resize rolls back with zero leaks */
    const VkVideoSessionKHR oldSess = session.handle;
    const unsigned oldMem = mock.liveMemories, oldImgs = mock.liveImages;
    mock.createImageCalls = 0;
    mock.failCreateImageAt = 4;
    assert(garnet_vt_av1_resize_session(&dev, &profile, seq1280Payload, seq1280PLen, pixel, &params, &session,
                                        slots, mirrors, &outputPool, &dpb, &coded, &initializedDpb) ==
           VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(session.handle == oldSess && coded.width == 640 && initializedDpb &&
           mock.liveMemories == oldMem && mock.liveImages == oldImgs && mock.liveSessions == 1);
    mock.failCreateImageAt = 0;

    /* Resize succeeds atomically */
    assert(garnet_vt_av1_resize_session(&dev, &profile, seq1280Payload, seq1280PLen, pixel, &params, &session,
                                        slots, mirrors, &outputPool, &dpb, &coded, &initializedDpb) == VK_SUCCESS);
    assert(session.handle != oldSess && coded.width == 1280 && coded.height == 720 && !initializedDpb &&
           mock.liveSessions == 1 && mock.liveImages == STD_VIDEO_AV1_NUM_REF_FRAMES + 1);

    /* Record 1280x720 keyframe */
    uint8_t bsBuf[512] = {0};
    memcpy(bsBuf, tu, n);
    const struct garnet_vt_bitstream bs = { .buffer = (VkBuffer)(uintptr_t)9, .mapping = bsBuf, .bytes = sizeof(bsBuf) };
    struct garnet_vt_av1_tu_result rec = {0};
    assert(garnet_vt_record_av1_tu(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, n, coded,
                                   NULL, mirrors, slots, &dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 1280 && mock.lastDstExtent.height == 720);
    dpb = pending;

    /* Per-frame RPR (frame_size_override_flag=1 at 640x360 referencing 1280x720 slot 0) */
    uint8_t rprTu[256];
    const size_t rprN = build_av1_frame_obu(rprTu, sizeof(rprTu), false, 1, true, 640, 360);
    assert(garnet_vt_inspect_av1_tu(&params, rprTu, rprN, coded, &dpb, &summary) == VK_SUCCESS);
    assert(!summary.requiresSessionResize && summary.outputExtent.width == 640 && summary.outputExtent.height == 360);
    memcpy(bsBuf, rprTu, rprN);
    assert(garnet_vt_record_av1_tu(&dev, &session, &params, (VkCommandBuffer)(uintptr_t)12, &bs, rprN, coded,
                                   NULL, mirrors, slots, &dpb, &pending, NULL, NULL, &rec) == VK_SUCCESS);
    assert(mock.lastDstExtent.width == 640 && mock.lastDstExtent.height == 360 &&
           mock.lastSetupExtent.width == 640 && mock.lastSetupExtent.height == 360 &&
           mock.lastRefCount == 1 && mock.lastRefExtents[0].width == 1280 && mock.lastRefExtents[0].height == 720);

    for (unsigned s = 0; s < STD_VIDEO_AV1_NUM_REF_FRAMES + 1; ++s) garnet_vt_destroy_optimal_image(&dev, &slots[s]);
    for (unsigned m = 0; m < STD_VIDEO_AV1_NUM_REF_FRAMES; ++m) garnet_vt_destroy_optimal_image(&dev, &mirrors[m]);
    garnet_vt_destroy_output_pool(&dev, &outputPool);
    garnet_vt_destroy_session(&dev, &session);
    assert(!mock.liveSessions && !mock.liveParams && !mock.liveImages && !mock.liveViews && !mock.liveMemories);
}

/* ---------- 5. Encoder Properties, Dynamic Rate Control, Color/VUI, Staging ---------- */

static void test_encoder_profile_level_and_helpers(void) {
    struct garnet_vt_profile_level pl;

    /* H.264 explicit & AutoLevel */
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_Baseline_3_1", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_3_1);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_ConstrainedBaseline_AutoLevel", &pl) &&
           pl.autoLevel && pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_Main_4_1", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_MAIN &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_4_1);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_High_5_2", &pl) &&
           !pl.autoLevel && !pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_HIGH &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_5_2);
    assert(garnet_vt_parse_profile_level('avc1', 8, "H264_ConstrainedHigh_5_1", &pl) &&
           !pl.autoLevel && pl.h264Constrained && pl.h264Profile == STD_VIDEO_H264_PROFILE_IDC_HIGH &&
           pl.h264Level == STD_VIDEO_H264_LEVEL_IDC_5_1);
    assert(!garnet_vt_parse_profile_level('avc1', 10, "H264_High_4_0", &pl));
    assert(!garnet_vt_parse_profile_level('avc1', 8, "H264_Extended_5_0", &pl));
    assert(!garnet_vt_parse_profile_level('avc1', 8, "H264_High_9_9", &pl));

    /* HEVC explicit & AutoLevel + bit-depth enforcement */
    assert(garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main_4_1", &pl) &&
           !pl.autoLevel && pl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_MAIN &&
           pl.h265Level == STD_VIDEO_H265_LEVEL_IDC_4_1);
    assert(garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_5_1_MainTier", &pl) &&
           !pl.autoLevel && pl.h265Profile == STD_VIDEO_H265_PROFILE_IDC_MAIN_10 &&
           pl.h265Level == STD_VIDEO_H265_LEVEL_IDC_5_1);
    assert(garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_AutoLevel", &pl) && pl.autoLevel);
    assert(!garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main_4_1", &pl));
    assert(!garnet_vt_parse_profile_level('hvc1', 8, "HEVC_Main10_5_1", &pl));
    assert(!garnet_vt_parse_profile_level('hvc1', 10, "HEVC_Main10_5_1_HighTier", &pl));

    /* AV1 explicit & AutoLevel */
    assert(garnet_vt_parse_profile_level('av01', 8, "AV1_Main_AutoLevel", &pl) && pl.autoLevel);
    assert(garnet_vt_parse_profile_level('av01', 10, "AV1_Main_5_1", &pl) &&
           !pl.autoLevel && pl.av1Profile == STD_VIDEO_AV1_PROFILE_MAIN &&
           pl.av1Level == STD_VIDEO_AV1_LEVEL_5_1);
    assert(garnet_vt_parse_profile_level('av01', 10, "AV1_Main10_4_0", &pl) &&
           pl.av1Level == STD_VIDEO_AV1_LEVEL_4_0);
    assert(!garnet_vt_parse_profile_level('av01', 8, "AV1_Main10_4_0", &pl));
    assert(!garnet_vt_parse_profile_level('av01', 8, "AV1_Main_1_0", &pl));

    /* Quality -> QP/QIndex */
    assert(garnet_vt_quality_to_qp(1.0, 0, 51) == 0);
    assert(garnet_vt_quality_to_qp(0.0, 0, 51) == 51);
    assert(garnet_vt_quality_to_qp(0.5, 0, 51) == 26);
    assert(garnet_vt_quality_to_qp(1.0, 10, 255) == 10);
    assert(garnet_vt_quality_to_qp(0.0, 10, 255) == 255);
    assert(garnet_vt_quality_to_qp(0.5, 0, 255) == 128);
    assert(garnet_vt_quality_to_qp(-0.01, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(1.01, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(NAN, 0, 51) == -1);
    assert(garnet_vt_quality_to_qp(0.5, 30, 20) == -1);

    /* GOP / MaxKeyFrameInterval + Duration */
    assert(garnet_vt_encode_should_keyframe(false, false, 0, 0.0, 0, 0.0));
    assert(garnet_vt_encode_should_keyframe(true, true, 1, 0.03, 60, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 29, 0.96, 30, 2.0));
    assert(garnet_vt_encode_should_keyframe(false, true, 30, 1.0, 30, 2.0));
    assert(garnet_vt_encode_should_keyframe(false, true, 1, 0.01, 1, 0.0)); /* all-intra */
    assert(garnet_vt_encode_should_keyframe(false, true, 10, 2.0, 0, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 10, 1.99, 0, 2.0));
    assert(!garnet_vt_encode_should_keyframe(false, true, 10, NAN, 0, 2.0));

    /* 420f / xf20 surface format range helper & legacy preservation */
    uint32_t depth = 0;
    bool fullRange = false;
    assert(garnet_vt_encode_surface_format('420f', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_encode_surface_format('xf20', &depth) == VK_FORMAT_UNDEFINED);
    assert(garnet_vt_encode_surface_format_range('420f', &depth, &fullRange) == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM &&
           depth == 8 && fullRange);
    assert(garnet_vt_encode_surface_format_range('xf20', &depth, &fullRange) ==
               VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 && depth == 10 && fullRange);
    assert(garnet_vt_encode_surface_format_range('420v', &depth, &fullRange) == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM &&
           depth == 8 && !fullRange);
    assert(garnet_vt_encode_surface_format_range('x420', &depth, &fullRange) ==
               VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 && depth == 10 && !fullRange);

    /* Plane staging row copy */
    uint8_t src[4 * 10], dst[4 * 16];
    memset(dst, 0xee, sizeof(dst));
    for (uint32_t r = 0; r < 4; ++r)
        for (uint32_t c = 0; c < 10; ++c) src[r * 10 + c] = (uint8_t)(r * 16 + c);
    assert(garnet_vt_copy_plane_rows(dst, 16, src, 10, 8, 4));
    for (uint32_t r = 0; r < 4; ++r) {
        assert(memcmp(dst + r * 16, src + r * 10, 8) == 0);
        assert(dst[r * 16 + 8] == 0xee);
    }
    assert(!garnet_vt_copy_plane_rows(dst, 6, src, 10, 8, 4));
    assert(!garnet_vt_copy_plane_rows(dst, 16, src, 6, 8, 4));
    assert(!garnet_vt_copy_plane_rows(NULL, 16, src, 10, 8, 4));
    /* Strided offset overflow guard */
    assert(!garnet_vt_copy_plane_rows(dst, (SIZE_MAX / 2u) + 16u, src, 16, 8, 3));
    assert(!garnet_vt_copy_plane_rows(dst, 16, src, (SIZE_MAX / 2u) + 16u, 8, 3));

    /* Exact-integer float conversion */
    int64_t exactInt = 0;
    assert(garnet_vt_double_to_exact_int64(4000000.0, &exactInt) && exactInt == 4000000);
    assert(garnet_vt_double_to_exact_int64(0.0, &exactInt) && exactInt == 0);
    assert(garnet_vt_double_to_exact_int64((double)UINT32_MAX, &exactInt) && exactInt == (int64_t)UINT32_MAX);
    assert(!garnet_vt_double_to_exact_int64(4000000.5, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(NAN, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(INFINITY, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(-INFINITY, &exactInt));
    assert(!garnet_vt_double_to_exact_int64(0x1p63, &exactInt));

    /* ExpectedFrameRate bounds (fps >= 0.001) */
    int64_t durVal = 0;
    int32_t durScale = 0;
    assert(!garnet_vt_fps_to_duration(0.0, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(-1.0, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(0.0001, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(0.0009, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(1000.1, &durVal, &durScale));
    assert(!garnet_vt_fps_to_duration(NAN, &durVal, &durScale));
    assert(garnet_vt_fps_to_duration(0.001, &durVal, &durScale) && durVal == 1000 && durScale == 1);
    assert(garnet_vt_fps_to_duration(29.97, &durVal, &durScale) && durVal == 1000 && durScale == 29970);
    assert(garnet_vt_fps_to_duration(60.0, &durVal, &durScale) && durVal == 1 && durScale == 60);
    assert(garnet_vt_fps_to_duration(1000.0, &durVal, &durScale) && durVal == 1 && durScale == 1000);

    /* >4.29s NSEC_PER_SEC duration rescaling */
    uint32_t fpsNum = 0, fpsDen = 0;
    assert(garnet_vt_frame_rate_from_duration(1001, 60000, &fpsNum, &fpsDen) && fpsNum == 60000 && fpsDen == 1001);
    assert(garnet_vt_frame_rate_from_duration(5000000000LL, 1000000000, &fpsNum, &fpsDen) &&
           fpsNum == 1 && fpsDen == 5);
    assert(garnet_vt_frame_rate_from_duration(5000000001LL, 1000000000, &fpsNum, &fpsDen) &&
           fpsNum > 0 && fpsDen > 0 && fabs((double)fpsNum / (double)fpsDen - 0.2) < 1e-6);
    assert(!garnet_vt_frame_rate_from_duration(INT64_MAX, 1, &fpsNum, &fpsDen));
    assert(!garnet_vt_frame_rate_from_duration(0, 1000, &fpsNum, &fpsDen));

    /* RGB encode YCbCrMatrix capability gate */
    const VkVideoEncodeRgbModelConversionFlagsVALVE allModels =
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE |
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_601_BIT_VALVE |
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE;
    const VkVideoEncodeRgbModelConversionFlagsVALVE only709 =
        VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE;
    VkVideoEncodeRgbModelConversionFlagBitsVALVE chosenModel = 0;
    uint8_t matrix = 6; /* BT.601 */
    assert(garnet_vt_select_rgb_model(allModels, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_601_BIT_VALVE && matrix == 6);
    matrix = 9; /* BT.2020 */
    assert(garnet_vt_select_rgb_model(allModels, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_2020_BIT_VALVE && matrix == 9);
    matrix = 6;
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 1);
    matrix = 9;
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 1);
    matrix = 2; /* Unspecified */
    assert(garnet_vt_select_rgb_model(only709, &matrix, &chosenModel) &&
           chosenModel == VK_VIDEO_ENCODE_RGB_MODEL_CONVERSION_YCBCR_709_BIT_VALVE && matrix == 2);
    matrix = 6;
    assert(!garnet_vt_select_rgb_model(0, &matrix, &chosenModel));

    /* Encoder min/max coded extent capability gate */
    assert(!garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){320, 180}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){384, 128}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){8192, 4352}, (VkExtent2D){384, 128}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('av01', (VkExtent2D){8192, 4352}, (VkExtent2D){64, 64}, (VkExtent2D){8192, 4352}));
    assert(!garnet_vt_encode_extent_supported('avc1', (VkExtent2D){8192, 4352}, (VkExtent2D){16, 16}, (VkExtent2D){8192, 4352}));
    assert(garnet_vt_encode_extent_supported('avc1', (VkExtent2D){4096, 2160}, (VkExtent2D){16, 16}, (VkExtent2D){4096, 4096}));
    assert(!garnet_vt_encode_extent_supported('av01', (VkExtent2D){1921, 1080}, (VkExtent2D){64, 64}, (VkExtent2D){8192, 4352}));
    assert(!garnet_vt_encode_extent_supported('hvc1', (VkExtent2D){1920, 1080}, (VkExtent2D){64, 64}, (VkExtent2D){0, 0}));
}

static void test_encoder_vui_entropy_and_dynamic_rate(void) {
    /* Bitstream VUI / ColorConfig + H.264 Entropy */
    const struct garnet_vt_encode_color full709 = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 1, .transferCharacteristics = 1, .matrixCoefficients = 1,
    };
    const struct garnet_vt_encode_color badIdentity = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 1, .transferCharacteristics = 1, .matrixCoefficients = 0,
    };
    struct garnet_vt_h264_encoder h264Enc;
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_BASELINE, STD_VIDEO_H264_LEVEL_IDC_4_0,
                                               true, false, &full709) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_BASELINE, STD_VIDEO_H264_LEVEL_IDC_4_0,
                                               false, false, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set0_flag == 1 && h264Enc.sps.flags.constraint_set1_flag == 1 &&
           h264Enc.sps.flags.constraint_set4_flag == 0 && h264Enc.sps.flags.constraint_set5_flag == 0);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_5_1,
                                               true, true, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set0_flag == 0 && h264Enc.sps.flags.constraint_set1_flag == 0 &&
           h264Enc.sps.flags.constraint_set4_flag == 1 && h264Enc.sps.flags.constraint_set5_flag == 1);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_5_1,
                                               true, false, NULL) == VK_SUCCESS);
    assert(h264Enc.sps.flags.constraint_set4_flag == 0 && h264Enc.sps.flags.constraint_set5_flag == 0);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_MAIN, STD_VIDEO_H264_LEVEL_IDC_4_1,
                                               false, false, &full709) == VK_SUCCESS);
    assert(h264Enc.pps.flags.entropy_coding_mode_flag == 0 &&
           h264Enc.sps.flags.vui_parameters_present_flag == 1 &&
           h264Enc.sps.pSequenceParameterSetVui == &h264Enc.vui &&
           h264Enc.vui.flags.video_full_range_flag == 1 &&
           h264Enc.vui.flags.color_description_present_flag == 1 &&
           h264Enc.vui.colour_primaries == 1 && h264Enc.vui.matrix_coefficients == 1);
    assert(garnet_vt_h264_encode_parameters_ex(&h264Enc, (VkExtent2D){1920, 1080},
                                               STD_VIDEO_H264_PROFILE_IDC_HIGH, STD_VIDEO_H264_LEVEL_IDC_4_1,
                                               true, false, &badIdentity) == VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    const struct garnet_vt_encode_color hdr2020 = {
        .fullRange = true, .hasColorDescription = true,
        .colorPrimaries = 9, .transferCharacteristics = 16, .matrixCoefficients = 9,
    };
    struct garnet_vt_h265_encoder h265Enc;
    assert(garnet_vt_h265_encode_parameters_ex(&h265Enc, (VkExtent2D){1920, 1080}, 10,
                                               STD_VIDEO_H265_LEVEL_IDC_5_1, &hdr2020) == VK_SUCCESS);
    assert(h265Enc.sps.flags.vui_parameters_present_flag == 1 &&
           h265Enc.vui.flags.video_full_range_flag == 1 &&
           h265Enc.vui.flags.colour_description_present_flag == 1 &&
           h265Enc.vui.colour_primaries == 9 && h265Enc.vui.transfer_characteristics == 16 &&
           h265Enc.vui.matrix_coeffs == 9);
    assert(garnet_vt_h265_encode_parameters_ex(&h265Enc, (VkExtent2D){1920, 1080}, 10,
                                               STD_VIDEO_H265_LEVEL_IDC_5_1, &badIdentity) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    struct garnet_vt_av1_encoder av1Enc;
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){1920, 1080}, 10,
                                              STD_VIDEO_AV1_LEVEL_5_1, &hdr2020) == VK_SUCCESS);
    assert(av1Enc.color.flags.color_range == 1 && av1Enc.color.flags.color_description_present_flag == 1 &&
           av1Enc.color.color_primaries == STD_VIDEO_AV1_COLOR_PRIMARIES_BT_2020 &&
           av1Enc.color.transfer_characteristics == STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SMPTE_2084 &&
           av1Enc.color.matrix_coefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_2020_NCL);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){8192, 4352}, 10,
                                              STD_VIDEO_AV1_LEVEL_6_1, NULL) == VK_SUCCESS);
    assert(av1Enc.sequence.frame_width_bits_minus_1 == 12 && av1Enc.sequence.max_frame_width_minus_1 == 8191 &&
           av1Enc.sequence.max_frame_height_minus_1 == 4351);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){8194, 4352}, 8,
                                              STD_VIDEO_AV1_LEVEL_6_1, NULL) ==
           VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR);
    assert(garnet_vt_av1_encode_parameters_ex(&av1Enc, (VkExtent2D){1920, 1080}, 10,
                                              STD_VIDEO_AV1_LEVEL_5_1, &badIdentity) ==
           VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR);

    /* ConstantBitRate mode & VBV bufferMs clamp in garnet_vt_init_rate_control */
    const VkVideoEncodeCapabilitiesKHR caps = {
        .rateControlModes = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR |
                            VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR,
        .maxRateControlLayers = 1, .maxBitrate = 100000000,
    };
    struct garnet_vt_rate_request req1 = {
        .averageBitrate = 4000000, .maximumBitrate = 8000000, .frameRate = {30, 1}, .constantBitrate = true,
    };
    struct garnet_vt_rate_control rate1, rateCbr2, rateVbr, rateDisabled;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_SUCCESS);
    assert(rate1.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR &&
           rate1.layer.averageBitrate == 4000000 && rate1.layer.maxBitrate == 4000000);
    struct garnet_vt_rate_request reqClamp = {
        .averageBitrate = 50000000, .maximumBitrate = 50000000, .peakWindowMs = 600000,
        .frameRate = {30, 1}, .constantBitrate = true,
    };
    assert(garnet_vt_init_rate_control(&rateCbr2, &reqClamp, &caps) == VK_SUCCESS);
    assert(rateCbr2.info.virtualBufferSizeInMs == 85899u &&
           ((double)rateCbr2.info.virtualBufferSizeInMs / 1000.0) * (double)reqClamp.averageBitrate <= (double)UINT32_MAX);
    req1.averageBitrate = 0;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_ERROR_FEATURE_NOT_PRESENT);

    /* Dynamic rate-control updates across H.264, H.265, AV1:
     * - Same-mode CBR->CBR emits ENCODE_RATE_CONTROL_BIT without RESET_BIT and preserves P-frame.
     * - Mode transition CBR->VBR and DISABLED mode OR RESET_BIT_KHR and force IDR/keyframe. */
    req1.averageBitrate = 4000000;
    req1.maximumBitrate = 4000000;
    req1.constantBitrate = true;
    assert(garnet_vt_init_rate_control(&rate1, &req1, &caps) == VK_SUCCESS);
    struct garnet_vt_rate_request reqCbr2 = {
        .averageBitrate = 6000000, .maximumBitrate = 6000000, .frameRate = {60, 1}, .constantBitrate = true,
    };
    assert(garnet_vt_init_rate_control(&rateCbr2, &reqCbr2, &caps) == VK_SUCCESS);
    rateCbr2.pendingUpdate = true;
    rateCbr2.previousInfo = &rate1.info;

    struct garnet_vt_rate_request reqVbr = {
        .averageBitrate = 6000000, .maximumBitrate = 10000000, .frameRate = {60, 1},
    };
    assert(garnet_vt_init_rate_control(&rateVbr, &reqVbr, &caps) == VK_SUCCESS);
    rateVbr.pendingUpdate = true;
    rateVbr.previousInfo = &rateCbr2.info;

    struct garnet_vt_rate_request reqDisabled = { .frameRate = {30, 1} };
    assert(garnet_vt_init_rate_control(&rateDisabled, &reqDisabled, &caps) == VK_SUCCESS);
    rateDisabled.pendingUpdate = true;
    rateDisabled.previousInfo = &rateDisabled.info;

    const struct garnet_video_device dev = make_mock_device();
    const VkVideoPictureResourceInfoKHR src = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR src8k = { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR,
        .codedExtent = {8192, 4352}, .imageViewBinding = (VkImageView)(uintptr_t)1 };
    const VkVideoPictureResourceInfoKHR slots[2] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)2 },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, .codedExtent = {1920, 1080}, .imageViewBinding = (VkImageView)(uintptr_t)3 },
    };
    uint8_t outBuf[512];
    const struct garnet_vt_bitstream output = { .buffer = (VkBuffer)(uintptr_t)4, .mapping = outBuf, .bytes = sizeof(outBuf) };
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)5;
    const VkQueryPool qp = (VkQueryPool)(uintptr_t)6;
    const VkVideoCodingControlFlagsKHR resetRc =
        VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR | VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;

    /* H.264 */
    mock_reset();
    struct garnet_vt_session sess = { .handle = (VkVideoSessionKHR)(uintptr_t)7,
        .parameters = (VkVideoSessionParametersKHR)(uintptr_t)8,
        .operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR,
        .bitstreamOffsetAlignment = 128, .bitstreamSizeAlignment = 256 };
    struct garnet_vt_h264_encode_state s264 = {0}, n264 = {0};
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rate1, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc);
    s264 = n264;
    mock.controlCount = 0;
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rate1, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 0 && mock.lastBeginPNext == &rate1.info && n264.reference.FrameNum == 1);
    s264 = n264;
    /* Same-mode CBR -> CBR: no RESET_BIT, continues P-frame */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateCbr2, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && n264.reference.FrameNum == 2);
    s264 = n264;
    mock.controlCount = 0;
    /* Mode change CBR -> VBR: ORs RESET_BIT and forces IDR */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateVbr, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rateCbr2.info &&
           mock.lastControlFlags == resetRc && mock.lastControlPNext == &rateVbr.info && n264.reference.FrameNum == 0);
    s264 = n264;
    mock.controlCount = 0;
    /* DISABLED with pendingUpdate: always ORs RESET_BIT */
    assert(garnet_vt_record_h264_encode(&dev, &sess, cmd, &output, &src, slots, &s264, false, 24, &rateDisabled, qp, &n264) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n264.reference.FrameNum == 0);

    /* H.265 */
    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
    struct garnet_vt_h265_encode_state s265 = {0}, n265 = {0};
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rate1, qp, &n265) == VK_SUCCESS);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateCbr2, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && n265.reference.PicOrderCntVal == 1);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateVbr, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n265.reference.PicOrderCntVal == 0);
    s265 = n265;
    mock.controlCount = 0;
    assert(garnet_vt_record_h265_encode(&dev, &sess, cmd, &output, &src, slots, &s265, false, 24, &rateDisabled, qp, &n265) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && n265.reference.PicOrderCntVal == 0);

    /* AV1 (including 8192x4352 encode record) */
    mock_reset();
    sess.operation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    struct garnet_vt_av1_encode_state sAv1 = {0}, nAv1 = {0};
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src8k, slots, &sAv1, false, false, 128, &rate1, qp, &nAv1) == VK_SUCCESS);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateCbr2, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastBeginPNext == &rate1.info &&
           mock.lastControlFlags == VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR &&
           mock.lastControlPNext == &rateCbr2.info && nAv1.reference.OrderHint == 1);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateVbr, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && nAv1.reference.OrderHint == 0);
    sAv1 = nAv1;
    mock.controlCount = 0;
    assert(garnet_vt_record_av1_encode(&dev, &sess, cmd, &output, &src, slots, &sAv1, false, false, 128, &rateDisabled, qp, &nAv1) == VK_SUCCESS);
    assert(mock.controlCount == 1 && mock.lastControlFlags == resetRc && nAv1.reference.OrderHint == 0);

    /* Step-level GPU hang quarantine: unretired pendingStep keeps timeline non-NULL across timeout/DEVICE_LOST */
    mock_reset();
    struct garnet_vt_import_device imports = { .device = dev.device, .proc = mock_dev_proc };
    struct garnet_vt_surface_image pendingStep = {0};
    const VkSemaphore timeline = (VkSemaphore)(uintptr_t)42;
    mock.submitResult = VK_SUCCESS;
    mock.waitResult = VK_TIMEOUT;
    assert(garnet_vt_submit_frame(&dev, &pendingStep.frame, cmd, timeline, 1) == VK_SUCCESS);
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 2000000000ull) == VK_TIMEOUT);
    assert(pendingStep.frame.timeline == timeline && pendingStep.frame.value == 1);
    /* Teardown non-blocking poll (timeout=0) must still refuse to free while GPU is hung */
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_TIMEOUT && mock.lastWaitTimeout == 0);
    assert(pendingStep.frame.timeline == timeline);
    /* Once GPU completes, retirement clears quarantine */
    mock.waitResult = VK_SUCCESS;
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_SUCCESS);
    assert(pendingStep.frame.timeline == VK_NULL_HANDLE);
    /* DEVICE_LOST on submit also arms quarantine timeline */
    mock.submitResult = VK_ERROR_DEVICE_LOST;
    mock.waitResult = VK_ERROR_DEVICE_LOST;
    assert(garnet_vt_submit_frame(&dev, &pendingStep.frame, cmd, timeline, 2) == VK_ERROR_DEVICE_LOST);
    assert(pendingStep.frame.timeline == timeline && pendingStep.frame.value == 2);
    assert(garnet_vt_retire_surface_image(&imports, &pendingStep, 0) == VK_ERROR_DEVICE_LOST);
    assert(pendingStep.frame.timeline == timeline);
}

int main(void) {
    test_h264_vui_hrd_and_scaling();
    puts("PASS 1/7 H.264 VUI HRD and custom scaling matrices");
    test_h264_multi_sps_pps();
    puts("PASS 2/7 H.264 multi-SPS/PPS and slice selection");
    test_hevc_hrd_and_scaling();
    puts("PASS 3/7 HEVC VPS/VUI HRD and custom scaling lists");
    test_hevc_ltr_and_multi_param_sets();
    puts("PASS 4/7 HEVC LTR and multi-VPS/SPS/PPS");
    test_vp9_dynamic_resize();
    puts("PASS 5/7 VP9 dynamic resolution change and atomic session resize");
    test_av1_dynamic_resize();
    puts("PASS 6/7 AV1 dynamic resolution change, RPR, and atomic session resize");
    test_encoder_profile_level_and_helpers();
    test_encoder_vui_entropy_and_dynamic_rate();
    puts("PASS 7/7 Encoder ProfileLevel, GOP, Quality, dynamic rate control, VUI/color, 420f/xf20, staging");
    puts("ALL 7/7 GARNET-VT CODEC & ENCODER SUITES PASSED");
    return 0;
}
