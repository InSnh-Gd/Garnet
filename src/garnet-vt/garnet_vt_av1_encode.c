#include "garnet_vt_av1_encode.h"

VkResult garnet_vt_av1_encode_parameters_ex(struct garnet_vt_av1_encoder *encoder, VkExtent2D extent,
                                            uint32_t depth, StdVideoAV1Level level,
                                            const struct garnet_vt_encode_color *color) {
    *encoder = (struct garnet_vt_av1_encoder){0};
    if (extent.width < 64 || extent.height < 64 || extent.width > 8192 || extent.height > 4352 ||
        ((extent.width | extent.height) & 1u)) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if ((depth != 8 && depth != 10) || (unsigned)level > STD_VIDEO_AV1_LEVEL_7_3)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (color && color->hasColorDescription && color->matrixCoefficients == STD_VIDEO_AV1_MATRIX_COEFFICIENTS_IDENTITY)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    encoder->color = (StdVideoAV1ColorConfig){ .BitDepth = depth, .subsampling_x = 1, .subsampling_y = 1 };
    if (color) {
        encoder->color.flags.color_range = color->fullRange ? 1 : 0;
        if (color->hasColorDescription) {
            encoder->color.flags.color_description_present_flag = 1;
            encoder->color.color_primaries = (StdVideoAV1ColorPrimaries)(
                color->colorPrimaries ? color->colorPrimaries : STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED);
            encoder->color.transfer_characteristics = (StdVideoAV1TransferCharacteristics)(
                color->transferCharacteristics ? color->transferCharacteristics : STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED);
            encoder->color.matrix_coefficients = (StdVideoAV1MatrixCoefficients)color->matrixCoefficients;
        } else {
            encoder->color.color_primaries = STD_VIDEO_AV1_COLOR_PRIMARIES_UNSPECIFIED;
            encoder->color.transfer_characteristics = STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_UNSPECIFIED;
            encoder->color.matrix_coefficients = STD_VIDEO_AV1_MATRIX_COEFFICIENTS_UNSPECIFIED;
        }
    }
    encoder->sequence = (StdVideoAV1SequenceHeader){ .flags.enable_order_hint = 1,
        .seq_profile = STD_VIDEO_AV1_PROFILE_MAIN, .order_hint_bits_minus_1 = 7,
        .frame_width_bits_minus_1 = 31u - __builtin_clz(extent.width - 1),
        .frame_height_bits_minus_1 = 31u - __builtin_clz(extent.height - 1),
        .max_frame_width_minus_1 = extent.width - 1, .max_frame_height_minus_1 = extent.height - 1,
        .pColorConfig = &encoder->color };
    encoder->operatingPoint.seq_level_idx = level;
    encoder->info = (VkVideoEncodeAV1SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .pStdSequenceHeader = &encoder->sequence, .stdOperatingPointCount = 1, .pStdOperatingPoints = &encoder->operatingPoint };
    return VK_SUCCESS;
}

VkResult garnet_vt_av1_encode_parameters(struct garnet_vt_av1_encoder *encoder, VkExtent2D extent,
                                         uint32_t depth, StdVideoAV1Level level) {
    return garnet_vt_av1_encode_parameters_ex(encoder, extent, depth, level, NULL);
}

VkResult garnet_vt_record_av1_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                    const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                    const struct garnet_vt_av1_encode_state *state, bool keyframe, bool padded, uint32_t qindex,
                                    const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                    struct garnet_vt_av1_encode_state *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!source->imageViewBinding || !slots[0].imageViewBinding || !slots[1].imageViewBinding || state->slot > 1 ||
        qindex > 255 || state == pending || !source->codedExtent.width || !source->codedExtent.height ||
        source->codedExtent.width > 8192 || source->codedExtent.height > 4352) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkVideoEncodeRateControlInfoKHR cqp = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR };
    const VkVideoEncodeRateControlInfoKHR *configuration = rate ? &rate->info : &cqp;
    const bool rateUpdate = state->valid && rate && rate->pendingUpdate;
    const bool modeChanged = rateUpdate &&
        (!rate->previousInfo || rate->previousInfo->rateControlMode != configuration->rateControlMode);
    const bool resetControl = !state->valid ||
        (rateUpdate && (modeChanged ||
                        configuration->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR));
    const bool key = keyframe || resetControl || state->reference.OrderHint == 255;
    const uint8_t slot = state->valid ? state->slot ^ 1u : 0;
    const uint8_t order = key ? 0 : state->reference.OrderHint + 1;
    const StdVideoAV1FrameType type = key ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
    const StdVideoEncodeAV1ReferenceInfo reconstructed = { .frame_type = type, .OrderHint = order };
    const StdVideoEncodeAV1PictureInfo standard = { .flags = { .show_frame = 1, .error_resilient_mode = key,
        .render_and_frame_size_different = padded, .is_filter_switchable = 1 },
        .frame_type = type, .order_hint = order, .primary_ref_frame = key ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0,
        .refresh_frame_flags = key ? 255 : 1, .render_width_minus_1 = source->codedExtent.width - 1,
        .render_height_minus_1 = source->codedExtent.height - 1, .interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE,
        .TxMode = STD_VIDEO_AV1_TX_MODE_SELECT };
    const bool constantQ = !rate || rate->info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    VkVideoEncodeAV1PictureInfoKHR codec = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR,
        .predictionMode = key ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR : VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR,
        .rateControlGroup = key ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR : VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR,
        .constantQIndex = constantQ ? qindex : 0, .pStdPictureInfo = &standard };
    for (size_t index = 0; index < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; ++index) codec.referenceNameSlotIndices[index] = -1;
    if (!key) codec.referenceNameSlotIndices[0] = state->slot;
    const VkVideoEncodeAV1DpbSlotInfoKHR prior = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &state->reference };
    const VkVideoEncodeAV1DpbSlotInfoKHR current = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR,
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
        .pNext = beginRate, .referenceSlotCount = key ? 1 : 2, .pReferenceSlots = &references[key] };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .pNext = configuration,
        .flags = (resetControl ? VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR : 0u) |
                 VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR };
    const VkVideoEncodeInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, .pNext = &codec,
        .dstBuffer = output->buffer, .dstBufferRange = output->bytes, .srcPictureResource = *source,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = key ? 0 : 1, .pReferenceSlots = key ? NULL : references };
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin,
                                                     (!state->valid || rateUpdate) ? &control : NULL, &picture, feedback);
    if (result == VK_SUCCESS) *pending = (struct garnet_vt_av1_encode_state){ .reference = reconstructed, .slot = slot, .valid = true };
    return result;
}

VkResult garnet_vt_record_av1_encode_pic(const struct garnet_video_device *device,
                                        const struct garnet_vt_session *session,
                                        VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                        const VkVideoPictureResourceInfoKHR *source,
                                        const VkVideoPictureResourceInfoKHR *slots,
                                        const struct garnet_vt_av1_encode_pic *pic, uint32_t qindex,
                                        const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                        StdVideoEncodeAV1ReferenceInfo *outRef) {
    if (!session || !source || !slots || !pic || !pic->dpbRefs || !outRef)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!source->imageViewBinding || pic->dpbSlotCount < 2 || pic->dpbSlotCount > 3 ||
        pic->setupSlot >= pic->dpbSlotCount || qindex > 255 ||
        !source->codedExtent.width || !source->codedExtent.height ||
        source->codedExtent.width > 8192 || source->codedExtent.height > 4352)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    for (uint32_t i = 0; i < pic->dpbSlotCount; ++i) {
        if (!slots[i].imageViewBinding) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }

    const bool key = pic->keyframe;
    const bool isB = !key && pic->l1Slot >= 0;
    if (key && (pic->l0Slot >= 0 || pic->l1Slot >= 0))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (!key && (pic->l0Slot < 0 || (uint32_t)pic->l0Slot >= pic->dpbSlotCount ||
                 (uint8_t)pic->l0Slot == pic->setupSlot))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    if (isB && (pic->dpbSlotCount < 3 ||
                (uint32_t)pic->l1Slot >= pic->dpbSlotCount ||
                (uint8_t)pic->l1Slot == pic->setupSlot ||
                pic->l0Slot == pic->l1Slot))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;

    const VkVideoEncodeRateControlInfoKHR cqp = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR };
    const VkVideoEncodeRateControlInfoKHR *configuration = rate ? &rate->info : &cqp;
    const bool rateUpdate = pic->initialized && rate && rate->pendingUpdate;
    const bool modeChanged = rateUpdate &&
        (!rate->previousInfo || rate->previousInfo->rateControlMode != configuration->rateControlMode);
    const bool resetControl = !pic->initialized ||
        (rateUpdate && (modeChanged ||
                        configuration->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR));

    const VkExtent2D renderExtent = (pic->displayExtent.width && pic->displayExtent.height)
        ? pic->displayExtent : source->codedExtent;
    const bool renderDifferent = pic->padded ||
        renderExtent.width != source->codedExtent.width ||
        renderExtent.height != source->codedExtent.height;
    const StdVideoAV1FrameType type = key ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
    const StdVideoEncodeAV1ReferenceInfo reconstructed = { .frame_type = type, .OrderHint = pic->orderHint };

    StdVideoEncodeAV1PictureInfo standard = {
        .flags = {
            .show_frame = pic->showFrame ? 1u : 0u,
            .showable_frame = (!pic->showFrame && pic->showableFrame) ? 1u : 0u,
            .error_resilient_mode = key ? 1u : 0u,
            .render_and_frame_size_different = renderDifferent ? 1u : 0u,
            .is_filter_switchable = 1u,
        },
        .frame_type = type,
        .order_hint = pic->orderHint,
        .primary_ref_frame = key ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0u,
        .refresh_frame_flags = key ? 255u : (pic->isReference ? (uint8_t)(1u << pic->setupSlot) : 0u),
        .render_width_minus_1 = renderExtent.width - 1u,
        .render_height_minus_1 = renderExtent.height - 1u,
        .interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE,
        .TxMode = STD_VIDEO_AV1_TX_MODE_SELECT,
    };
    if (!key) {
        for (size_t i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; ++i)
            standard.ref_frame_idx[i] = (uint8_t)pic->l0Slot;
        standard.ref_order_hint[pic->l0Slot] = pic->dpbRefs[pic->l0Slot].OrderHint;
        if (isB) {
            standard.ref_frame_idx[6] = (uint8_t)pic->l1Slot;
            standard.ref_order_hint[pic->l1Slot] = pic->dpbRefs[pic->l1Slot].OrderHint;
        }
    }

    const bool constantQ = !rate || rate->info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    VkVideoEncodeAV1PictureInfoKHR codec = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR,
        .predictionMode = key ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR :
            (isB ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_BIDIRECTIONAL_COMPOUND_KHR :
                   VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR),
        .rateControlGroup = key ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR :
            (isB ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_BIPREDICTIVE_KHR :
                   VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR),
        .constantQIndex = constantQ ? qindex : 0u,
        .pStdPictureInfo = &standard,
    };
    for (size_t index = 0; index < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; ++index)
        codec.referenceNameSlotIndices[index] = -1;
    if (!key) codec.referenceNameSlotIndices[0] = pic->l0Slot;
    if (isB) codec.referenceNameSlotIndices[6] = pic->l1Slot;

    VkVideoEncodeAV1DpbSlotInfoKHR dpbInfos[2];
    VkVideoReferenceSlotInfoKHR references[3];
    uint32_t refCount = 0;
    if (!key) {
        dpbInfos[refCount] = (VkVideoEncodeAV1DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR,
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
        dpbInfos[refCount] = (VkVideoEncodeAV1DpbSlotInfoKHR){
            .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR,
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

    const VkVideoEncodeAV1DpbSlotInfoKHR current = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR,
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
