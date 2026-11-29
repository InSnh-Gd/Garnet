#include "garnet_vt_vp9.h"

#include <stdbool.h>
#include <string.h>

struct vp9_reader {
    const uint8_t *next;
    size_t remaining;
    unsigned bits;
    uint8_t byte;
    bool invalid;
};

static unsigned vp9_read(struct vp9_reader *reader, unsigned width) {
    unsigned value = 0;
    for (unsigned bit = 0; bit < width; ++bit) {
        if (!reader->bits) {
            if (!reader->remaining) {
                reader->invalid = true;
                return 0;
            }
            reader->bits = 8;
            reader->byte = *reader->next++;
            --reader->remaining;
        }
        value = (value << 1) | ((reader->byte >> --reader->bits) & 1u);
    }
    return value;
}

static int vp9_signed(struct vp9_reader *reader, unsigned width) {
    const int magnitude = (int)vp9_read(reader, width);
    return vp9_read(reader, 1) ? -magnitude : magnitude;
}

static void vp9_loop_filter(struct vp9_reader *reader, StdVideoVP9LoopFilter *filter) {
    filter->flags = (StdVideoVP9LoopFilterFlags){0};
    filter->update_ref_delta = filter->update_mode_delta = 0;
    filter->loop_filter_level = vp9_read(reader, 6);
    filter->loop_filter_sharpness = vp9_read(reader, 3);
    filter->flags.loop_filter_delta_enabled = vp9_read(reader, 1);
    if (!filter->flags.loop_filter_delta_enabled) return;
    filter->flags.loop_filter_delta_update = vp9_read(reader, 1);
    if (!filter->flags.loop_filter_delta_update) return;
    for (unsigned index = 0; index < STD_VIDEO_VP9_MAX_REF_FRAMES; ++index) {
        if (!vp9_read(reader, 1)) continue;
        filter->update_ref_delta |= 1u << index;
        filter->loop_filter_ref_deltas[index] = vp9_signed(reader, 6);
    }
    for (unsigned index = 0; index < STD_VIDEO_VP9_LOOP_FILTER_ADJUSTMENTS; ++index) {
        if (!vp9_read(reader, 1)) continue;
        filter->update_mode_delta |= 1u << index;
        filter->loop_filter_mode_deltas[index] = vp9_signed(reader, 6);
    }
}

static void vp9_segmentation(struct vp9_reader *reader, StdVideoVP9Segmentation *segmentation) {
    segmentation->flags.segmentation_temporal_update = 0;
    segmentation->flags.segmentation_update_map = vp9_read(reader, 1);
    if (segmentation->flags.segmentation_update_map) {
        for (unsigned index = 0; index < STD_VIDEO_VP9_MAX_SEGMENTATION_TREE_PROBS; ++index)
            segmentation->segmentation_tree_probs[index] = vp9_read(reader, 1) ? vp9_read(reader, 8) : 255;
        segmentation->flags.segmentation_temporal_update = vp9_read(reader, 1);
        for (unsigned index = 0; index < STD_VIDEO_VP9_MAX_SEGMENTATION_PRED_PROB; ++index)
            segmentation->segmentation_pred_prob[index] = segmentation->flags.segmentation_temporal_update &&
                vp9_read(reader, 1) ? vp9_read(reader, 8) : 255;
    }
    segmentation->flags.segmentation_update_data = vp9_read(reader, 1);
    if (!segmentation->flags.segmentation_update_data) return;
    segmentation->flags.segmentation_abs_or_delta_update = vp9_read(reader, 1);
    const unsigned widths[] = { 8, 6, 2, 0 };
    for (unsigned segment = 0; segment < STD_VIDEO_VP9_MAX_SEGMENTS; ++segment) {
        segmentation->FeatureEnabled[segment] = 0;
        for (unsigned feature = 0; feature < STD_VIDEO_VP9_SEG_LVL_MAX; ++feature) {
            segmentation->FeatureData[segment][feature] = 0;
            if (!vp9_read(reader, 1)) continue;
            segmentation->FeatureEnabled[segment] |= 1u << feature;
            segmentation->FeatureData[segment][feature] = feature < 2 ? vp9_signed(reader, widths[feature]) :
                                                           (int)vp9_read(reader, widths[feature]);
        }
    }
}

static VkExtent2D vp9_extent(struct vp9_reader *reader) {
    const unsigned width = vp9_read(reader, 16) + 1;
    return (VkExtent2D){width, vp9_read(reader, 16) + 1};
}

VkResult garnet_vt_vp9_frame_init(struct garnet_vt_vp9_frame *frame, const uint8_t *sample, size_t bytes,
                                 const struct garnet_vt_vp9_frame *previous, const struct garnet_vt_vp9_reference *references) {
    if (frame == previous) return VK_ERROR_INITIALIZATION_FAILED;
    *frame = (struct garnet_vt_vp9_frame){ .slot = -1 };
    if (!sample || bytes < 4 || bytes > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    struct vp9_reader reader = { .next = sample, .remaining = bytes };
    StdVideoDecodeVP9PictureInfo *std = &frame->std;
    if (vp9_read(&reader, 2) != 2) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned lowProfile = vp9_read(&reader, 1);
    std->profile = lowProfile | (vp9_read(&reader, 1) << 1);
    if (std->profile != STD_VIDEO_VP9_PROFILE_0 && std->profile != STD_VIDEO_VP9_PROFILE_2)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (vp9_read(&reader, 1)) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    const bool inter = vp9_read(&reader, 1);
    std->frame_type = inter ? STD_VIDEO_VP9_FRAME_TYPE_NON_KEY : STD_VIDEO_VP9_FRAME_TYPE_KEY;
    std->flags.show_frame = vp9_read(&reader, 1);
    std->flags.error_resilient_mode = vp9_read(&reader, 1);
    if (!std->flags.show_frame) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    VkVideoDecodeVP9PictureInfoKHR *picture = &frame->picture;
    *picture = (VkVideoDecodeVP9PictureInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR,
        .referenceNameSlotIndices = {-1, -1, -1} };
    frame->filter.loop_filter_ref_deltas[0] = 1;
    frame->filter.loop_filter_ref_deltas[2] = frame->filter.loop_filter_ref_deltas[3] = -1;
    memset(frame->segmentation.segmentation_tree_probs, 255, sizeof(frame->segmentation.segmentation_tree_probs));
    memset(frame->segmentation.segmentation_pred_prob, 255, sizeof(frame->segmentation.segmentation_pred_prob));
    if (!inter) {
        if (vp9_read(&reader, 24) != 0x498342) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        frame->color.BitDepth = std->profile == STD_VIDEO_VP9_PROFILE_0 ? 8 : vp9_read(&reader, 1) ? 12 : 10;
        frame->color.color_space = vp9_read(&reader, 3);
        if (frame->color.BitDepth == 12 || frame->color.color_space >= STD_VIDEO_VP9_COLOR_SPACE_RESERVED)
            return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        frame->color.flags.color_range = vp9_read(&reader, 1);
        frame->color.subsampling_x = frame->color.subsampling_y = 1;
        frame->extent = vp9_extent(&reader);
        std->refresh_frame_flags = 255;
    } else {
        if (!previous || !references || previous->std.profile != std->profile || !previous->picture.pStdPictureInfo)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        frame->color = previous->color;
        if (!std->flags.error_resilient_mode) {
            std->reset_frame_context = vp9_read(&reader, 2);
            frame->filter = previous->filter;
            frame->segmentation = previous->segmentation;
        }
        std->refresh_frame_flags = vp9_read(&reader, 8);
        unsigned indices[VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR];
        for (unsigned index = 0; index < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; ++index) {
            indices[index] = vp9_read(&reader, 3);
            const struct garnet_vt_vp9_reference *reference = &references[indices[index]];
            if (!reference->extent.width || !reference->extent.height || reference->slot < 0 ||
                (uint32_t)reference->slot > STD_VIDEO_VP9_NUM_REF_FRAMES) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            picture->referenceNameSlotIndices[index] = reference->slot;
            std->ref_frame_sign_bias_mask |= vp9_read(&reader, 1) << (index + 1);
        }
        for (unsigned index = 0; index < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; ++index) {
            if (!vp9_read(&reader, 1)) continue;
            frame->extent = references[indices[index]].extent;
            break;
        }
        if (!frame->extent.width) frame->extent = vp9_extent(&reader);
        std->flags.UsePrevFrameMvs = !std->flags.error_resilient_mode && previous->std.flags.show_frame &&
            previous->std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_NON_KEY && frame->extent.width == previous->extent.width &&
            frame->extent.height == previous->extent.height;
    }
    if (frame->extent.width > 8192 || frame->extent.height > 4352) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if (vp9_read(&reader, 1)) vp9_read(&reader, 32);
    if (inter) {
        static const StdVideoVP9InterpolationFilter filters[] = {
            STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SMOOTH, STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP,
            STD_VIDEO_VP9_INTERPOLATION_FILTER_EIGHTTAP_SHARP, STD_VIDEO_VP9_INTERPOLATION_FILTER_BILINEAR,
        };
        std->flags.allow_high_precision_mv = vp9_read(&reader, 1);
        std->interpolation_filter = vp9_read(&reader, 1) ? STD_VIDEO_VP9_INTERPOLATION_FILTER_SWITCHABLE : filters[vp9_read(&reader, 2)];
    }
    if (!std->flags.error_resilient_mode) {
        std->flags.refresh_frame_context = vp9_read(&reader, 1);
        std->flags.frame_parallel_decoding_mode = vp9_read(&reader, 1);
    } else {
        std->flags.frame_parallel_decoding_mode = 1;
    }
    std->frame_context_idx = vp9_read(&reader, 2);
    vp9_loop_filter(&reader, &frame->filter);
    std->base_q_idx = vp9_read(&reader, 8);
    if (vp9_read(&reader, 1)) std->delta_q_y_dc = vp9_signed(&reader, 4);
    if (vp9_read(&reader, 1)) std->delta_q_uv_dc = vp9_signed(&reader, 4);
    if (vp9_read(&reader, 1)) std->delta_q_uv_ac = vp9_signed(&reader, 4);
    std->flags.segmentation_enabled = vp9_read(&reader, 1);
    if (std->flags.segmentation_enabled) vp9_segmentation(&reader, &frame->segmentation);

    const unsigned superblockColumns = (frame->extent.width + 63) / 64;
    unsigned minimum = 0, maximum = 0;
    while ((64u << minimum) < superblockColumns) ++minimum;
    while ((superblockColumns >> (maximum + 1)) >= 4) ++maximum;
    std->tile_cols_log2 = minimum;
    while (std->tile_cols_log2 < maximum && vp9_read(&reader, 1)) ++std->tile_cols_log2;
    if (vp9_read(&reader, 1)) std->tile_rows_log2 = 1 + vp9_read(&reader, 1);
    const unsigned compressedBytes = vp9_read(&reader, 16);
    if (reader.invalid || !compressedBytes || compressedBytes >= reader.remaining)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t compressedOffset = (uint32_t)(bytes - reader.remaining);
    std->pColorConfig = &frame->color;
    std->pLoopFilter = &frame->filter;
    if (std->flags.segmentation_enabled) std->pSegmentation = &frame->segmentation;
    picture->pStdPictureInfo = std;
    picture->compressedHeaderOffset = compressedOffset;
    picture->tilesOffset = compressedOffset + compressedBytes;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_vp9(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream, size_t bytes,
                              const VkVideoPictureResourceInfoKHR *output,
                              const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                              const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_frame *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bitstream->buffer || !bitstream->mapping || bytes > bitstream->bytes)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize remainder = bytes % alignment;
    const VkDeviceSize padding = remainder ? alignment - remainder : 0;
    if (padding > SIZE_MAX - bytes || padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    VkResult result = garnet_vt_vp9_frame_init(pending, bitstream->mapping, bytes, &dpb->previous, dpb->references);
    if (result != VK_SUCCESS) return result;
    if (session->bitDepth && (pending->color.BitDepth != session->bitDepth ||
        pending->color.flags.color_range != session->fullRange)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (!output->imageViewBinding || output->codedExtent.width != pending->extent.width ||
        output->codedExtent.height != pending->extent.height) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    const bool reset = pending->std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY;
    uint32_t used = 0;
    if (!reset) {
        for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
            if (dpb->references[name].extent.width) used |= 1u << dpb->references[name].slot;
        }
    }
    const uint32_t slot = (uint32_t)__builtin_ctz(~used);
    if (!slots[slot].imageViewBinding || slots[slot].codedExtent.width != pending->extent.width ||
        slots[slot].codedExtent.height != pending->extent.height) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    VkVideoReferenceSlotInfoKHR references[VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR + 1];
    uint32_t count = 0, active = 0;
    for (size_t name = 0; name < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; ++name) {
        const int32_t ref = pending->picture.referenceNameSlotIndices[name];
        if (ref < 0 || (active & (1u << ref))) continue;
        if (!slots[ref].imageViewBinding) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        active |= 1u << ref;
        references[count++] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .slotIndex = ref, .pPictureResource = &slots[ref] };
    }
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = (int32_t)slot, .pPictureResource = &slots[slot] };
    references[count] = setup;
    references[count].slotIndex = -1;
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = count + 1, .pReferenceSlots = references };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &pending->picture,
        .srcBuffer = bitstream->buffer, .srcBufferRange = bytes + padding, .dstPictureResource = *output,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = count, .pReferenceSlots = count ? references : NULL };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &picture, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) pending->slot = (int32_t)slot;
    return result;
}

void garnet_vt_commit_vp9(struct garnet_vt_vp9_dpb *dpb, const struct garnet_vt_vp9_frame *decoded) {
    for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
        if (decoded->std.refresh_frame_flags & (1u << name))
            dpb->references[name] = (struct garnet_vt_vp9_reference){ .extent = decoded->extent, .slot = decoded->slot };
    }
    dpb->previous = *decoded;
    dpb->previous.picture.pStdPictureInfo = &dpb->previous.std;
    dpb->previous.std.pColorConfig = &dpb->previous.color;
    dpb->previous.std.pLoopFilter = &dpb->previous.filter;
    if (decoded->std.pSegmentation) dpb->previous.std.pSegmentation = &dpb->previous.segmentation;
}
