/*
 * gm_sdma_blit.h - async SDMA 7.0 native blit/copy planner, multi-chunk
 * segmenter, and Vulkan transfer queue submission helper.
 *
 * Routes >= 1 MiB (and > 16 MiB segmented) aligned, non-overlapping buffer copies
 * through async SDMA / Vulkan transfer queues when GARNET_SDMA_RING_F_KERNEL_ASYNC
 * or a dedicated transfer queue is active, while validating bounds/alignment and
 * falling back cleanly for small, unaligned, overlapping, or host-only edges.
 */
#ifndef GARNET_METAL_CORE_GM_SDMA_BLIT_H
#define GARNET_METAL_CORE_GM_SDMA_BLIT_H

#include "gm_render_compute_encode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Matches kernel ABI RDNA4N_SDMA_RING_F_* flags in GarnetNativeABI.h. */
#ifndef GARNET_SDMA_RING_F_DIRECT_USER
#define GARNET_SDMA_RING_F_DIRECT_USER   (1u << 0)
#endif
#ifndef GARNET_SDMA_RING_F_KERNEL_ASYNC
#define GARNET_SDMA_RING_F_KERNEL_ASYNC  (1u << 1)
#endif

#define GM_SDMA_BLIT_ASYNC_MIN_BYTES     (1ull << 20)   /* 1 MiB async offload threshold */
#define GM_SDMA_BLIT_CHUNK_MAX_BYTES     (16ull << 20)  /* 16 MiB per SDMA segment */
#define GM_SDMA_BLIT_CHUNK_MIN_BYTES     (4096ull)      /* 4 KiB minimum custom chunk */
#define GM_SDMA_BLIT_ALIGN_BYTES         (4ull)         /* 4-byte SDMA 7.0 dword alignment */
#define GM_SDMA_BLIT_REGION_BATCH        64u

typedef enum {
    GM_SDMA_ROUTE_REJECT          = 0,
    GM_SDMA_ROUTE_INLINE_FALLBACK = 1,
    GM_SDMA_ROUTE_ASYNC_SDMA      = 2,
} gm_sdma_blit_route_t;

typedef enum {
    GM_SDMA_REASON_OK              = 0,
    GM_SDMA_REASON_INVALID_ARGS    = 1,
    GM_SDMA_REASON_DST_READ_ONLY   = 2,
    GM_SDMA_REASON_OUT_OF_BOUNDS   = 3,
    GM_SDMA_REASON_BELOW_THRESHOLD = 4,
    GM_SDMA_REASON_NO_ASYNC_ENGINE = 5,
    GM_SDMA_REASON_UNALIGNED       = 6,
    GM_SDMA_REASON_HOST_ONLY       = 7,
    GM_SDMA_REASON_OVERLAP         = 8,
} gm_sdma_blit_reason_t;

typedef struct {
    uint32_t sdma_ring_flags;       /* Bitmask including GARNET_SDMA_RING_F_KERNEL_ASYNC */
    bool     has_vk_transfer_queue; /* Dedicated Vulkan transfer-only queue active */
    bool     disabled_by_env;       /* GARNET_NO_ASYNC_SDMA=1 kill-switch */
    uint64_t async_min_bytes;       /* 0 => GM_SDMA_BLIT_ASYNC_MIN_BYTES (1 MiB) */
    uint64_t max_chunk_bytes;       /* 0 => GM_SDMA_BLIT_CHUNK_MAX_BYTES (16 MiB) */
} gm_sdma_blit_caps_t;

typedef struct {
    VkBuffer src;
    uint64_t src_off;
    uint64_t src_len;
    VkBuffer dst;
    uint64_t dst_off;
    uint64_t dst_len;
    uint64_t copy_size;
    bool     dst_read_only;
    bool     src_host_only;
    bool     dst_host_only;
} gm_sdma_copy_req_t;

typedef struct {
    gm_sdma_blit_route_t  route;
    gm_sdma_blit_reason_t reason;
    int                   err_code;       /* 0, -EINVAL, -EACCES, -ERANGE */
    uint64_t              chunk_bytes;
    uint64_t              segment_count;  /* Exact segment count for ASYNC_SDMA */
} gm_sdma_copy_plan_t;

typedef struct {
    uint64_t async_copies;
    uint64_t async_bytes;
    uint64_t async_segments;
    uint64_t fallback_copies;
    uint64_t fallback_bytes;
    uint64_t rejected_copies;
} gm_sdma_blit_stats_t;

/* Optional async SDMA segment emitter (return 0 on success; non-zero triggers safe fallback). */
typedef int (*gm_sdma_async_chunk_fn)(void *ctx,
                                      VkBuffer src, uint64_t src_off,
                                      VkBuffer dst, uint64_t dst_off,
                                      uint64_t chunk_size,
                                      uint64_t seg_index,
                                      uint64_t seg_total);

gm_sdma_blit_caps_t gm_sdma_blit_caps_from_device(const gm_vk_device_t *vkd,
                                                  uint32_t sdma_ring_flags,
                                                  bool disabled_by_env);

/* Pure deterministic routing & segmentation planner (bounds, alignment, overlap, chunking). */
gm_sdma_copy_plan_t gm_sdma_blit_plan_copy(const gm_sdma_blit_caps_t *caps,
                                           const gm_sdma_copy_req_t *req);

/* Record or submit a buffer-to-buffer copy according to gm_sdma_blit_plan_copy(). */
bool gm_sdma_blit_record_copy(gm_vk_device_t *vkd,
                              gm_cb_state_t *cb,
                              VkCommandBuffer cmd,
                              const gm_sdma_blit_caps_t *caps,
                              const gm_sdma_copy_req_t *req,
                              gm_sdma_async_chunk_fn async_fn,
                              void *async_ctx,
                              gm_sdma_blit_stats_t *stats_out,
                              gm_sdma_copy_plan_t *plan_out);

/* Submit a recorded transfer command buffer on the dedicated transfer queue (or gfx fallback). */
VkResult gm_sdma_blit_submit_transfer(gm_vk_device_t *vkd,
                                      VkCommandBuffer transfer_cmd,
                                      VkSemaphore wait_sem, uint64_t wait_val,
                                      VkSemaphore signal_sem, uint64_t signal_val,
                                      VkFence fence);

typedef enum {
    GM_BUF_TEX_DIR_BUF_TO_TEX = 0,
    GM_BUF_TEX_DIR_TEX_TO_BUF = 1,
} gm_buf_tex_dir_t;

typedef struct {
    gm_buf_tex_dir_t   dir;
    VkBuffer           buf;
    uint64_t           buf_vk_base;     /* [buf rdna4VkOffset] */
    uint64_t           buf_mtl_off;     /* Metal sourceOffset / destinationOffset */
    uint64_t           buf_mtl_len;     /* Metal buffer length */
    uint64_t           bytes_per_row;   /* 0 => tight */
    uint64_t           bytes_per_image; /* 0 => tight (used when is_3d && ext_d > 1) */
    VkImage            img;
    VkImageLayout      img_layout;
    VkFormat           vk_fmt;
    uint32_t           tex_mtl_fmt;     /* texture pixelFormat (e.g. GM_PF_X32_Stencil8) */
    uint32_t           fmt_bpp;         /* format bytes per pixel/block */
    uint32_t           block_dim;       /* 1 uncompressed, 4 BC */
    VkImageAspectFlags fmt_copy_aspect; /* default format copy aspect */
    uint32_t           blit_options;    /* GM_BLIT_OPT_* */
    bool               is_depth_stencil;
    bool               is_3d;
    uint32_t           mip_level;       /* level + parentLevel */
    uint32_t           base_layer;      /* slice + parentSlice */
    int32_t            ox, oy, oz;
    uint32_t           ext_w, ext_h, ext_d;
} gm_buf_tex_copy_req_t;

typedef struct {
    bool               valid;
    int                err_code;            /* 0, -EINVAL, -ERANGE */
    bool               needs_staging;       /* true iff DS && (total_buf_off & 3) != 0 */
    bool               tight_layout;
    VkImageAspectFlags copy_aspect;
    uint32_t           copy_bpp;            /* aspect-aware bpp from gm_tex_copy_bpp() */
    uint32_t           buffer_row_length;
    uint32_t           buffer_image_height;
    uint64_t           total_buf_off;       /* buf_vk_base + buf_mtl_off */
    uint64_t           tight_row_bytes;
    uint64_t           eff_bpr;
    uint64_t           eff_bpi;
    uint64_t           block_rows;
    uint64_t           span_bytes;          /* exact accessed byte span in caller buffer */
    uint64_t           tight_total_bytes;   /* tight_row_bytes * block_rows * ext_d */
    uint64_t           scratch_bytes;       /* 4-byte-aligned scratch size when needs_staging */
} gm_buf_tex_copy_plan_t;

/* Allocates a 4-byte-aligned GPU scratch buffer (>= min_bytes) retained by the caller CB. */
typedef bool (*gm_buf_tex_scratch_alloc_fn)(void *ctx,
                                            uint64_t min_bytes,
                                            VkBuffer *out_buf,
                                            uint64_t *out_off);

/* Pure deterministic planner for buffer<->texture copies: resolves view/option aspect,
 * aspect-aware bpp, row/image strides, total Vulkan offset alignment (VUID-07978),
 * bounds, and scratch sizing. */
gm_buf_tex_copy_plan_t gm_buf_tex_plan_copy(const gm_buf_tex_copy_req_t *req);

/* Records a buffer<->texture copy, staging unaligned depth/stencil transfers through
 * scratch_alloc with a TRANSFER_WRITE -> TRANSFER_READ barrier. Fails closed on error/OOM. */
bool gm_buf_tex_record_copy(gm_vk_device_t *vkd,
                            gm_cb_state_t *cb,
                            VkCommandBuffer cmd,
                            const gm_buf_tex_copy_req_t *req,
                            gm_buf_tex_scratch_alloc_fn scratch_alloc,
                            void *scratch_ctx,
                            gm_buf_tex_copy_plan_t *plan_out);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SDMA_BLIT_H */
