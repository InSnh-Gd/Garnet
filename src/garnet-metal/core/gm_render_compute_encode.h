/*
 * gm_render_compute_encode.h - render, compute, and blit command recording,
 * occlusion query pool state machine, Metal 4 Suspending/Resuming pass-chain lowering,
 * integrated WMMA compute dispatch hook, copyFromTensor:, Private indirect dispatch,
 * and fail-closed read-only NoCopy rejection.
 */
#ifndef GARNET_METAL_CORE_GM_RENDER_COMPUTE_ENCODE_H
#define GARNET_METAL_CORE_GM_RENDER_COMPUTE_ENCODE_H

#include "gm_binding_encode.h"
#include "gm_command_sched.h"
#include "gm_dynamic_render.h"
#include "gm_pipeline_core.h"
#include "gm_texture_format.h"
#include "../garnet_mtl4_pure.h"
#include "../garnet_tensor_pure.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Occlusion Query Pool State Machine (replaces legacy garnet_occ.h) ---- */
#define GM_OCC_MAX_QUERIES   256u
#define GM_OCC_MAX_UPDATES   256u
#define GM_OCC_MAX_BYTES     (16u * 1024u * 1024u)

typedef enum {
    GM_VIS_MODE_DISABLED = 0,
    GM_VIS_MODE_BOOLEAN  = 1,
    GM_VIS_MODE_COUNTING = 2,
} gm_vis_mode_t;

typedef struct {
    uint32_t      query_idx;
    uint64_t      dst_offset;
    gm_vis_mode_t mode;
} gm_occ_slot_t;

typedef struct {
    bool          dead;
    bool          query_open;
    gm_vis_mode_t mode;
    uint64_t      cur_offset;
    uint64_t      buf_length;
    uint32_t      used_queries;
    uint32_t      update_count;
    gm_occ_slot_t slots[GM_OCC_MAX_QUERIES];
} gm_occ_t;

void gm_occ_init(gm_occ_t *o, uint64_t result_buf_length);
bool gm_occ_set(gm_occ_t *o, gm_vis_mode_t mode, uint64_t offset);
bool gm_occ_on_draw(gm_occ_t *o, uint32_t *out_begin_query_idx);
bool gm_occ_end(gm_occ_t *o, uint32_t *out_end_query_idx);
void gm_occ_resolve(const gm_occ_t *o, const uint64_t *raw_counts,
                    uint64_t *out_buf_u64, size_t buf_u64_count);

/* ---- Metal 4 Suspending / Resuming Render Pass-Chain Lowering ---- */
typedef enum {
    GM_M4_PASS_NORMAL     = 0,
    GM_M4_PASS_SUSPENDING = 1,
    GM_M4_PASS_RESUMING   = 2,
    GM_M4_PASS_BOTH       = 3, /* Resuming + Suspending middle pass */
} gm_m4_pass_role_t;

typedef struct {
    uint64_t            pass_signature;
    gm_m4_pass_role_t   role;
    VkAttachmentLoadOp  load_op;
    VkAttachmentStoreOp store_op;
    bool                has_msaa_resolve;
} gm_m4_pass_node_t;

typedef struct {
    VkAttachmentLoadOp  eff_load_op;
    VkAttachmentStoreOp eff_store_op;
    bool                emit_msaa_resolve;
    VkRenderingFlags    vk_rendering_flags;
} gm_m4_pass_lowered_t;

/* Validates balance & pass-signature equality across a multi-CB Metal 4 pass chain,
 * and rewrites load/store/resolve actions per Metal 4 specification. */
bool gm_m4_lower_pass_chain(const gm_m4_pass_node_t *nodes, uint32_t count,
                            gm_m4_pass_lowered_t *out_lowered);

/* ---- Render, Compute, and Blit Recording Validation & Dispatch ---- */
bool gm_render_image_view_ready(VkResult create_rc, VkImageView view);

bool gm_render_validate_sample_positions(bool ext_supported,
                                         uint32_t supported_counts,
                                         uint32_t sample_count,
                                         uint32_t pos_count);

bool gm_render_pass_begin_fail(gm_cb_state_t *cb, int err_code,
                               bool *drop_writes_out,
                               VkCommandBuffer *vk_cmd_out);

bool gm_render_should_emit_commands(bool ended, bool drop_writes,
                                    VkCommandBuffer vk_cmd);

bool gm_render_should_emit_clear_only_pass(bool pass_started, bool in_pass,
                                           bool has_target, bool drop_writes,
                                           VkCommandBuffer vk_cmd);

bool gm_render_validate_attachments(gm_cb_state_t *cb,
                                    const bool *color_ro, uint32_t color_count,
                                    bool depth_ro, bool stencil_ro);

bool gm_render_record_draw(gm_vk_device_t *vkd, gm_cb_state_t *cb,
                           gm_draw_cache_t *dc,
                           gm_stage_slots_t *vert_slots, gm_stage_slots_t *frag_slots,
                           uint32_t vert_write_mask, uint32_t frag_write_mask,
                           VkPipeline pipe, VkCommandBuffer cmd,
                           uint32_t vertex_count, uint32_t instance_count,
                           uint32_t first_vertex, uint32_t first_instance);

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
                                bool *used_wmma_out);

/* Metal 4 dispatchThreadsWithIndirectBuffer: supporting BOTH Shared/Managed and Private buffers. */
bool gm_compute_record_indirect_dispatch(gm_vk_device_t *vkd,
                                         gm_cb_state_t *cb,
                                         VkCommandBuffer cmd,
                                         VkBuffer indirect_buf,
                                         uint64_t indirect_offset,
                                         uint64_t indirect_buf_len,
                                         bool is_private_storage);

/* Blit validation & recording (fails CB on read-only NoCopy destinations). */
bool gm_blit_record_copy_buffer(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer src, uint64_t src_off, uint64_t src_len,
                                VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                bool dst_read_only, uint64_t copy_size);

bool gm_blit_record_fill_buffer(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                bool dst_read_only, uint64_t fill_size, uint8_t value);

/* Fill buffer supporting arbitrary unaligned byte offsets/lengths via an 8-byte staging slice
 * filled with `value`, reserving vkCmdFillBuffer strictly for the 4-byte-aligned interior. */
bool gm_blit_record_fill_buffer_staged(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                       VkBuffer dst, uint64_t dst_off, uint64_t dst_len,
                                       bool dst_read_only, uint64_t fill_size, uint8_t value,
                                       VkBuffer stg_buf, uint64_t stg_off);

/* Metal 4 copyFromTensor: strided span planner -> vkCmdCopyBuffer regions. */
bool gm_blit_record_tensor_copy(gm_vk_device_t *vkd, gm_cb_state_t *cb, VkCommandBuffer cmd,
                                VkBuffer src, uint64_t src_base, uint64_t src_len,
                                VkBuffer dst, uint64_t dst_base, uint64_t dst_len,
                                bool dst_read_only,
                                uint32_t rank, const uint64_t *extents,
                                const uint64_t *src_strides, const uint64_t *dst_strides,
                                uint64_t elem_bytes, uint32_t *out_regions);

/* Recycled per-render-pass working buffer kept out-of-line from RDNA4RenderEncoder
 * so the ObjC encoder object stays well under macOS's 32 KiB small_malloc ceiling
 * (avoiding per-encoder large_malloc / mach_vm_map / madvise syscalls in WindowServer). */
typedef struct {
    gm_stage_slots_t        vslots;
    gm_stage_slots_t        fslots;
    gm_dr_pass_desc_t       dr_desc;
    gm_dr_built_pass_t      dr_built;
    gm_dr_local_read_map_t  local_read_map;
    VkAttachmentDescription att_descs[18];
    VkClearValue            clears[18];
} gm_render_pass_buf_t;

_Static_assert(sizeof(gm_render_pass_buf_t) < 16384u,
               "gm_render_pass_buf_t must stay under 16 KiB small_malloc budget");

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_RENDER_COMPUTE_ENCODE_H */
