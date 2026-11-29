#include "garnet_vt_h265.h"
#include "garnet_vt_rbsp.h"

#include <string.h>

static bool hevc_profile(struct rbsp *reader, StdVideoH265ProfileTierLevel *profile, unsigned layers) {
    if (read_bits(reader, 2)) return false;
    profile->flags.general_tier_flag = read_bits(reader, 1);
    profile->general_profile_idc = read_bits(reader, 5);
    if (profile->general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN &&
        profile->general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN_10) return false;
    read_bits(reader, 32);
    profile->flags.general_progressive_source_flag = read_bits(reader, 1);
    profile->flags.general_interlaced_source_flag = read_bits(reader, 1);
    profile->flags.general_non_packed_constraint_flag = read_bits(reader, 1);
    profile->flags.general_frame_only_constraint_flag = read_bits(reader, 1);
    if (profile->flags.general_interlaced_source_flag && !profile->flags.general_progressive_source_flag) return false;
    read_bits(reader, 32);
    read_bits(reader, 12);
    const uint32_t level = read_bits(reader, 8);
    const uint8_t levels[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    profile->general_level_idc = STD_VIDEO_H265_LEVEL_IDC_INVALID;
    for (size_t index = 0; index < sizeof(levels); ++index) {
        if (level == levels[index]) profile->general_level_idc = (StdVideoH265LevelIdc)index;
    }
    if (profile->general_level_idc == STD_VIDEO_H265_LEVEL_IDC_INVALID) return false;
    unsigned sublayer[STD_VIDEO_H265_SUBLAYERS_LIST_SIZE];
    for (unsigned layer = 0; layer < layers; ++layer) sublayer[layer] = read_bits(reader, 2);
    if (layers && read_bits(reader, 2 * (8 - layers))) return false;
    for (unsigned layer = 0; layer < layers; ++layer) {
        if (sublayer[layer] & 2u) for (unsigned word = 0; word < 3; ++word) read_bits(reader, word == 2 ? 24 : 32);
        if (sublayer[layer] & 1u) read_bits(reader, 8);
    }
    return !reader->invalid;
}

static void hevc_ordering(struct rbsp *reader, StdVideoH265DecPicBufMgr *manager, unsigned layers, bool present) {
    for (unsigned layer = present ? 0 : layers; layer <= layers; ++layer) {
        manager->max_dec_pic_buffering_minus1[layer] = read_ue(reader, 15);
        manager->max_num_reorder_pics[layer] = read_ue(reader, manager->max_dec_pic_buffering_minus1[layer]);
        manager->max_latency_increase_plus1[layer] = read_ue(reader, UINT32_MAX - 1);
    }
    if (!present) {
        for (unsigned layer = 0; layer < layers; ++layer) {
            manager->max_dec_pic_buffering_minus1[layer] = manager->max_dec_pic_buffering_minus1[layers];
            manager->max_num_reorder_pics[layer] = manager->max_num_reorder_pics[layers];
            manager->max_latency_increase_plus1[layer] = manager->max_latency_increase_plus1[layers];
        }
    }
}

static bool hevc_vps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters) {
    StdVideoH265VideoParameterSet *vps = &parameters->vps;
    vps->vps_video_parameter_set_id = read_bits(reader, 4);
    read_bits(reader, 2);
    if (read_bits(reader, 6)) return false;
    const unsigned layers = read_bits(reader, 3);
    vps->vps_max_sub_layers_minus1 = layers;
    vps->flags.vps_temporal_id_nesting_flag = read_bits(reader, 1);
    if (layers >= STD_VIDEO_H265_SUBLAYERS_LIST_SIZE || read_bits(reader, 16) != UINT16_MAX ||
        !hevc_profile(reader, &parameters->vpsProfile, layers)) return false;
    vps->pProfileTierLevel = &parameters->vpsProfile;
    vps->pDecPicBufMgr = &parameters->vpsBuffering;
    vps->flags.vps_sub_layer_ordering_info_present_flag = read_bits(reader, 1);
    hevc_ordering(reader, &parameters->vpsBuffering, layers, vps->flags.vps_sub_layer_ordering_info_present_flag);
    if (read_bits(reader, 6) || read_ue(reader, 0)) return false;
    if ((vps->flags.vps_timing_info_present_flag = read_bits(reader, 1))) {
        vps->vps_num_units_in_tick = read_bits(reader, 32);
        vps->vps_time_scale = read_bits(reader, 32);
        if (!vps->vps_num_units_in_tick || !vps->vps_time_scale) return false;
        if ((vps->flags.vps_poc_proportional_to_timing_flag = read_bits(reader, 1)))
            vps->vps_num_ticks_poc_diff_one_minus1 = read_ue(reader, UINT32_MAX - 1);
        read_ue(reader, 0);
    }
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

static bool hevc_vui(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters) {
    if (read_bits(reader, 1) && read_bits(reader, 8) == 255) read_bits(reader, 32);
    if (read_bits(reader, 1)) read_bits(reader, 1);
    if (read_bits(reader, 1)) {
        read_bits(reader, 3);
        parameters->fullRange = read_bits(reader, 1);
        if (read_bits(reader, 1)) read_bits(reader, 24);
    }
    if (read_bits(reader, 1)) {
        read_ue(reader, 5);
        read_ue(reader, 5);
    }
    read_bits(reader, 1);
    if (read_bits(reader, 1)) return false;
    read_bits(reader, 1);
    if (read_bits(reader, 1)) for (unsigned side = 0; side < 4; ++side) read_ue(reader, UINT16_MAX);
    if (read_bits(reader, 1)) {
        if (!read_bits(reader, 32) || !read_bits(reader, 32)) return false;
        if (read_bits(reader, 1)) read_ue(reader, UINT32_MAX - 1);
        if (read_bits(reader, 1)) return false;
    }
    if (read_bits(reader, 1)) {
        read_bits(reader, 3);
        read_ue(reader, 4095);
        for (unsigned field = 0; field < 4; ++field) read_ue(reader, 16);
    }
    return !reader->invalid;
}

static bool hevc_predicted_rps(struct rbsp *reader, StdVideoH265ShortTermRefPicSet *set,
                               const StdVideoH265ShortTermRefPicSet *reference) {
    set->flags.delta_rps_sign = read_bits(reader, 1);
    set->abs_delta_rps_minus1 = read_ue(reader, INT16_MAX);
    const int32_t shift = (set->flags.delta_rps_sign ? -1 : 1) * (set->abs_delta_rps_minus1 + 1);
    const unsigned negatives = reference->num_negative_pics;
    const unsigned references = negatives + reference->num_positive_pics;
    struct { int32_t delta; bool used; } selected[15];
    unsigned count = 0;
    int32_t delta = shift;
    for (unsigned index = 0; index <= references; ++index) {
        if (index == negatives || index == references) delta = shift;
        if (index < negatives) delta -= reference->delta_poc_s0_minus1[index] + 1;
        else if (index < references) delta += reference->delta_poc_s1_minus1[index - negatives] + 1;
        const bool used = read_bits(reader, 1);
        const bool keep = used || read_bits(reader, 1);
        set->used_by_curr_pic_flag |= (unsigned)used << index;
        set->use_delta_flag |= (unsigned)keep << index;
        if (!keep || !delta) continue;
        if (count == sizeof(selected) / sizeof(selected[0])) return false;
        unsigned position = count++;
        while (position && selected[position - 1].delta > delta) {
            selected[position] = selected[position - 1];
            --position;
        }
        selected[position].delta = delta;
        selected[position].used = used;
        if (delta < 0) ++set->num_negative_pics;
        else ++set->num_positive_pics;
    }

    int32_t previous = 0;
    for (unsigned index = 0; index < set->num_negative_pics; ++index) {
        const unsigned position = set->num_negative_pics - 1 - index;
        const int32_t distance = previous - selected[position].delta - 1;
        if (distance < 0 || distance > UINT16_MAX) return false;
        set->delta_poc_s0_minus1[index] = (uint16_t)distance;
        set->used_by_curr_pic_s0_flag |= (unsigned)selected[position].used << index;
        previous = selected[position].delta;
    }
    previous = 0;
    for (unsigned index = 0; index < set->num_positive_pics; ++index) {
        const unsigned position = set->num_negative_pics + index;
        const int32_t distance = selected[position].delta - previous - 1;
        if (distance < 0 || distance > UINT16_MAX) return false;
        set->delta_poc_s1_minus1[index] = (uint16_t)distance;
        set->used_by_curr_pic_s1_flag |= (unsigned)selected[position].used << index;
        previous = selected[position].delta;
    }
    return !reader->invalid;
}

static bool hevc_st_rps(struct rbsp *reader, StdVideoH265ShortTermRefPicSet *set,
                        const StdVideoH265ShortTermRefPicSet *spsSets, unsigned index, uint8_t *predictionSize) {
    if ((set->flags.inter_ref_pic_set_prediction_flag = index && read_bits(reader, 1))) {
        if (predictionSize) set->delta_idx_minus1 = read_ue(reader, index - 1);
        const StdVideoH265ShortTermRefPicSet *reference = &spsSets[index - 1 - set->delta_idx_minus1];
        if (predictionSize) *predictionSize = reference->num_negative_pics + reference->num_positive_pics;
        return hevc_predicted_rps(reader, set, reference);
    }
    set->num_negative_pics = read_ue(reader, 15);
    set->num_positive_pics = read_ue(reader, 15 - set->num_negative_pics);
    for (unsigned ref = 0; ref < set->num_negative_pics; ++ref) {
        set->delta_poc_s0_minus1[ref] = read_ue(reader, INT16_MAX);
        set->used_by_curr_pic_s0_flag |= read_bits(reader, 1) << ref;
    }
    for (unsigned ref = 0; ref < set->num_positive_pics; ++ref) {
        set->delta_poc_s1_minus1[ref] = read_ue(reader, INT16_MAX);
        set->used_by_curr_pic_s1_flag |= read_bits(reader, 1) << ref;
    }
    return !reader->invalid;
}

static bool hevc_sps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters) {
    StdVideoH265SequenceParameterSet *sps = &parameters->sps;
    sps->sps_video_parameter_set_id = read_bits(reader, 4);
    const unsigned layers = read_bits(reader, 3);
    sps->sps_max_sub_layers_minus1 = layers;
    sps->flags.sps_temporal_id_nesting_flag = read_bits(reader, 1);
    if (sps->sps_video_parameter_set_id != parameters->vps.vps_video_parameter_set_id ||
        layers > parameters->vps.vps_max_sub_layers_minus1 || !hevc_profile(reader, &parameters->spsProfile, layers)) return false;
    sps->pProfileTierLevel = &parameters->spsProfile;
    sps->sps_seq_parameter_set_id = read_ue(reader, 15);
    sps->chroma_format_idc = read_ue(reader, 3);
    if (sps->chroma_format_idc != STD_VIDEO_H265_CHROMA_FORMAT_IDC_420) return false;
    sps->pic_width_in_luma_samples = read_ue(reader, 8192);
    sps->pic_height_in_luma_samples = read_ue(reader, 4352);
    if (sps->pic_width_in_luma_samples < 64 || sps->pic_height_in_luma_samples < 64 ||
        ((sps->pic_width_in_luma_samples | sps->pic_height_in_luma_samples) & 1u)) return false;
    if ((sps->flags.conformance_window_flag = read_bits(reader, 1))) {
        sps->conf_win_left_offset = read_ue(reader, sps->pic_width_in_luma_samples / 2 - 1);
        sps->conf_win_right_offset = read_ue(reader, sps->pic_width_in_luma_samples / 2 - 1 - sps->conf_win_left_offset);
        sps->conf_win_top_offset = read_ue(reader, sps->pic_height_in_luma_samples / 2 - 1);
        sps->conf_win_bottom_offset = read_ue(reader, sps->pic_height_in_luma_samples / 2 - 1 - sps->conf_win_top_offset);
    }
    sps->bit_depth_luma_minus8 = read_ue(reader, 2);
    sps->bit_depth_chroma_minus8 = read_ue(reader, 2);
    if (sps->bit_depth_luma_minus8 != sps->bit_depth_chroma_minus8 ||
        (sps->bit_depth_luma_minus8 != 0 && (sps->bit_depth_luma_minus8 != 2 ||
         parameters->spsProfile.general_profile_idc != STD_VIDEO_H265_PROFILE_IDC_MAIN_10))) return false;
    sps->log2_max_pic_order_cnt_lsb_minus4 = read_ue(reader, 12);
    sps->flags.sps_sub_layer_ordering_info_present_flag = read_bits(reader, 1);
    sps->pDecPicBufMgr = &parameters->spsBuffering;
    hevc_ordering(reader, &parameters->spsBuffering, layers, sps->flags.sps_sub_layer_ordering_info_present_flag);
    sps->log2_min_luma_coding_block_size_minus3 = read_ue(reader, 3);
    sps->log2_diff_max_min_luma_coding_block_size = read_ue(reader, 3 - sps->log2_min_luma_coding_block_size_minus3);
    sps->log2_min_luma_transform_block_size_minus2 = read_ue(reader, 3);
    sps->log2_diff_max_min_luma_transform_block_size = read_ue(reader, 3 - sps->log2_min_luma_transform_block_size_minus2);
    sps->max_transform_hierarchy_depth_inter = read_ue(reader, 4);
    sps->max_transform_hierarchy_depth_intra = read_ue(reader, 4);
    if ((sps->flags.scaling_list_enabled_flag = read_bits(reader, 1)) && read_bits(reader, 1)) return false;
    sps->flags.amp_enabled_flag = read_bits(reader, 1);
    sps->flags.sample_adaptive_offset_enabled_flag = read_bits(reader, 1);
    if (read_bits(reader, 1)) return false;
    sps->num_short_term_ref_pic_sets = read_ue(reader, STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS);
    for (unsigned index = 0; index < sps->num_short_term_ref_pic_sets; ++index) {
        if (!hevc_st_rps(reader, &parameters->shortTerm[index], parameters->shortTerm, index, NULL)) return false;
    }
    if (sps->num_short_term_ref_pic_sets) sps->pShortTermRefPicSet = parameters->shortTerm;
    if (read_bits(reader, 1)) return false;
    sps->flags.sps_temporal_mvp_enabled_flag = read_bits(reader, 1);
    sps->flags.strong_intra_smoothing_enabled_flag = read_bits(reader, 1);
    if ((sps->flags.vui_parameters_present_flag = read_bits(reader, 1)) && !hevc_vui(reader, parameters)) return false;
    sps->flags.vui_parameters_present_flag = 0;
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

static bool hevc_pps(struct rbsp *reader, struct garnet_vt_h265_parameters *parameters) {
    StdVideoH265PictureParameterSet *pps = &parameters->pps;
    pps->pps_pic_parameter_set_id = read_ue(reader, 63);
    pps->pps_seq_parameter_set_id = read_ue(reader, 15);
    if (pps->pps_seq_parameter_set_id != parameters->sps.sps_seq_parameter_set_id) return false;
    pps->sps_video_parameter_set_id = parameters->sps.sps_video_parameter_set_id;
    pps->flags.dependent_slice_segments_enabled_flag = read_bits(reader, 1);
    pps->flags.output_flag_present_flag = read_bits(reader, 1);
    pps->num_extra_slice_header_bits = read_bits(reader, 3);
    pps->flags.sign_data_hiding_enabled_flag = read_bits(reader, 1);
    pps->flags.cabac_init_present_flag = read_bits(reader, 1);
    pps->num_ref_idx_l0_default_active_minus1 = read_ue(reader, 14);
    pps->num_ref_idx_l1_default_active_minus1 = read_ue(reader, 14);
    pps->init_qp_minus26 = read_se(reader, -26 - 6 * parameters->sps.bit_depth_luma_minus8, 25);
    pps->flags.constrained_intra_pred_flag = read_bits(reader, 1);
    pps->flags.transform_skip_enabled_flag = read_bits(reader, 1);
    if ((pps->flags.cu_qp_delta_enabled_flag = read_bits(reader, 1)))
        pps->diff_cu_qp_delta_depth = read_ue(reader, parameters->sps.log2_diff_max_min_luma_coding_block_size);
    pps->pps_cb_qp_offset = read_se(reader, -12, 12);
    pps->pps_cr_qp_offset = read_se(reader, -12, 12);
    pps->flags.pps_slice_chroma_qp_offsets_present_flag = read_bits(reader, 1);
    pps->flags.weighted_pred_flag = read_bits(reader, 1);
    pps->flags.weighted_bipred_flag = read_bits(reader, 1);
    pps->flags.transquant_bypass_enabled_flag = read_bits(reader, 1);
    pps->flags.tiles_enabled_flag = read_bits(reader, 1);
    pps->flags.entropy_coding_sync_enabled_flag = read_bits(reader, 1);
    if (pps->flags.tiles_enabled_flag) {
        const StdVideoH265SequenceParameterSet *sps = &parameters->sps;
        const uint32_t ctb = 8u << (sps->log2_min_luma_coding_block_size_minus3 + sps->log2_diff_max_min_luma_coding_block_size);
        uint32_t width = (sps->pic_width_in_luma_samples + ctb - 1) / ctb;
        uint32_t height = (sps->pic_height_in_luma_samples + ctb - 1) / ctb;
        pps->num_tile_columns_minus1 = read_ue(reader, STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE);
        pps->num_tile_rows_minus1 = read_ue(reader, STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE);
        if (pps->num_tile_columns_minus1 >= width || pps->num_tile_rows_minus1 >= height) return false;
        if (!(pps->flags.uniform_spacing_flag = read_bits(reader, 1))) {
            for (unsigned col = 0; col < pps->num_tile_columns_minus1; ++col) {
                if (width < 2) return false;
                pps->column_width_minus1[col] = read_ue(reader, width - 2);
                width -= 1 + pps->column_width_minus1[col];
            }
            for (unsigned row = 0; row < pps->num_tile_rows_minus1; ++row) {
                if (height < 2) return false;
                pps->row_height_minus1[row] = read_ue(reader, height - 2);
                height -= 1 + pps->row_height_minus1[row];
            }
        }
        pps->flags.loop_filter_across_tiles_enabled_flag = read_bits(reader, 1);
    }
    pps->flags.pps_loop_filter_across_slices_enabled_flag = read_bits(reader, 1);
    if ((pps->flags.deblocking_filter_control_present_flag = read_bits(reader, 1))) {
        pps->flags.deblocking_filter_override_enabled_flag = read_bits(reader, 1);
        if (!(pps->flags.pps_deblocking_filter_disabled_flag = read_bits(reader, 1))) {
            pps->pps_beta_offset_div2 = read_se(reader, -6, 6);
            pps->pps_tc_offset_div2 = read_se(reader, -6, 6);
        }
    }
    if (read_bits(reader, 1)) return false;
    pps->flags.lists_modification_present_flag = read_bits(reader, 1);
    pps->log2_parallel_merge_level_minus2 = read_ue(reader, 4);
    pps->flags.slice_segment_header_extension_present_flag = read_bits(reader, 1);
    return !read_bits(reader, 1) && rbsp_finished(*reader);
}

VkResult garnet_vt_h265_parameters_init(struct garnet_vt_h265_parameters *parameters, const uint8_t *const nals[3],
                                       const size_t bytes[3]) {
    *parameters = (struct garnet_vt_h265_parameters){0};
    bool (*const parse[])(struct rbsp *, struct garnet_vt_h265_parameters *) = {hevc_vps, hevc_sps, hevc_pps};
    for (size_t index = 0; index < 3; ++index) {
        if (!nals[index] || bytes[index] < 3 || bytes[index] > UINT16_MAX ||
            nals[index][0] != ((32 + index) << 1) || nals[index][1] != 1) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct rbsp reader = { .next = nals[index] + 2, .remaining = bytes[index] - 2 };
        if (!parse[index](&reader, parameters)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    }
    parameters->add = (VkVideoDecodeH265SessionParametersAddInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR,
        .stdVPSCount = 1, .pStdVPSs = &parameters->vps, .stdSPSCount = 1, .pStdSPSs = &parameters->sps,
        .stdPPSCount = 1, .pStdPPSs = &parameters->pps };
    parameters->info = (VkVideoDecodeH265SessionParametersCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR,
        .maxStdVPSCount = 1, .maxStdSPSCount = 1, .maxStdPPSCount = 1, .pParametersAddInfo = &parameters->add };
    return VK_SUCCESS;
}

VkResult garnet_vt_h265_decode_session(const struct garnet_video_device *device,
                                      const struct garnet_vt_h265_parameters *parameters, struct garnet_vt_session *session) {
    const StdVideoH265SequenceParameterSet *sps = &parameters->sps;
    const uint32_t depth = 8u + sps->bit_depth_luma_minus8;
    struct garnet_vt_profile profile;
    VkResult result = garnet_vt_init_profile(&profile, 'hvc1', VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
        depth, STD_VIDEO_H264_PROFILE_IDC_INVALID, false);
    if (result != VK_SUCCESS) return result;
    if (parameters->spsProfile.general_profile_idc != profile.codec.decodeH265.stdProfileIdc)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    const VkFormat pixel = depth == 10 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    uint32_t maxRefs = parameters->spsBuffering.max_dec_pic_buffering_minus1[sps->sps_max_sub_layers_minus1];
    if (!maxRefs) maxRefs = 1;
    const VkVideoSessionCreateInfoKHR info = { .sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR,
        .queueFamilyIndex = device->videoFamily, .pVideoProfile = &profile.info,
        .maxCodedExtent = {sps->pic_width_in_luma_samples, sps->pic_height_in_luma_samples},
        .pictureFormat = pixel, .referencePictureFormat = pixel,
        .maxDpbSlots = maxRefs + 1, .maxActiveReferencePictures = maxRefs };
    result = garnet_vt_create_session(device, &info, &parameters->info, session);
    if (result == VK_SUCCESS) {
        session->bitDepth = depth;
        session->fullRange = parameters->fullRange;
    }
    return result;
}

struct hevc_slice {
    StdVideoDecodeH265PictureInfo picture;
    StdVideoH265ShortTermRefPicSet inlineRefs;
    const StdVideoH265ShortTermRefPicSet *refs;
    bool updatePoc, dependent;
    unsigned address;
};

static bool hevc_slice(struct hevc_slice *slice, const struct garnet_vt_h265_parameters *parameters,
                       const struct garnet_vt_h265_dpb *state, const uint8_t *data, size_t bytes) {
    if (bytes < 7 || data[0] || data[1] || data[2] || data[3] != 1 || (data[4] & 0x81u) || (data[5] & 0xf8u)) return false;
    const uint8_t type = data[4] >> 1, temporal = data[5] & 7u;
    const StdVideoH265SequenceParameterSet *sps = &parameters->sps;
    const StdVideoH265PictureParameterSet *pps = &parameters->pps;
    if (!temporal || temporal > 1u + sps->sps_max_sub_layers_minus1 || (type > 9 && (type < 19 || type > 21))) return false;
    struct rbsp reader = { .next = data + 6, .remaining = bytes - 6 };
    const bool first = read_bits(&reader, 1), irap = type >= 19;
    if (irap) read_bits(&reader, 1);
    if (read_ue(&reader, 63) != pps->pps_pic_parameter_set_id) return false;
    if (!first) {
        const uint32_t block = 8u << (sps->log2_min_luma_coding_block_size_minus3 + sps->log2_diff_max_min_luma_coding_block_size);
        const uint32_t blocks = ((sps->pic_width_in_luma_samples + block - 1) / block) *
                                ((sps->pic_height_in_luma_samples + block - 1) / block);
        if (blocks <= 1) return false;
        slice->dependent = pps->flags.dependent_slice_segments_enabled_flag && read_bits(&reader, 1);
        slice->address = read_bits(&reader, 32u - __builtin_clz(blocks - 1));
        if (!slice->address || slice->address >= blocks) return false;
    }
    if (slice->dependent) return !reader.invalid;
    read_bits(&reader, pps->num_extra_slice_header_bits);
    const uint32_t sliceType = read_ue(&reader, 2);
    if (irap && sliceType != STD_VIDEO_H265_SLICE_TYPE_I) return false;
    if (pps->flags.output_flag_present_flag && !read_bits(&reader, 1)) return false;
    StdVideoDecodeH265PictureInfo *picture = &slice->picture;
    picture->flags.IrapPicFlag = irap;
    picture->flags.IdrPicFlag = type == 19 || type == 20;
    picture->flags.IsReference = irap || (type & 1u);
    picture->sps_video_parameter_set_id = sps->sps_video_parameter_set_id;
    picture->pps_seq_parameter_set_id = sps->sps_seq_parameter_set_id;
    picture->pps_pic_parameter_set_id = pps->pps_pic_parameter_set_id;
    slice->updatePoc = temporal == 1 && (type < 6 || irap) && picture->flags.IsReference;
    if (!picture->flags.IdrPicFlag) {
        const uint32_t width = sps->log2_max_pic_order_cnt_lsb_minus4 + 4u;
        const uint32_t limit = 1u << width;
        const uint32_t current = read_bits(&reader, width);
        const uint32_t previous = (uint32_t)state->previousPoc & (limit - 1);
        int64_t base = state->initialized ? (int64_t)state->previousPoc - previous : 0;
        if (state->initialized && current < previous && previous - current >= limit / 2) base += limit;
        if (state->initialized && current > previous && current - previous > limit / 2) base -= limit;
        if (base + current < INT32_MIN || base + current > INT32_MAX) return false;
        picture->PicOrderCntVal = (int32_t)(base + current);
        picture->flags.short_term_ref_pic_set_sps_flag = read_bits(&reader, 1);
        const uint32_t sets = sps->num_short_term_ref_pic_sets;
        if (picture->flags.short_term_ref_pic_set_sps_flag) {
            if (!sets) return false;
            const uint32_t index = sets == 1 ? 0 : read_bits(&reader, 32u - __builtin_clz(sets - 1));
            if (index >= sets) return false;
            slice->refs = &parameters->shortTerm[index];
        } else {
            const size_t start = reader.consumed;
            if (!hevc_st_rps(&reader, &slice->inlineRefs, parameters->shortTerm, sets,
                             &picture->NumDeltaPocsOfRefRpsIdx)) return false;
            picture->NumBitsForSTRefPicSetInSlice = (uint16_t)(reader.consumed - start);
            slice->refs = &slice->inlineRefs;
        }
        if (sliceType != STD_VIDEO_H265_SLICE_TYPE_I &&
            !(slice->refs->used_by_curr_pic_s0_flag | slice->refs->used_by_curr_pic_s1_flag)) return false;
    }
    return !reader.invalid;
}

VkResult garnet_vt_record_h265(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                              const struct garnet_vt_h265_parameters *parameters, VkCommandBuffer commands,
                              const struct garnet_vt_bitstream *bitstream, size_t bytes, const uint32_t *offsets,
                              uint32_t count, const VkVideoPictureResourceInfoKHR *destination,
                              const VkVideoPictureResourceInfoKHR *slots, const struct garnet_vt_h265_dpb *state,
                              struct garnet_vt_h265_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bytes || bytes > bitstream->bytes || !bitstream->mapping || !bitstream->buffer || !count || !offsets ||
        offsets[0] || !destination->imageViewBinding || state == pending) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize padding = (alignment - bytes % alignment) % alignment;
    if (padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    struct hevc_slice first = {0};
    unsigned address = 0;
    for (uint32_t index = 0; index < count; ++index) {
        const size_t start = offsets[index], end = index + 1 == count ? bytes : offsets[index + 1];
        if (start >= end || end > bytes) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        struct hevc_slice subsequent = {0};
        struct hevc_slice *slice = index ? &subsequent : &first;
        if (!hevc_slice(slice, parameters, state, (const uint8_t *)bitstream->mapping + start, end - start) ||
            (index ? slice->address <= address : slice->address != 0)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        if (index && !slice->dependent && (memcmp(&first.picture, &slice->picture, sizeof(first.picture)) ||
            (first.refs != slice->refs && (!first.refs || !slice->refs || memcmp(first.refs, slice->refs, sizeof(*first.refs))))))
            return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
        address = slice->address;
    }
    if (!state->initialized && !first.picture.flags.IrapPicFlag) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const bool reset = !state->initialized || first.picture.flags.IdrPicFlag;
    uint32_t maxRefs = parameters->spsBuffering.max_dec_pic_buffering_minus1[parameters->sps.sps_max_sub_layers_minus1];
    if (!maxRefs) maxRefs = 1;
    const uint32_t available = reset ? 0 : state->active;
    if (available >> (maxRefs + 1)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    memset(first.picture.RefPicSetStCurrBefore, 255, sizeof(first.picture.RefPicSetStCurrBefore));
    memset(first.picture.RefPicSetStCurrAfter, 255, sizeof(first.picture.RefPicSetStCurrAfter));
    memset(first.picture.RefPicSetLtCurr, 255, sizeof(first.picture.RefPicSetLtCurr));
    uint32_t retained = 0, used = 0;
    if (first.refs) {
        for (size_t direction = 0; direction < 2; ++direction) {
            const uint8_t entries = direction ? first.refs->num_positive_pics : first.refs->num_negative_pics;
            const uint16_t *deltas = direction ? first.refs->delta_poc_s1_minus1 : first.refs->delta_poc_s0_minus1;
            const uint16_t usedByCurrent = direction ? first.refs->used_by_curr_pic_s1_flag : first.refs->used_by_curr_pic_s0_flag;
            uint8_t *current = direction ? first.picture.RefPicSetStCurrAfter : first.picture.RefPicSetStCurrBefore;
            unsigned currentCount = 0;
            int64_t poc = first.picture.PicOrderCntVal;
            for (uint32_t index = 0; index < entries; ++index) {
                const int32_t delta = deltas[index] + 1;
                poc += direction ? delta : -delta;
                uint32_t slot = 0;
                while (slot <= maxRefs && (!(available & (1u << slot)) || state->references[slot].PicOrderCntVal != poc)) ++slot;
                if (slot > maxRefs) {
                    if (usedByCurrent & (1u << index)) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    continue;
                }
                retained |= 1u << slot;
                if (usedByCurrent & (1u << index)) {
                    if (currentCount == STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    current[currentCount++] = slot;
                    used |= 1u << slot;
                }
            }
        }
    }
    if ((uint32_t)__builtin_popcount(retained) > maxRefs ||
        (first.picture.flags.IsReference && (uint32_t)__builtin_popcount(retained) == maxRefs + 1))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const uint32_t slot = (uint32_t)__builtin_ctz(~retained);
    if (!slots[slot].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    struct garnet_vt_h265_dpb next = *state;
    next.initialized = true;
    if (first.updatePoc || reset) next.previousPoc = first.picture.PicOrderCntVal;
    next.active = retained;
    next.references[slot] = (StdVideoDecodeH265ReferenceInfo){ .PicOrderCntVal = first.picture.PicOrderCntVal };
    if (first.picture.flags.IsReference) next.active |= 1u << slot;

    VkVideoDecodeH265DpbSlotInfoKHR codecSlots[16];
    VkVideoReferenceSlotInfoKHR referenceSlots[17];
    uint32_t activeCount = 0, boundCount = 0;
    for (size_t includeUsed = 0; includeUsed < 2; ++includeUsed) {
        uint32_t selected = includeUsed ? retained & ~used : used;
        while (selected) {
            const uint32_t index = (uint32_t)__builtin_ctz(selected);
            selected &= selected - 1;
            if (!slots[index].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            codecSlots[boundCount] = (VkVideoDecodeH265DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR,
                .pStdReferenceInfo = &state->references[index] };
            referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)index, .pPictureResource = &slots[index] };
            ++boundCount;
        }
        if (!includeUsed) activeCount = boundCount;
    }
    codecSlots[boundCount] = (VkVideoDecodeH265DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &next.references[slot] };
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)slot, .pPictureResource = &slots[slot] };
    referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1, .pPictureResource = &slots[slot] };
    const VkVideoDecodeH265PictureInfoKHR codec = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR,
        .pStdPictureInfo = &first.picture, .sliceSegmentCount = count, .pSliceSegmentOffsets = offsets };
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = boundCount + 1, .pReferenceSlots = referenceSlots };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR decode = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &codec,
        .srcBuffer = bitstream->buffer, .srcBufferRange = bytes + padding, .dstPictureResource = *destination,
        .pSetupReferenceSlot = first.picture.flags.IsReference ? &setup : NULL, .referenceSlotCount = activeCount,
        .pReferenceSlots = activeCount ? referenceSlots : NULL };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &decode, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) *pending = next;
    return result;
}
