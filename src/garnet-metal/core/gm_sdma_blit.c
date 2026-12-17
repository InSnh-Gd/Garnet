/*
 * gm_sdma_blit.c - async SDMA 7.0 native blit/copy planner, multi-chunk
 * segmenter, and Vulkan transfer queue submission helper.
 */
#include "gm_sdma_blit.h"

static bool gm_sdma_ranges_overlap(uint64_t a_off, uint64_t b_off, uint64_t size) {
    /* Caller has already verified a_off + size and b_off + size do not overflow. */
    return !(a_off + size <= b_off || b_off + size <= a_off);
}

static uint64_t gm_sdma_effective_chunk_bytes(const gm_sdma_blit_caps_t *caps) {
    uint64_t c = (caps && caps->max_chunk_bytes > 0ull)
                     ? caps->max_chunk_bytes
                     : GM_SDMA_BLIT_CHUNK_MAX_BYTES;
    if (c < GM_SDMA_BLIT_CHUNK_MIN_BYTES) c = GM_SDMA_BLIT_CHUNK_MIN_BYTES;
    /* Keep chunk size a multiple of 4 bytes so every segment stays dword-aligned. */
    c &= ~(GM_SDMA_BLIT_ALIGN_BYTES - 1ull);
    if (c < GM_SDMA_BLIT_CHUNK_MIN_BYTES) c = GM_SDMA_BLIT_CHUNK_MIN_BYTES;
    return c;
}

gm_sdma_blit_caps_t gm_sdma_blit_caps_from_device(const gm_vk_device_t *vkd,
                                                  uint32_t sdma_ring_flags,
                                                  bool disabled_by_env) {
    gm_sdma_blit_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.sdma_ring_flags = sdma_ring_flags;
    caps.has_vk_transfer_queue = (vkd && vkd->ok && vkd->async_transfer_on &&
                                  vkd->transfer_q != VK_NULL_HANDLE &&
                                  vkd->transfer_qfi != vkd->gfx_qfi);
    caps.disabled_by_env = disabled_by_env;
    caps.async_min_bytes = GM_SDMA_BLIT_ASYNC_MIN_BYTES;
    caps.max_chunk_bytes = GM_SDMA_BLIT_CHUNK_MAX_BYTES;
    return caps;
}

gm_sdma_copy_plan_t gm_sdma_blit_plan_copy(const gm_sdma_blit_caps_t *caps,
                                           const gm_sdma_copy_req_t *req) {
    gm_sdma_copy_plan_t plan;
    memset(&plan, 0, sizeof(plan));

    if (!req) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->dst_read_only) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_DST_READ_ONLY;
        plan.err_code = -EACCES;
        return plan;
    }
    if (req->src == VK_NULL_HANDLE || req->dst == VK_NULL_HANDLE || req->copy_size == 0ull) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->src_off > req->src_len || req->copy_size > req->src_len - req->src_off ||
        req->dst_off > req->dst_len || req->copy_size > req->dst_len - req->dst_off) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }

    const uint64_t chunk_bytes = gm_sdma_effective_chunk_bytes(caps);
    const uint64_t min_bytes = (caps && caps->async_min_bytes > 0ull)
                                   ? caps->async_min_bytes
                                   : GM_SDMA_BLIT_ASYNC_MIN_BYTES;

    /* Overlapping self-copy cannot be split across independent SDMA packets. */
    if (req->src == req->dst && gm_sdma_ranges_overlap(req->src_off, req->dst_off, req->copy_size)) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_OVERLAP;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    /* Host-only non-GPU buffers stay on the inline fallback path. */
    if (req->src_host_only || req->dst_host_only) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_HOST_ONLY;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    /* SDMA 7.0 linear copies require 4-byte dword alignment on offsets and size. */
    if ((req->src_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (req->dst_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (req->copy_size & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_UNALIGNED;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    const bool async_enabled = caps && !caps->disabled_by_env &&
        (((caps->sdma_ring_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) != 0u) ||
         caps->has_vk_transfer_queue);
    if (!async_enabled) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_NO_ASYNC_ENGINE;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    if (req->copy_size < min_bytes) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_BELOW_THRESHOLD;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    plan.route = GM_SDMA_ROUTE_ASYNC_SDMA;
    plan.reason = GM_SDMA_REASON_OK;
    plan.err_code = 0;
    plan.chunk_bytes = chunk_bytes;
    plan.segment_count = (req->copy_size / chunk_bytes) +
                         ((req->copy_size % chunk_bytes) != 0ull ? 1ull : 0ull);
    return plan;
}

bool gm_sdma_blit_record_copy(gm_vk_device_t *vkd,
                              gm_cb_state_t *cb,
                              VkCommandBuffer cmd,
                              const gm_sdma_blit_caps_t *caps,
                              const gm_sdma_copy_req_t *req,
                              gm_sdma_async_chunk_fn async_fn,
                              void *async_ctx,
                              gm_sdma_blit_stats_t *stats_out,
                              gm_sdma_copy_plan_t *plan_out) {
    gm_sdma_copy_plan_t plan = gm_sdma_blit_plan_copy(caps, req);
    if (plan_out) *plan_out = plan;

    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) {
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }

    if (plan.route == GM_SDMA_ROUTE_REJECT) {
        if (plan.err_code == -EACCES || plan.err_code == -ERANGE) {
            gm_cb_fail(cb, plan.err_code);
        }
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }

    if (plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK) {
        bool ok = gm_blit_record_copy_buffer(vkd, cb, cmd,
                                             req->src, req->src_off, req->src_len,
                                             req->dst, req->dst_off, req->dst_len,
                                             req->dst_read_only, req->copy_size);
        if (stats_out) {
            if (ok) {
                stats_out->fallback_copies++;
                stats_out->fallback_bytes += req->copy_size;
            } else {
                stats_out->rejected_copies++;
            }
        }
        return ok;
    }

    /* GM_SDMA_ROUTE_ASYNC_SDMA: emit exact <= chunk_bytes segments with zero 1 MiB cap. */
    uint64_t done = 0ull;
    uint64_t seg_idx = 0ull;

    if (async_fn) {
        while (done < req->copy_size) {
            uint64_t rem = req->copy_size - done;
            uint64_t seg_sz = (rem > plan.chunk_bytes) ? plan.chunk_bytes : rem;
            int rc = async_fn(async_ctx,
                              req->src, req->src_off + done,
                              req->dst, req->dst_off + done,
                              seg_sz, seg_idx, plan.segment_count);
            if (rc != 0) {
                /* Safe fallback for any remaining bytes if async ring submission declines. */
                bool fb_ok = gm_blit_record_copy_buffer(vkd, cb, cmd,
                                                        req->src, req->src_off + done, req->src_len,
                                                        req->dst, req->dst_off + done, req->dst_len,
                                                        req->dst_read_only, rem);
                if (stats_out) {
                    if (done > 0ull) {
                        stats_out->async_bytes += done;
                        stats_out->async_segments += seg_idx;
                    }
                    if (fb_ok) {
                        stats_out->fallback_copies++;
                        stats_out->fallback_bytes += rem;
                    } else {
                        stats_out->rejected_copies++;
                    }
                }
                return fb_ok;
            }
            done += seg_sz;
            seg_idx++;
        }
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    } else {
        VkBufferCopy batch[GM_SDMA_BLIT_REGION_BATCH];
        while (done < req->copy_size) {
            uint32_t n = 0u;
            while (done < req->copy_size && n < GM_SDMA_BLIT_REGION_BATCH) {
                uint64_t rem = req->copy_size - done;
                uint64_t seg_sz = (rem > plan.chunk_bytes) ? plan.chunk_bytes : rem;
                batch[n++] = (VkBufferCopy){
                    .srcOffset = req->src_off + done,
                    .dstOffset = req->dst_off + done,
                    .size      = seg_sz,
                };
                done += seg_sz;
                seg_idx++;
            }
            if (n > 0u && vkd->vk.cmd_copy_buffer) {
                vkd->vk.cmd_copy_buffer(cmd, req->src, req->dst, n, batch);
            }
        }
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    }

    if (stats_out) {
        stats_out->async_copies++;
        stats_out->async_bytes += req->copy_size;
        stats_out->async_segments += seg_idx;
    }
    return true;
}

VkResult gm_sdma_blit_submit_transfer(gm_vk_device_t *vkd,
                                      VkCommandBuffer transfer_cmd,
                                      VkSemaphore wait_sem, uint64_t wait_val,
                                      VkSemaphore signal_sem, uint64_t signal_val,
                                      VkFence fence) {
    if (!vkd || !vkd->ok || transfer_cmd == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_is_quarantined(vkd))
        return gm_vk_fault_code(vkd);
    if (!vkd->vk.queue_submit)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool use_xfer = vkd->async_transfer_on && vkd->transfer_q != VK_NULL_HANDLE;
    VkQueue q = use_xfer ? vkd->transfer_q : vkd->gfx_q;
    gm_mutex_t *mu = use_xfer ? &vkd->transfer_q_mu : &vkd->queue_mu;
    if (q == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount   = (wait_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pWaitSemaphoreValues      = (wait_sem != VK_NULL_HANDLE) ? &wait_val : NULL,
        .signalSemaphoreValueCount = (signal_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphoreValues    = (signal_sem != VK_NULL_HANDLE) ? &signal_val : NULL,
    };
    const bool use_timeline = (wait_sem != VK_NULL_HANDLE && wait_val > 0ull) ||
                              (signal_sem != VK_NULL_HANDLE && signal_val > 0ull);
    if (use_timeline && !vkd->feats.timeline_semaphore)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    VkSubmitInfo si = {
        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext                = use_timeline ? &tsi : NULL,
        .waitSemaphoreCount   = (wait_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pWaitSemaphores      = (wait_sem != VK_NULL_HANDLE) ? &wait_sem : NULL,
        .pWaitDstStageMask    = (wait_sem != VK_NULL_HANDLE) ? &wait_stage : NULL,
        .commandBufferCount   = 1u,
        .pCommandBuffers      = &transfer_cmd,
        .signalSemaphoreCount = (signal_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphores    = (signal_sem != VK_NULL_HANDLE) ? &signal_sem : NULL,
    };

    gm_mutex_lock(mu);
    VkResult r = vkd->vk.queue_submit(q, 1u, &si, fence);
    gm_mutex_unlock(mu);

    if (r == VK_ERROR_DEVICE_LOST) {
        gm_vk_quarantine(vkd, r);
    }
    return r;
}

gm_buf_tex_copy_plan_t gm_buf_tex_plan_copy(const gm_buf_tex_copy_req_t *req) {
    gm_buf_tex_copy_plan_t plan;
    memset(&plan, 0, sizeof(plan));

    if (!req || req->buf == VK_NULL_HANDLE || req->img == VK_NULL_HANDLE ||
        req->ext_w == 0u || req->ext_h == 0u || req->ext_d == 0u) {
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->buf_vk_base > UINT64_MAX - req->buf_mtl_off) {
        plan.err_code = -ERANGE;
        return plan;
    }

    const VkImageAspectFlags copy_aspect =
        gm_tex_blit_copy_aspect(req->tex_mtl_fmt, req->fmt_copy_aspect, req->blit_options);
    const uint32_t copy_bpp = gm_tex_copy_bpp(req->vk_fmt, req->fmt_bpp, copy_aspect);
    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    const bool is_ds = req->is_depth_stencil ||
                       ((copy_aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u);

    const uint64_t block_cols = ((uint64_t)req->ext_w + (uint64_t)bd - 1ull) / (uint64_t)bd;
    const uint64_t block_rows = ((uint64_t)req->ext_h + (uint64_t)bd - 1ull) / (uint64_t)bd;
    if (copy_bpp == 0u || block_cols == 0ull || block_rows == 0ull ||
        block_cols > UINT64_MAX / (uint64_t)copy_bpp) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t tight_row = block_cols * (uint64_t)copy_bpp;

    uint32_t buf_row_len = 0u;
    if (req->bytes_per_row != 0ull) {
        if (req->bytes_per_row < tight_row) {
            plan.err_code = -ERANGE;
            return plan;
        }
        if (is_ds && (req->bytes_per_row % (uint64_t)copy_bpp) != 0ull) {
            plan.err_code = -EINVAL;
            return plan;
        }
        const uint64_t row_blocks = req->bytes_per_row / (uint64_t)copy_bpp;
        if (row_blocks > (uint64_t)UINT32_MAX / (uint64_t)bd) {
            plan.err_code = -ERANGE;
            return plan;
        }
        buf_row_len = (uint32_t)(row_blocks * (uint64_t)bd);
    }
    const uint64_t eff_bpr = req->bytes_per_row ? req->bytes_per_row : tight_row;
    if (eff_bpr > UINT64_MAX / block_rows) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t tight_img = eff_bpr * block_rows;

    const bool multi_depth = req->is_3d && req->ext_d > 1u;
    uint32_t buf_img_h = 0u;
    if (multi_depth && req->bytes_per_image != 0ull) {
        if (req->bytes_per_image < tight_img) {
            plan.err_code = -ERANGE;
            return plan;
        }
        if (is_ds && (req->bytes_per_image % eff_bpr) != 0ull) {
            plan.err_code = -EINVAL;
            return plan;
        }
        if (eff_bpr != 0ull) {
            const uint64_t img_blocks = req->bytes_per_image / eff_bpr;
            if (img_blocks > (uint64_t)UINT32_MAX / (uint64_t)bd) {
                plan.err_code = -ERANGE;
                return plan;
            }
            buf_img_h = (uint32_t)(img_blocks * (uint64_t)bd);
        }
    }
    const uint64_t eff_bpi = (multi_depth && req->bytes_per_image != 0ull)
                                 ? req->bytes_per_image
                                 : tight_img;

    const uint64_t last_slice_off = (block_rows - 1ull) * eff_bpr;
    if (last_slice_off > UINT64_MAX - tight_row) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t last_slice_bytes = last_slice_off + tight_row;
    const uint64_t depth_minus_one = (uint64_t)req->ext_d - 1ull;
    if (depth_minus_one > 0ull && eff_bpi > UINT64_MAX / depth_minus_one) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t prior_slices = depth_minus_one * eff_bpi;
    if (prior_slices > UINT64_MAX - last_slice_bytes) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t span_bytes = prior_slices + last_slice_bytes;

    if (tight_row > UINT64_MAX / block_rows) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t tight_slice = tight_row * block_rows;
    if (tight_slice > UINT64_MAX / (uint64_t)req->ext_d) {
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t tight_total = tight_slice * (uint64_t)req->ext_d;

    if (req->buf_mtl_off > req->buf_mtl_len ||
        span_bytes > req->buf_mtl_len - req->buf_mtl_off) {
        plan.err_code = -ERANGE;
        return plan;
    }

    const uint64_t total_off = req->buf_vk_base + req->buf_mtl_off;
    /* VUID-vkCmdCopy{BufferToImage,ImageToBuffer}-bufferOffset-07978 requires 4-byte
     * alignment on the total Vulkan bufferOffset for depth/stencil formats. */
    const bool needs_staging = is_ds && ((total_off & 3ull) != 0ull);
    uint64_t scratch_bytes = 0ull;
    if (needs_staging) {
        const uint64_t raw_scratch =
            (req->dir == GM_BUF_TEX_DIR_BUF_TO_TEX) ? span_bytes : tight_total;
        if (raw_scratch == 0ull || raw_scratch > UINT64_MAX - 3ull) {
            plan.err_code = -ERANGE;
            return plan;
        }
        scratch_bytes = (raw_scratch + 3ull) & ~3ull;
    }

    plan.valid               = true;
    plan.err_code            = 0;
    plan.needs_staging       = needs_staging;
    plan.tight_layout        = (eff_bpr == tight_row) && (!multi_depth || eff_bpi == tight_img);
    plan.copy_aspect         = copy_aspect;
    plan.copy_bpp            = copy_bpp;
    plan.buffer_row_length   = buf_row_len;
    plan.buffer_image_height = buf_img_h;
    plan.total_buf_off       = total_off;
    plan.tight_row_bytes     = tight_row;
    plan.eff_bpr             = eff_bpr;
    plan.eff_bpi             = eff_bpi;
    plan.block_rows          = block_rows;
    plan.span_bytes          = span_bytes;
    plan.tight_total_bytes   = tight_total;
    plan.scratch_bytes       = scratch_bytes;
    return plan;
}

bool gm_buf_tex_record_copy(gm_vk_device_t *vkd,
                            gm_cb_state_t *cb,
                            VkCommandBuffer cmd,
                            const gm_buf_tex_copy_req_t *req,
                            gm_buf_tex_scratch_alloc_fn scratch_alloc,
                            void *scratch_ctx,
                            gm_buf_tex_copy_plan_t *plan_out) {
    gm_buf_tex_copy_plan_t plan = gm_buf_tex_plan_copy(req);
    if (plan_out) *plan_out = plan;

    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) {
        return false;
    }
    if (!plan.valid) {
        if (plan.err_code != 0) gm_cb_fail(cb, plan.err_code);
        return false;
    }

    VkBufferImageCopy bic = {
        .bufferOffset      = plan.total_buf_off,
        .bufferRowLength   = plan.buffer_row_length,
        .bufferImageHeight = plan.buffer_image_height,
        .imageSubresource  = {
            .aspectMask     = plan.copy_aspect,
            .mipLevel       = req->mip_level,
            .baseArrayLayer = req->base_layer,
            .layerCount     = 1u,
        },
        .imageOffset = { req->ox, req->oy, req->oz },
        .imageExtent = { req->ext_w, req->ext_h, req->ext_d },
    };

    if (!plan.needs_staging) {
        if (req->dir == GM_BUF_TEX_DIR_BUF_TO_TEX) {
            if (!vkd->vk.cmd_copy_buffer_to_image) {
                gm_cb_fail(cb, -ENOSYS);
                return false;
            }
            vkd->vk.cmd_copy_buffer_to_image(cmd, req->buf, req->img, req->img_layout, 1u, &bic);
        } else {
            if (!vkd->vk.cmd_copy_image_to_buffer) {
                gm_cb_fail(cb, -ENOSYS);
                return false;
            }
            vkd->vk.cmd_copy_image_to_buffer(cmd, req->img, req->img_layout, req->buf, 1u, &bic);
        }
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
        return true;
    }

    if (!vkd->vk.cmd_copy_buffer || !vkd->vk.cmd_pipeline_barrier ||
        (req->dir == GM_BUF_TEX_DIR_BUF_TO_TEX && !vkd->vk.cmd_copy_buffer_to_image) ||
        (req->dir == GM_BUF_TEX_DIR_TEX_TO_BUF && !vkd->vk.cmd_copy_image_to_buffer)) {
        gm_cb_fail(cb, -ENOSYS);
        return false;
    }

    VkBuffer scratch_buf = VK_NULL_HANDLE;
    uint64_t scratch_off = 0ull;
    if (!scratch_alloc ||
        !scratch_alloc(scratch_ctx, plan.scratch_bytes, &scratch_buf, &scratch_off) ||
        scratch_buf == VK_NULL_HANDLE || (scratch_off & 3ull) != 0ull) {
        gm_cb_fail(cb, -ENOMEM);
        return false;
    }

    const VkMemoryBarrier mb = {
        .sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };

    if (req->dir == GM_BUF_TEX_DIR_BUF_TO_TEX) {
        const VkBufferCopy bc = {
            .srcOffset = plan.total_buf_off,
            .dstOffset = scratch_off,
            .size      = plan.span_bytes,
        };
        vkd->vk.cmd_copy_buffer(cmd, req->buf, scratch_buf, 1u, &bc);
        vkd->vk.cmd_pipeline_barrier(cmd,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 1u, &mb, 0u, NULL, 0u, NULL);
        bic.bufferOffset = scratch_off;
        vkd->vk.cmd_copy_buffer_to_image(cmd, scratch_buf, req->img, req->img_layout, 1u, &bic);
    } else {
        bic.bufferOffset = scratch_off;
        bic.bufferRowLength = 0u;
        bic.bufferImageHeight = 0u;
        vkd->vk.cmd_copy_image_to_buffer(cmd, req->img, req->img_layout, scratch_buf, 1u, &bic);
        vkd->vk.cmd_pipeline_barrier(cmd,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 1u, &mb, 0u, NULL, 0u, NULL);
        if (plan.tight_layout) {
            const VkBufferCopy bc = {
                .srcOffset = scratch_off,
                .dstOffset = plan.total_buf_off,
                .size      = plan.tight_total_bytes,
            };
            vkd->vk.cmd_copy_buffer(cmd, scratch_buf, req->buf, 1u, &bc);
        } else {
            /* Copy row-by-row from tightly packed scratch so inter-row padding in dst is preserved. */
            VkBufferCopy batch[GM_SDMA_BLIT_REGION_BATCH];
            uint32_t n = 0u;
            uint64_t s_off = scratch_off;
            for (uint32_t z = 0u; z < req->ext_d; ++z) {
                const uint64_t slice_dst = plan.total_buf_off + (uint64_t)z * plan.eff_bpi;
                for (uint64_t y = 0ull; y < plan.block_rows; ++y) {
                    batch[n++] = (VkBufferCopy){
                        .srcOffset = s_off,
                        .dstOffset = slice_dst + y * plan.eff_bpr,
                        .size      = plan.tight_row_bytes,
                    };
                    s_off += plan.tight_row_bytes;
                    if (n == GM_SDMA_BLIT_REGION_BATCH) {
                        vkd->vk.cmd_copy_buffer(cmd, scratch_buf, req->buf, n, batch);
                        n = 0u;
                    }
                }
            }
            if (n > 0u) {
                vkd->vk.cmd_copy_buffer(cmd, scratch_buf, req->buf, n, batch);
            }
        }
    }

    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    return true;
}
