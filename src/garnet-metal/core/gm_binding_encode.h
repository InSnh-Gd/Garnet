/*
 * gm_binding_encode.h - ABI v4 Set-0 packing, Set-1 fence-gated bindless
 * heap slot recycling, draw-state dirty-mask & backing_gen deduplication cache,
 * push-constant dedupe, continuation LOAD_OP_LOAD suppression, and read-only NoCopy checks.
 */
#ifndef GARNET_METAL_CORE_GM_BINDING_ENCODE_H
#define GARNET_METAL_CORE_GM_BINDING_ENCODE_H

#include "gm_managed_lifecycle.h"
#include "../garnet_xlate_v4_bind.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_STAGE_MAX_BUFS     31u
#define GM_STAGE_MAX_TEXS     128u
#define GM_STAGE_MAX_SAMPS    16u
#define GM_INLINE_TRACK_CAP   64u
#define GM_MAX_PUSH_BYTES     256u

/* Draw-state dirty flags. */
enum {
    GM_DIRTY_PIPE   = (1u << 0),
    GM_DIRTY_VSTAGE = (1u << 1),
    GM_DIRTY_FSTAGE = (1u << 2),
    GM_DIRTY_VB     = (1u << 3),
    GM_DIRTY_PASS   = (1u << 4),
    GM_DIRTY_VTEX   = (1u << 5),
    GM_DIRTY_FTEX   = (1u << 6),
    GM_DIRTY_IB     = (1u << 7),
    GM_DIRTY_ALL    = 0xFFu,
};

/* Flat C11 buffer slot binding (zero ObjC messages inside draw/dispatch loops). */
typedef struct {
    uintptr_t        buf_id;
    VkBuffer         vk_buf;
    VkDeviceAddress  gpu_va;
    uint64_t         vk_offset;
    uint64_t         offset;
    uint64_t         length;
    uint32_t         backing_gen;
    gm_managed_buf_t *managed;      /* Optional pointer to check backing_gen staleness */
    bool             read_only;     /* True for read-only NoCopy host-imported buffers */
    bool             writable_hint;
} gm_buf_slot_t;

typedef struct {
    uint32_t levels;
    uint32_t level_base;
    uint32_t int_channels;
    uint32_t bicubic;
} gm_stage_tex_meta_t;

typedef struct {
    gm_buf_slot_t       bufs[GM_STAGE_MAX_BUFS];
    uint32_t            buf_mask;
    uint64_t            tex_res_ids[GM_STAGE_MAX_TEXS];
    gm_stage_tex_meta_t tex_meta[GM_STAGE_MAX_TEXS];
    uint64_t            tex_mask_lo;
    uint64_t            tex_mask_hi;
    uint64_t            storage_alpha_mask[2];
    uint64_t            samp_res_ids[GM_STAGE_MAX_SAMPS];
    uint32_t            samp_mask;
    uint32_t            tg_lengths[32];
    uint32_t            tg_count;
} gm_stage_slots_t;

/* Draw-state deduplication cache with backing_gen validation & push-constant dedupe. */
typedef struct {
    uint32_t         dirty;
    VkPipeline       bound_pipe;
    VkBuffer         bound_ib;
    uint64_t         bound_ib_off;
    uint32_t         bound_ib_gen;
    VkIndexType      bound_ib_type;

    uintptr_t        vb_id[GM_STAGE_MAX_BUFS];
    uint64_t         vb_off[GM_STAGE_MAX_BUFS];
    uint32_t         vb_gen[GM_STAGE_MAX_BUFS];
    uint32_t         vb_mask;

    uint8_t          last_push[GM_MAX_PUSH_BYTES];
    uint32_t         last_push_size;
    VkShaderStageFlags last_push_stages;
    bool             push_valid;
} gm_draw_cache_t;

/* Inline fixed-capacity resource tracking array (heap overflow only past 64 entries). */
typedef struct {
    uintptr_t  inline_ids[GM_INLINE_TRACK_CAP];
    uintptr_t *heap_ids;
    uint32_t   count;
    uint32_t   heap_cap;
} gm_res_track_list_t;

/* Fence-gated Set-1 bindless heap slot allocator (zero reuse before completion serial). */
typedef struct {
    uint32_t slot;
    uint64_t retire_serial;
} gm_bindless_retire_t;

typedef struct {
    gm_fast_mutex_t        mu; /* Rank 5 (pure-memory bindless slot allocator) */
    rdna4x_v4_slot_alloc_t alloc;
    gm_bindless_retire_t  *retired;
    size_t                 nretired;
    size_t                 retire_cap;
    const _Atomic uint64_t *gate_submitted;
    const _Atomic uint32_t *gate_active_encode;
    const _Atomic uint64_t *gate_abandoned_wm;
} gm_bindless_heap_t;

/* Draw-state cache operations. */
void gm_draw_cache_reset(gm_draw_cache_t *dc);
GM_HOT bool gm_draw_cache_bind_pipeline(gm_draw_cache_t *dc, VkPipeline pipe);
GM_HOT bool gm_draw_cache_bind_vb(gm_draw_cache_t *dc, uint32_t slot, uintptr_t id,
                                  uint64_t off, uint32_t backing_gen);
GM_HOT bool gm_draw_cache_bind_ib(gm_draw_cache_t *dc, VkBuffer ib, uint64_t off,
                                  uint32_t backing_gen, VkIndexType itype);
GM_HOT bool gm_draw_cache_push_constants_changed(gm_draw_cache_t *dc,
                                                 VkShaderStageFlags stages,
                                                 const void *data, uint32_t size);

/* Refresh stage slots against managed backing_gen; returns true if any slot changed. */
bool gm_stage_sync_backing_gen(gm_stage_slots_t *st, gm_draw_cache_t *dc, uint32_t dirty_bit);

/* Check whether any bound slot has read-only NoCopy violation under write mask. */
bool gm_stage_has_readonly_write(const gm_stage_slots_t *st, uint32_t write_slot_mask);

/* Continuation pass LOAD_OP_LOAD suppression for absent depth/stencil aspects. */
VkAttachmentLoadOp gm_continuation_load_op(bool has_aspect, VkAttachmentLoadOp requested);

/* Pack ABI v4 Set-0 stage inputs from flat C11 gm_stage_slots_t (uses internal non-pinning VA). */
GM_HOT void gm_pack_v4_stage_inputs(const gm_stage_slots_t *st,
                                    uint64_t zero_addr,
                                    uint64_t arg_table_addr,
                                    uint64_t private_arena_addr,
                                    rdna4x_v4_stage_inputs_t *out);

/* Rebased Vulkan buffer descriptor window for storage/uniform bindings with
 * unaligned Metal byte offsets and null/empty guards.
 * Clamps alignment to at least 16 bytes for ABI v4 Set-0 residual parity;
 * needs_staging notes when desc_vk_offset backs up below vk_base (still valid
 * inside 4 KiB-aligned host-imported VkBuffers covering [0..hostSpan)). */
typedef struct {
    uint64_t desc_vk_offset;
    uint64_t desc_range;
    uint32_t bias_bytes;
    bool     needs_staging;
    bool     use_null_page;
} gm_storage_buf_rebase_t;

bool gm_storage_buf_rebase(uint64_t vk_base, uint64_t bind_offset, uint64_t buf_len,
                           uint64_t min_align, uint64_t max_range,
                           gm_storage_buf_rebase_t *out);

/* Guard a bound buffer slot against null BDA (gpu_va == 0) or out-of-range offset
 * (length > 0 && offset >= length) by routing it onto the zero-filled dummy page. */
bool gm_resolve_safe_buf_binding(uint64_t gpu_va, uint64_t offset, uint64_t length,
                                 uint64_t zero_addr,
                                 uint64_t *out_va, uint64_t *out_off,
                                 uint64_t *out_len, uint32_t *out_residual);

/* Inline resource tracking list. */
void gm_res_track_init(gm_res_track_list_t *l);
void gm_res_track_destroy(gm_res_track_list_t *l);
bool gm_res_track_add(gm_res_track_list_t *l, uintptr_t id);
bool gm_res_track_contains(const gm_res_track_list_t *l, uintptr_t id);

/* Fence-gated Set-1 bindless slot allocator (zero Set-1 UAF before GPU completion). */
typedef void (*gm_bindless_poll_fn)(void *ctx);
typedef bool (*gm_bindless_wait_serial_fn)(void *ctx, uint64_t serial, uint64_t timeout_ns);

int      gm_bindless_heap_init(gm_bindless_heap_t *h, uint32_t capacity);
void     gm_bindless_heap_destroy(gm_bindless_heap_t *h);
GM_HOT uint32_t gm_bindless_heap_alloc(gm_bindless_heap_t *h, uint64_t completed_serial);
uint32_t gm_bindless_heap_alloc_with_retry(gm_bindless_heap_t *h,
                                           _Atomic uint64_t *submitted_serial,
                                           _Atomic uint64_t *completed_serial,
                                           gm_bindless_poll_fn poll_fn,
                                           gm_bindless_wait_serial_fn wait_fn,
                                           void *ctx,
                                           uint64_t wait_timeout_ns);
void     gm_bindless_heap_retire(gm_bindless_heap_t *h, uint32_t slot, uint64_t retire_serial);
uint32_t gm_bindless_heap_reap(gm_bindless_heap_t *h, uint64_t completed_serial);
void     gm_bindless_heap_clamp_cap(gm_bindless_heap_t *h, uint32_t max_capacity);
void     gm_bindless_heap_set_encode_gate(gm_bindless_heap_t *h,
                                          const _Atomic uint64_t *submitted_serial,
                                          const _Atomic uint32_t *active_encode_cbs,
                                          const _Atomic uint64_t *abandoned_watermark);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_BINDING_ENCODE_H */
