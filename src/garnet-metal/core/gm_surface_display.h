/*
 * gm_surface_display.h - IOSurface import cache, linear VkImage reuse cache,
 * WindowServer OPTIMAL hi-pool VRAM surface cache (GFX12 DCC format lists, Class 2
 * admission, capture exclusion, 50 ms idle flush), alias detector, ledger, CRC32,
 * multi-slot scanout flip state machine, and adaptive condvar Present Hold.
 */
#ifndef GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H
#define GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H

#include "gm_memory_pool.h"
#include "gm_texture_format.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_IMPCACHE_WS_CAP          128u
#define GM_IMPCACHE_APP_CAP         128u
#define GM_IMPCACHE_WS_MIN_BYTE_CAP  (256ull << 20)
#define GM_IMPCACHE_WS_MAX_BYTE_CAP  (1024ull << 20)
#define GM_IMPCACHE_APP_MIN_BYTE_CAP (128ull << 20)
#define GM_IMPCACHE_APP_MAX_BYTE_CAP (512ull << 20)
#define GM_IMPCACHE_WS_BYTE_CAP      GM_IMPCACHE_WS_MIN_BYTE_CAP
#define GM_IMPCACHE_APP_BYTE_CAP     GM_IMPCACHE_APP_MIN_BYTE_CAP
#define GM_IMPCACHE_IDLE_NS          UINT64_C(2000000000)

#define GM_VS_CACHE_CAP                 64u
#define GM_VS_CLASS2_MIN_DIM            256u
#define GM_VS_CLASS2_WRITES_ADMIT       2u
#define GM_VS_IDLE_FLUSH_NS             UINT64_C(50000000)   /* 50 ms idle writeback */
#define GM_VS_CAPTURE_ACTIVE_WINDOW_NS  UINT64_C(5000000000) /* 5 s Screen Sharing / capture readback window */
#define GM_VS_CLASS2_CAP_NORMAL_BYTES   (512ull << 20)       /* 512 MiB normal pressure ceiling (fits 4K FP16 HDRProcessor + SkyLight surfaces) */
#define GM_VS_CLASS2_CAP_WARN_BYTES     (96ull << 20)        /* 96 MiB warn pressure ceiling */
#define GM_VS_CLASS2_CAP_CRITICAL_BYTES UINT64_C(0)          /* 0 MiB critical pressure ceiling */

#define GM_DF_MAX_SLOTS             8u
#define GM_DF_HOLD_ADAPT_DECAY      8u
#define GM_DF_HOLD_WINDOW_NS        UINT64_C(3000000)    /* 3.0 ms adaptive hold window */
#define GM_DF_RETRY_CAP             4u

#define GM_LEDGER_MAX_ENTRIES       256u
#define GM_ALIAS_MAX_ENTRIES        128u

/* ---- CRC32 (IEEE 802.3 polynomial 0xEDB88320) ---- */
uint32_t gm_crc32_update(uint32_t crc, const void *data, size_t len);
uint32_t gm_crc32(const void *data, size_t len);

/* Row-sampled frame CRC signature for scanout diff telemetry. */
uint32_t gm_surface_row_crc(const uint8_t *base, uint32_t width, uint32_t height,
                            uint32_t bpp, size_t bytes_per_row, uint32_t sample_rows);

/* ---- IOSurface Import & Linear VkImage Reuse Cache ---- */
typedef struct {
    uint32_t  iosurface_id;
    uint32_t  width;
    uint32_t  height;
    uint32_t  mtl_fmt;
    uint32_t  bytes_per_row;
    uint32_t  plane;
    uintptr_t host_base;
} gm_imp_key_t;

typedef struct {
    gm_imp_key_t    key;
    VkDeviceMemory  mem;
    VkImage         linear_img;
    void           *owner;
    void          (*release_owner)(void *);
    uint64_t        bytes;
    bool            inited;
    uint32_t        refcnt;
    uint64_t        last_used_ns;
    bool            occupied;
} gm_imp_entry_t;

typedef struct {
    gm_vk_device_t *vkd;
    gm_mutex_t      mu;       /* Rank 4 (CACHE) */
    uint32_t        cap;
    uint32_t        count;
    uint64_t        byte_cap;
    uint64_t        cached_bytes;
    uint64_t        hits;
    uint64_t        misses;
    uint64_t        evictions;
    uint32_t        fault_inject_every;
    uint32_t        import_calls;
    gm_imp_entry_t *entries;
} gm_impcache_t;

/* VRAM-scaled IOSurface import cache byte budget:
 * WindowServer = clamp(vram_pool / 16, 256 MiB, 1024 MiB)
 * App          = clamp(vram_pool / 32, 128 MiB,  512 MiB) */
static inline uint64_t gm_impcache_byte_cap_for_vram(uint64_t vram_pool_bytes, bool is_ws) {
    const uint64_t min_cap = is_ws ? GM_IMPCACHE_WS_MIN_BYTE_CAP : GM_IMPCACHE_APP_MIN_BYTE_CAP;
    const uint64_t max_cap = is_ws ? GM_IMPCACHE_WS_MAX_BYTE_CAP : GM_IMPCACHE_APP_MAX_BYTE_CAP;
    const uint64_t scaled = is_ws ? (vram_pool_bytes / 16ull) : (vram_pool_bytes / 32ull);
    if (scaled < min_cap) return min_cap;
    if (scaled > max_cap) return max_cap;
    return scaled;
}

void gm_impcache_init(gm_impcache_t *c, gm_vk_device_t *vkd, bool is_ws, uint32_t fault_every);
void gm_impcache_resize_budget(gm_impcache_t *c, uint64_t vram_pool_bytes, bool is_ws);
void gm_impcache_destroy(gm_impcache_t *c);
bool gm_impcache_lookup(gm_impcache_t *c, const gm_imp_key_t *key, uint64_t now_ns,
                        VkDeviceMemory *out_mem, VkImage *out_img, bool *out_inited);
bool gm_impcache_insert_sized(gm_impcache_t *c, const gm_imp_key_t *key,
                              VkDeviceMemory mem, VkImage linear_img,
                              void *owner, void (*release_owner)(void *),
                              uint64_t alloc_bytes, uint64_t now_ns);
bool gm_impcache_insert(gm_impcache_t *c, const gm_imp_key_t *key,
                        VkDeviceMemory mem, VkImage linear_img,
                        void *owner, void (*release_owner)(void *), uint64_t now_ns);
void gm_impcache_mark_inited(gm_impcache_t *c, VkDeviceMemory mem);
void gm_impcache_unref(gm_impcache_t *c, VkDeviceMemory mem, uint64_t now_ns);
uint32_t gm_impcache_evict_idle(gm_impcache_t *c, uint64_t now_ns);

/* ---- WindowServer OPTIMAL Hi-Pool VRAM Surface Cache ---- */

typedef struct {
    uint64_t        vs_id;
    uint32_t        iosurface_id;
    uint32_t        width;
    uint32_t        height;
    uint32_t        mtl_fmt;
    VkImage         opt_img;
    VkImageLayout   last_layout;
    uint32_t        last_ios_seed;
    bool            ios_seed_valid;
    gm_mem_alloc_t  vram_mem;
    uint32_t           observed_writes;
    bool               admitted;
    bool               dirty_for_ios;
    bool               needs_read_barrier;
    uint64_t           write_gen;
    bool               has_storage;
    VkImageUsageFlags  vk_usage;
    VkImageCreateFlags image_flags;
    bool               is_class2;
    uint64_t           vram_bytes;
    uint64_t           last_write_ns;
    uint32_t           refcnt;
    bool               occupied;
    /* Optional retained IOSurface owner (prevents kernel IOSurfaceID reuse while cached). */
    void           *ios_owner;
    void          (*ios_release)(void *);
} gm_vram_surf_entry_t;

typedef struct {
    gm_vk_device_t      *vkd;
    gm_memory_pool_t    *pool;
    gm_mutex_t           surface_mu;     /* Rank 3 (always acquired BEFORE pool_mu Rank 5) */
    bool                 enabled;
    bool                 is_ws;
    uint64_t             next_id;
    gm_vram_surf_entry_t entries[GM_VS_CACHE_CAP];
    uint64_t             flushes_completed;
    uint64_t             capture_exclusions;
    uint32_t             vram_pressure_level;
    uint64_t             class2_vram_bytes;
    uint64_t             class2_cap_normal;
    uint64_t             class2_cap_warn;
    uint64_t             class2_cap_critical;
    uint64_t             last_submit_ns;
    uint64_t             quiesce_deferrals;
} gm_vram_surf_cache_t;

void gm_vs_cache_init(gm_vram_surf_cache_t *vc, gm_vk_device_t *vkd,
                      gm_memory_pool_t *pool, bool is_ws, bool kill_flag);
void gm_vs_cache_destroy(gm_vram_surf_cache_t *vc);

/* Exclude screen-capture / readback callers from staying resident in OPTIMAL VRAM. */
bool gm_vs_caller_is_capture(const char *caller_sym);

/* ---- Refcounted LRU Cache for Imported Producer GPU Timeline Fences ---- */
#define GM_SHADOW_FENCE_CACHE_CAP 32u

typedef int  (*gm_shadow_fence_import_fn)(void *ctx, uint64_t export_token, VkSemaphore *out_sem);
typedef void (*gm_shadow_fence_destroy_fn)(void *ctx, VkSemaphore sem);

typedef struct {
    bool        occupied;
    uint64_t    export_token;
    VkSemaphore sem;
    uint64_t    last_use;
    uint32_t    refcnt;
} gm_shadow_fence_slot_t;

typedef struct gm_shadow_fence_cache gm_shadow_fence_cache_t;

typedef struct gm_shadow_fence_reap {
    uint64_t                     export_token;
    VkSemaphore                  sem;
    bool                         canceled;
    gm_shadow_fence_cache_t     *cache;
    struct gm_shadow_fence_reap *next;
} gm_shadow_fence_reap_t;

struct gm_shadow_fence_cache {
    gm_memory_pool_t          *pool;
    void                      *cb_ctx;
    gm_shadow_fence_import_fn  import_fn;
    gm_shadow_fence_destroy_fn destroy_fn;
    pthread_mutex_t            import_mu;
    pthread_mutex_t            cache_mu;
    gm_shadow_fence_slot_t     slots[GM_SHADOW_FENCE_CACHE_CAP];
    uint64_t                   clock;
    gm_shadow_fence_reap_t    *pending_reap;
};

void        gm_shadow_fence_cache_init(gm_shadow_fence_cache_t *c,
                                       gm_memory_pool_t *pool,
                                       void *cb_ctx,
                                       gm_shadow_fence_import_fn import_fn,
                                       gm_shadow_fence_destroy_fn destroy_fn);
void        gm_shadow_fence_cache_destroy(gm_shadow_fence_cache_t *c);
VkSemaphore gm_shadow_fence_cache_acquire(gm_shadow_fence_cache_t *c, uint64_t export_token);
void        gm_shadow_fence_cache_release(gm_shadow_fence_cache_t *c, uint64_t export_token);

void gm_vs_cache_set_vram_pressure(gm_vram_surf_cache_t *vc, uint32_t pressure_level);
uint64_t gm_vs_cache_class2_active_cap(const gm_vram_surf_cache_t *vc);
bool gm_vs_cache_class2_over_cap(gm_vram_surf_cache_t *vc);
uint32_t gm_vs_cache_evict_class2_for_pressure(gm_vram_surf_cache_t *vc,
                                               bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                               void *flush_ctx);

/* Record latest WindowServer compositor submit timestamp for 50 ms idle-flush quiescence. */
void gm_vs_cache_note_submit(gm_vram_surf_cache_t *vc, uint64_t submit_ns);

/* Observe write & promote recurring Class 2 WindowServer surfaces with GFX12 DCC format list. */
VkResult gm_vs_cache_observe_and_bind(gm_vram_surf_cache_t *vc,
                                      uint32_t iosurface_id,
                                      uint32_t width, uint32_t height,
                                      uint32_t mtl_fmt,
                                      const char *caller_sym,
                                      uint64_t now_ns,
                                      VkImage *out_img,
                                      uint64_t *out_vs_id);
VkResult gm_vs_cache_observe_and_bind_owned(gm_vram_surf_cache_t *vc,
                                            uint32_t iosurface_id,
                                            uint32_t width, uint32_t height,
                                            uint32_t mtl_fmt,
                                            const char *caller_sym,
                                            uint64_t now_ns,
                                            void *ios_owner,
                                            void (*ios_release)(void *),
                                            VkImage *out_img,
                                            uint64_t *out_vs_id);
VkResult gm_vs_cache_observe_and_bind_owned_ex(gm_vram_surf_cache_t *vc,
                                               uint32_t iosurface_id,
                                               uint32_t width, uint32_t height,
                                               uint32_t mtl_fmt,
                                               const char *caller_sym,
                                               uint64_t now_ns,
                                               bool require_storage,
                                               void *ios_owner,
                                               void (*ios_release)(void *),
                                               VkImage *out_img,
                                               uint64_t *out_vs_id,
                                               bool *out_is_new,
                                               VkImageLayout *out_layout,
                                               VkImageUsageFlags *out_vk_usage,
                                               VkImageCreateFlags *out_image_flags,
                                               bool *out_has_storage);

/* Bind or immediately admit a Class 1 WindowServer display surface into persistent VRAM. */
VkResult gm_vs_cache_bind_display(gm_vram_surf_cache_t *vc,
                                  uint32_t iosurface_id,
                                  uint32_t width, uint32_t height,
                                  uint32_t mtl_fmt,
                                  uint64_t now_ns,
                                  VkImage *out_img,
                                  uint64_t *out_vs_id,
                                  bool *out_is_new,
                                  VkImageLayout *out_layout);
VkResult gm_vs_cache_bind_display_owned(gm_vram_surf_cache_t *vc,
                                        uint32_t iosurface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t mtl_fmt,
                                        uint64_t now_ns,
                                        void *ios_owner,
                                        void (*ios_release)(void *),
                                        VkImage *out_img,
                                        uint64_t *out_vs_id,
                                        bool *out_is_new,
                                        VkImageLayout *out_layout);
VkResult gm_vs_cache_bind_display_owned_ex(gm_vram_surf_cache_t *vc,
                                           uint32_t iosurface_id,
                                           uint32_t width, uint32_t height,
                                           uint32_t mtl_fmt,
                                           uint64_t now_ns,
                                           bool require_storage,
                                           void *ios_owner,
                                           void (*ios_release)(void *),
                                           VkImage *out_img,
                                           uint64_t *out_vs_id,
                                           bool *out_is_new,
                                           VkImageLayout *out_layout,
                                           VkImageUsageFlags *out_vk_usage,
                                           VkImageCreateFlags *out_image_flags,
                                           bool *out_has_storage);
/* Lookup an already-resident VRAM surface without allocating (for read-only WS wraps). */
bool gm_vs_cache_lookup_existing(gm_vram_surf_cache_t *vc,
                                 uint32_t iosurface_id,
                                 uint32_t width, uint32_t height,
                                 uint32_t mtl_fmt,
                                 VkImage *out_img,
                                 uint64_t *out_vs_id,
                                 VkImageLayout *out_layout,
                                 uint32_t *out_ios_seed,
                                 bool *out_seed_valid);
bool gm_vs_cache_lookup_existing_ex(gm_vram_surf_cache_t *vc,
                                    uint32_t iosurface_id,
                                    uint32_t width, uint32_t height,
                                    uint32_t mtl_fmt,
                                    VkImage *out_img,
                                    uint64_t *out_vs_id,
                                    VkImageLayout *out_layout,
                                    uint32_t *out_ios_seed,
                                    bool *out_seed_valid,
                                    VkImageUsageFlags *out_vk_usage,
                                    VkImageCreateFlags *out_image_flags,
                                    bool *out_has_storage,
                                    bool *out_needs_read_barrier,
                                    uint64_t *out_write_gen);
void gm_vs_cache_clear_read_barrier(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t seen_write_gen);
void gm_vs_cache_set_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id, VkImageLayout layout);
VkImageLayout gm_vs_cache_get_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id);
bool gm_vs_cache_seed_matches(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed);
void gm_vs_cache_set_seed(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed, bool mark_dirty, uint64_t now_ns);
bool gm_vs_cache_flush_one(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                           void (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                           void *ctx);
uint32_t gm_vs_cache_flush_iosurface(gm_vram_surf_cache_t *vc, uint32_t iosurface_id,
                                     void (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                     void *ctx);

void gm_vs_cache_put(gm_vram_surf_cache_t *vc, uint64_t vs_id);
void gm_vs_cache_mark_dirty(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t now_ns);
uint32_t gm_vs_cache_flush_idle(gm_vram_surf_cache_t *vc, uint64_t now_ns,
                                void (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                void *ctx);

/* ---- IOSurface Byte-Range Alias Detector ---- */
typedef struct {
    uintptr_t tex_handle;
    uint32_t  iosurface_id;
    uint64_t  offset;
    uint64_t  length;
    bool      dirty;
    bool      active;
} gm_alias_binding_t;

typedef struct {
    bool               enabled;
    gm_alias_binding_t items[GM_ALIAS_MAX_ENTRIES];
    uint32_t           count;
} gm_ioalias_t;

void     gm_ioalias_init(gm_ioalias_t *a, bool enabled);
bool     gm_ioalias_register(gm_ioalias_t *a, uintptr_t tex, uint32_t sid,
                             uint64_t offset, uint64_t length);
void     gm_ioalias_unregister(gm_ioalias_t *a, uintptr_t tex);
bool     gm_ioalias_overlaps(const gm_ioalias_t *a, uintptr_t tex_a, uintptr_t tex_b);
uint32_t gm_ioalias_mark_overlapping_dirty(gm_ioalias_t *a, uintptr_t writer_tex);

/* ---- Resource Ledger ---- */
typedef struct {
    uint64_t resource_id;
    uint32_t kind;
    uint64_t bytes;
    uint32_t active_uses;
    uint64_t touch_count;
    bool     occupied;
} gm_ledger_entry_t;

typedef struct {
    gm_ledger_entry_t entries[GM_LEDGER_MAX_ENTRIES];
    uint32_t          count;
    uint64_t          total_releases;
} gm_ledger_t;

void gm_ledger_init(gm_ledger_t *l);
bool gm_ledger_insert(gm_ledger_t *l, uint64_t id, uint32_t kind, uint64_t bytes);
bool gm_ledger_touch(gm_ledger_t *l, uint64_t id);
bool gm_ledger_untouch(gm_ledger_t *l, uint64_t id);
bool gm_ledger_remove(gm_ledger_t *l, uint64_t id);
const gm_ledger_entry_t *gm_ledger_find(const gm_ledger_t *l, uint64_t id);

/* ---- Multi-Slot Scanout Flip & Adaptive Condvar Present Hold ---- */
typedef struct {
    int32_t x, y, w, h;
} gm_rect_t;

typedef struct {
    gm_mutex_t      surface_mu; /* Rank 3 */
    pthread_cond_t  hold_cond;
    bool            active;
    uint32_t        num_slots;
    bool            inflight[GM_DF_MAX_SLOTS];
    bool            superseded[GM_DF_MAX_SLOTS];
    uint32_t        slot_sid[GM_DF_MAX_SLOTS];
    uint64_t        slot_commit[GM_DF_MAX_SLOTS];
    uint32_t        slot_retries[GM_DF_MAX_SLOTS];
    gm_rect_t       slot_damage[GM_DF_MAX_SLOTS];

    /* Adaptive Present Hold state. */
    uint32_t        single_pass_streak;
    bool            hold_armed;
    uint64_t        hold_window_ns;
    uint64_t        last_single_submit_ns;
    uint64_t        wake_comp_count;
    uint64_t        wake_superseded_count;
    uint64_t        wake_timeout_count;
} gm_dispflip_t;

void gm_dispflip_init(gm_dispflip_t *df, uint32_t num_slots);
void gm_dispflip_destroy(gm_dispflip_t *df);
int  gm_dispflip_acquire_slot(gm_dispflip_t *df, uint32_t sid, uint64_t commit_order,
                              const gm_rect_t *damage);
bool gm_dispflip_retry_slot(gm_dispflip_t *df, int slot);
void gm_dispflip_complete_slot(gm_dispflip_t *df, int slot);
void gm_dispflip_supersede_older(gm_dispflip_t *df, uint32_t sid, uint64_t newer_commit);
bool gm_dispflip_is_superseded(gm_dispflip_t *df, int slot);
void gm_dispflip_note_frame(gm_dispflip_t *df, bool is_comp_commit, uint64_t now_ns);

/* Blocks on hold_cond under surface_mu (never nanosleep); returns 1 if woken by COMP/supersede, 0 on timeout. */
int  gm_dispflip_present_hold_wait(gm_dispflip_t *df, int slot, uint64_t wait_ns);

gm_rect_t gm_rect_union(gm_rect_t a, gm_rect_t b);
gm_rect_t gm_rect_clamp(gm_rect_t r, int32_t max_w, int32_t max_h);

#ifndef GM_SCAN_SLOT_TRANSIENT_BUSY
#define GM_SCAN_SLOT_TRANSIENT_BUSY (-2)
#endif

/* Per-surface DisplayPipe sync contribution for a WindowServer display texture:
 * - disp_slot == -2 (suppressed same-geometry secondary 'BGRA' on a 10-bit/HDR10 primary,
 *   skipped by gm_cb_publish_iosurfaces) never requires DisplayPipe sync.
 * - Different-geometry Display 1 (disp_slot == -1, needs_vs_flush == true) or any active
 *   display surface that structurally declined in-CB scanout (scan_slot == -1) requires sync.
 * - Transient 3-slot contention (scan_slot == GM_SCAN_SLOT_TRANSIENT_BUSY) on an active
 *   Display 0 surface (needs_vs_flush == false) stays asynchronous on gm_scanout_present_queue(). */
static inline bool gm_cb_disp_surface_needs_sync(int disp_slot,
                                                 int scan_slot,
                                                 bool check_prepared_slots,
                                                 bool needs_vs_flush) {
    if (check_prepared_slots && disp_slot == -2) return false;
    if (needs_vs_flush) return true;
    if (check_prepared_slots && scan_slot == GM_SCAN_SLOT_TRANSIENT_BUSY) return false;
    return check_prepared_slots && scan_slot < 0;
}

/* Returns true when an unscanned Display 0 surface should dispatch its scanout fallback
 * asynchronously onto gm_scanout_present_queue() instead of blocking ws_main_thread. */
static inline bool gm_cb_should_async_present_fallback(bool scanout_active,
                                                       bool needs_vs_flush,
                                                       int scan_slot) {
    return scanout_active && !needs_vs_flush && scan_slot == GM_SCAN_SLOT_TRANSIENT_BUSY;
}

/* Per-CB WindowServer DisplayPipe completion-sync decision: returns true when any active
 * (non-suppressed) display surface written by the CB requires GPU completion + IOSurface
 * DRAM flush before returning to WindowServer. Display-0-only rdna4scan CBs return false
 * so the zero-wait submit fast path stays intact. */
static inline bool gm_cb_needs_display_pipe_sync(bool is_ws,
                                                 bool has_disp,
                                                 bool scanout_active,
                                                 bool any_disp_needs_vs_flush,
                                                 bool any_disp_unscanned) {
    if (!is_ws || !has_disp) return false;
    if (!scanout_active) return true;
    return any_disp_needs_vs_flush || any_disp_unscanned;
}

/* Whether a WindowServer GFX command buffer may fire scheduledHandlers and return on GPU
 * submit instead of waiting for GPU retirement and IOSurface DRAM publication. */
static inline bool gm_cb_allow_ws_async_sched(bool is_ws,
                                              bool scanout_active,
                                              bool needs_display_pipe_sync,
                                              bool has_non_vs_ios_write,
                                              bool has_ios_writebacks,
                                              bool has_event_segments,
                                              bool uses_compute_queue,
                                              bool has_pm4_submit,
                                              bool env_async_allowed) {
    if (!is_ws || !scanout_active || needs_display_pipe_sync) return false;
    return !has_non_vs_ios_write && !has_ios_writebacks &&
           !has_event_segments && !uses_compute_queue &&
           !has_pm4_submit && env_async_allowed;
}

/* Imported host-memory buffer-backed linear texture policy: default ON unless
 * GARNET_NO_BUF_TEX_LINEAR_IMPORTED=1 is explicitly set. */
static inline bool gm_buf_tex_linear_imported_policy_enabled(const char *no_imported_env) {
    return !(no_imported_env != NULL && no_imported_env[0] == '1' && no_imported_env[1] == '\0');
}

/* Whether an IOSurface GPU write requires legacy DRAM staging & synchronous completion sync.
 * Shared-VRAM IOAccelResource2 surfaces synchronize across processes via 64-bit GPU timeline
 * semaphores and kernel SDMA pageon/pageoff, so they bypass legacy staging when a GPU timeline
 * is available (failing closed to synchronous completion if no timeline exists). */
static inline bool gm_cb_iosurface_write_needs_staging_sync(bool is_vs_owned,
                                                            bool is_ioaccel_shared_vram,
                                                            bool has_gpu_timeline) {
    if (is_vs_owned) return false;
    if (is_ioaccel_shared_vram) return !has_gpu_timeline;
    return true;
}

/* Whether waitUntilScheduled must block until GPU completion instead of returning on submit. */
static inline bool gm_cb_wait_scheduled_needs_completion(bool has_ios_handoff,
                                                         bool schedule_after_publish,
                                                         bool allow_ws_async_sched,
                                                         bool only_ioaccel_shared_vram_published) {
    if (has_ios_handoff) return true;
    if (!schedule_after_publish) return false;
    if (only_ioaccel_shared_vram_published) return false;
    return !allow_ws_async_sched;
}

/* Extended waitUntilScheduled completion-sync policy:
 * - GARNET_SYNC_WAIT_SCHEDULED=1 (force_sync_env) forces completion wait for triage.
 * - Real non-ioaccel_vram (host_import CPU staging) handoffs, event-segmented CBs,
 *   un-run scheduledHandlers, or unsubmitted ioaccel_vram publishes require completion
 *   + CPU publish before returning.
 * - Pure ioaccel_vram CBs published with a GPU timeline syncobj (!has_non_ioaccel_ios_write
 *   && ioaccel_shared_writes_published && !has_event_segments && !has_sched_handlers)
 *   return once submitted, scheduledHandlers finish, and status reaches Scheduled. */
static inline bool gm_cb_wait_scheduled_needs_completion_ex(bool force_sync_env,
                                                            bool has_ios_handoff,
                                                            bool schedule_after_publish,
                                                            bool allow_ws_async_sched,
                                                            bool has_non_ioaccel_ios_write,
                                                            bool has_ioaccel_writes,
                                                            bool ioaccel_shared_writes_published,
                                                            bool has_event_segments,
                                                            bool has_sched_handlers) {
    if (force_sync_env) return true;
    if (has_ios_handoff) return true;
    if (has_event_segments || has_sched_handlers) return true;
    if (has_ioaccel_writes && !ioaccel_shared_writes_published) return true;
    const bool only_ioaccel_published =
        ioaccel_shared_writes_published && !has_non_ioaccel_ios_write;
    if (only_ioaccel_published) return false;
    return gm_cb_wait_scheduled_needs_completion(
        has_ios_handoff, schedule_after_publish, allow_ws_async_sched, only_ioaccel_published);
}

/* Returns true for processes whose cross-process IOSurface presentation assumes
 * drawn-first synchronous completion inside waitUntilScheduled (e.g. SimMetalHost). */
static inline bool gm_cb_proc_requires_drawn_first_sched(const char *progname) {
    if (!progname || !progname[0]) return false;
    const char *base = progname;
    for (const char *p = progname; *p; ++p) {
        if (*p == '/') base = p + 1;
    }
    return strcmp(base, "SimMetalHost") == 0;
}

/* Resolves forced completion-wait policy for waitUntilScheduled:
 * GARNET_SYNC_WAIT_SCHEDULED=0 disables forced sync (kill-switch), =1 forces sync
 * for any process, and unset enables drawn-first sync for SimMetalHost. */
static inline bool gm_cb_sync_wait_sched_policy(const char *progname, const char *sync_env) {
    if (sync_env && sync_env[0] == '0' && sync_env[1] == '\0') return false;
    if (sync_env && sync_env[0] == '1' && sync_env[1] == '\0') return true;
    return gm_cb_proc_requires_drawn_first_sched(progname);
}

/* Whether periodic idle VRAM->DRAM readback should run: shared-VRAM IOAccelResource2 surfaces
 * never enroll (IOSurfaceLock triggers kernel pageoff on demand); WindowServer OPTIMAL+DCC
 * display surfaces flush to DRAM only when capture/Screen Sharing or explicit readback is active. */
static inline bool gm_vs_idle_flush_should_run(bool is_ioaccel_shared_vram,
                                               bool capture_active,
                                               bool explicit_readback) {
    if (is_ioaccel_shared_vram) return false;
    return capture_active || explicit_readback;
}

/* Returns true when an IOAccelResource2 sync_seed observed an external GPU or CPU write
 * (SDMA pageon completed, synced IOSurface seed changed, or remote timeline fence changed),
 * requiring consumer L2 invalidation / layout barrier while keeping unchanged read-after-read free. */
static inline bool gm_ioaccel_sync_did_external_write(bool did_pageon,
                                                      uint32_t prev_seed,
                                                      uint32_t synced_seed,
                                                      uint64_t prev_token,
                                                      uint64_t prev_val,
                                                      uint64_t out_token,
                                                      uint64_t out_val) {
    if (did_pageon) return true;
    if (synced_seed != prev_seed) return true;
    if (out_token != 0ull && out_val != 0ull &&
        (out_token != prev_token || out_val != prev_val)) {
        return true;
    }
    return false;
}

/* Kernel RDNA4N_IOACCEL_IMPORT_F_WRITABLE decision: only eager-clear cross-process
 * PureVramRecyclePool owner_uid when the descriptor advertises shader/render-target writes
 * (or MTLTextureUsageUnknown == 0), so WindowServer sampling an app's ShaderRead IOSurface
 * keeps same-task live-resize recycling intact. */
static inline bool gm_ioaccel_vram_import_kernel_writable(uint32_t mtl_usage) {
    /* MTLTextureUsageUnknown = 0, ShaderWrite = 1<<1, RenderTarget = 1<<2 */
    return (mtl_usage == 0u) || ((mtl_usage & ((1u << 1) | (1u << 2))) != 0u);
}

/* RADV GPU PTE AMDGPU_VM_PAGE_WRITEABLE decision for imported ioaccel_vram BOs:
 * Metal MTLBlitCommandEncoder (copyFromBuffer:toTexture:, copyFromTexture:toTexture:,
 * generateMipmapsForTexture:) is always valid on any MTLTexture regardless of MTLTextureUsage,
 * matching VK_IMAGE_USAGE_TRANSFER_DST_BIT on the linear VkImage. Mapping the PTE read-only for
 * MTLTextureUsageShaderRead causes GFX12 UTCL2 prot=0x04 rw=1 faults on blit uploads. */
static inline bool gm_ioaccel_vram_import_gpu_writable(uint32_t mtl_usage) {
    (void)mtl_usage;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H */
