/*
 * gm_binding_encode.c - Implementation of ABI v4 stage packing, Set-1
 * fence-gated bindless heap recycling, draw-state & backing_gen dedupe cache,
 * continuation LOAD_OP suppression, and read-only NoCopy checks.
 */
#include "gm_binding_encode.h"

void gm_draw_cache_reset(gm_draw_cache_t *dc) {
    if (!dc) return;
    memset(dc, 0, sizeof(*dc));
    dc->dirty = GM_DIRTY_ALL;
}

bool gm_draw_cache_bind_pipeline(gm_draw_cache_t *dc, VkPipeline pipe) {
    if (pipe == VK_NULL_HANDLE) return false;
    if (!dc) return true;
    if (!(dc->dirty & GM_DIRTY_PIPE) && dc->bound_pipe == pipe) return false;
    dc->bound_pipe = pipe;
    dc->dirty &= ~GM_DIRTY_PIPE;
    dc->push_valid = false;
    return true;
}

bool gm_draw_cache_bind_vb(gm_draw_cache_t *dc, uint32_t slot, uintptr_t id,
                           uint64_t off, uint32_t backing_gen) {
    if (!dc || slot >= GM_STAGE_MAX_BUFS) return true;
    if (dc->dirty & GM_DIRTY_VB) {
        dc->vb_mask = 0u;
        dc->dirty &= ~GM_DIRTY_VB;
    }
    uint32_t bit = (1u << slot);
    if ((dc->vb_mask & bit) &&
        dc->vb_id[slot] == id && dc->vb_off[slot] == off &&
        dc->vb_gen[slot] == backing_gen) {
        return false;
    }
    dc->vb_id[slot] = id;
    dc->vb_off[slot] = off;
    dc->vb_gen[slot] = backing_gen;
    dc->vb_mask |= bit;
    return true;
}

bool gm_draw_cache_bind_ib(gm_draw_cache_t *dc, VkBuffer ib, uint64_t off,
                           uint32_t backing_gen, VkIndexType itype) {
    if (!dc) return true;
    if (!(dc->dirty & GM_DIRTY_IB) && dc->bound_ib == ib &&
        dc->bound_ib_off == off && dc->bound_ib_gen == backing_gen &&
        dc->bound_ib_type == itype) {
        return false;
    }
    dc->bound_ib = ib;
    dc->bound_ib_off = off;
    dc->bound_ib_gen = backing_gen;
    dc->bound_ib_type = itype;
    dc->dirty &= ~GM_DIRTY_IB;
    return true;
}

bool gm_draw_cache_push_constants_changed(gm_draw_cache_t *dc,
                                          VkShaderStageFlags stages,
                                          const void *data, uint32_t size) {
    if (!dc || !data || size == 0u || size > GM_MAX_PUSH_BYTES) return true;
    if (dc->push_valid && dc->last_push_stages == stages &&
        dc->last_push_size == size &&
        memcmp(dc->last_push, data, size) == 0) {
        return false;
    }
    memcpy(dc->last_push, data, size);
    dc->last_push_size = size;
    dc->last_push_stages = stages;
    dc->push_valid = true;
    return true;
}

bool gm_stage_sync_backing_gen(gm_stage_slots_t *st, gm_draw_cache_t *dc, uint32_t dirty_bit) {
    if (!st) return false;
    bool changed = false;
    uint32_t mask = st->buf_mask;
    while (mask) {
        uint32_t slot = (uint32_t)__builtin_ctz(mask);
        mask &= (mask - 1u);
        gm_buf_slot_t *s = &st->bufs[slot];
        if (!s->managed) continue;
        uint32_t live_gen = atomic_load_explicit(&s->managed->backing_gen, memory_order_acquire);
        if (s->backing_gen != live_gen) {
            s->backing_gen = live_gen;
            s->vk_buf = s->managed->active_buf;
            s->gpu_va = gm_managed_internal_va(s->managed);
            changed = true;
            if (dc) {
                dc->dirty |= dirty_bit | GM_DIRTY_VB | GM_DIRTY_IB;
                dc->push_valid = false;
            }
        }
    }
    return changed;
}

bool gm_stage_has_readonly_write(const gm_stage_slots_t *st, uint32_t write_slot_mask) {
    if (!st) return false;
    uint32_t mask = st->buf_mask & write_slot_mask;
    while (mask) {
        uint32_t slot = (uint32_t)__builtin_ctz(mask);
        mask &= (mask - 1u);
        if (st->bufs[slot].read_only) return true;
    }
    return false;
}

VkAttachmentLoadOp gm_continuation_load_op(bool has_aspect, VkAttachmentLoadOp requested) {
    if (!has_aspect) return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    return requested;
}

bool gm_storage_buf_rebase(uint64_t vk_base, uint64_t bind_offset, uint64_t buf_len,
                           uint64_t min_align, uint64_t max_range,
                           gm_storage_buf_rebase_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (buf_len == 0ull || bind_offset >= buf_len) {
        out->use_null_page = true;
        return true;
    }
    if (bind_offset > UINT64_MAX - vk_base) return false;
    uint64_t align = min_align < 16ull ? 16ull : min_align;
    if ((align & (align - 1ull)) != 0ull) {
        uint64_t p = 16ull;
        while (p < align && p < (UINT64_C(1) << 30)) p <<= 1;
        align = p;
    }
    const uint64_t abs_off = vk_base + bind_offset;
    const uint64_t aligned_off = abs_off & ~(align - 1ull);
    const uint64_t bias = abs_off - aligned_off;
    if (bias > UINT32_MAX) return false;
    const uint64_t rem = buf_len - bind_offset;
    if (bias > UINT64_MAX - rem) return false;
    uint64_t range = rem + bias;
    if (max_range > 0ull && range > max_range) range = max_range;
    out->desc_vk_offset = aligned_off;
    out->desc_range = range;
    out->bias_bytes = (uint32_t)bias;
    out->needs_staging = (aligned_off < vk_base);
    return true;
}

bool gm_resolve_safe_buf_binding(uint64_t gpu_va, uint64_t offset, uint64_t length,
                                 uint64_t zero_addr,
                                 uint64_t *out_va, uint64_t *out_off,
                                 uint64_t *out_len, uint32_t *out_residual) {
    if (!out_va || !out_off || !out_len || !out_residual) return false;
    const bool is_null_or_oob = (gpu_va == 0ull) || (length > 0ull && offset >= length);
    if (is_null_or_oob) {
        *out_va = zero_addr;
        *out_off = 0ull;
        *out_len = 0ull;
        *out_residual = 0u;
        return false;
    }
    *out_va = gpu_va;
    *out_off = offset;
    *out_len = length;
    *out_residual = (uint32_t)(offset & 0xFFFFFFFFu);
    return true;
}

void gm_pack_v4_stage_inputs(const gm_stage_slots_t *st,
                             uint64_t zero_addr,
                             uint64_t arg_table_addr,
                             uint64_t private_arena_addr,
                             rdna4x_v4_stage_inputs_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->zero_addr = zero_addr;
    out->arg_table_addr = arg_table_addr;
    out->private_arena_addr = private_arena_addr;
    if (!st) return;

    uint32_t bmask = st->buf_mask;
    while (bmask) {
        uint32_t i = (uint32_t)__builtin_ctz(bmask);
        bmask &= (bmask - 1u);
        const gm_buf_slot_t *s = &st->bufs[i];
        /* Use internal non-pinning VA accessor for managed buffers; route null/OOB bindings
         * onto zero_addr so shader storage reads cannot trigger UTCL2 page faults. */
        const uint64_t raw_va = s->managed ? gm_managed_internal_va(s->managed) : s->gpu_va;
        (void)gm_resolve_safe_buf_binding(raw_va, s->offset, s->length, zero_addr,
                                          &out->buf_gpu_addr[i],
                                          &out->buf_bind_offset[i],
                                          &out->buf_length[i],
                                          &out->buf_desc_residual[i]);
    }

    uint64_t tlo = st->tex_mask_lo;
    while (tlo) {
        uint32_t i = (uint32_t)__builtin_ctzll(tlo);
        tlo &= (tlo - 1ull);
        out->tex_res_id[i] = st->tex_res_ids[i];
        out->tex_levels[i] = st->tex_meta[i].levels;
        out->tex_level_base[i] = st->tex_meta[i].level_base;
        out->tex_int_channels[i] = st->tex_meta[i].int_channels;
        out->tex_bicubic[i] = st->tex_meta[i].bicubic;
    }
    uint64_t thi = st->tex_mask_hi;
    while (thi) {
        uint32_t i = (uint32_t)__builtin_ctzll(thi);
        thi &= (thi - 1ull);
        uint32_t idx = 64u + i;
        out->tex_res_id[idx] = st->tex_res_ids[idx];
        out->tex_levels[idx] = st->tex_meta[idx].levels;
        out->tex_level_base[idx] = st->tex_meta[idx].level_base;
        out->tex_int_channels[idx] = st->tex_meta[idx].int_channels;
        out->tex_bicubic[idx] = st->tex_meta[idx].bicubic;
    }

    uint32_t smask = st->samp_mask;
    while (smask) {
        uint32_t i = (uint32_t)__builtin_ctz(smask);
        smask &= (smask - 1u);
        out->samp_res_id[i] = st->samp_res_ids[i];
    }
}

void gm_res_track_init(gm_res_track_list_t *l) {
    if (!l) return;
    memset(l, 0, sizeof(*l));
}

void gm_res_track_destroy(gm_res_track_list_t *l) {
    if (!l) return;
    free(l->heap_ids);
    memset(l, 0, sizeof(*l));
}

bool gm_res_track_contains(const gm_res_track_list_t *l, uintptr_t id) {
    if (!l || !id) return false;
    const uintptr_t *arr = l->heap_ids ? l->heap_ids : l->inline_ids;
    for (uint32_t i = 0u; i < l->count; ++i) {
        if (arr[i] == id) return true;
    }
    return false;
}

bool gm_res_track_add(gm_res_track_list_t *l, uintptr_t id) {
    if (!l || !id) return false;
    if (gm_res_track_contains(l, id)) return true;
    if (!l->heap_ids && l->count < GM_INLINE_TRACK_CAP) {
        l->inline_ids[l->count++] = id;
        return true;
    }
    if (!l->heap_ids) {
        uint32_t cap = GM_INLINE_TRACK_CAP * 2u;
        uintptr_t *h = (uintptr_t *)malloc(cap * sizeof(*h));
        if (!h) return false;
        memcpy(h, l->inline_ids, l->count * sizeof(*h));
        l->heap_ids = h;
        l->heap_cap = cap;
    } else if (l->count == l->heap_cap) {
        uint32_t cap = l->heap_cap * 2u;
        uintptr_t *h = (uintptr_t *)realloc(l->heap_ids, cap * sizeof(*h));
        if (!h) return false;
        l->heap_ids = h;
        l->heap_cap = cap;
    }
    l->heap_ids[l->count++] = id;
    return true;
}

/* ---- Fence-Gated Set-1 Bindless Heap Table ---- */

int gm_bindless_heap_init(gm_bindless_heap_t *h, uint32_t capacity) {
    if (!h) return -EINVAL;
    memset(h, 0, sizeof(*h));
    gm_fast_mutex_init(&h->mu, GM_LOCK_RANK_POOL, "bindless_mu");
    return rdna4x_v4_slot_alloc_init(&h->alloc, capacity);
}

void gm_bindless_heap_destroy(gm_bindless_heap_t *h) {
    if (!h) return;
    gm_fast_mutex_lock(&h->mu);
    free(h->retired);
    h->retired = NULL;
    h->nretired = 0u;
    h->retire_cap = 0u;
    rdna4x_v4_slot_alloc_destroy(&h->alloc);
    gm_fast_mutex_unlock(&h->mu);
    gm_fast_mutex_destroy(&h->mu);
}

static uint64_t gm_bindless_effective_completed_locked(const gm_bindless_heap_t *h,
                                                       uint64_t completed_serial) {
    if (!h || !h->gate_submitted || !h->gate_active_encode || !h->gate_abandoned_wm) {
        return completed_serial;
    }
    const uint64_t sub1 = atomic_load_explicit(h->gate_submitted, memory_order_seq_cst);
    const uint32_t enc  = atomic_load_explicit(h->gate_active_encode, memory_order_seq_cst);
    const uint64_t sub2 = atomic_load_explicit(h->gate_submitted, memory_order_seq_cst);
    if (enc == 0u && sub1 == sub2 && completed_serial >= sub2) {
        const uint64_t wm = atomic_load_explicit(h->gate_abandoned_wm, memory_order_seq_cst);
        if (wm > completed_serial) return wm;
    }
    return completed_serial;
}

static uint32_t gm_bindless_reap_locked(gm_bindless_heap_t *h, uint64_t completed_serial) {
    const uint64_t limit = gm_bindless_effective_completed_locked(h, completed_serial);
    uint32_t reaped = 0u;
    size_t keep = 0u;
    for (size_t i = 0u; i < h->nretired; ++i) {
        if (h->retired[i].retire_serial <= limit) {
            rdna4x_v4_slot_alloc_give(&h->alloc, h->retired[i].slot);
            reaped++;
        } else {
            h->retired[keep++] = h->retired[i];
        }
    }
    h->nretired = keep;
    return reaped;
}

void gm_bindless_heap_set_encode_gate(gm_bindless_heap_t *h,
                                      const _Atomic uint64_t *submitted_serial,
                                      const _Atomic uint32_t *active_encode_cbs,
                                      const _Atomic uint64_t *abandoned_watermark) {
    if (!h) return;
    gm_fast_mutex_lock(&h->mu);
    h->gate_submitted = submitted_serial;
    h->gate_active_encode = active_encode_cbs;
    h->gate_abandoned_wm = abandoned_watermark;
    gm_fast_mutex_unlock(&h->mu);
}

uint32_t gm_bindless_heap_reap(gm_bindless_heap_t *h, uint64_t completed_serial) {
    if (!h) return 0u;
    gm_fast_mutex_lock(&h->mu);
    uint32_t r = gm_bindless_reap_locked(h, completed_serial);
    gm_fast_mutex_unlock(&h->mu);
    return r;
}

void gm_bindless_heap_clamp_cap(gm_bindless_heap_t *h, uint32_t max_capacity) {
    if (!h) return;
    gm_fast_mutex_lock(&h->mu);
    rdna4x_v4_slot_alloc_clamp_limit(&h->alloc, max_capacity);
    gm_fast_mutex_unlock(&h->mu);
}

uint32_t gm_bindless_heap_alloc(gm_bindless_heap_t *h, uint64_t completed_serial) {
    if (!h) return 0u;
    gm_fast_mutex_lock(&h->mu);
    (void)gm_bindless_reap_locked(h, completed_serial);
    uint32_t slot = rdna4x_v4_slot_alloc_take(&h->alloc);
    gm_fast_mutex_unlock(&h->mu);
    return slot;
}

uint32_t gm_bindless_heap_alloc_with_retry(gm_bindless_heap_t *h,
                                           _Atomic uint64_t *submitted_serial,
                                           _Atomic uint64_t *completed_serial,
                                           gm_bindless_poll_fn poll_fn,
                                           gm_bindless_wait_serial_fn wait_fn,
                                           void *ctx,
                                           uint64_t wait_timeout_ns) {
    if (!h) return 0u;
    uint64_t done = completed_serial
        ? atomic_load_explicit(completed_serial, memory_order_acquire) : 0ull;
    uint32_t slot = gm_bindless_heap_alloc(h, done);
    if (slot != 0u && slot != UINT32_MAX) return slot;

    /* Never invoke poll/wait callbacks while caller holds any ranked gm_mutex_t. */
    if (gm_lock_tls()->depth != 0u) return 0u;

    if (poll_fn) {
        poll_fn(ctx);
        done = completed_serial
            ? atomic_load_explicit(completed_serial, memory_order_acquire) : 0ull;
        slot = gm_bindless_heap_alloc(h, done);
        if (slot != 0u && slot != UINT32_MAX) return slot;
    }

    if (wait_fn && submitted_serial && completed_serial) {
        uint64_t sub = atomic_load_explicit(submitted_serial, memory_order_acquire);
        done = atomic_load_explicit(completed_serial, memory_order_acquire);
        if (sub > done) {
            (void)wait_fn(ctx, sub, wait_timeout_ns);
            if (poll_fn) poll_fn(ctx);
            done = atomic_load_explicit(completed_serial, memory_order_acquire);
            slot = gm_bindless_heap_alloc(h, done);
            if (slot != 0u && slot != UINT32_MAX) return slot;
        }
    }
    return 0u;
}

void gm_bindless_heap_retire(gm_bindless_heap_t *h, uint32_t slot, uint64_t retire_serial) {
    if (!h || slot == 0u) return;
    gm_fast_mutex_lock(&h->mu);
    if (h->nretired == h->retire_cap) {
        size_t nc = h->retire_cap ? h->retire_cap * 2u : 64u;
        gm_bindless_retire_t *nr = (gm_bindless_retire_t *)realloc(h->retired, nc * sizeof(*nr));
        if (!nr) {
            gm_fast_mutex_unlock(&h->mu);
            return;
        }
        h->retired = nr;
        h->retire_cap = nc;
    }
    h->retired[h->nretired++] = (gm_bindless_retire_t){
        .slot = slot,
        .retire_serial = retire_serial,
    };
    gm_fast_mutex_unlock(&h->mu);
}
