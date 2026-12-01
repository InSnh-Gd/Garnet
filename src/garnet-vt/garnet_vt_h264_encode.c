#include "garnet_vt_h264_encode.h"

#include <string.h>

VkResult garnet_vt_h264_encode_parameters_ex(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                             StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level,
                                             bool cabac, bool constrained,
                                             const struct garnet_vt_encode_color *color) {
    *encoder = (struct garnet_vt_h264_encoder){0};
    if (!extent.width || !extent.height || extent.width > 4096 || extent.height > 4096 || ((extent.width | extent.height) & 1u))
        return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    if ((profile != STD_VIDEO_H264_PROFILE_IDC_BASELINE && profile != STD_VIDEO_H264_PROFILE_IDC_MAIN &&
         profile != STD_VIDEO_H264_PROFILE_IDC_HIGH) || (unsigned)level > STD_VIDEO_H264_LEVEL_IDC_6_2)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE && cabac)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    if (color && color->hasColorDescription && color->matrixCoefficients == 0)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const uint32_t widthMbs = (extent.width + 15) / 16, heightMbs = (extent.height + 15) / 16;
    encoder->sps = (StdVideoH264SequenceParameterSet){ .profile_idc = profile, .level_idc = level,
        .chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420,
        .flags = { .frame_mbs_only_flag = 1, .direct_8x8_inference_flag = 1,
                   .constraint_set0_flag = profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE,
                   .constraint_set1_flag = profile == STD_VIDEO_H264_PROFILE_IDC_BASELINE,
                   .constraint_set4_flag = profile == STD_VIDEO_H264_PROFILE_IDC_HIGH && constrained,
                   .constraint_set5_flag = profile == STD_VIDEO_H264_PROFILE_IDC_HIGH && constrained,
                   .frame_cropping_flag = ((extent.width | extent.height) & 15u) != 0 },
        .pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0, .log2_max_frame_num_minus4 = 4, .log2_max_pic_order_cnt_lsb_minus4 = 5,
        .max_num_ref_frames = 1, .pic_width_in_mbs_minus1 = widthMbs - 1, .pic_height_in_map_units_minus1 = heightMbs - 1,
        .frame_crop_right_offset = (widthMbs * 16 - extent.width) / 2, .frame_crop_bottom_offset = (heightMbs * 16 - extent.height) / 2 };
    if (color && (color->fullRange || color->hasColorDescription)) {
        encoder->vui = (StdVideoH264SequenceParameterSetVui){
            .flags = {
                .video_signal_type_present_flag = 1,
                .video_full_range_flag = color->fullRange ? 1 : 0,
                .color_description_present_flag = color->hasColorDescription ? 1 : 0,
            },
            .video_format = 5,
            .colour_primaries = color->hasColorDescription ? (color->colorPrimaries ? color->colorPrimaries : 2) : 2,
            .transfer_characteristics = color->hasColorDescription ? (color->transferCharacteristics ? color->transferCharacteristics : 2) : 2,
            .matrix_coefficients = color->hasColorDescription ? color->matrixCoefficients : 2,
        };
        encoder->sps.flags.vui_parameters_present_flag = 1;
        encoder->sps.pSequenceParameterSetVui = &encoder->vui;
    }
    encoder->pps = (StdVideoH264PictureParameterSet){ .flags = { .deblocking_filter_control_present_flag = 1,
        .entropy_coding_mode_flag = cabac ? 1 : 0 },
        .weighted_bipred_idc = STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_DEFAULT };
    encoder->add = (VkVideoEncodeH264SessionParametersAddInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = 1, .pStdSPSs = &encoder->sps, .stdPPSCount = 1, .pStdPPSs = &encoder->pps };
    encoder->info = (VkVideoEncodeH264SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &encoder->add };
    return VK_SUCCESS;
}

VkResult garnet_vt_h264_encode_parameters(struct garnet_vt_h264_encoder *encoder, VkExtent2D extent,
                                          StdVideoH264ProfileIdc profile, StdVideoH264LevelIdc level) {
    return garnet_vt_h264_encode_parameters_ex(encoder, extent, profile, level,
                                               profile != STD_VIDEO_H264_PROFILE_IDC_BASELINE, false, NULL);
}

VkResult garnet_vt_record_h264_encode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                     VkCommandBuffer commands, const struct garnet_vt_bitstream *output,
                                     const VkVideoPictureResourceInfoKHR *source, const VkVideoPictureResourceInfoKHR slots[2],
                                     const struct garnet_vt_h264_encode_state *state, bool keyframe, int32_t qp,
                                     const struct garnet_vt_rate_control *rate, VkQueryPool feedback,
                                     struct garnet_vt_h264_encode_state *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (!source->imageViewBinding || !slots[0].imageViewBinding || !slots[1].imageViewBinding ||
        state->slot > 1 || qp < 0 || qp > 51 || state == pending) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkVideoEncodeRateControlInfoKHR cqp = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR,
        .rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR };
    const VkVideoEncodeRateControlInfoKHR *configuration = rate ? &rate->info : &cqp;
    const bool rateUpdate = state->valid && rate && rate->pendingUpdate;
    const bool modeChanged = rateUpdate &&
        (!rate->previousInfo || rate->previousInfo->rateControlMode != configuration->rateControlMode);
    /* Mode transitions and DISABLED rate control require RESET so RADV rebuilds VCN5 RC state cleanly. */
    const bool resetControl = !state->valid ||
        (rateUpdate && (modeChanged ||
                        configuration->rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR));
    const bool idr = keyframe || resetControl || state->reference.FrameNum >= 255;
    const uint8_t slot = state->valid ? state->slot ^ 1u : 0;
    const uint32_t frameNum = idr ? 0 : state->reference.FrameNum + 1u;
    const uint16_t idrId = idr && state->valid ? (uint16_t)(state->idrId + 1) : state->idrId;
    const int32_t poc = (int32_t)(frameNum * 2u);
    const StdVideoH264PictureType pictureType = idr ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    const StdVideoEncodeH264ReferenceInfo reconstructed = { .primary_pic_type = pictureType, .FrameNum = frameNum, .PicOrderCnt = poc };
    StdVideoEncodeH264ReferenceListsInfo lists = {0};
    memset(lists.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList0));
    memset(lists.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists.RefPicList1));
    if (!idr) lists.RefPicList0[0] = state->slot;
    const StdVideoEncodeH264PictureInfo pictureInfo = { .flags = { .IdrPicFlag = idr, .is_reference = 1 },
        .idr_pic_id = idrId, .primary_pic_type = pictureType, .frame_num = frameNum, .PicOrderCnt = poc,
        .pRefLists = idr ? NULL : &lists };
    const StdVideoEncodeH264SliceHeader header = { .slice_type = idr ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P,
        .disable_deblocking_filter_idc = STD_VIDEO_H264_DISABLE_DEBLOCKING_FILTER_IDC_DISABLED };
    const bool constantQp = !rate || rate->info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    const VkVideoEncodeH264NaluSliceInfoKHR slice = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR,
        .constantQp = constantQp ? qp : 0, .pStdSliceHeader = &header };
    const VkVideoEncodeH264PictureInfoKHR codec = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR,
        .naluSliceEntryCount = 1, .pNaluSliceEntries = &slice, .pStdPictureInfo = &pictureInfo };
    const VkVideoEncodeH264DpbSlotInfoKHR prior = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &state->reference };
    const VkVideoEncodeH264DpbSlotInfoKHR current = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &reconstructed };
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &current, .slotIndex = slot, .pPictureResource = &slots[slot] };
    const VkVideoReferenceSlotInfoKHR references[] = {
        { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &prior, .slotIndex = state->slot,
          .pPictureResource = &slots[state->slot] },
        { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .slotIndex = -1, .pPictureResource = &slots[slot] },
    };
    const VkVideoEncodeRateControlInfoKHR *beginRate =
        !state->valid ? NULL : (rateUpdate && rate->previousInfo ? rate->previousInfo : configuration);
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .pNext = beginRate, .referenceSlotCount = idr ? 1 : 2,
        .pReferenceSlots = &references[idr] };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .pNext = configuration,
        .flags = (resetControl ? VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR : 0u) |
                 VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR };
    const VkVideoEncodeInfoKHR picture = { .sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR, .pNext = &codec,
        .dstBuffer = output->buffer, .dstBufferRange = output->bytes, .srcPictureResource = *source,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = idr ? 0 : 1, .pReferenceSlots = idr ? NULL : references };
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin,
                                                     (!state->valid || rateUpdate) ? &control : NULL, &picture, feedback);
    if (result == VK_SUCCESS) *pending = (struct garnet_vt_h264_encode_state){ .reference = reconstructed, .idrId = idrId,
        .slot = slot, .valid = true };
    return result;
}
