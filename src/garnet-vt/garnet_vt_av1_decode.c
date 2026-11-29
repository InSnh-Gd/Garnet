#include "garnet_vt_av1_decode.h"
#include "garnet_vt_av1_bits.h"

#include <string.h>

enum { maxTiles = 256 };

struct av1_frame {
    StdVideoDecodeAV1PictureInfo standard;
    StdVideoAV1TileInfo tiles;
    StdVideoAV1Quantization quant;
    StdVideoAV1CDEF cdef;
    StdVideoAV1LoopRestoration restoration;
    struct garnet_vt_av1_reference reference;
    VkVideoDecodeAV1PictureInfoKHR info;
    uint16_t colStarts[STD_VIDEO_AV1_MAX_TILE_COLS + 1], rowStarts[STD_VIDEO_AV1_MAX_TILE_ROWS + 1];
    uint16_t colWidths[STD_VIDEO_AV1_MAX_TILE_COLS], rowHeights[STD_VIDEO_AV1_MAX_TILE_ROWS];
    uint32_t tileOffsets[maxTiles], tileSizes[maxTiles];
    uint32_t width, height;
    unsigned colBits, rowBits, tileCount, validLogical;
    bool key;
};

static int av1_signed(struct av1_bits *reader, unsigned width) {
    const unsigned value = av1_read(reader, width);
    return (int)value - ((value & (1u << (width - 1))) ? (1 << width) : 0);
}

static unsigned av1_log2(unsigned block, unsigned target) {
    unsigned count = 0;
    while (block < target) {
        block *= 2;
        ++count;
    }
    return count;
}

static unsigned av1_ns(struct av1_bits *reader, unsigned maximum) {
    if (maximum <= 1) return 0;
    const unsigned width = av1_log2(1, maximum);
    const unsigned split = (1u << width) - maximum;
    const unsigned prefix = av1_read(reader, width - 1);
    return prefix < split ? prefix : prefix * 2 - split + av1_read(reader, 1);
}

static unsigned tile_axis(struct av1_bits *reader, bool uniform, unsigned blocks, unsigned step, unsigned maximum,
                          unsigned miPerBlock, uint16_t *starts, uint16_t *sizes) {
    unsigned count = 0;
    for (unsigned start = 0; start < blocks; ++count) {
        if (count == 64) return 0;
        const unsigned remaining = blocks - start;
        const unsigned run = uniform ? (step < remaining ? step : remaining) :
            1 + av1_ns(reader, maximum < remaining ? maximum : remaining);
        starts[count] = start * miPerBlock;
        sizes[count] = run - 1;
        start += run;
    }
    starts[count] = blocks * miPerBlock;
    return count;
}

static bool av1_tiles(struct av1_bits *reader, struct av1_frame *frame, bool largeBlocks) {
    const unsigned block = largeBlocks ? 128 : 64;
    const unsigned across = (frame->width + block - 1) / block, down = (frame->height + block - 1) / block;
    const unsigned maxWidth = 4096 / block, maxArea = (4096 * 2304) / (block * block);
    const unsigned minCols = av1_log2(maxWidth, across);
    const unsigned maxCols = av1_log2(1, across < 64 ? across : 64), maxRows = av1_log2(1, down < 64 ? down : 64);
    const unsigned minTiles = av1_log2(maxArea, across * down);
    const unsigned minimum = minTiles > minCols ? minTiles : minCols;
    StdVideoAV1TileInfo *tiles = &frame->tiles;
    const bool uniform = (tiles->flags.uniform_tile_spacing_flag = av1_read(reader, 1));
    unsigned rows, columns;
    if (uniform) {
        frame->colBits = minCols;
        while (frame->colBits < maxCols && av1_read(reader, 1)) ++frame->colBits;
        frame->rowBits = minimum > frame->colBits ? minimum - frame->colBits : 0;
        if (frame->rowBits > maxRows) return false;
        while (frame->rowBits < maxRows && av1_read(reader, 1)) ++frame->rowBits;
        const unsigned colStep = (across + (1u << frame->colBits) - 1) >> frame->colBits;
        const unsigned rowStep = (down + (1u << frame->rowBits) - 1) >> frame->rowBits;
        columns = tile_axis(reader, true, across, colStep, 0, block / 4, frame->colStarts, frame->colWidths);
        rows = tile_axis(reader, true, down, rowStep, 0, block / 4, frame->rowStarts, frame->rowHeights);
    } else {
        columns = tile_axis(reader, false, across, 0, maxWidth, block / 4, frame->colStarts, frame->colWidths);
        if (!columns) return false;
        unsigned widest = 1;
        for (unsigned col = 0; col < columns; ++col) if (frame->colWidths[col] >= widest) widest = frame->colWidths[col] + 1;
        const unsigned area = minimum ? (across * down) >> (minimum + 1) : across * down;
        unsigned maxHeight = area / widest;
        if (!maxHeight) maxHeight = 1;
        rows = tile_axis(reader, false, down, 0, maxHeight, block / 4, frame->rowStarts, frame->rowHeights);
        frame->colBits = av1_log2(1, columns);
        frame->rowBits = av1_log2(1, rows);
    }
    if (!columns || !rows || columns * rows > maxTiles) return false;
    tiles->TileCols = columns;
    tiles->TileRows = rows;
    tiles->pMiColStarts = frame->colStarts;
    tiles->pMiRowStarts = frame->rowStarts;
    tiles->pWidthInSbsMinus1 = frame->colWidths;
    tiles->pHeightInSbsMinus1 = frame->rowHeights;
    if (frame->colBits || frame->rowBits) {
        tiles->context_update_tile_id = av1_read(reader, frame->colBits + frame->rowBits);
        tiles->tile_size_bytes_minus_1 = av1_read(reader, 2);
    }
    return tiles->context_update_tile_id < columns * rows && !reader->invalid;
}

static int8_t read_delta(struct av1_bits *reader) {
    return av1_read(reader, 1) ? av1_signed(reader, 7) : 0;
}

static bool av1_filters(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_parameters *parameters) {
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    StdVideoAV1Quantization *quant = &frame->quant;
    quant->base_q_idx = av1_read(reader, 8);
    quant->DeltaQYDc = read_delta(reader);
    quant->flags.diff_uv_delta = parameters->color.flags.separate_uv_delta_q && av1_read(reader, 1);
    quant->DeltaQUDc = read_delta(reader);
    quant->DeltaQUAc = read_delta(reader);
    quant->DeltaQVDc = quant->flags.diff_uv_delta ? read_delta(reader) : quant->DeltaQUDc;
    quant->DeltaQVAc = quant->flags.diff_uv_delta ? read_delta(reader) : quant->DeltaQUAc;
    if ((quant->flags.using_qmatrix = av1_read(reader, 1))) {
        quant->qm_y = av1_read(reader, 4);
        quant->qm_u = av1_read(reader, 4);
        quant->qm_v = parameters->color.flags.separate_uv_delta_q ? av1_read(reader, 4) : quant->qm_u;
    }
    StdVideoAV1Segmentation *seg = &frame->reference.segmentation;
    if ((standard->flags.segmentation_enabled = av1_read(reader, 1))) {
        const bool independent = standard->primary_ref_frame == STD_VIDEO_AV1_PRIMARY_REF_NONE;
        standard->flags.segmentation_update_map = independent || av1_read(reader, 1);
        standard->flags.segmentation_temporal_update = !independent && standard->flags.segmentation_update_map && av1_read(reader, 1);
        standard->flags.segmentation_update_data = independent || av1_read(reader, 1);
        if (standard->flags.segmentation_update_data) {
            *seg = (StdVideoAV1Segmentation){0};
            static const uint8_t bits[] = {8, 6, 6, 6, 6, 3, 0, 0};
            for (unsigned index = 0; index < STD_VIDEO_AV1_MAX_SEGMENTS; ++index) {
                for (unsigned feature = 0; feature < sizeof(bits); ++feature) {
                    if (!av1_read(reader, 1)) continue;
                    seg->FeatureEnabled[index] |= 1u << feature;
                    int value = feature < 5 ? av1_signed(reader, bits[feature] + 1) : (int)av1_read(reader, bits[feature]);
                    if (feature < 5 && value == -(1 << bits[feature])) ++value;
                    seg->FeatureData[index][feature] = value;
                }
            }
        }
    } else {
        *seg = (StdVideoAV1Segmentation){0};
    }
    bool codedLossless = !quant->DeltaQYDc && !quant->DeltaQUDc && !quant->DeltaQUAc && !quant->DeltaQVDc && !quant->DeltaQVAc;
    for (unsigned index = 0; codedLossless && index < STD_VIDEO_AV1_MAX_SEGMENTS; ++index) {
        const int indexQ = quant->base_q_idx + ((seg->FeatureEnabled[index] & 1u) ? seg->FeatureData[index][0] : 0);
        codedLossless = indexQ <= 0;
    }
    if (quant->base_q_idx && (standard->flags.delta_q_present = av1_read(reader, 1))) {
        standard->delta_q_res = av1_read(reader, 2);
        if (!standard->flags.allow_intrabc && (standard->flags.delta_lf_present = av1_read(reader, 1))) {
            standard->delta_lf_res = av1_read(reader, 2);
            standard->flags.delta_lf_multi = av1_read(reader, 1);
        }
    }
    StdVideoAV1LoopFilter *filter = &frame->reference.filter;
    if (!codedLossless && !standard->flags.allow_intrabc) {
        filter->loop_filter_level[0] = av1_read(reader, 6);
        filter->loop_filter_level[1] = av1_read(reader, 6);
        filter->loop_filter_level[2] = filter->loop_filter_level[3] = 0;
        if (filter->loop_filter_level[0] || filter->loop_filter_level[1]) {
            filter->loop_filter_level[2] = av1_read(reader, 6);
            filter->loop_filter_level[3] = av1_read(reader, 6);
        }
        filter->loop_filter_sharpness = av1_read(reader, 3);
        filter->flags.loop_filter_delta_enabled = av1_read(reader, 1);
        filter->flags.loop_filter_delta_update = filter->flags.loop_filter_delta_enabled && av1_read(reader, 1);
        filter->update_ref_delta = filter->update_mode_delta = 0;
        if (filter->flags.loop_filter_delta_update) {
            for (unsigned index = 0; index < STD_VIDEO_AV1_TOTAL_REFS_PER_FRAME; ++index) {
                if (!av1_read(reader, 1)) continue;
                filter->update_ref_delta |= 1u << index;
                filter->loop_filter_ref_deltas[index] = av1_signed(reader, 7);
            }
            for (unsigned index = 0; index < STD_VIDEO_AV1_LOOP_FILTER_ADJUSTMENTS; ++index) {
                if (!av1_read(reader, 1)) continue;
                filter->update_mode_delta |= 1u << index;
                filter->loop_filter_mode_deltas[index] = av1_signed(reader, 7);
            }
        }
    } else {
        memset(filter->loop_filter_level, 0, sizeof(filter->loop_filter_level));
        filter->flags = (StdVideoAV1LoopFilterFlags){0};
    }
    if (!codedLossless && !standard->flags.allow_intrabc && parameters->sequence.flags.enable_cdef) {
        frame->cdef.cdef_damping_minus_3 = av1_read(reader, 2);
        frame->cdef.cdef_bits = av1_read(reader, 2);
        for (unsigned index = 0; index < (1u << frame->cdef.cdef_bits); ++index) {
            frame->cdef.cdef_y_pri_strength[index] = av1_read(reader, 4);
            frame->cdef.cdef_y_sec_strength[index] = av1_read(reader, 2);
            frame->cdef.cdef_uv_pri_strength[index] = av1_read(reader, 4);
            frame->cdef.cdef_uv_sec_strength[index] = av1_read(reader, 2);
        }
        standard->pCDEF = &frame->cdef;
    }
    if (!(codedLossless && !standard->flags.use_superres) && !standard->flags.allow_intrabc && parameters->sequence.flags.enable_restoration) {
        static const StdVideoAV1FrameRestorationType types[] = {STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SWITCHABLE, STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_WIENER,
            STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_SGRPROJ};
        for (unsigned plane = 0; plane < STD_VIDEO_AV1_MAX_NUM_PLANES; ++plane) {
            const StdVideoAV1FrameRestorationType type = types[av1_read(reader, 2)];
            frame->restoration.FrameRestorationType[plane] = type;
            standard->flags.UsesLr |= type != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE;
            if (plane) standard->flags.usesChromaLr |= type != STD_VIDEO_AV1_FRAME_RESTORATION_TYPE_NONE;
        }
        if (standard->flags.UsesLr) {
            unsigned shift = av1_read(reader, 1);
            if (parameters->sequence.flags.use_128x128_superblock) ++shift;
            else if (shift) shift += av1_read(reader, 1);
            const unsigned uvShift = standard->flags.usesChromaLr ? av1_read(reader, 1) : 0;
            frame->restoration.LoopRestorationSize[0] = 1 + shift;
            frame->restoration.LoopRestorationSize[1] = frame->restoration.LoopRestorationSize[2] = 1 + shift - uvShift;
            standard->pLoopRestoration = &frame->restoration;
        }
    }
    standard->TxMode = codedLossless ? STD_VIDEO_AV1_TX_MODE_ONLY_4X4 :
        av1_read(reader, 1) ? STD_VIDEO_AV1_TX_MODE_SELECT : STD_VIDEO_AV1_TX_MODE_LARGEST;
    standard->pLoopFilter = filter;
    standard->pSegmentation = seg;
    standard->pQuantization = quant;
    return !reader->invalid;
}

static bool grain_points(struct av1_bits *reader, uint8_t *count, uint8_t *values, uint8_t *scaling, unsigned maximum) {
    *count = av1_read(reader, 4);
    if (*count > maximum) return false;
    for (unsigned index = 0; index < *count; ++index) {
        values[index] = av1_read(reader, 8);
        scaling[index] = av1_read(reader, 8);
        if (index && values[index] <= values[index - 1]) return false;
    }
    return !reader->invalid;
}

static bool av1_grain(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_dpb *state, unsigned validSlots) {
    StdVideoAV1FilmGrain *grain = &frame->reference.grain;
    frame->reference.applyGrain = frame->standard.flags.apply_grain = av1_read(reader, 1);
    if (!frame->reference.applyGrain) return !reader->invalid;
    const uint16_t seed = av1_read(reader, 16);
    if (frame->standard.frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTER && !av1_read(reader, 1)) {
        const unsigned logical = av1_read(reader, 3);
        const unsigned slot = state->map[logical];
        if (!(validSlots & (1u << logical)) || !state->slots[slot].applyGrain) return false;
        *grain = state->slots[slot].grain;
        grain->flags.update_grain = 0;
        grain->film_grain_params_ref_idx = logical;
    } else {
        grain->flags.update_grain = 1;
        if (!grain_points(reader, &grain->num_y_points, grain->point_y_value, grain->point_y_scaling, STD_VIDEO_AV1_MAX_NUM_Y_POINTS)) return false;
        grain->flags.chroma_scaling_from_luma = av1_read(reader, 1);
        if (!grain->flags.chroma_scaling_from_luma && grain->num_y_points) {
            if (!grain_points(reader, &grain->num_cb_points, grain->point_cb_value, grain->point_cb_scaling, STD_VIDEO_AV1_MAX_NUM_CB_POINTS) ||
                !grain_points(reader, &grain->num_cr_points, grain->point_cr_value, grain->point_cr_scaling, STD_VIDEO_AV1_MAX_NUM_CR_POINTS) ||
                (!grain->num_cb_points != !grain->num_cr_points)) return false;
        }
        grain->grain_scaling_minus_8 = av1_read(reader, 2);
        grain->ar_coeff_lag = av1_read(reader, 2);
        const unsigned luma = 2u * grain->ar_coeff_lag * (grain->ar_coeff_lag + 1u);
        if (grain->num_y_points)
            for (unsigned index = 0; index < luma; ++index) grain->ar_coeffs_y_plus_128[index] = (int8_t)av1_read(reader, 8);
        const unsigned chroma = luma + (grain->num_y_points != 0);
        if (grain->flags.chroma_scaling_from_luma || grain->num_cb_points)
            for (unsigned index = 0; index < chroma; ++index) grain->ar_coeffs_cb_plus_128[index] = (int8_t)av1_read(reader, 8);
        if (grain->flags.chroma_scaling_from_luma || grain->num_cr_points)
            for (unsigned index = 0; index < chroma; ++index) grain->ar_coeffs_cr_plus_128[index] = (int8_t)av1_read(reader, 8);
        grain->ar_coeff_shift_minus_6 = av1_read(reader, 2);
        grain->grain_scale_shift = av1_read(reader, 2);
        if (grain->num_cb_points) {
            grain->cb_mult = av1_read(reader, 8);
            grain->cb_luma_mult = av1_read(reader, 8);
            grain->cb_offset = av1_read(reader, 9);
        }
        if (grain->num_cr_points) {
            grain->cr_mult = av1_read(reader, 8);
            grain->cr_luma_mult = av1_read(reader, 8);
            grain->cr_offset = av1_read(reader, 9);
        }
        grain->flags.overlap_flag = av1_read(reader, 1);
        grain->flags.clip_to_restricted_range = av1_read(reader, 1);
    }
    grain->grain_seed = seed;
    frame->standard.pFilmGrain = grain;
    return !reader->invalid;
}

static int order_distance(unsigned left, unsigned right, unsigned bits) {
    const unsigned mask = (1u << bits) - 1;
    const unsigned difference = (left - right) & mask;
    return (int)difference - ((difference & (1u << (bits - 1))) ? (int)(mask + 1) : 0);
}

static void av1_skip_mode(struct av1_bits *reader, struct av1_frame *frame, unsigned bits) {
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    if (!standard->flags.reference_select) return;
    int earlier = 0, later = 0;
    unsigned forward = 0, backward = 0;
    for (unsigned name = 1; name <= STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int difference = order_distance(standard->OrderHints[name], standard->OrderHint, bits);
        if (difference < 0 && (!forward || difference > earlier)) {
            forward = name;
            earlier = difference;
        } else if (difference > 0 && (!backward || difference < later)) {
            backward = name;
            later = difference;
        }
    }
    if (!forward) return;
    if (!backward) {
        for (unsigned name = 1; name <= STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
            const int difference = order_distance(standard->OrderHints[name], standard->OrderHint, bits);
            if (difference < earlier && (!backward || difference > later)) {
                backward = name;
                later = difference;
            }
        }
    }
    if (!backward) return;
    standard->SkipModeFrame[0] = forward < backward ? forward : backward;
    standard->SkipModeFrame[1] = forward < backward ? backward : forward;
    standard->flags.skip_mode_present = av1_read(reader, 1);
}

static bool av1_frame_header(struct av1_bits *reader, struct av1_frame *frame, const struct garnet_vt_av1_parameters *parameters,
                             const struct garnet_vt_av1_dpb *state, VkExtent2D extent) {
    const StdVideoAV1SequenceHeader *sequence = &parameters->sequence;
    if (parameters->decoderModel || sequence->flags.frame_id_numbers_present_flag ||
        (sequence->flags.timing_info_present_flag && !parameters->timing.flags.equal_picture_interval)) return false;
    StdVideoDecodeAV1PictureInfo *standard = &frame->standard;
    const bool reduced = sequence->flags.reduced_still_picture_header;
    if (!reduced && av1_read(reader, 1)) return false;
    standard->frame_type = reduced ? STD_VIDEO_AV1_FRAME_TYPE_KEY : av1_read(reader, 2);
    if (!reduced && !av1_read(reader, 1)) return false;
    frame->key = standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_KEY;
    const bool intra = frame->key || standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_INTRA_ONLY;
    const bool switchFrame = standard->frame_type == STD_VIDEO_AV1_FRAME_TYPE_SWITCH;
    if (!frame->key && !state->initialized) return false;
    standard->flags.error_resilient_mode = frame->key || switchFrame || av1_read(reader, 1);
    standard->flags.disable_cdf_update = av1_read(reader, 1);
    standard->flags.allow_screen_content_tools = sequence->seq_force_screen_content_tools == STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS ?
        av1_read(reader, 1) : sequence->seq_force_screen_content_tools;
    if (standard->flags.allow_screen_content_tools)
        standard->flags.force_integer_mv = sequence->seq_force_integer_mv == STD_VIDEO_AV1_SELECT_INTEGER_MV ?
            av1_read(reader, 1) : sequence->seq_force_integer_mv;
    if (intra) standard->flags.force_integer_mv = 1;
    standard->flags.frame_size_override_flag = switchFrame || (!reduced && av1_read(reader, 1));
    const unsigned orderBits = sequence->flags.enable_order_hint ? sequence->order_hint_bits_minus_1 + 1u : 0;
    standard->OrderHint = av1_read(reader, orderBits);
    standard->primary_ref_frame = intra || standard->flags.error_resilient_mode ? STD_VIDEO_AV1_PRIMARY_REF_NONE : av1_read(reader, 3);
    standard->refresh_frame_flags = frame->key || switchFrame ? 255 : av1_read(reader, 8);
    if (!frame->key && standard->refresh_frame_flags == 255 && intra) return false;
    unsigned validSlots = 0;
    if (state->initialized && !frame->key) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            if (state->map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1 && state->slots[state->map[index]].valid) validSlots |= 1u << index;
        }
    }
    if ((!intra || standard->refresh_frame_flags != 255) && standard->flags.error_resilient_mode && orderBits) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            const unsigned hint = av1_read(reader, orderBits);
            if ((validSlots & (1u << index)) && state->slots[state->map[index]].info.OrderHint != hint) validSlots &= ~(1u << index);
        }
    }
    for (unsigned name = 0; name < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; ++name) frame->info.referenceNameSlotIndices[name] = -1;
    if (!intra) {
        if (orderBits && av1_read(reader, 1)) return false;
        for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
            const unsigned index = av1_read(reader, 3);
            if (!(validSlots & (1u << index))) return false;
            const unsigned slot = state->map[index];
            frame->info.referenceNameSlotIndices[name] = slot;
            standard->OrderHints[name + 1] = state->slots[slot].info.OrderHint;
            if (orderBits && order_distance(standard->OrderHints[name + 1], standard->OrderHint, orderBits) > 0)
                frame->reference.info.RefFrameSignBias |= 1u << (name + 1);
        }
        if (standard->flags.frame_size_override_flag && !standard->flags.error_resilient_mode) return false;
    }
    const unsigned upscaledWidth = (standard->flags.frame_size_override_flag ? av1_read(reader, sequence->frame_width_bits_minus_1 + 1u) :
        sequence->max_frame_width_minus_1) + 1;
    frame->height = (standard->flags.frame_size_override_flag ? av1_read(reader, sequence->frame_height_bits_minus_1 + 1u) :
        sequence->max_frame_height_minus_1) + 1;
    if (upscaledWidth != extent.width || frame->height != extent.height || upscaledWidth > 8192 || frame->height > 4352) return false;
    standard->flags.use_superres = sequence->flags.enable_superres && av1_read(reader, 1);
    standard->coded_denom = standard->flags.use_superres ? av1_read(reader, 3) : 0;
    const unsigned denom = standard->flags.use_superres ? 9u + standard->coded_denom : 8u;
    frame->width = (upscaledWidth * 8 + denom / 2) / denom;
    if ((standard->flags.render_and_frame_size_different = av1_read(reader, 1))) av1_read(reader, 32);
    if (intra) {
        standard->flags.allow_intrabc = standard->flags.allow_screen_content_tools && !standard->flags.use_superres && av1_read(reader, 1);
    } else {
        standard->flags.allow_high_precision_mv = !standard->flags.force_integer_mv && av1_read(reader, 1);
        standard->flags.is_filter_switchable = av1_read(reader, 1);
        standard->interpolation_filter = standard->flags.is_filter_switchable ? STD_VIDEO_AV1_INTERPOLATION_FILTER_SWITCHABLE : av1_read(reader, 2);
        standard->flags.is_motion_mode_switchable = av1_read(reader, 1);
        standard->flags.use_ref_frame_mvs = !standard->flags.error_resilient_mode && sequence->flags.enable_ref_frame_mvs && av1_read(reader, 1);
    }
    standard->flags.disable_frame_end_update_cdf = reduced || standard->flags.disable_cdf_update || av1_read(reader, 1);
    if (standard->primary_ref_frame != STD_VIDEO_AV1_PRIMARY_REF_NONE) {
        const struct garnet_vt_av1_reference *primary = &state->slots[frame->info.referenceNameSlotIndices[standard->primary_ref_frame]];
        frame->reference.segmentation = primary->segmentation;
        frame->reference.filter = primary->filter;
    } else {
        const int8_t defaults[] = {1, 0, 0, 0, -1, 0, -1, -1};
        memcpy(frame->reference.filter.loop_filter_ref_deltas, defaults, sizeof(defaults));
    }
    if (!av1_tiles(reader, frame, sequence->flags.use_128x128_superblock) || !av1_filters(reader, frame, parameters)) return false;
    standard->pTileInfo = &frame->tiles;
    standard->flags.reference_select = !intra && av1_read(reader, 1);
    if (!intra && orderBits) av1_skip_mode(reader, frame, orderBits);
    standard->flags.allow_warped_motion = !intra && !standard->flags.error_resilient_mode && sequence->flags.enable_warped_motion && av1_read(reader, 1);
    standard->flags.reduced_tx_set = av1_read(reader, 1);
    if (!intra) for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) if (av1_read(reader, 1)) return false;
    if (sequence->flags.film_grain_params_present && !av1_grain(reader, frame, state, validSlots)) return false;
    frame->validLogical = validSlots;
    frame->reference.info.flags.disable_frame_end_update_cdf = standard->flags.disable_frame_end_update_cdf;
    frame->reference.info.flags.segmentation_enabled = standard->flags.segmentation_enabled;
    frame->reference.info.frame_type = standard->frame_type;
    frame->reference.info.OrderHint = standard->OrderHint;
    memcpy(frame->reference.info.SavedOrderHints, standard->OrderHints, sizeof(standard->OrderHints));
    frame->reference.valid = true;
    return !reader->invalid;
}

static bool av1_tile_group(struct av1_frame *frame, const uint8_t *sample, size_t start, size_t end) {
    const unsigned total = frame->tiles.TileCols * frame->tiles.TileRows;
    struct av1_bits reader = { .data = sample + start, .bits = (end - start) * 8 };
    unsigned first = 0, last = total - 1;
    if (total > 1 && av1_read(&reader, 1)) {
        first = av1_read(&reader, frame->colBits + frame->rowBits);
        last = av1_read(&reader, frame->colBits + frame->rowBits);
    }
    if (reader.invalid || av1_read(&reader, (8 - reader.index % 8) % 8) || first != frame->tileCount || first > last || last >= total)
        return false;
    size_t cursor = start + reader.index / 8;
    if (reader.invalid || cursor >= end) return false;
    for (unsigned index = first; index <= last; ++index) {
        size_t bytes = end - cursor;
        if (index != last) {
            const unsigned prefix = frame->tiles.tile_size_bytes_minus_1 + 1;
            if (bytes <= prefix) return false;
            uint32_t encoded = 0;
            for (unsigned field = 0; field < prefix; ++field) encoded |= (uint32_t)sample[cursor++] << (field * 8);
            if (encoded >= end - cursor) return false;
            bytes = (size_t)encoded + 1;
        }
        if (!bytes) return false;
        frame->tileOffsets[index] = (uint32_t)cursor;
        frame->tileSizes[index] = (uint32_t)bytes;
        cursor += bytes;
    }
    frame->tileCount = last + 1;
    return cursor == end;
}

static bool av1_sample(struct av1_frame *frame, const struct garnet_vt_av1_parameters *parameters, const struct garnet_vt_av1_dpb *state,
                       const uint8_t *sample, size_t bytes, VkExtent2D extent) {
    bool haveHeader = false;
    for (size_t cursor = 0; cursor < bytes;) {
        const size_t start = cursor;
        const unsigned header = sample[cursor++];
        if ((header & 0x87u) != 2u) return false;
        uint64_t size = 0;
        for (unsigned shift = 0;; shift += 7) {
            if (cursor == bytes || shift == 56) return false;
            const unsigned value = sample[cursor++];
            size |= (uint64_t)(value & 127u) << shift;
            if (!(value & 128u)) break;
        }
        if (size > bytes - cursor) return false;
        const unsigned type = (header >> 3) & 15u;
        const size_t end = cursor + (size_t)size;
        if (type == 1) {
            if (haveHeader || size != parameters->sequenceBytes || memcmp(sample + cursor, parameters->sequencePayload, size)) return false;
        } else if (type == 3 || type == 6) {
            if (haveHeader || !size) return false;
            struct av1_bits reader = { .data = sample + cursor, .bits = (size_t)size * 8 };
            if (!av1_frame_header(&reader, frame, parameters, state, extent)) return false;
            frame->info.frameHeaderOffset = (uint32_t)start;
            if (type == 3 && av1_read(&reader, 1) != 1) return false;
            if (av1_read(&reader, (8 - reader.index % 8) % 8) || reader.invalid) return false;
            cursor += reader.index / 8;
            if (type == 6) {
                if (!av1_tile_group(frame, sample, cursor, end)) return false;
            } else if (cursor != end) return false;
            haveHeader = true;
        } else if (type == 4) {
            if (!haveHeader || !av1_tile_group(frame, sample, cursor, end)) return false;
        } else if (type != 2 && type != 5 && type != 15) {
            return false;
        }
        cursor = end;
    }
    return haveHeader && frame->tileCount == frame->tiles.TileCols * frame->tiles.TileRows;
}

VkResult garnet_vt_record_av1_decode(const struct garnet_video_device *device, const struct garnet_vt_session *session,
                                    const struct garnet_vt_av1_parameters *parameters, VkCommandBuffer commands,
                                    const struct garnet_vt_bitstream *bitstream, size_t bytes,
                                    const VkVideoPictureResourceInfoKHR *destination, const VkVideoPictureResourceInfoKHR *slots,
                                    const struct garnet_vt_av1_dpb *state, struct garnet_vt_av1_dpb *pending) {
    if (session->operation != VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkDeviceSize alignment = session->bitstreamSizeAlignment;
    if (!alignment || !bytes || bytes > bitstream->bytes || bytes > UINT32_MAX / 8 || !bitstream->mapping || !bitstream->buffer ||
        !destination->imageViewBinding || state == pending) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const VkDeviceSize padding = (alignment - bytes % alignment) % alignment;
    if (padding > bitstream->bytes - bytes) return VK_INCOMPLETE;
    struct av1_frame frame = {0};
    if (!av1_sample(&frame, parameters, state, bitstream->mapping, bytes, destination->codedExtent))
        return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    frame.info.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_PICTURE_INFO_KHR;
    frame.info.pStdPictureInfo = &frame.standard;
    frame.info.tileCount = frame.tileCount;
    frame.info.pTileOffsets = frame.tileOffsets;
    frame.info.pTileSizes = frame.tileSizes;

    unsigned used = 0, live = 0;
    const bool reset = !state->initialized || frame.key;
    if (!reset) {
        for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
            if (state->map[index] < STD_VIDEO_AV1_NUM_REF_FRAMES + 1 && state->slots[state->map[index]].valid) live |= 1u << state->map[index];
        }
    }
    for (unsigned name = 0; name < STD_VIDEO_AV1_REFS_PER_FRAME; ++name) {
        const int32_t index = frame.info.referenceNameSlotIndices[name];
        if (index >= 0) used |= 1u << index;
    }
    if (used & ~live) return VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
    const unsigned slot = (unsigned)__builtin_ctz(~live);
    if (!slots[slot].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
    struct garnet_vt_av1_dpb next = *state;
    next.initialized = true;
    next.slots[slot] = frame.reference;
    for (unsigned index = 0; index < STD_VIDEO_AV1_NUM_REF_FRAMES; ++index) {
        if (frame.standard.refresh_frame_flags & (1u << index)) next.map[index] = slot;
        else if (!(frame.validLogical & (1u << index))) next.map[index] = UINT8_MAX;
    }
    VkVideoDecodeAV1DpbSlotInfoKHR codecSlots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    VkVideoReferenceSlotInfoKHR referenceSlots[STD_VIDEO_AV1_NUM_REF_FRAMES + 1];
    unsigned boundCount = 0, activeCount = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned selected = pass ? live & ~used : used;
        while (selected) {
            const unsigned index = (unsigned)__builtin_ctz(selected);
            selected &= selected - 1;
            if (!slots[index].imageViewBinding) return VK_ERROR_VIDEO_PICTURE_LAYOUT_NOT_SUPPORTED_KHR;
            codecSlots[boundCount] = (VkVideoDecodeAV1DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR,
                .pStdReferenceInfo = &state->slots[index].info };
            referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
                .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)index, .pPictureResource = &slots[index] };
            ++boundCount;
        }
        if (!pass) activeCount = boundCount;
    }
    codecSlots[boundCount] = (VkVideoDecodeAV1DpbSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_AV1_DPB_SLOT_INFO_KHR,
        .pStdReferenceInfo = &next.slots[slot].info };
    const VkVideoReferenceSlotInfoKHR setup = { .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .pNext = &codecSlots[boundCount], .slotIndex = (int32_t)slot, .pPictureResource = &slots[slot] };
    referenceSlots[boundCount] = (VkVideoReferenceSlotInfoKHR){ .sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR,
        .slotIndex = -1, .pPictureResource = &slots[slot] };
    const VkVideoBeginCodingInfoKHR begin = { .sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR,
        .referenceSlotCount = boundCount + 1, .pReferenceSlots = referenceSlots };
    const VkVideoCodingControlInfoKHR control = { .sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR, .flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };
    const VkVideoDecodeInfoKHR decode = { .sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR, .pNext = &frame.info,
        .srcBuffer = bitstream->buffer, .srcBufferRange = bytes + padding, .dstPictureResource = *destination,
        .pSetupReferenceSlot = &setup, .referenceSlotCount = activeCount,
        .pReferenceSlots = activeCount ? referenceSlots : NULL };
    memset((uint8_t *)bitstream->mapping + bytes, 0, padding);
    const VkResult result = garnet_vt_record_picture(device, session, commands, &begin, reset ? &control : NULL, &decode, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) *pending = next;
    return result;
}
