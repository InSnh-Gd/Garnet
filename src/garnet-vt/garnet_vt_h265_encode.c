#include "garnet_vt_h265_encode.h"

#include <string.h>

VkResult garnet_vt_h265_encode_parameters_gop(struct garnet_vt_h265_encoder *encoder,
                                              VkExtent2D codedExtent, VkExtent2D displayExtent,
                                              uint32_t depth, StdVideoH265LevelIdc level,
                                              uint8_t maxDecPicBuffering, uint8_t maxNumReorderPics,
                                              uint8_t maxSubLayers,
                                              const struct garnet_vt_encode_color *color) {
    *encoder = (struct garnet_vt_h265_encoder){0};
    if (codedExtent.width < 64 || codedExtent.height < 64 || codedExtent.width > 8192 || codedExtent.height > 4352 ||
        ((codedExtent.width | codedExtent.height) & 1u) ||
        displayExtent.width < 64 || displayExtent.height < 64 ||
        displayExtent.width > codedExtent.width || displayExtent.height > codedExtent.height ||
        ((displayExtent.width | displayExtent.height) & 1u))
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if ((depth != 8 && depth != 10) || (unsigned)level > STD_VIDEO_H265_LEVEL_IDC_6_2)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (maxDecPicBuffering < 2 || maxDecPicBuffering > 16 ||
        maxNumReorderPics >= maxDecPicBuffering ||
        maxSubLayers < 1 || maxSubLayers > 4)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (color && color->hasColorDescription && color->matrixCoefficients == 0)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    encoder->profile = (StdVideoH265ProfileTierLevel){
        .flags = { .general_progressive_source_flag = 1, .general_non_packed_constraint_flag = 1, .general_frame_only_constraint_flag = 1 },
        .general_profile_idc = depth == 10 ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10 : STD_VIDEO_H265_PROFILE_IDC_MAIN,
        .general_level_idc = level };
    for (uint8_t t = 0; t < maxSubLayers; ++t) {
        encoder->manager.max_dec_pic_buffering_minus1[t] = (uint8_t)(maxDecPicBuffering - 1u);
        encoder->manager.max_num_reorder_pics[t] = maxNumReorderPics;
    }
    encoder->vps = (StdVideoH265VideoParameterSet){
        .flags.vps_temporal_id_nesting_flag = 1,
        .vps_max_sub_layers_minus1 = (uint8_t)(maxSubLayers - 1u),
        .pDecPicBufMgr = &encoder->manager,
        .pProfileTierLevel = &encoder->profile };
    const uint32_t cropRight = (codedExtent.width - displayExtent.width) / 2u;
    const uint32_t cropBottom = (codedExtent.height - displayExtent.height) / 2u;
    encoder->sps = (StdVideoH265SequenceParameterSet){ .flags = { .sps_temporal_id_nesting_flag = 1, .amp_enabled_flag = 1,
        .strong_intra_smoothing_enabled_flag = 1,
        .conformance_window_flag = (cropRight || cropBottom) ? 1u : 0u },
        .chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420,
        .sps_max_sub_layers_minus1 = (uint8_t)(maxSubLayers - 1u),
        .pic_width_in_luma_samples = codedExtent.width, .pic_height_in_luma_samples = codedExtent.height,
        .conf_win_right_offset = cropRight, .conf_win_bottom_offset = cropBottom,
        .bit_depth_luma_minus8 = depth - 8, .bit_depth_chroma_minus8 = depth - 8, .log2_max_pic_order_cnt_lsb_minus4 = 4,
        .log2_diff_max_min_luma_coding_block_size = 3, .log2_diff_max_min_luma_transform_block_size = 3,
        .max_transform_hierarchy_depth_inter = 3, .max_transform_hierarchy_depth_intra = 3,
        .pProfileTierLevel = &encoder->profile, .pDecPicBufMgr = &encoder->manager };
    if (color && (color->fullRange || color->hasColorDescription)) {
        encoder->vui = (StdVideoH265SequenceParameterSetVui){
            .flags = {
                .video_signal_type_present_flag = 1,
                .video_full_range_flag = color->fullRange ? 1 : 0,
                .colour_description_present_flag = color->hasColorDescription ? 1 : 0,
            },
            .video_format = 5,
            .colour_primaries = color->hasColorDescription ? (color->colorPrimaries ? color->colorPrimaries : 2) : 2,
            .transfer_characteristics = color->hasColorDescription ? (color->transferCharacteristics ? color->transferCharacteristics : 2) : 2,
            .matrix_coeffs = color->hasColorDescription ? color->matrixCoefficients : 2,
        };
        encoder->sps.flags.vui_parameters_present_flag = 1;
        encoder->sps.pSequenceParameterSetVui = &encoder->vui;
    }
    encoder->add = (VkVideoEncodeH265SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdVPSCount = 1, .pStdVPSs = &encoder->vps, .stdSPSCount = 1, .pStdSPSs = &encoder->sps,
        .stdPPSCount = 1, .pStdPPSs = &encoder->pps };
    encoder->info = (VkVideoEncodeH265SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdVPSCount = 1, .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &encoder->add };
    return VK_SUCCESS;
}

VkResult garnet_vt_h265_encode_parameters_cropped(struct garnet_vt_h265_encoder *encoder,
                                                  VkExtent2D codedExtent, VkExtent2D displayExtent,
                                                  uint32_t depth, StdVideoH265LevelIdc level,
                                                  const struct garnet_vt_encode_color *color) {
    return garnet_vt_h265_encode_parameters_gop(encoder, codedExtent, displayExtent, depth, level,
                                                2u, 0u, 1u, color);
}

VkResult garnet_vt_h265_encode_parameters_ex(struct garnet_vt_h265_encoder *encoder, VkExtent2D extent,
                                             uint32_t depth, StdVideoH265LevelIdc level,
                                             const struct garnet_vt_encode_color *color) {
    return garnet_vt_h265_encode_parameters_cropped(encoder, extent, extent, depth, level, color);
}

VkResult garnet_vt_h265_encode_parameters(struct garnet_vt_h265_encoder *encoder, VkExtent2D extent,
                                          uint32_t depth, StdVideoH265LevelIdc level) {
    return garnet_vt_h265_encode_parameters_ex(encoder, extent, depth, level, NULL);
}

VkResult garnet_vt_record_h265_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                     const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                     const struct garnet_vt_h265_encode_state *state, bool keyframe, int32_t qp,
                                     const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                     struct garnet_vt_h265_encode_state *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!source->imageViewBinding || !slots[0].imageViewBinding || !slots[1].imageViewBinding || state->slot > 1 ||
        qp < 0 || qp > 51 || state == pending) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkVideoEncodeRateControlInfoKHR cqp = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR };
    const VkVideoEncodeRateControlInfoKHR *configuration = rate ? &rate->info : &cqp;
    const bool rateUpdate = state->valid && rate && rate->pendingUpdate;
    const bool modeChanged = rateUpdate &&
        (!rate->previousInfo || rate->previousInfo->rateControlMode != configuration->rateControlMode);
    const bool resetControl = !state->valid ||
        (rateUpdate && (modeChanged ||
                        configuration->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR));
    const bool idr = keyframe || resetControl || state->reference.PicOrderCntVal >= 255;
    const uint8_t slot = state->valid ? state->slot ^ 1u : 0;
    const int32_t order = idr ? 0 : state->reference.PicOrderCntVal + 1;
    const StdVideoH265PictureType type = idr ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
    const StdVideoEncodeH265ReferenceInfo reconstructed = { .pic_type = type, .PicOrderCntVal = order };
    StdVideoEncodeH265ReferenceListsInfo lists = {0};
    memset(lists.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
    memset(lists.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
    lists.RefPicList0[0] = state->slot;
    const StdVideoH265ShortTermRefPicSet previous = { .num_negative_pics = 1, .used_by_curr_pic_s0_flag = 1 };
    const StdVideoEncodeH265PictureInfo standard = { .flags = { .is_reference = 1, .IrapPicFlag = idr, .pic_output_flag = 1 },
        .pic_type = type, .PicOrderCntVal = order, .pRefLists = idr ? NULL : &lists, .pShortTermRefPicSet = idr ? NULL : &previous };
    const StdVideoEncodeH265SliceSegmentHeader header = { .flags.first_slice_segment_in_pic_flag = 1,
        .slice_type = idr ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P, .MaxNumMergeCand = 5 };
    const bool constantQp = !rate || rate->info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    const VkVideoEncodeH265NaluSliceSegmentInfoKHR slice = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR,
        .constantQp = constantQp ? qp : 0, .pStdSliceSegmentHeader = &header };
    const VkVideoEncodeH265PictureInfoKHR codec = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR,
        .naluSliceSegmentEntryCount = 1, .pNaluSliceSegmentEntries = &slice, .pStdPictureInfo = &standard };
    const VkVideoEncodeH265DpbSlotInfoKHR prior = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &state->reference };
    const VkVideoEncodeH265DpbSlotInfoKHR current = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &reconstructed };
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &current, .slotIndex = slot, .pPictureResource = &slots[slot] };
    const VkVideoReferenceSlotInfoKHR references[] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &prior, .slotIndex = state->slot,
          .pPictureResource = &slots[state->slot] },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .slotIndex = -1, .pPictureResource = &slots[slot] } };
    const VkVideoEncodeRateControlInfoKHR *beginRate =
        !state->valid ? NULL : (rateUpdate && rate->previousInfo ? rate->previousInfo : configuration);
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .pNext = beginRate, .referenceSlotCount = idr ? 1 : 2, .pReferenceSlots = &references[idr] };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .pNext = configuration,
        .flags = (resetControl ? VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR : 0u) |
                 VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR };
    const VkVideoEncodeInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, .pNext = &codec,
        .dstBuffer = output->buffer, .dstBufferRange = output->bytes, .srcPictureResource = *source,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = idr ? 0 : 1, .pReferenceSlots = idr ? NULL : references };
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin,
                                                     (!state->valid || rateUpdate) ? &control : NULL, &picture, feedback);
    if (result == VK_SUCCESS) *pending = (struct garnet_vt_h265_encode_state){ .reference = reconstructed, .slot = slot, .valid = true };
    return result;
}

VkResult garnet_vt_record_h265_encode_pic(const struct garnet_video_device *device,
                                         const struct garnet_vt_session *session,
                                         VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                         const VkVideoPictureResourceInfoKHR *source,
                                         const VkVideoPictureResourceInfoKHR *slots,
                                         const struct garnet_vt_h265_encode_pic *pic, int32_t qp,
                                         const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                         StdVideoEncodeH265ReferenceInfo *outRef) {
    if (!session || !source || !slots || !pic || !pic->dpbRefs || !outRef)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!source->imageViewBinding || pic->dpbSlotCount < 2 || pic->dpbSlotCount > 4 ||
        pic->setupSlot >= pic->dpbSlotCount || pic->temporalId > 3 || qp < 0 || qp > 51)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    for (uint32_t i = 0; i < pic->dpbSlotCount; ++i) {
        if (!slots[i].imageViewBinding) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }

    const bool isIdr = (pic->pictureType == STD_VIDEO_H265_PICTURE_TYPE_IDR);
    const bool isP = (pic->pictureType == STD_VIDEO_H265_PICTURE_TYPE_P);
    const bool isB = (pic->pictureType == STD_VIDEO_H265_PICTURE_TYPE_B);
    if (!isIdr && !isP && !isB) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (isIdr && (pic->l0Slot >= 0 || pic->l1Slot >= 0 || !pic->isReference || pic->temporalId != 0))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (isP && (pic->l0Slot < 0 || (uint32_t)pic->l0Slot >= pic->dpbSlotCount ||
                (uint8_t)pic->l0Slot == pic->setupSlot || pic->l1Slot >= 0))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (isB && (pic->dpbSlotCount < 3 ||
                pic->l0Slot < 0 || (uint32_t)pic->l0Slot >= pic->dpbSlotCount ||
                pic->l1Slot < 0 || (uint32_t)pic->l1Slot >= pic->dpbSlotCount ||
                (uint8_t)pic->l0Slot == pic->setupSlot || (uint8_t)pic->l1Slot == pic->setupSlot ||
                pic->l0Slot == pic->l1Slot))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    if (pic->hasKeepPosRef) {
        if (!isB || pic->keepPosRefSlot >= pic->dpbSlotCount ||
            pic->keepPosRefSlot == pic->setupSlot ||
            (int8_t)pic->keepPosRefSlot == pic->l0Slot ||
            (int8_t)pic->keepPosRefSlot == pic->l1Slot)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }

    StdVideoH265ShortTermRefPicSet stRps = {0};
    if (!isIdr) {
        const int64_t deltaS0 = (int64_t)pic->poc - (int64_t)pic->dpbRefs[pic->l0Slot].PicOrderCntVal;
        if (deltaS0 <= 0 || deltaS0 > 32768) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        stRps.num_negative_pics = 1;
        stRps.delta_poc_s0_minus1[0] = (uint16_t)(deltaS0 - 1);
        stRps.used_by_curr_pic_s0_flag = 1u;
        if (isB) {
            const int64_t l1Poc = (int64_t)pic->dpbRefs[pic->l1Slot].PicOrderCntVal;
            const int64_t deltaS1 = l1Poc - (int64_t)pic->poc;
            if (deltaS1 <= 0 || deltaS1 > 32768) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            stRps.num_positive_pics = 1;
            stRps.delta_poc_s1_minus1[0] = (uint16_t)(deltaS1 - 1);
            stRps.used_by_curr_pic_s1_flag = 1u;
            if (pic->hasKeepPosRef) {
                const int64_t keepPoc = (int64_t)pic->dpbRefs[pic->keepPosRefSlot].PicOrderCntVal;
                const int64_t deltaS1Keep = keepPoc - l1Poc;
                if (deltaS1Keep <= 0 || deltaS1Keep > 32768)
                    return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                stRps.num_positive_pics = 2;
                stRps.delta_poc_s1_minus1[1] = (uint16_t)(deltaS1Keep - 1);
                /* bit 0 = 1 (l1Slot used), bit 1 = 0 (keepPosRefSlot retained in DPB, unused by curr pic) */
            }
        }
    }

    const VkVideoEncodeRateControlInfoKHR cqp = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR };
    const VkVideoEncodeRateControlInfoKHR *configuration = rate ? &rate->info : &cqp;
    const bool rateUpdate = pic->initialized && rate && rate->pendingUpdate;
    const bool modeChanged = rateUpdate &&
        (!rate->previousInfo || rate->previousInfo->rateControlMode != configuration->rateControlMode);
    const bool resetControl = !pic->initialized ||
        (rateUpdate && (modeChanged ||
                        configuration->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR));

    const StdVideoEncodeH265ReferenceInfo reconstructed = {
        .pic_type = pic->pictureType,
        .PicOrderCntVal = pic->poc,
        .TemporalId = pic->temporalId,
    };
    StdVideoEncodeH265ReferenceListsInfo lists = {0};
    memset(lists.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
    memset(lists.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
    if (!isIdr) {
        lists.num_ref_idx_l0_active_minus1 = 0;
        lists.RefPicList0[0] = (uint8_t)pic->l0Slot;
    }
    if (isB) {
        lists.num_ref_idx_l1_active_minus1 = 0;
        lists.RefPicList1[0] = (uint8_t)pic->l1Slot;
    }

    const StdVideoEncodeH265PictureInfo standard = {
        .flags = {
            .is_reference = pic->isReference ? 1u : 0u,
            .IrapPicFlag = isIdr ? 1u : 0u,
            .pic_output_flag = 1u,
        },
        .pic_type = pic->pictureType,
        .PicOrderCntVal = pic->poc,
        .TemporalId = pic->temporalId,
        .pRefLists = isIdr ? NULL : &lists,
        .pShortTermRefPicSet = isIdr ? NULL : &stRps,
    };
    const StdVideoH265SliceType sliceType =
        isIdr ? STD_VIDEO_H265_SLICE_TYPE_I :
        (isB ? STD_VIDEO_H265_SLICE_TYPE_B : STD_VIDEO_H265_SLICE_TYPE_P);
    const StdVideoEncodeH265SliceSegmentHeader header = {
        .flags = {
            .first_slice_segment_in_pic_flag = 1u,
            .collocated_from_l0_flag = isB ? 1u : 0u,
        },
        .slice_type = sliceType,
        .MaxNumMergeCand = 5,
    };
    const bool constantQp = !rate || rate->info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    const VkVideoEncodeH265NaluSliceSegmentInfoKHR slice = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR,
        .constantQp = constantQp ? qp : 0,
        .pStdSliceSegmentHeader = &header,
    };
    const VkVideoEncodeH265PictureInfoKHR codec = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR,
        .naluSliceSegmentEntryCount = 1,
        .pNaluSliceSegmentEntries = &slice,
        .pStdPictureInfo = &standard,
    };

    VkVideoEncodeH265DpbSlotInfoKHR dpbInfos[2];
    VkVideoReferenceSlotInfoKHR references[3];
    uint32_t refCount = 0;
    if (!isIdr) {
        dpbInfos[refCount] = (VkVideoEncodeH265DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR,
            .pStdReferenceInfo = &pic->dpbRefs[pic->l0Slot],
        };
        references[refCount] = (VkVideoReferenceSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &dpbInfos[refCount],
            .slotIndex = pic->l0Slot,
            .pPictureResource = &slots[pic->l0Slot],
        };
        refCount++;
    }
    if (isB) {
        dpbInfos[refCount] = (VkVideoEncodeH265DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR,
            .pStdReferenceInfo = &pic->dpbRefs[pic->l1Slot],
        };
        references[refCount] = (VkVideoReferenceSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &dpbInfos[refCount],
            .slotIndex = pic->l1Slot,
            .pPictureResource = &slots[pic->l1Slot],
        };
        refCount++;
    }
    references[refCount] = (VkVideoReferenceSlotInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1,
        .pPictureResource = &slots[pic->setupSlot],
    };

    const VkVideoEncodeH265DpbSlotInfoKHR current = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &reconstructed,
    };
    const VkVideoReferenceSlotInfoKHR setup = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &current,
        .slotIndex = pic->setupSlot,
        .pPictureResource = &slots[pic->setupSlot],
    };
    const VkVideoEncodeRateControlInfoKHR *beginRate =
        !pic->initialized ? NULL : (rateUpdate && rate->previousInfo ? rate->previousInfo : configuration);
    const VkVideoBeginCodingInfoKHR begin = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .pNext = beginRate,
        .referenceSlotCount = refCount + 1u,
        .pReferenceSlots = references,
    };
    const VkVideoCodingControlInfoKHR control = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .pNext = configuration,
        .flags = (resetControl ? VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR : 0u) |
                 VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR,
    };
    const VkVideoEncodeInfoKHR picture = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR,
        .pNext = &codec,
        .dstBuffer = output->buffer,
        .dstBufferRange = output->bytes,
        .srcPictureResource = *source,
        .pSetupReferenceSlot = &setup,
        .referenceSlotCount = refCount,
        .pReferenceSlots = refCount ? references : NULL,
    };
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin,
                                                     (!pic->initialized || rateUpdate) ? &control : NULL,
                                                     &picture, feedback);
    if (result == VK_SUCCESS) *outRef = reconstructed;
    return result;
}
