#include "garnet_vt_h264.h"
#include "garnet_vt_rbsp.h"

#include <stdbool.h>
#include <string.h>

static VkResult read_vui(struct rbsp *reader, struct garnet_vt_h264_parameters *parameters) {
    StdVideoH264SequenceParameterSetVui *vui = &parameters->vui;
    if ((vui->flags.aspect_ratio_info_present_flag = read_bits(reader, 1))) {
        const uint32_t aspect = read_bits(reader, 8);
        if (aspect > STD_VIDEO_H264_ASPECT_RATIO_IDC_2_1 && aspect != STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        vui->aspect_ratio_idc = aspect;
        if (aspect == STD_VIDEO_H264_ASPECT_RATIO_IDC_EXTENDED_SAR) {
            vui->sar_width = read_bits(reader, 16);
            vui->sar_height = read_bits(reader, 16);
        }
    }
    if ((vui->flags.overscan_info_present_flag = read_bits(reader, 1)))
        vui->flags.overscan_appropriate_flag = read_bits(reader, 1);
    if ((vui->flags.video_signal_type_present_flag = read_bits(reader, 1))) {
        vui->video_format = read_bits(reader, 3);
        vui->flags.video_full_range_flag = read_bits(reader, 1);
        if ((vui->flags.color_description_present_flag = read_bits(reader, 1))) {
            vui->colour_primaries = read_bits(reader, 8);
            vui->transfer_characteristics = read_bits(reader, 8);
            vui->matrix_coefficients = read_bits(reader, 8);
        }
    }
    if ((vui->flags.chroma_loc_info_present_flag = read_bits(reader, 1))) {
        vui->chroma_sample_loc_type_top_field = read_ue(reader, 5);
        vui->chroma_sample_loc_type_bottom_field = read_ue(reader, 5);
    }
    if ((vui->flags.timing_info_present_flag = read_bits(reader, 1))) {
        vui->num_units_in_tick = read_bits(reader, 32);
        vui->time_scale = read_bits(reader, 32);
        vui->flags.fixed_frame_rate_flag = read_bits(reader, 1);
        if (!vui->num_units_in_tick || !vui->time_scale) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    if (read_bits(reader, 1) || read_bits(reader, 1)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    read_bits(reader, 1);
    if ((vui->flags.bitstream_restriction_flag = read_bits(reader, 1))) {
        read_bits(reader, 1);
        for (unsigned limit = 0; limit < 4; ++limit) read_ue(reader, 16);
        vui->max_num_reorder_frames = read_ue(reader, 16);
        vui->max_dec_frame_buffering = read_ue(reader, 16);
        if (vui->max_num_reorder_frames > vui->max_dec_frame_buffering ||
            vui->max_dec_frame_buffering < parameters->sps.max_num_ref_frames)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    parameters->sps.pSequenceParameterSetVui = vui;
    return VK_SUCCESS;
}

VkResult garnet_vt_h264_decode_session(const struct garnet_video_device *device,
                                       const struct garnet_vt_h264_parameters *parameters, struct garnet_vt_session *session) {
    struct garnet_vt_profile profile;
    VkResult result = garnet_vt_init_profile(&profile, 'avc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                             VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, 8, parameters->sps.profile_idc, false);
    if (result != VK_SUCCESS) {
        *session = (struct garnet_vt_session){0};
        return result;
    }
    const uint32_t references = parameters->sps.max_num_ref_frames;
    const VkVideoSessionCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR, .queueFamilyIndex = device->videoFamily,
        .pVideoProfile = &profile.info, .pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .maxCodedExtent = { (parameters->sps.pic_width_in_mbs_minus1 + 1) * 16,
                            (parameters->sps.pic_height_in_map_units_minus1 + 1) * 16 },
        .referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
        .maxDpbSlots = references + 1, .maxActiveReferencePictures = references ? references : 1,
    };
    return garnet_vt_create_session(device, &info, &parameters->info, session);
}

static VkResult read_sps(struct rbsp *reader, struct garnet_vt_h264_parameters *parameters) {
    StdVideoH264SequenceParameterSet *sps = &parameters->sps;
    sps->profile_idc = read_bits(reader, 8);
    if (sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_BASELINE && sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_MAIN &&
        sps->profile_idc != STD_VIDEO_H264_PROFILE_IDC_HIGH) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    sps->flags.constraint_set0_flag = read_bits(reader, 1);
    sps->flags.constraint_set1_flag = read_bits(reader, 1);
    sps->flags.constraint_set2_flag = read_bits(reader, 1);
    sps->flags.constraint_set3_flag = read_bits(reader, 1);
    sps->flags.constraint_set4_flag = read_bits(reader, 1);
    sps->flags.constraint_set5_flag = read_bits(reader, 1);
    if (read_bits(reader, 2)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t level = read_bits(reader, 8);
    const uint8_t levels[] = {10, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60, 61, 62};
    sps->level_idc = STD_VIDEO_H264_LEVEL_IDC_INVALID;
    for (unsigned index = 0; index < sizeof(levels); ++index)
        if (level == levels[index]) sps->level_idc = index;
    if (sps->level_idc == STD_VIDEO_H264_LEVEL_IDC_INVALID || (level == 11 && sps->flags.constraint_set3_flag))
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    sps->seq_parameter_set_id = read_ue(reader, 31);
    sps->chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
    if (sps->profile_idc == STD_VIDEO_H264_PROFILE_IDC_HIGH) {
        if (read_ue(reader, 3) != STD_VIDEO_H264_CHROMA_FORMAT_IDC_420 || read_ue(reader, 6) || read_ue(reader, 6) ||
            read_bits(reader, 1) || read_bits(reader, 1)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    }
    sps->log2_max_frame_num_minus4 = read_ue(reader, 12);
    sps->pic_order_cnt_type = read_ue(reader, 2);
    if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        sps->log2_max_pic_order_cnt_lsb_minus4 = read_ue(reader, 12);
    } else if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
        sps->flags.delta_pic_order_always_zero_flag = read_bits(reader, 1);
        sps->offset_for_non_ref_pic = read_se(reader, INT32_MIN, INT32_MAX);
        sps->offset_for_top_to_bottom_field = read_se(reader, INT32_MIN, INT32_MAX);
        sps->num_ref_frames_in_pic_order_cnt_cycle = read_ue(reader, UINT8_MAX);
        for (unsigned index = 0; index < sps->num_ref_frames_in_pic_order_cnt_cycle; ++index)
            parameters->refOffsets[index] = read_se(reader, INT32_MIN, INT32_MAX);
        if (sps->num_ref_frames_in_pic_order_cnt_cycle) sps->pOffsetForRefFrame = parameters->refOffsets;
    }
    sps->max_num_ref_frames = read_ue(reader, 16);
    sps->flags.gaps_in_frame_num_value_allowed_flag = read_bits(reader, 1);
    sps->pic_width_in_mbs_minus1 = read_ue(reader, UINT16_MAX);
    sps->pic_height_in_map_units_minus1 = read_ue(reader, UINT16_MAX);
    sps->flags.frame_mbs_only_flag = read_bits(reader, 1);
    if (!sps->flags.frame_mbs_only_flag) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    sps->flags.direct_8x8_inference_flag = read_bits(reader, 1);
    if ((sps->flags.frame_cropping_flag = read_bits(reader, 1))) {
        const uint32_t halfWidth = (sps->pic_width_in_mbs_minus1 + 1) * 8;
        const uint32_t halfHeight = (sps->pic_height_in_map_units_minus1 + 1) * 8;
        sps->frame_crop_left_offset = read_ue(reader, halfWidth - 1);
        sps->frame_crop_right_offset = read_ue(reader, halfWidth - 1 - sps->frame_crop_left_offset);
        sps->frame_crop_top_offset = read_ue(reader, halfHeight - 1);
        sps->frame_crop_bottom_offset = read_ue(reader, halfHeight - 1 - sps->frame_crop_top_offset);
    }
    if ((sps->flags.vui_parameters_present_flag = read_bits(reader, 1))) {
        const VkResult result = read_vui(reader, parameters);
        if (result != VK_SUCCESS) return result;
    }
    return rbsp_finished(*reader) ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

static VkResult read_pps(struct rbsp *reader, struct garnet_vt_h264_parameters *parameters) {
    StdVideoH264PictureParameterSet *pps = &parameters->pps;
    pps->pic_parameter_set_id = read_ue(reader, UINT8_MAX);
    pps->seq_parameter_set_id = read_ue(reader, 31);
    if (pps->seq_parameter_set_id != parameters->sps.seq_parameter_set_id) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    pps->flags.entropy_coding_mode_flag = read_bits(reader, 1);
    pps->flags.bottom_field_pic_order_in_frame_present_flag = read_bits(reader, 1);
    if (read_ue(reader, 7)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    pps->num_ref_idx_l0_default_active_minus1 = read_ue(reader, 31);
    pps->num_ref_idx_l1_default_active_minus1 = read_ue(reader, 31);
    pps->flags.weighted_pred_flag = read_bits(reader, 1);
    pps->weighted_bipred_idc = read_bits(reader, 2);
    if (pps->weighted_bipred_idc > STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_IMPLICIT)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    pps->pic_init_qp_minus26 = read_se(reader, -26, 25);
    pps->pic_init_qs_minus26 = read_se(reader, -26, 25);
    pps->chroma_qp_index_offset = read_se(reader, -12, 12);
    pps->flags.deblocking_filter_control_present_flag = read_bits(reader, 1);
    pps->flags.constrained_intra_pred_flag = read_bits(reader, 1);
    pps->flags.redundant_pic_cnt_present_flag = read_bits(reader, 1);
    pps->second_chroma_qp_index_offset = pps->chroma_qp_index_offset;
    if (!rbsp_finished(*reader) && !reader->invalid) {
        if (parameters->sps.profile_idc != STD_VIDEO_H264_PROFILE_IDC_HIGH)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        pps->flags.transform_8x8_mode_flag = read_bits(reader, 1);
        if (read_bits(reader, 1)) return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        pps->second_chroma_qp_index_offset = read_se(reader, -12, 12);
    }
    return rbsp_finished(*reader) ? VK_SUCCESS : VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
}

VkResult garnet_vt_h264_parameters_init(struct garnet_vt_h264_parameters *parameters,
                                      const uint8_t *sps, size_t spsBytes, const uint8_t *pps, size_t ppsBytes) {
    *parameters = (struct garnet_vt_h264_parameters){0};
    if (!sps || !pps || spsBytes < 2 || ppsBytes < 2 || (sps[0] & 0x9fu) != 7u || (pps[0] & 0x9fu) != 8u ||
        !(sps[0] & 0x60u) || !(pps[0] & 0x60u)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    struct rbsp spsReader = { .next = sps + 1, .remaining = spsBytes - 1 };
    struct rbsp ppsReader = { .next = pps + 1, .remaining = ppsBytes - 1 };
    VkResult result = read_sps(&spsReader, parameters);
    if (result != VK_SUCCESS) return result;
    result = read_pps(&ppsReader, parameters);
    if (result != VK_SUCCESS) return result;
    parameters->add = (VkVideoDecodeH264SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdSPSCount = 1, .pStdSPSs = &parameters->sps, .stdPPSCount = 1, .pStdPPSs = &parameters->pps,
    };
    parameters->info = (VkVideoDecodeH264SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &parameters->add,
    };
    return VK_SUCCESS;
}

static void read_ref_list(struct rbsp *reader, uint32_t count) {
    if (!read_bits(reader, 1)) return;
    for (uint32_t index = 0; index <= count && !reader->invalid; ++index) {
        if (read_ue(reader, 3) == 3) return;
        read_ue(reader, UINT16_MAX);
    }
    reader->invalid = true;
}

static void read_weight_list(struct rbsp *reader, uint32_t count) {
    for (uint32_t index = 0; index < count; ++index) {
        if (read_bits(reader, 1)) {
            read_se(reader, -128, 127);
            read_se(reader, -128, 127);
        }
        if (read_bits(reader, 1)) {
            for (unsigned component = 0; component < 4; ++component) read_se(reader, -128, 127);
        }
    }
}

VkResult garnet_vt_h264_picture_init(const struct garnet_vt_h264_parameters *parameters, const uint8_t *bitstream,
                                    size_t bytes, const uint32_t *offsets, uint32_t slices,
                                    const struct garnet_vt_h264_order *previous, struct garnet_vt_h264_picture *picture) {
    *picture = (struct garnet_vt_h264_picture){0};
    if (!bitstream || !offsets || !slices || offsets[0]) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const StdVideoH264SequenceParameterSet *sps = &parameters->sps;
    const StdVideoH264PictureParameterSet *pps = &parameters->pps;
    const uint64_t macroblocks = (uint64_t)(sps->pic_width_in_mbs_minus1 + 1) * (sps->pic_height_in_map_units_minus1 + 1);
    uint32_t previousMb = 0;
    for (uint32_t index = 0; index < slices; ++index) {
        const size_t start = offsets[index];
        const size_t end = index + 1 < slices ? offsets[index + 1] : bytes;
        if (end > bytes || end <= start || end - start < 6) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        const uint8_t *nal = bitstream + start;
        const unsigned nalType = nal[4] & 31u;
        const bool idr = nalType == 5, reference = (nal[4] & 0x60u) != 0;
        if (nal[0] || nal[1] || nal[2] || nal[3] != 1 || (nal[4] & 0x80u) || (nalType != 1 && !idr) || (idr && !reference))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (!idr && (!previous || !previous->initialized)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = nal + 5, .remaining = end - start - 5 };
        const uint32_t firstMb = read_ue(&reader, UINT32_MAX);
        const uint32_t type = read_ue(&reader, 9) % 5;
        const uint32_t ppsId = read_ue(&reader, UINT8_MAX);
        const uint32_t frameNum = read_bits(&reader, sps->log2_max_frame_num_minus4 + 4);
        const uint32_t idrId = idr ? read_ue(&reader, UINT16_MAX) : 0;
        if ((index ? firstMb <= previousMb : firstMb != 0) || firstMb >= macroblocks || type > 2 ||
            ppsId != pps->pic_parameter_set_id || (idr && (type != 2 || frameNum))) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        previousMb = firstMb;

        struct garnet_vt_h264_order order = idr ? (struct garnet_vt_h264_order){0} : *previous;
        const uint32_t maxFrameNum = 1u << (sps->log2_max_frame_num_minus4 + 4);
        if (!idr && frameNum < order.frameNum) {
            if (order.frameNumOffset > INT32_MAX - maxFrameNum) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            order.frameNumOffset += maxFrameNum;
        }
        order.frameNum = (uint16_t)frameNum;
        order.initialized = true;
        int64_t top = 0, bottom = 0;
        if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
            const uint32_t pocBits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
            const uint32_t lsb = read_bits(&reader, pocBits);
            const uint32_t maxLsb = 1u << pocBits;
            int64_t msb = order.picOrderMsb;
            if (!idr) {
                const int64_t delta = (int64_t)lsb - order.picOrderLsb;
                if (delta <= -(int64_t)(maxLsb / 2)) msb += maxLsb;
                if (delta > maxLsb / 2) msb -= maxLsb;
            }
            if (msb < INT32_MIN || msb > INT32_MAX) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            if (reference) {
                order.picOrderMsb = (int32_t)msb;
                order.picOrderLsb = lsb;
            }
            top = msb + lsb;
            bottom = top;
            if (pps->flags.bottom_field_pic_order_in_frame_present_flag) bottom += read_se(&reader, INT32_MIN, INT32_MAX);
        } else if (sps->pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
            const uint32_t cycle = sps->num_ref_frames_in_pic_order_cnt_cycle;
            uint32_t absoluteFrame = cycle ? order.frameNumOffset + frameNum : 0;
            if (absoluteFrame && !reference) --absoluteFrame;
            if (absoluteFrame) {
                const uint32_t repeat = (absoluteFrame - 1) / cycle;
                const uint32_t within = (absoluteFrame - 1) % cycle;
                for (uint32_t position = 0; position < cycle; ++position) {
                    const int64_t occurrences = repeat + (position <= within);
                    top += occurrences * parameters->refOffsets[position];
                }
            }
            if (!reference) top += sps->offset_for_non_ref_pic;
            if (!sps->flags.delta_pic_order_always_zero_flag) top += read_se(&reader, INT32_MIN, INT32_MAX);
            bottom = top + sps->offset_for_top_to_bottom_field;
            if (!sps->flags.delta_pic_order_always_zero_flag && pps->flags.bottom_field_pic_order_in_frame_present_flag)
                bottom += read_se(&reader, INT32_MIN, INT32_MAX);
        } else if (!idr) {
            top = bottom = 2 * ((int64_t)order.frameNumOffset + frameNum) - !reference;
        }
        if (pps->flags.redundant_pic_cnt_present_flag && read_ue(&reader, 127))
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if (type < 2) {
            const bool bidirectional = type == 1;
            if (bidirectional) read_bits(&reader, 1);
            uint32_t countL0 = pps->num_ref_idx_l0_default_active_minus1 + 1;
            uint32_t countL1 = pps->num_ref_idx_l1_default_active_minus1 + 1;
            if (read_bits(&reader, 1)) {
                countL0 = read_ue(&reader, 31) + 1;
                if (bidirectional) countL1 = read_ue(&reader, 31) + 1;
            }
            read_ref_list(&reader, countL0);
            if (bidirectional) read_ref_list(&reader, countL1);
            if (bidirectional ? pps->weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT : pps->flags.weighted_pred_flag) {
                read_ue(&reader, 7);
                read_ue(&reader, 7);
                read_weight_list(&reader, countL0);
                if (bidirectional) read_weight_list(&reader, countL1);
            }
        }
        if (!idr && reference && read_bits(&reader, 1)) {
            for (;;) {
                const uint32_t operation = read_ue(&reader, 6);
                if (!operation) break;
                if (operation != 1 || picture->unmarkedCount == 16) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
                const uint32_t distance = read_ue(&reader, UINT16_MAX) + 1u;
                picture->unmarked[picture->unmarkedCount++] =
                    (uint16_t)((frameNum + maxFrameNum - distance % maxFrameNum) % maxFrameNum);
            }
        }
        const bool noPriorOutput = idr && read_bits(&reader, 1);
        const bool longTermReference = idr && read_bits(&reader, 1);
        if (reader.invalid || top < INT32_MIN || top > INT32_MAX || bottom < INT32_MIN || bottom > INT32_MAX)
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (index && (picture->std.flags.IdrPicFlag != idr || picture->std.flags.is_reference != reference ||
                      picture->std.frame_num != frameNum || picture->std.idr_pic_id != idrId || picture->std.PicOrderCnt[0] != top ||
                      picture->std.PicOrderCnt[1] != bottom || picture->noPriorOutput != noPriorOutput ||
                      picture->reference.flags.used_for_long_term_reference != longTermReference)) {
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        }
        picture->std.flags = (StdVideoDecodeH264PictureInfoFlags){ .is_intra = type == 2 && (!index || picture->std.flags.is_intra),
            .IdrPicFlag = idr, .is_reference = reference };
        picture->std.frame_num = (uint16_t)frameNum;
        picture->std.idr_pic_id = (uint16_t)idrId;
        picture->std.PicOrderCnt[0] = (int32_t)top;
        picture->std.PicOrderCnt[1] = (int32_t)bottom;
        picture->noPriorOutput = noPriorOutput;
        picture->reference.flags.used_for_long_term_reference = longTermReference;
        picture->order = order;
    }
    picture->std.seq_parameter_set_id = sps->seq_parameter_set_id;
    picture->std.pic_parameter_set_id = pps->pic_parameter_set_id;
    picture->reference.FrameNum = picture->std.frame_num;
    picture->reference.PicOrderCnt[0] = picture->std.PicOrderCnt[0];
    picture->reference.PicOrderCnt[1] = picture->std.PicOrderCnt[1];
    picture->picture = (VkVideoDecodeH264PictureInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR,
        .pStdPictureInfo = &picture->std, .sliceCount = slices, .pSliceOffsets = offsets };
    picture->dpb = (VkVideoDecodeH264DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &picture->reference };
    return VK_SUCCESS;
}

VkResult garnet_vt_record_h264(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h264_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t slices, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h264_dpb *state,
                              struct garnet_vt_h264_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    const uint32_t maxRefs = parameters->sps.max_num_ref_frames;
    if (!alignment || !bitstream->buffer || !bytes || bytes > bitstream->bytes || !bitstream->mapping ||
        !destination || !destination->imageViewBinding || !slots || state == pending)
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize remainder = bytes % alignment;
    const VkDeviceSize padding = remainder ? alignment - remainder : 0;
    if (padding > SIZE_MAX - bytes || padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    struct garnet_vt_h264_picture frame;
    const VkResult parsed = garnet_vt_h264_picture_init(parameters, bitstream->mapping, bytes, offsets, slices, &state->order, &frame);
    if (parsed != VK_SUCCESS) return parsed;
    const bool reset = frame.std.flags.IdrPicFlag;
    const uint32_t active = reset ? 0 : state->active;
    if (active >> (maxRefs + 1) || (uint32_t)__builtin_popcount(active) > maxRefs || (!frame.std.flags.is_intra && !active))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~active);
    if (!slots[slot].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    struct garnet_vt_h264_dpb next = *state;
    next.order = frame.order;
    next.active = active;
    if (maxRefs && frame.std.flags.is_reference) {
        const uint32_t maxFrameNum = 1u << (parameters->sps.log2_max_frame_num_minus4 + 4);
        const uint32_t frameNum = frame.std.frame_num;
        if (!reset && frameNum != (state->lastReference + 1u) % maxFrameNum)
            return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        if ((uint32_t)__builtin_popcount(active) == maxRefs) {
            uint32_t oldest = UINT32_MAX;
            uint32_t age = 0;
            for (uint32_t index = 0; index <= maxRefs; ++index) {
                if (!(active & (1u << index)) || state->references[index].flags.used_for_long_term_reference) continue;
                const uint32_t difference = (frameNum + maxFrameNum - state->references[index].FrameNum) % maxFrameNum;
                if (difference > age) {
                    oldest = index;
                    age = difference;
                }
            }
            if (oldest == UINT32_MAX) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            next.active &= ~(1u << oldest);
        }
        next.active |= 1u << slot;
        next.references[slot] = frame.reference;
        next.lastReference = frame.std.frame_num;
    }
    for (uint32_t index = 0; index < frame.unmarkedCount; ++index) {
        uint32_t found = UINT32_MAX;
        for (uint32_t candidate = 0; candidate <= maxRefs && found == UINT32_MAX; ++candidate)
            if ((next.active & (1u << candidate)) && next.references[candidate].FrameNum == frame.unmarked[index])
                found = candidate;
        if (found == UINT32_MAX) continue;
        next.active &= ~(1u << found);
    }

    VkVideoDecodeH264DpbSlotInfoKHR h264Refs[16];
    VkVideoReferenceSlotInfoKHR references[17];
    uint32_t count = 0;
    for (uint32_t index = 0; index <= maxRefs; ++index) {
        if (!(active & (1u << index))) continue;
        if (!slots[index].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
        h264Refs[count] = (VkVideoDecodeH264DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR,
            .pStdReferenceInfo = &state->references[index] };
        references[count] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
            .pNext = &h264Refs[count], .slotIndex = (int32_t)index, .pPictureResource = &slots[index] };
        ++count;
    }
    const VkVideoReferenceSlotInfoKHR setup = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, .pNext = &frame.dpb, .slotIndex = (int32_t)slot,
        .pPictureResource = &slots[slot],
    };
    references[count] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1, .pPictureResource = &slots[slot] };
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = count + 1, .pReferenceSlots = references };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
        .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR picture = {
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &frame.picture, .srcBuffer = bitstream->buffer,
        .srcBufferRange = bytes + padding, .dstPictureResource = *destination, .pSetupReferenceSlot = &setup,
        .referenceSlotCount = count, .pReferenceSlots = count ? references : NULL,
    };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &picture, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) *pending = next;
    return result;
}
