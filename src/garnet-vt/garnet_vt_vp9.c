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

static VkResult vp9_color_config(struct vp9_reader *reader, StdVideoVP9Profile profile, StdVideoVP9ColorConfig *color) {
    color->BitDepth = profile == STD_VIDEO_VP9_PROFILE_0 ? 8 : vp9_read(reader, 1) ? 12 : 10;
    color->color_space = vp9_read(reader, 3);
    if (color->BitDepth == 12 || color->color_space >= STD_VIDEO_VP9_COLOR_SPACE_RESERVED)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    color->flags.color_range = vp9_read(reader, 1);
    color->subsampling_x = color->subsampling_y = 1;
    return VK_SUCCESS;
}

static void vp9_rebind_frame(struct garnet_vt_vp9_frame *frame) {
    if (!frame->picture.pStdPictureInfo) return;
    frame->picture.pStdPictureInfo = &frame->std;
    frame->std.pColorConfig = &frame->color;
    frame->std.pLoopFilter = &frame->filter;
    if (frame->std.pSegmentation) frame->std.pSegmentation = &frame->segmentation;
}

VkResult garnet_vt_vp9_parse_superframe(const uint8_t *sample, size_t bytes,
                                        struct garnet_vt_vp9_slice frames[GARNET_VT_VP9_MAX_SUPERFRAME_FRAMES],
                                        uint32_t *countOut) {
    if (!sample || !bytes || bytes > UINT32_MAX || !frames || !countOut)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    *countOut = 0;
    const uint8_t marker = sample[bytes - 1];
    if (bytes >= 2 && (marker & 0xe0u) == 0xc0u) {
        const uint32_t bytesPerLength = ((marker >> 3) & 3u) + 1u;
        const uint32_t count = (marker & 7u) + 1u;
        const size_t indexBytes = 2u + (size_t)count * bytesPerLength;
        if (bytes >= indexBytes && sample[bytes - indexBytes] == marker) {
            const uint8_t *lengths = sample + bytes - indexBytes + 1u;
            const size_t payloadBytes = bytes - indexBytes;
            size_t offset = 0;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t size = 0;
                for (uint32_t b = 0; b < bytesPerLength; ++b)
                    size |= (uint32_t)lengths[i * bytesPerLength + b] << (8u * b);
                if (!size || size > payloadBytes - offset)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                frames[i] = (struct garnet_vt_vp9_slice){ .offset = offset, .size = size };
                offset += size;
            }
            if (offset != payloadBytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            *countOut = count;
            return VK_SUCCESS;
        }
    }
    frames[0] = (struct garnet_vt_vp9_slice){ .offset = 0, .size = bytes };
    *countOut = 1;
    return VK_SUCCESS;
}

VkResult garnet_vt_vp9_frame_init(struct garnet_vt_vp9_frame *frame, const uint8_t *sample, size_t bytes,
                                 const struct garnet_vt_vp9_frame *previous, const struct garnet_vt_vp9_reference *references) {
    if (frame == previous) return VK_ERROR_INITIALIZATION_FAILED;
    *frame = (struct garnet_vt_vp9_frame){ .slot = -1 };
    if (!sample || !bytes || bytes > UINT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    struct vp9_reader reader = { .next = sample, .remaining = bytes };
    StdVideoDecodeVP9PictureInfo *std = &frame->std;
    if (vp9_read(&reader, 2) != 2) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned lowProfile = vp9_read(&reader, 1);
    std->profile = lowProfile | (vp9_read(&reader, 1) << 1);
    if (std->profile == STD_VIDEO_VP9_PROFILE_3) (void)vp9_read(&reader, 1);
    if (std->profile != STD_VIDEO_VP9_PROFILE_0 && std->profile != STD_VIDEO_VP9_PROFILE_2)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (vp9_read(&reader, 1)) {
        const unsigned idx = vp9_read(&reader, 3);
        if (reader.invalid || !references) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const struct garnet_vt_vp9_reference *reference = &references[idx];
        if (!reference->extent.width || !reference->extent.height || reference->slot < 0 ||
            (uint32_t)reference->slot > STD_VIDEO_VP9_NUM_REF_FRAMES)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        frame->showExisting = true;
        frame->showExistingIdx = (uint8_t)idx;
        frame->slot = reference->slot;
        frame->extent = reference->extent;
        std->flags.show_frame = 1;
        if (previous) frame->color = previous->color;
        return VK_SUCCESS;
    }
    const bool inter = vp9_read(&reader, 1);
    std->frame_type = inter ? STD_VIDEO_VP9_FRAME_TYPE_NON_KEY : STD_VIDEO_VP9_FRAME_TYPE_KEY;
    std->flags.show_frame = vp9_read(&reader, 1);
    std->flags.error_resilient_mode = vp9_read(&reader, 1);
    VkVideoDecodeVP9PictureInfoKHR *picture = &frame->picture;
    *picture = (VkVideoDecodeVP9PictureInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR,
        .referenceNameSlotIndices = {-1, -1, -1} };
    frame->filter.loop_filter_ref_deltas[0] = 1;
    frame->filter.loop_filter_ref_deltas[2] = frame->filter.loop_filter_ref_deltas[3] = -1;
    memset(frame->segmentation.segmentation_tree_probs, 255, sizeof(frame->segmentation.segmentation_tree_probs));
    memset(frame->segmentation.segmentation_pred_prob, 255, sizeof(frame->segmentation.segmentation_pred_prob));
    if (!inter) {
        if (vp9_read(&reader, 24) != 0x498342) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const VkResult colorResult = vp9_color_config(&reader, std->profile, &frame->color);
        if (colorResult != VK_SUCCESS) return colorResult;
        frame->extent = vp9_extent(&reader);
        std->refresh_frame_flags = 255;
    } else {
        const bool intraOnly = !std->flags.show_frame && vp9_read(&reader, 1);
        std->flags.intra_only = intraOnly;
        if (!std->flags.error_resilient_mode) std->reset_frame_context = vp9_read(&reader, 2);
        if (intraOnly) {
            if (vp9_read(&reader, 24) != 0x498342) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (std->profile > STD_VIDEO_VP9_PROFILE_0) {
                const VkResult colorResult = vp9_color_config(&reader, std->profile, &frame->color);
                if (colorResult != VK_SUCCESS) return colorResult;
            } else {
                frame->color = (StdVideoVP9ColorConfig){
                    .BitDepth = 8, .subsampling_x = 1, .subsampling_y = 1,
                    .color_space = STD_VIDEO_VP9_COLOR_SPACE_BT_601,
                };
            }
            std->refresh_frame_flags = vp9_read(&reader, 8);
            frame->extent = vp9_extent(&reader);
        } else {
            if (!previous || !references || previous->std.profile != std->profile || !previous->picture.pStdPictureInfo)
                return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            frame->color = previous->color;
            if (!std->flags.error_resilient_mode) {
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
            for (unsigned index = 0; index < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; ++index) {
                const VkExtent2D refExt = references[indices[index]].extent;
                /* VCN 5.0 fails closed on >2x VP9 spatial SVC reference scaling (upscale or downscale)
                 * so VideoToolbox / MediaExtension triggers clean software decode fallback. */
                if ((uint64_t)frame->extent.width > (uint64_t)refExt.width * 2ull ||
                    (uint64_t)frame->extent.height > (uint64_t)refExt.height * 2ull ||
                    (uint64_t)refExt.width > (uint64_t)frame->extent.width * 2ull ||
                    (uint64_t)refExt.height > (uint64_t)frame->extent.height * 2ull)
                    return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            }
            std->flags.UsePrevFrameMvs = !std->flags.error_resilient_mode && previous->std.flags.show_frame &&
                previous->std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_NON_KEY && !previous->std.flags.intra_only &&
                frame->extent.width == previous->extent.width && frame->extent.height == previous->extent.height;
        }
    }
    if (frame->extent.width > 8192 || frame->extent.height > 4352) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if (vp9_read(&reader, 1)) vp9_read(&reader, 32);
    if (inter && !std->flags.intra_only) {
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

static VkResult vp9_check_format(const struct garnet_vt_vp9_frame *frame, uint32_t bitDepth, bool fullRange) {
    if (!bitDepth) return VK_SUCCESS;
    if (frame->color.BitDepth != bitDepth) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (frame->std.flags.intra_only && frame->std.profile == STD_VIDEO_VP9_PROFILE_0) return VK_SUCCESS;
    return frame->color.flags.color_range == fullRange ? VK_SUCCESS : VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
}

static uint32_t vp9_select_slot(const struct garnet_vt_vp9_dpb *dpb, bool keyFrame) {
    uint32_t used = 0;
    if (!keyFrame) {
        for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
            if (dpb->references[name].extent.width) used |= 1u << dpb->references[name].slot;
        }
    }
    return (uint32_t)__builtin_ctz(~used);
}

static bool vp9_find_slot_extent(const struct garnet_vt_vp9_dpb *dpb, int32_t slot, VkExtent2D *extentOut) {
    if (!dpb) return false;
    for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
        if (dpb->references[name].slot == slot && dpb->references[name].extent.width &&
            dpb->references[name].extent.height) {
            *extentOut = dpb->references[name].extent;
            return true;
        }
    }
    return false;
}

static VkResult vp9_record_picture_step(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                        VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                        size_t bytes, VkDeviceSize padding, const VkVideoPictureResourceInfoKHR *output,
                                        const VkVideoPictureResourceInfoKHR slots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                        const struct garnet_vt_vp9_dpb *dpb, uint32_t slot, bool reset,
                                        struct garnet_vt_vp9_frame *pending) {
    if (!slots[slot].imageViewBinding || slots[slot].codedExtent.width < pending->extent.width ||
        slots[slot].codedExtent.height < pending->extent.height || !output->imageViewBinding ||
        output->codedExtent.width < pending->extent.width || output->codedExtent.height < pending->extent.height)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    VkVideoPictureResourceInfoKHR refResources[VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR];
    VkVideoReferenceSlotInfoKHR references[VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR + 1];
    uint32_t count = 0, active = 0;
    for (size_t name = 0; name < VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR; ++name) {
        const int32_t ref = pending->picture.referenceNameSlotIndices[name];
        if (ref < 0 || (active & (1u << ref))) continue;
        if (!slots[ref].imageViewBinding) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        VkExtent2D refExtent = {0};
        if (!vp9_find_slot_extent(dpb, ref, &refExtent) ||
            refExtent.width > slots[ref].codedExtent.width || refExtent.height > slots[ref].codedExtent.height)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        active |= 1u << ref;
        refResources[count] = slots[ref];
        refResources[count].codedExtent = refExtent;
        references[count] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .slotIndex = ref, .pPictureResource = &refResources[count] };
        ++count;
    }
    VkVideoPictureResourceInfoKHR setupResource = slots[slot];
    setupResource.codedExtent = pending->extent;
    VkVideoPictureResourceInfoKHR dstResource = *output;
    dstResource.codedExtent = pending->extent;
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = (int32_t)slot, .pPictureResource = &setupResource };
    references[count] = setup;
    references[count].slotIndex = -1;
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = count + 1, .pReferenceSlots = references };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &pending->picture,
        .srcBuffer = bitstream->buffer, .srcBufferRange = bytes + padding, .dstPictureResource = dstResource,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = count, .pReferenceSlots = count ? references : NULL };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &picture, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) pending->slot = (int32_t)slot;
    return result;
}

static VkResult walk_vp9_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                            VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                            const uint8_t *sample, size_t bytes, VkExtent2D codedExtent, uint32_t bitDepth,
                            bool fullRange, struct garnet_vt_optimal_image *scratchOutput,
                            struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                            const VkVideoPictureResourceInfoKHR dpbSlots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                            const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_dpb *pending,
                            garnet_vt_vp9_flush_fn flushVideo, void *flushContext,
                            struct garnet_vt_vp9_tu_result *summary, bool record, bool allowResize) {
    *summary = (struct garnet_vt_vp9_tu_result){ .outputSlot = -1 };
    struct garnet_vt_vp9_slice slices[GARNET_VT_VP9_MAX_SUPERFRAME_FRAMES];
    uint32_t sliceCount = 0;
    VkResult result = garnet_vt_vp9_parse_superframe(sample, bytes, slices, &sliceCount);
    if (result != VK_SUCCESS) return result;

    struct garnet_vt_vp9_dpb working;
    garnet_vt_vp9_dpb_copy(&working, dpb);
    bool keyReset = false;

    for (uint32_t i = 0; i < sliceCount; ++i) {
        const uint8_t *sub = sample + slices[i].offset;
        const size_t subBytes = slices[i].size;
        struct garnet_vt_vp9_frame frame;
        result = garnet_vt_vp9_frame_init(&frame, sub, subBytes, &working.previous, working.references);
        if (result != VK_SUCCESS) return result;
        if (!frame.extent.width || !frame.extent.height || frame.extent.width > 8192 || frame.extent.height > 4352)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if (i == 0 && !frame.showExisting && frame.std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY)
            keyReset = true;
        if (frame.extent.width > summary->maxFrameExtent.width) summary->maxFrameExtent.width = frame.extent.width;
        if (frame.extent.height > summary->maxFrameExtent.height) summary->maxFrameExtent.height = frame.extent.height;
        if ((!keyReset || !allowResize) &&
            (frame.extent.width > codedExtent.width || frame.extent.height > codedExtent.height))
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

        if (frame.showExisting) {
            if (summary->hasOutput) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (record && (!slotImages || !slotImages[frame.slot].image))
                return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            summary->hasOutput = true;
            summary->outputSlot = (int8_t)frame.slot;
            summary->outputExtent = frame.extent;
            ++summary->frameCount;
            continue;
        }

        result = vp9_check_format(&frame, bitDepth, fullRange);
        if (result != VK_SUCCESS) return result;

        const bool keyFrame = frame.std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY;
        const bool reset = !working.initialized || keyFrame;
        const uint32_t slot = vp9_select_slot(&working, keyFrame);
        const bool isRef = frame.std.refresh_frame_flags != 0;
        summary->dpbWrittenMask |= (uint16_t)(1u << slot);
        if (isRef) summary->slotAllocMask |= (uint16_t)(1u << slot);
        else summary->needsScratchOutput = true;

        if (frame.std.flags.show_frame) {
            if (summary->hasOutput) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            summary->hasOutput = true;
            summary->outputSlot = isRef ? (int8_t)slot : -1;
            summary->outputExtent = frame.extent;
        }

        if (record) {
            const VkDeviceSize alignment = session->bitstreamSizeAlignment;
            const VkDeviceSize remainder = subBytes % alignment;
            const VkDeviceSize padding = remainder ? alignment - remainder : 0;
            if (subBytes > bitstream->bytes || padding > bitstream->bytes - subBytes) return VK_INCOMPLETE;
            if (summary->decodeCount > 0) {
                if (!flushVideo) return VK_ERROR_INITIALIZATION_FAILED;
                result = flushVideo(flushContext);
                if (result != VK_SUCCESS) return result;
            }
            struct garnet_vt_optimal_image *dstImg = isRef ? &slotImages[slot] : scratchOutput;
            if (!dstImg || !dstImg->image || !dstImg->resource.imageViewBinding)
                return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            if (bitstream->mapping != sub) memmove(bitstream->mapping, sub, subBytes);
            result = garnet_vt_record_image_transition(
                device, commands, dstImg->image, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
            if (result != VK_SUCCESS) return result;
            dstImg->layout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
            result = vp9_record_picture_step(device, session, commands, bitstream, subBytes, padding,
                                             &dstImg->resource, dpbSlots, &working, slot, reset, &frame);
            if (result != VK_SUCCESS) return result;
        } else {
            frame.slot = (int32_t)slot;
        }

        garnet_vt_commit_vp9(&working, &frame);
        ++summary->frameCount;
        ++summary->decodeCount;
    }

    summary->keyReset = keyReset;
    if (allowResize && keyReset &&
        (summary->maxFrameExtent.width != codedExtent.width || summary->maxFrameExtent.height != codedExtent.height))
        summary->requiresSessionResize = true;

    if (pending) garnet_vt_vp9_dpb_copy(pending, &working);
    return VK_SUCCESS;
}

VkResult garnet_vt_inspect_vp9_tu(const uint8_t *sample, size_t bytes, VkExtent2D codedExtent, uint32_t bitDepth,
                                  bool fullRange, const struct garnet_vt_vp9_dpb *dpb,
                                  struct garnet_vt_vp9_tu_result *summary) {
    if (!sample || !bytes || !dpb || !summary) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    return walk_vp9_tu(NULL, NULL, VK_NULL_HANDLE, NULL, sample, bytes, codedExtent, bitDepth, fullRange,
                       NULL, NULL, NULL, dpb, NULL, NULL, NULL, summary, false, true);
}

VkResult garnet_vt_vp9_resize_session(const struct garnet_video_device *device, const struct garnet_vt_profile *profile,
                                      VkExtent2D newExtent, VkFormat pixelFormat, struct garnet_vt_session *session,
                                      struct garnet_vt_dpb_image *dpb,
                                      struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                      struct garnet_vt_output_pool *outputPool, struct garnet_vt_vp9_dpb *vp9Dpb,
                                      VkExtent2D *codedOut, bool *initializedDpb) {
    if (!device || !profile || !session || !dpb || !slotImages || !outputPool || !vp9Dpb || !codedOut ||
        !initializedDpb || pixelFormat == VK_FORMAT_UNDEFINED)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (!newExtent.width || !newExtent.height || newExtent.width > 8192 || newExtent.height > 4352)
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    const uint32_t layers = STD_VIDEO_VP9_NUM_REF_FRAMES + 1u;
    const VkVideoSessionCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = device->videoFamily,
        .pVideoProfile = &profile->info,
        .maxCodedExtent = newExtent,
        .pictureFormat = pixelFormat,
        .referencePictureFormat = pixelFormat,
        .maxDpbSlots = layers,
        .maxActiveReferencePictures = VK_MAX_VIDEO_VP9_REFERENCES_PER_FRAME_KHR,
    };
    struct garnet_vt_session nextSession = {0};
    VkResult result = garnet_vt_create_session(device, &info, NULL, &nextSession);
    if (result != VK_SUCCESS) return result;
    nextSession.bitDepth = session->bitDepth;
    nextSession.fullRange = session->fullRange;

    struct garnet_vt_dpb_image nextDpb = {0};
    result = garnet_vt_create_dpb(device, &profile->info, newExtent, pixelFormat, layers, false, &nextDpb);
    if (result != VK_SUCCESS) {
        garnet_vt_destroy_session(device, &nextSession);
        return result;
    }

    for (unsigned s = 0; s < STD_VIDEO_VP9_NUM_REF_FRAMES + 1u; ++s)
        garnet_vt_destroy_optimal_image(device, &slotImages[s]);
    garnet_vt_destroy_output_pool(device, outputPool);
    garnet_vt_destroy_dpb(device, dpb);
    garnet_vt_destroy_session(device, session);

    *dpb = nextDpb;
    *session = nextSession;
    *vp9Dpb = (struct garnet_vt_vp9_dpb){0};
    *codedOut = newExtent;
    *initializedDpb = false;
    return VK_SUCCESS;
}

VkResult garnet_vt_record_vp9_tu(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                 VkCommandBuffer commands, const struct garnet_vt_bitstream *bitstream,
                                 const uint8_t *sample, size_t bytes, VkExtent2D codedExtent,
                                 struct garnet_vt_optimal_image *scratchOutput,
                                 struct garnet_vt_optimal_image slotImages[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                 const VkVideoPictureResourceInfoKHR dpbSlots[STD_VIDEO_VP9_NUM_REF_FRAMES + 1],
                                 const struct garnet_vt_vp9_dpb *dpb, struct garnet_vt_vp9_dpb *pending,
                                 garnet_vt_vp9_flush_fn flushVideo, void *flushContext,
                                 struct garnet_vt_vp9_tu_result *resultOut) {
    if (!session || session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!session->bitstreamSizeAlignment || !bitstream || !bitstream->buffer || !bitstream->mapping ||
        !sample || !bytes || !slotImages || !dpbSlots || !dpb || !pending || dpb == pending)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    struct garnet_vt_vp9_tu_result summary;
    const VkResult valid = walk_vp9_tu(NULL, NULL, VK_NULL_HANDLE, NULL, sample, bytes, codedExtent,
                                       session->bitDepth, session->fullRange, NULL, NULL, NULL,
                                       dpb, NULL, NULL, NULL, &summary, false, false);
    if (valid != VK_SUCCESS) return valid;

    struct garnet_vt_vp9_tu_result recorded;
    const VkResult result = walk_vp9_tu(device, session, commands, bitstream, sample, bytes, codedExtent,
                                        session->bitDepth, session->fullRange, scratchOutput, slotImages, dpbSlots,
                                        dpb, pending, flushVideo, flushContext, &recorded, true, false);
    if (result == VK_SUCCESS && resultOut) *resultOut = recorded;
    return result;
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
    if (pending->showExisting) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    result = vp9_check_format(pending, session->bitDepth, session->fullRange);
    if (result != VK_SUCCESS) return result;
    if (!output->imageViewBinding || output->codedExtent.width < pending->extent.width ||
        output->codedExtent.height < pending->extent.height) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;

    const bool keyFrame = pending->std.frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY;
    const bool reset = !dpb->initialized || keyFrame;
    const uint32_t slot = vp9_select_slot(dpb, keyFrame);
    return vp9_record_picture_step(device, session, commands, bitstream, bytes, padding, output, slots, dpb, slot, reset, pending);
}

void garnet_vt_vp9_dpb_copy(struct garnet_vt_vp9_dpb *dst, const struct garnet_vt_vp9_dpb *src) {
    *dst = *src;
    vp9_rebind_frame(&dst->previous);
}

void garnet_vt_commit_vp9(struct garnet_vt_vp9_dpb *dpb, const struct garnet_vt_vp9_frame *decoded) {
    if (decoded->showExisting) return;
    for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
        if (decoded->std.refresh_frame_flags & (1u << name))
            dpb->references[name] = (struct garnet_vt_vp9_reference){ .extent = decoded->extent, .slot = decoded->slot };
    }
    dpb->initialized = true;
    dpb->previous = *decoded;
    vp9_rebind_frame(&dpb->previous);
}

void garnet_vt_vp9_dpb_clear_slot(struct garnet_vt_vp9_dpb *dpb, int32_t slot) {
    if (!dpb || slot < 0 || (uint32_t)slot > STD_VIDEO_VP9_NUM_REF_FRAMES) return;
    for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name) {
        if (dpb->references[name].slot == slot) {
            dpb->references[name] = (struct garnet_vt_vp9_reference){ .slot = -1 };
        }
    }
    if (dpb->previous.slot == slot) dpb->previous.slot = -1;
}

void garnet_vt_vp9_dpb_clear_mask(struct garnet_vt_vp9_dpb *dpb, uint16_t slotMask) {
    if (!dpb || !slotMask) return;
    for (uint32_t slot = 0; slot <= STD_VIDEO_VP9_NUM_REF_FRAMES; ++slot) {
        if (slotMask & (1u << slot))
            garnet_vt_vp9_dpb_clear_slot(dpb, (int32_t)slot);
    }
}

void garnet_vt_vp9_dpb_reset(struct garnet_vt_vp9_dpb *dpb) {
    if (!dpb) return;
    *dpb = (struct garnet_vt_vp9_dpb){0};
    dpb->previous.slot = -1;
    for (size_t name = 0; name < STD_VIDEO_VP9_NUM_REF_FRAMES; ++name)
        dpb->references[name].slot = -1;
}

bool garnet_vt_vp9_failure_mutates_dpb(const struct garnet_vt_vp9_tu_result *summary, bool inspected, bool partialFlushed) {
    if (!inspected || partialFlushed || !summary) return true;
    return summary->keyReset || summary->slotAllocMask != 0u || summary->dpbWrittenMask != 0u ||
           summary->requiresSessionResize;
}
