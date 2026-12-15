/*
 * gm_render_compute_encode.c - Implementation of occlusion query pool,
 * Metal 4 Suspending/Resuming pass-chain lowering, render/compute/blit recording,
 * integrated WMMA dispatch hook, Private indirect dispatch, and NoCopy read-only guards.
 */
#include "gm_render_compute_encode.h"

/* ---- Occlusion Query Pool State Machine ---- */

void gm_occ_init(gm_occ_t *o, uint64_t result_buf_length) {
    if (!o) return;
    memset(o, 0, sizeof(*o));
    o->buf_length = result_buf_length;
    if (result_buf_length > GM_OCC_MAX_BYTES)
        o->dead = true;
}

bool gm_occ_set(gm_occ_t *o, gm_vis_mode_t mode, uint64_t offset) {
    if (!o || o->dead) return false;
    if (mode == GM_VIS_MODE_DISABLED) {
        o->mode = GM_VIS_MODE_DISABLED;
        o->query_open = false;
        return true;
    }
    if ((offset & 7ull) != 0ull || offset + 8ull > o->buf_length) {
        o->dead = true;
        return false;
    }
    if (o->update_count >= GM_OCC_MAX_UPDATES) {
        o->dead = true;
        return false;
    }
    o->mode = mode;
    o->cur_offset = offset;
    o->update_count++;
    return true;
}

bool gm_occ_on_draw(gm_occ_t *o, uint32_t *out_begin_query_idx) {
    if (out_begin_query_idx) *out_begin_query_idx = UINT32_MAX;
    if (!o || o->dead || o->mode == GM_VIS_MODE_DISABLED) return false;
    if (o->query_open) return true;
    if (o->used_queries >= GM_OCC_MAX_QUERIES) {
        o->dead = true;
        return false;
    }
    uint32_t qidx = o->used_queries++;
    o->slots[qidx] = (gm_occ_slot_t){
        .query_idx = qidx,
        .dst_offset = o->cur_offset,
        .mode = o->mode,
    };
    o->query_open = true;
    if (out_begin_query_idx) *out_begin_query_idx = qidx;
    return true;
}

bool gm_occ_end(gm_occ_t *o, uint32_t *out_end_query_idx) {
    if (out_end_query_idx) *out_end_query_idx = UINT32_MAX;
    if (!o || !o->query_open || o->used_queries == 0u) return false;
    o->query_open = false;
    if (out_end_query_idx) *out_end_query_idx = o->used_queries - 1u;
    return true;
}

void gm_occ_resolve(const gm_occ_t *o, const uint64_t *raw_counts,
                    uint64_t *out_buf_u64, size_t buf_u64_count) {
    if (!o || !raw_counts || !out_buf_u64 || buf_u64_count == 0u) return;
    for (uint32_t i = 0u; i < o->used_queries; ++i) {
        const gm_occ_slot_t *s = &o->slots[i];
        size_t word_idx = (size_t)(s->dst_offset >> 3u);
        if (word_idx >= buf_u64_count) continue;
        uint64_t v = raw_counts[s->query_idx];
        if (s->mode == GM_VIS_MODE_BOOLEAN) {
            if (v > 0ull) out_buf_u64[word_idx] = 1ull;
        } else if (s->mode == GM_VIS_MODE_COUNTING) {
            out_buf_u64[word_idx] += v;
        }
    }
}

/* ---- Metal 4 Suspending / Resuming Pass-Chain Lowering ---- */

bool gm_m4_lower_pass_chain(const gm_m4_pass_node_t *nodes, uint32_t count,
                            gm_m4_pass_lowered_t *out_lowered) {
    if (!nodes || !out_lowered || count == 0u) return false;

    bool in_chain = false;
    uint64_t chain_sig = 0ull;

    for (uint32_t i = 0u; i < count; ++i) {
        const gm_m4_pass_node_t *n = &nodes[i];
        bool is_resuming   = (n->role == GM_M4_PASS_RESUMING || n->role == GM_M4_PASS_BOTH);
        bool is_suspending = (n->role == GM_M4_PASS_SUSPENDING || n->role == GM_M4_PASS_BOTH);

        if (is_resuming) {
            if (!in_chain || n->pass_signature != chain_sig) return false;
        } else {
            if (in_chain) return false; /* Unclosed suspending chain before a new non-resuming pass */
            if (is_suspending) {
                in_chain = true;
                chain_sig = n->pass_signature;
            }
        }

        gm_m4_pass_lowered_t l;
        memset(&l, 0, sizeof(l));
        /* Resuming converts Clear/DontCare -> Load so prior suspended pass contents survive. */
        l.eff_load_op = is_resuming ? VK_ATTACHMENT_LOAD_OP_LOAD : n->load_op;
        /* Suspending converts DontCare -> Store and defers MSAA resolve until chain closes. */
        l.eff_store_op = is_suspending ? VK_ATTACHMENT_STORE_OP_STORE : n->store_op;
        l.emit_msaa_resolve = (!is_suspending) && n->has_msaa_resolve;

        if (is_suspending) l.vk_rendering_flags |= VK_RENDERING_SUSPENDING_BIT;
        if (is_resuming)   l.vk_rendering_flags |= VK_RENDERING_RESUMING_BIT;

        out_lowered[i] = l;
        if (in_chain && !is_suspending) {
            in_chain = false;
            chain_sig = 0ull;
        }
    }
    return !in_chain; /* Every suspending chain must close cleanly. */
}

/* ---- Render, Compute, and Blit Recording ---- */

bool gm_render_image_view_ready(VkResult create_rc, VkImageView view) {
    return create_rc == VK_SUCCESS && view != VK_NULL_HANDLE;
}

bool gm_render_validate_sample_positions(bool ext_supported,
                                         uint32_t supported_counts,
                                         uint32_t sample_count,
                                         uint32_t pos_count) {
    if (pos_count == 0u) return true;
    return ext_supported && sample_count > 0u && pos_count == sample_count &&
           pos_count <= 8u && (supported_counts & sample_count) != 0u;
}

bool gm_render_pass_begin_fail(gm_cb_state_t *cb, int err_code,
                               bool *drop_writes_out,
                               VkCommandBuffer *vk_cmd_out) {
    if (cb) gm_cb_fail(cb, err_code);
    if (drop_writes_out) *drop_writes_out = true;
    if (vk_cmd_out) *vk_cmd_out = VK_NULL_HANDLE;
    return true;
}

bool gm_render_should_emit_commands(bool ended, bool drop_writes,
                                    VkCommandBuffer vk_cmd) {
    return !ended && !drop_writes && vk_cmd != VK_NULL_HANDLE;
}

bool gm_render_should_emit_clear_only_pass(bool pass_started, bool in_pass,
                                           bool has_target, bool drop_writes,
                                           VkCommandBuffer vk_cmd) {
    return !pass_started && !in_pass && has_target &&
           gm_render_should_emit_commands(false, drop_writes, vk_cmd);
}

bool gm_render_validate_attachments(gm_cb_state_t *cb,
                                    const bool *color_ro, uint32_t color_count,
                                    bool depth_ro, bool stencil_ro) {
    if (depth_ro || stencil_ro) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    for (uint32_t i = 0u; i < color_count; ++i) {
        if (color_ro && color_ro[i]) {
            gm_cb_fail(cb, -EACCES);
            return false;
        }
    }
    return true;
}

bool gm_render_record_draw(gm_vk_device_t *vkd, gm_cb_state_t *cb,
                           gm_draw_cache_t *dc,
                           gm_stage_slots_t *vert_slots, gm_stage_slots_t *frag_slots,
                           uint32_t vert_write_mask, uint32_t frag_write_mask,
                           VkPipeline pipe, VkCommandBuffer cmd,
                           uint32_t vertex_count, uint32_t instance_count,
                           uint32_t first_vertex, uint32_t first_instance) {
    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) return false;
    if (gm_stage_has_readonly_write(vert_slots, vert_write_mask) ||
        gm_stage_has_readonly_write(frag_slots, frag_write_mask)) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    (void)gm_stage_sync_backing_gen(vert_slots, dc, GM_DIRTY_VSTAGE);
    (void)gm_stage_sync_backing_gen(frag_slots, dc, GM_DIRTY_FSTAGE);

    if (pipe != VK_NULL_HANDLE && dc && gm_draw_cache_bind_pipeline(dc, pipe) && vkd->vk.cmd_bind_pipeline)
        vkd->vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    if (vkd->vk.cmd_draw)
        vkd->vk.cmd_draw(cmd, vertex_count, instance_count, first_vertex, first_instance);
    cb->segment_work_mask |= GM_SEG_WORK_RENDER_DRAW;
    return true;
}

bool gm_compute_record_dispatch(gm_vk_device_t *vkd,
                                gm_pipeline_mgr_t *pmgr,
                                gm_cb_state_t *cb,
                                gm_compute_pso_fast_t *pso,
                                gm_stage_slots_t *slots,
                                uint32_t write_slot_mask,
                                const gm_wmma_dispatch_req_t *wmma_req,
                                VkPipeline wmma_pipe, VkPipelineLayout wmma_layout,
                                VkCommandBuffer cmd,
                                const uint32_t grid[3],
                                const uint32_t local[3],
                                uint32_t multi_region_flags,
                                bool *used_wmma_out) {
    if (used_wmma_out) *used_wmma_out = false;
    if (!vkd || !cb || !pso || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE)
        return false;

    if (gm_stage_has_readonly_write(slots, write_slot_mask)) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    (void)gm_stage_sync_backing_gen(slots, NULL, 0u);
    cb->segment_work_mask |= GM_SEG_WORK_COMPUTE;

    /* 1. Try native CoreML/MPS/MPSGraph WMMA dispatch hook first (fail-closed). */
    if (pmgr && wmma_req && pso->wmma.eligible &&
        wmma_pipe != VK_NULL_HANDLE && wmma_layout != VK_NULL_HANDLE) {
        if (gm_wmma_dispatch_hook(pmgr, pso, wmma_req, cmd, wmma_pipe, wmma_layout, NULL)) {
            if (used_wmma_out) *used_wmma_out = true;
            return true;
        }
    }

    /* 2. Standard translated compute pipeline via C11 specialization hash table. */
    gm_comp_spec_key_t sk = {
        .local = { local ? local[0] : 1u, local ? local[1] : 1u, local ? local[2] : 1u },
        .multi_region_flags = multi_region_flags,
    };
    VkPipeline pipe = gm_comp_spec_lookup(&pso->spec_table, &sk);
    if (pipe == VK_NULL_HANDLE) pipe = pso->base_pipeline;
    if (pipe == VK_NULL_HANDLE) return false;

    if (vkd->vk.cmd_bind_pipeline)
        vkd->vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (vkd->vk.cmd_dispatch && grid)
        vkd->vk.cmd_dispatch(cmd, grid[0], grid[1], grid[2]);
    return true;
}

bool gm_compute_record_indirect_dispatch(gm_vk_device_t *vkd,
                                         gm_cb_state_t *cb,
                                         VkCommandBuffer cmd,
                                         VkBuffer indirect_buf,
                                         uint64_t indirect_offset,
                                         uint64_t indirect_buf_len,
                                         bool is_private_storage) {
    (void)is_private_storage; /* Both Private and Shared/Managed indirect buffers work on GPU! */
    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) return false;
    if (indirect_buf == VK_NULL_HANDLE) return false;
    /* Metal 4 indirect threadgroup args are 3 x uint32 (12 bytes), 4-byte aligned. */
    if ((indirect_offset & 3ull) != 0ull || indirect_offset > indirect_buf_len ||
        12ull > indirect_buf_len - indirect_offset) {
        gm_cb_fail(cb, -EINVAL);
        return false;
    }
    cb->segment_work_mask |= GM_SEG_WORK_COMPUTE | GM_SEG_WORK_RENDER_INDIRECT;
    if (vkd->vk.cmd_dispatch_indirect)
        vkd->vk.cmd_dispatch_indirect(cmd, indirect_buf, indirect_offset);
    return true;
}

bool gm_blit_record_copy_buffer(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer src, uint64_t src_off, uint64_t src_len,
                                VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                bool dst_read_only, uint64_t copy_size) {
    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) return false;
    if (dst_read_only) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    if (src == VK_NULL_HANDLE || dst == VK_NULL_HANDLE || copy_size == 0ull) return false;
    if (src_off > src_len || copy_size > src_len - src_off) return false;
    if (dst_off > dst_len || copy_size > dst_len - dst_off) return false;

    VkBufferCopy region = { .srcOffset = src_off, .dstOffset = dst_off, .size = copy_size };
    if (vkd->vk.cmd_copy_buffer)
        vkd->vk.cmd_copy_buffer(cmd, src, dst, 1u, &region);
    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    return true;
}

bool gm_blit_record_fill_buffer_staged(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                       VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                       bool dst_read_only, uint64_t fill_size, uint8_t value,
                                       VkBuffer stg_buf, uint64_t stg_off) {
    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) return false;
    if (dst_read_only) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    if (dst == VK_NULL_HANDLE || fill_size == 0ull ||
        dst_off > dst_len || fill_size > dst_len - dst_off) return false;

    const uint64_t end = dst_off + fill_size;
    const uint64_t aligned_start = (dst_off + 3ull) & ~3ull;
    const uint64_t aligned_end   = end & ~3ull;
    const uint32_t pattern = (uint32_t)value | ((uint32_t)value << 8u) |
                             ((uint32_t)value << 16u) | ((uint32_t)value << 24u);

    if ((dst_off & 3ull) == 0ull && (fill_size & 3ull) == 0ull) {
        if (vkd->vk.cmd_fill_buffer)
            vkd->vk.cmd_fill_buffer(cmd, dst, dst_off, fill_size, pattern);
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
        return true;
    }

    /* Unaligned head/tail (< 4 B): require staging buffer so vkCmdFillBuffer never violates
     * VUID-vkCmdFillBuffer-dstOffset-00025 / size-00028. */
    if (stg_buf == VK_NULL_HANDLE) return false;

    if (aligned_start >= aligned_end) {
        /* Entire range has no 4-byte-aligned interior (<= 6 bytes total); copy directly from stg_buf. */
        VkBufferCopy reg = { .srcOffset = stg_off, .dstOffset = dst_off, .size = fill_size };
        if (vkd->vk.cmd_copy_buffer)
            vkd->vk.cmd_copy_buffer(cmd, stg_buf, dst, 1u, &reg);
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
        return true;
    }

    const uint64_t head_len = aligned_start - dst_off;
    const uint64_t mid_len  = aligned_end - aligned_start;
    const uint64_t tail_len = end - aligned_end;

    if (head_len > 0ull && vkd->vk.cmd_copy_buffer) {
        VkBufferCopy head = { .srcOffset = stg_off, .dstOffset = dst_off, .size = head_len };
        vkd->vk.cmd_copy_buffer(cmd, stg_buf, dst, 1u, &head);
    }
    if (mid_len > 0ull && vkd->vk.cmd_fill_buffer) {
        vkd->vk.cmd_fill_buffer(cmd, dst, aligned_start, mid_len, pattern);
    }
    if (tail_len > 0ull && vkd->vk.cmd_copy_buffer) {
        VkBufferCopy tail = { .srcOffset = stg_off, .dstOffset = aligned_end, .size = tail_len };
        vkd->vk.cmd_copy_buffer(cmd, stg_buf, dst, 1u, &tail);
    }
    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    return true;
}

bool gm_blit_record_fill_buffer(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                bool dst_read_only, uint64_t fill_size, uint8_t value) {
    return gm_blit_record_fill_buffer_staged(vkd, cb, cmd, dst, dst_off, dst_len,
                                             dst_read_only, fill_size, value,
                                             VK_NULL_HANDLE, 0ull);
}

bool gm_blit_record_tensor_copy(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer src, uint64_t src_base, uint64_t src_len,
                                VkBuffer dst, uint64_t dst_base, uint64_t dst_len,
                                bool dst_read_only,
                                uint32_t rank, const uint64_t *extents,
                                const uint64_t *src_strides, const uint64_t *dst_strides,
                                uint64_t elem_bytes, uint32_t *out_regions) {
    if (out_regions) *out_regions = 0u;
    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) return false;
    if (dst_read_only) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    if (rank == 0u || rank > 4u || !extents || !src_strides || !dst_strides || elem_bytes == 0ull)
        return false;

    /* Contiguous inner span copy along dimension 0; outer dims iterate linearly (rank <= 4). */
    uint64_t inner_bytes = extents[0] * elem_bytes;
    if (inner_bytes == 0ull || src_strides[0] != elem_bytes || dst_strides[0] != elem_bytes)
        return false;

    uint64_t outer_iters = 1ull;
    for (uint32_t d = 1u; d < rank; ++d) {
        if (extents[d] == 0ull || extents[d] > 4096ull) return false;
        outer_iters *= extents[d];
        if (outer_iters > 4096ull) return false;
    }

    VkBufferCopy batch[64];
    uint32_t batch_n = 0u;
    uint32_t emitted = 0u;
    for (uint64_t idx = 0ull; idx < outer_iters; ++idx) {
        uint64_t rem = idx;
        uint64_t soff = src_base;
        uint64_t doff = dst_base;
        for (uint32_t d = 1u; d < rank; ++d) {
            uint64_t coord = rem % extents[d];
            rem /= extents[d];
            soff += coord * src_strides[d];
            doff += coord * dst_strides[d];
        }
        if (soff > src_len || inner_bytes > src_len - soff ||
            doff > dst_len || inner_bytes > dst_len - doff) {
            gm_cb_fail(cb, -ERANGE);
            return false;
        }
        batch[batch_n++] = (VkBufferCopy){ .srcOffset = soff, .dstOffset = doff, .size = inner_bytes };
        emitted++;
        if (batch_n == 64u) {
            if (vkd->vk.cmd_copy_buffer)
                vkd->vk.cmd_copy_buffer(cmd, src, dst, batch_n, batch);
            batch_n = 0u;
        }
    }
    if (batch_n > 0u && vkd->vk.cmd_copy_buffer) {
        vkd->vk.cmd_copy_buffer(cmd, src, dst, batch_n, batch);
    }
    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    if (out_regions) *out_regions = emitted;
    return true;
}
