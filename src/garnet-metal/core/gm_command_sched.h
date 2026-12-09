/*
 * gm_command_sched.h - Pure C11 command buffer scheduler: bounded multi-CB
 * pipelining (16-deep compute/app, 4-deep WindowServer, 1-deep serial kill-switch),
 * superseded dispCopyVk elision, strict FIFO completion, timeline semaphores,
 * CB-scoped Managed dirty upload filtering (+ fail-closed indirect fallback), narrowed
 * GFX12 barrier dstStage, NoCopy read-only writeback refusal, deferred IOSurface
 * publication, and per-CB telemetry ring.
 */
#ifndef GARNET_METAL_CORE_GM_COMMAND_SCHED_H
#define GARNET_METAL_CORE_GM_COMMAND_SCHED_H

#include "gm_managed_lifecycle.h"
#include "gm_binding_encode.h"
#include "../garnet_queue_pipe.h"
#include "../garnet_fencewait.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_CB_MAX_TOUCHED_INLINE 32u
#define GM_CB_MAX_EXT_WAITS      5u /* 3 internal (gfx+compute+managed) + 5 external = 8 == RDNA4N_TIMELINE_MAX_DEPS */
#define GM_CBLOG_RING_CAP        64u
#define GM_QPIPE_MAX_DEPTH       16u
#define GM_SERIAL_QUEUE_KILL     "/private/tmp/garnet-serial-queue"

/* Segment workload flags used to narrow GFX12 barrier dstStageMask. */
enum {
    GM_SEG_WORK_COMPUTE         = (1u << 0),
    GM_SEG_WORK_BLIT            = (1u << 1),
    GM_SEG_WORK_RENDER_DRAW     = (1u << 2),
    GM_SEG_WORK_RENDER_INDIRECT = (1u << 3),
    GM_SEG_WORK_RENDER_INDEX    = (1u << 4),
    GM_SEG_WORK_RT              = (1u << 5),
};

/* Command buffer execution status (matching MTLCommandBufferStatus). */
typedef enum {
    GM_CB_STATUS_NOT_ENQUEUED = 0,
    GM_CB_STATUS_ENQUEUED     = 1,
    GM_CB_STATUS_COMMITTED    = 2,
    GM_CB_STATUS_SCHEDULED    = 3,
    GM_CB_STATUS_COMPLETED    = 4,
    GM_CB_STATUS_ERROR        = 5,
} gm_cb_status_t;

/* Per-interval CB telemetry ring entry (replaces legacy garnet_cblog.h). */
typedef struct {
    uint64_t interval_ns;
    uint32_t submitted;
    uint32_t completed;
    uint32_t writebacks;
    uint32_t presents;
    uint32_t skipped_copies;
} gm_cblog_sample_t;

typedef struct {
    gm_cblog_sample_t ring[GM_CBLOG_RING_CAP];
    uint32_t          head;
    uint32_t          count;
    gm_cblog_sample_t cur;
} gm_cblog_t;

/* Per-CB C11 state. */
typedef struct gm_cb_state {
    uint64_t           cb_id;
    uint64_t           submit_serial;
    _Atomic gm_cb_status_t status;
    int                error_code;
    bool               uses_compute_queue;
    bool               retired;
    bool               needs_global_managed_drain; /* Managed overflow / residency / heap / BDA -> global drain, PM4-eligible */
    bool               uses_indirect_argbuf_or_rt; /* ICB / argbuf / RT VFT / IFT -> global drain AND PM4-ineligible */
    VkPipelineStageFlags managed_dst_stages;       /* Active GFX consumer stages for barrier narrowing */
    bool               schedule_after_publish;     /* True for BOTH linear & copy-back IOSurface writes */
    bool               has_disp_copy;
    bool               disp_copy_superseded;
    uint32_t           disp_sid;
    uint64_t           disp_commit_order;
    uint32_t           segment_work_mask;

    VkCommandBuffer    vk_cmd;
    VkCommandBuffer    managed_init_cmd;
    VkCommandBuffer    disp_copy_cmd;

    /* Per-CB touched dual-copy Managed buffers (inline array + heap overflow). */
    gm_managed_buf_t  *touched_inline[GM_CB_MAX_TOUCHED_INLINE];
    gm_managed_buf_t **touched_heap;
    uint32_t           touched_count;
    uint32_t           touched_heap_cap;
    bool               touched_encode_held;

    /* Timeline semaphore wait/signal values. */
    uint64_t           wait_gfx_val;
    uint64_t           wait_compute_val;
    uint64_t           wait_managed_val;
    uint64_t           signal_val;

    /* External GPU timeline waits (e.g., cross-session shadow fences, async-zero timeline). */
    VkSemaphore          ext_wait_sems[GM_CB_MAX_EXT_WAITS];
    uint64_t             ext_wait_vals[GM_CB_MAX_EXT_WAITS];
    VkPipelineStageFlags ext_wait_stages[GM_CB_MAX_EXT_WAITS];
    uint32_t             ext_wait_count;

    /* Optional linear-image PREINITIALIZED -> GENERAL preamble submitted with managed_init_cmd + vk_cmd. */
    VkCommandBuffer    linear_init_cmd;
} gm_cb_state_t;

/* Queue scheduler state (bounded pipelining + timeline semaphores). */
typedef struct {
    gm_vk_device_t    *vkd;
    gm_managed_mgr_t  *managed_mgr;
    gm_memory_pool_t  *pool;
    gm_mutex_t         sched_mu;           /* Rank 4: guards fifo/fifo_head/fifo_count/reserved/cblog */

    uint32_t           max_inflight;       /* 16 compute/app, 4 WindowServer, 1 when serial kill-switch active */
    uint32_t           cur_inflight;
    uint32_t           reserved_inflight;
    uint64_t           next_cb_id;

    VkSemaphore        gfx_timeline;
    VkSemaphore        compute_timeline;
    VkSemaphore        managed_timeline;
    uint32_t           gfx_tl_khandle;     /* Kernel timeline syncobj handle (0 if unavailable) */
    uint32_t           compute_tl_khandle; /* Kernel timeline syncobj handle (0 if unavailable) */
    _Atomic uint64_t   gfx_signal_seq;
    _Atomic uint64_t   compute_signal_seq;
    _Atomic uint64_t   managed_upload;
    _Atomic uint32_t   event_segments_in_flight;

    /* Strict FIFO completion queue. */
    gm_cb_state_t     *fifo[GM_QPIPE_MAX_DEPTH];
    bool               fifo_retired[GM_QPIPE_MAX_DEPTH];
    uint32_t           fifo_head;
    uint32_t           fifo_count;

    /* Counters for verification & telemetry. */
    uint64_t           disp_copies_elided;
    uint64_t           managed_cb_scoped_flushes;
    uint64_t           managed_global_flushes;
    uint64_t           managed_ranges_uploaded;
    VkPipelineStageFlags last_barrier_dst_stage;

    gm_cblog_t         cblog;
} gm_cmd_sched_t;

/* Per-CB lifecycle. */
void gm_cb_state_init(gm_cb_state_t *cb, uint64_t cb_id, VkCommandBuffer vk_cmd);
void gm_cb_state_destroy(gm_cb_state_t *cb);
void gm_cb_fail(gm_cb_state_t *cb, int err_code);
bool gm_cb_touch_managed(gm_cb_state_t *cb, gm_managed_buf_t *buf);
void gm_cb_mark_global_managed_drain(gm_cb_state_t *cb);
void gm_cb_mark_indirect_argbuf_or_rt(gm_cb_state_t *cb);
void gm_cb_note_managed_consumer_stages(gm_cb_state_t *cb, VkPipelineStageFlags stages);
VkPipelineStageFlags gm_managed_upload_dst_stage(bool uses_compute_queue,
                                                 VkPipelineStageFlags recorded_stages,
                                                 bool fail_closed_global);
bool gm_cb_add_ext_timeline_wait(gm_cb_state_t *cb, VkSemaphore sem, uint64_t val,
                                 VkPipelineStageFlags stage);
bool gm_cmd_sched_has_gpu_timeline_bridge(const gm_cmd_sched_t *s);

static inline void gm_cmd_sched_event_segments_begin(gm_cmd_sched_t *s) {
    if (s) atomic_fetch_add_explicit(&s->event_segments_in_flight, 1u, memory_order_acq_rel);
}
static inline void gm_cmd_sched_event_segments_end(gm_cmd_sched_t *s) {
    if (s) atomic_fetch_sub_explicit(&s->event_segments_in_flight, 1u, memory_order_acq_rel);
}

typedef enum {
    GM_EVSEG_SUBMIT_SYNC_WAIT  = 0, /* Submit + vkWaitForFences (host listener/action follows) */
    GM_EVSEG_SUBMIT_GPU_CHAIN  = 1, /* Submit via timeline semaphore; more GPU segments follow */
    GM_EVSEG_SUBMIT_ASYNC_TAIL = 2, /* Final GPU segment: timeline submit, release order, async retire */
} gm_event_seg_submit_mode_t;

/* Chooses how an event-segmented CB submits a GPU segment so plain GPU-only MTLEvent
 * chains and terminal segments never stall CPU threads on per-segment vkWaitForFences
 * or block subsequent waitUntilScheduled callers behind GPU execution. */
static inline gm_event_seg_submit_mode_t gm_event_seg_plan_submit(
    bool timeline_capable,
    bool has_queue_timeline,
    bool has_vk_cmd,
    bool is_host_only,
    bool has_later_active_work,
    bool has_shared_signal,
    bool has_mid_ios_writeback,
    bool has_mid_ios_publish,
    bool can_gpu_chain_plain_signals) {
    if (is_host_only || !has_vk_cmd) return GM_EVSEG_SUBMIT_SYNC_WAIT;
    if (!timeline_capable || !has_queue_timeline) return GM_EVSEG_SUBMIT_SYNC_WAIT;
    if (!has_later_active_work) return GM_EVSEG_SUBMIT_ASYNC_TAIL;
    if (!has_shared_signal && !has_mid_ios_writeback && !has_mid_ios_publish &&
        can_gpu_chain_plain_signals) {
        return GM_EVSEG_SUBMIT_GPU_CHAIN;
    }
    return GM_EVSEG_SUBMIT_SYNC_WAIT;
}

/* IOSurface write registration: sets schedule_after_publish = true for BOTH linear & copy-back. */
void gm_cb_note_iosurface_write(gm_cb_state_t *cb, bool is_linear);

/* IOSurface writeback refusal check for read-only NoCopy buffers/textures. */
bool gm_cb_check_writeback_writable(gm_cb_state_t *cb, bool is_host_readonly);

/* GFX12 barrier dstStageMask narrowing (never ALL_COMMANDS_BIT for compute/blit or non-indirect render). */
VkPipelineStageFlags gm_sched_narrow_dst_stage(uint32_t segment_work_mask);

/* Queue scheduler lifecycle & submission. */
VkResult gm_cmd_sched_init(gm_cmd_sched_t *s, gm_vk_device_t *vkd,
                           gm_managed_mgr_t *mmgr, gm_memory_pool_t *pool,
                           bool force_serial_queue);
void     gm_cmd_sched_destroy(gm_cmd_sched_t *s);

/* Prepare Managed dirty uploads and make them visible to later work on the same queue. */
uint32_t gm_cmd_sched_prepare_managed_uploads(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                              VkCommandBuffer upload_cmd);

/* Submit CB into 4-deep bounded FIFO pipeline; fails closed if device quarantined or CB failed. */
VkResult gm_cmd_sched_submit(gm_cmd_sched_t *s, gm_cb_state_t *cb);

/* Complete oldest CB in strict FIFO order. */
gm_cb_state_t *gm_cmd_sched_complete_next_fifo(gm_cmd_sched_t *s);

/* Thread-safe FIFO inspection & targeted completion (under sched_mu). */
bool gm_cmd_sched_peek_oldest(gm_cmd_sched_t *s, uint64_t *out_signal_val,
                              bool *out_uses_compute_queue);
gm_cb_state_t *gm_cmd_sched_complete_if_head(gm_cmd_sched_t *s, uint64_t signal_val,
                                             bool uses_compute_queue);
uint32_t gm_cmd_sched_complete_up_to(gm_cmd_sched_t *s, const gm_cb_state_t *target);

/* Telemetry ring helpers. */
void gm_cblog_init(gm_cblog_t *log);
void gm_cblog_flush_interval(gm_cblog_t *log, uint64_t now_ns);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_COMMAND_SCHED_H */
