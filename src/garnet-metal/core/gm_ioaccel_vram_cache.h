/*
 * gm_ioaccel_vram_cache.h - Bounded LRU and generation-validated caches for:
 *   1. Shared-VRAM IOAccel IOSurface imports (gm_ioaccel_vram_cache_t)
 *   2. Short-TTL negative IOAccel VRAM import cache (gm_ioaccel_vram_neg_cache_t)
 *   3. Standin zero-copy host-imported IOSurface staging buffers (gm_ios_staging_cache_t)
 *
 * Resource destructors run outside cache mutexes so IOKit and Vulkan release
 * calls never contend with concurrent lookups or invert lock ordering.
 */
#ifndef GARNET_METAL_CORE_GM_IOACCEL_VRAM_CACHE_H
#define GARNET_METAL_CORE_GM_IOACCEL_VRAM_CACHE_H

#include "gm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_IOACCEL_VRAM_WS_CAP              64u
#define GM_IOACCEL_VRAM_APP_CAP             32u
#define GM_IOACCEL_VRAM_WS_MIN_BYTES        (256ull << 20)
#define GM_IOACCEL_VRAM_WS_MAX_BYTES        (512ull << 20)
#define GM_IOACCEL_VRAM_APP_MIN_BYTES       (128ull << 20)
#define GM_IOACCEL_VRAM_APP_MAX_BYTES       (256ull << 20)
#define GM_IOACCEL_VRAM_IDLE_TTL_NS         UINT64_C(2000000000) /* 2.0 s normal idle TTL */
#define GM_IOACCEL_VRAM_HIGH_TTL_NS         UINT64_C(500000000)  /* 0.5 s high VRAM pressure TTL */
#define GM_IOACCEL_VRAM_CHURN_MISS_THRESH   8u
#define GM_IOACCEL_VRAM_CHURN_TTL_NS        UINT64_C(1000000000) /* 1.0 s resize miss-churn TTL */
#define GM_IOACCEL_VRAM_CHURN_CAP_DIV       2u
#define GM_IOACCEL_VRAM_CHURN_FLOOR_APP     (64ull << 20)
#define GM_IOACCEL_VRAM_CHURN_FLOOR_WS      (128ull << 20)
#define GM_IOACCEL_VRAM_ADMIT_RING_CAP      64u
#define GM_IOACCEL_VRAM_ADMIT_WINDOW_NS     UINT64_C(2000000000) /* 2.0 s 2-hit admission window */
#define GM_IOACCEL_VRAM_MAX_DEAD_BATCH      GM_IOACCEL_VRAM_WS_CAP

#define GM_IOACCEL_VRAM_NEG_CAP                 16u
#define GM_IOACCEL_VRAM_NEG_TTL_NS              UINT64_C(2000000000)  /* 2.0 s transient negative TTL */
#define GM_IOACCEL_VRAM_NEG_UNSUPPORTED_TTL_NS  UINT64_C(10000000000) /* 10.0 s usage/DCC-mismatch TTL */

#define GM_IOS_STAGING_CAP                  32u
#define GM_IOS_STAGING_WS_BYTES             (256ull << 20)
#define GM_IOS_STAGING_APP_BYTES            (128ull << 20)
#define GM_IOS_STAGING_IDLE_TTL_NS          UINT64_C(2000000000) /* 2.0 s idle TTL */
#define GM_IOS_STAGING_CHURN_MISS_THRESH    8u
#define GM_IOS_STAGING_CHURN_TTL_NS         UINT64_C(250000000)  /* 0.25 s resize miss-churn TTL */
#define GM_IOS_STAGING_CHURN_CAP_DIV        4u
#define GM_IOS_STAGING_ADMIT_RING_CAP       64u
#define GM_IOS_STAGING_ADMIT_WINDOW_NS      UINT64_C(2000000000) /* 2.0 s 2-hit admission window */

/* Default-ON unless GARNET_NO_IOACCEL_VRAM_CACHE=1 (or companion disable var) is set. */
static inline bool gm_ioaccel_vram_cache_env_enabled(const char *env_val) {
    return !(env_val && env_val[0] == '1' && env_val[1] == '\0');
}

/* VRAM-scaled byte cap for the shared-VRAM IOAccel IOSurface cache. */
static inline uint64_t gm_ioaccel_vram_byte_cap_for_vram(uint64_t vram_pool_bytes, bool is_ws) {
    const uint64_t min_cap = is_ws ? GM_IOACCEL_VRAM_WS_MIN_BYTES : GM_IOACCEL_VRAM_APP_MIN_BYTES;
    const uint64_t max_cap = is_ws ? GM_IOACCEL_VRAM_WS_MAX_BYTES : GM_IOACCEL_VRAM_APP_MAX_BYTES;
    const uint64_t scaled = is_ws ? (vram_pool_bytes / 16ull) : (vram_pool_bytes / 32ull);
    if (scaled < min_cap) return min_cap;
    if (scaled > max_cap) return max_cap;
    return scaled;
}

typedef struct {
    uint32_t  iosurface_id;
    uint32_t  pixel_format;
    uint32_t  width;
    uint32_t  height;
    uint32_t  bytes_per_row;
    uint32_t  usage;
    uint32_t  plane;
    uint32_t  swizzle_packed;
    uint64_t  alloc_size;
    uintptr_t host_base;
} gm_ioaccel_vram_key_t;

typedef struct {
    VkDeviceMemory     vram_mem;
    VkImage            img;
    VkImageView        view;
    void              *anchor;
    void              *iosurface;
    uint32_t           ioaccel_resource_id;
    uint32_t           bo_handle;
    uint64_t           bo_size;
    uint32_t           vram_pitch;
    uint32_t           swizzle_mode;
    uint64_t           drm_modifier;
    VkImageUsageFlags  vk_usage;
    VkImageCreateFlags image_flags;
    bool               view_swz;
    bool               pageon_done;
    VkImageLayout      layout;
    uint32_t           synced_seed;
    uint64_t           sync_fence_token;
    uint64_t           sync_fence_val;
    uint64_t           generation;
    uint64_t           write_gen;
} gm_ioaccel_vram_val_t;

typedef struct {
    gm_ioaccel_vram_key_t key;
    gm_ioaccel_vram_val_t val;
    uint32_t              refcnt;
    uint64_t              last_used_ns;
    bool                  occupied;
    bool                  stale;
} gm_ioaccel_vram_entry_t;

typedef void (*gm_ioaccel_vram_destroy_fn)(void *ctx, const gm_ioaccel_vram_val_t *val);
typedef void (*gm_ioaccel_vram_destroy_batch_fn)(void *ctx,
                                                 const gm_ioaccel_vram_val_t *vals,
                                                 uint32_t count);

typedef struct {
    gm_ioaccel_vram_key_t key;
    uint64_t              seen_ns;
    bool                  occupied;
} gm_ioaccel_vram_admit_slot_t;

typedef struct {
    gm_mutex_t                       mu;
    uint32_t                         cap;
    uint32_t                         count;
    uint64_t                         byte_cap;
    uint64_t                         cached_bytes;
    uint64_t                         next_gen;
    uint64_t                         hits;
    uint64_t                         misses;
    uint64_t                         evictions;
    uint64_t                         invalidations;
    uint64_t                         admit_filtered;
    uint64_t                         admit_promoted;
    uint32_t                         consecutive_misses;
    uint32_t                         admit_cursor;
    gm_ioaccel_vram_destroy_fn       destroy_fn;
    void                            *destroy_ctx;
    gm_ioaccel_vram_destroy_batch_fn destroy_batch_fn;
    void                            *destroy_batch_ctx;
    gm_ioaccel_vram_entry_t         *entries;
    gm_ioaccel_vram_admit_slot_t     admit_ring[GM_IOACCEL_VRAM_ADMIT_RING_CAP];
} gm_ioaccel_vram_cache_t;

static inline bool gm_ioaccel_vram_surface_identity_eq(const gm_ioaccel_vram_key_t *a,
                                                       const gm_ioaccel_vram_key_t *b) {
    if (a->plane != b->plane || a->width != b->width || a->height != b->height ||
        a->bytes_per_row != b->bytes_per_row || a->alloc_size != b->alloc_size) {
        return false;
    }
    if (a->host_base != 0u && b->host_base != 0u && a->host_base != b->host_base) {
        return false;
    }
    return true;
}

static inline bool gm_ioaccel_vram_key_eq(const gm_ioaccel_vram_key_t *a,
                                          const gm_ioaccel_vram_key_t *b) {
    return a->iosurface_id == b->iosurface_id &&
           a->pixel_format == b->pixel_format &&
           a->usage == b->usage &&
           a->swizzle_packed == b->swizzle_packed &&
           gm_ioaccel_vram_surface_identity_eq(a, b);
}

static inline uint64_t gm_ioaccel_vram_effective_byte_cap(const gm_ioaccel_vram_cache_t *c,
                                                          uint32_t pressure_level) {
    if (!c) return 0ull;
    if (pressure_level >= 2u) return 0ull;
    uint64_t base = (pressure_level == 1u) ? (c->byte_cap / 2ull) : c->byte_cap;
    uint64_t cap = base;
    if (c->consecutive_misses >= GM_IOACCEL_VRAM_CHURN_MISS_THRESH) {
        cap /= GM_IOACCEL_VRAM_CHURN_CAP_DIV;
        if (pressure_level == 0u) {
            const uint64_t floor_cap = (c->cap >= GM_IOACCEL_VRAM_WS_CAP)
                ? GM_IOACCEL_VRAM_CHURN_FLOOR_WS
                : GM_IOACCEL_VRAM_CHURN_FLOOR_APP;
            const uint64_t clamped_floor = (floor_cap < base) ? floor_cap : base;
            if (cap < clamped_floor) cap = clamped_floor;
        }
    }
    return cap;
}

static inline uint64_t gm_ioaccel_vram_base_byte_cap(const gm_ioaccel_vram_cache_t *c,
                                                     uint32_t pressure_level) {
    if (!c) return 0ull;
    if (pressure_level >= 2u) return 0ull;
    if (pressure_level == 1u) return c->byte_cap / 2ull;
    return c->byte_cap;
}

static inline uint64_t gm_ioaccel_vram_effective_ttl(uint32_t pressure_level) {
    if (pressure_level >= 2u) return 0ull;
    if (pressure_level == 1u) return GM_IOACCEL_VRAM_HIGH_TTL_NS;
    return GM_IOACCEL_VRAM_IDLE_TTL_NS;
}

static inline uint64_t gm_ioaccel_vram_effective_ttl_for_cache(const gm_ioaccel_vram_cache_t *c,
                                                               uint32_t pressure_level) {
    uint64_t ttl = gm_ioaccel_vram_effective_ttl(pressure_level);
    if (c && c->consecutive_misses >= GM_IOACCEL_VRAM_CHURN_MISS_THRESH &&
        ttl > GM_IOACCEL_VRAM_CHURN_TTL_NS) {
        ttl = GM_IOACCEL_VRAM_CHURN_TTL_NS;
    }
    return ttl;
}

static inline void gm_ioaccel_vram_detach_locked(gm_ioaccel_vram_cache_t *c,
                                                 gm_ioaccel_vram_entry_t *e,
                                                 gm_ioaccel_vram_val_t *dead,
                                                 uint32_t *ndead) {
    if (!e->occupied) return;
    const uint64_t sz = e->val.bo_size;
    if (*ndead < GM_IOACCEL_VRAM_MAX_DEAD_BATCH) {
        dead[(*ndead)++] = e->val;
    }
    memset(e, 0, sizeof(*e));
    if (c->count > 0u) c->count--;
    if (c->cached_bytes >= sz) c->cached_bytes -= sz;
    else c->cached_bytes = 0ull;
}

static inline void gm_ioaccel_vram_destroy_batch(const gm_ioaccel_vram_cache_t *c,
                                                 const gm_ioaccel_vram_val_t *dead,
                                                 uint32_t ndead) {
    if (!c || ndead == 0u) return;
    if (c->destroy_batch_fn) {
        c->destroy_batch_fn(c->destroy_batch_ctx, dead, ndead);
        return;
    }
    if (!c->destroy_fn) return;
    for (uint32_t i = 0u; i < ndead; ++i) {
        c->destroy_fn(c->destroy_ctx, &dead[i]);
    }
}

static inline void gm_ioaccel_vram_cache_set_batch_destroy(gm_ioaccel_vram_cache_t *c,
                                                           gm_ioaccel_vram_destroy_batch_fn batch_fn,
                                                           void *batch_ctx) {
    if (!c) return;
    gm_mutex_lock(&c->mu);
    c->destroy_batch_fn = batch_fn;
    c->destroy_batch_ctx = batch_ctx;
    gm_mutex_unlock(&c->mu);
}

static inline uint32_t gm_ioaccel_vram_sweep_idle_locked(gm_ioaccel_vram_cache_t *c,
                                                         uint64_t now_ns,
                                                         uint32_t pressure_level,
                                                         gm_ioaccel_vram_val_t *dead,
                                                         uint32_t *ndead) {
    const uint64_t ttl = gm_ioaccel_vram_effective_ttl_for_cache(c, pressure_level);
    uint32_t evicted = 0u;
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_ioaccel_vram_entry_t *e = &c->entries[i];
        if (!e->occupied || e->refcnt != 0u) continue;
        const bool expired = e->stale ||
                             (now_ns == UINT64_MAX) ||
                             (ttl == 0ull) ||
                             (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= ttl);
        if (expired) {
            gm_ioaccel_vram_detach_locked(c, e, dead, ndead);
            c->evictions++;
            evicted++;
        }
    }
    return evicted;
}

static inline uint32_t gm_ioaccel_vram_evict_to_budget_locked(gm_ioaccel_vram_cache_t *c,
                                                              uint64_t target_bytes,
                                                              gm_ioaccel_vram_val_t *dead,
                                                              uint32_t *ndead) {
    uint32_t evicted = 0u;
    while (c->cached_bytes > target_bytes) {
        int lru = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < c->cap; ++i) {
            gm_ioaccel_vram_entry_t *e = &c->entries[i];
            if (e->occupied && e->refcnt == 0u && e->last_used_ns < oldest) {
                oldest = e->last_used_ns;
                lru = (int)i;
            }
        }
        if (lru < 0) break;
        gm_ioaccel_vram_detach_locked(c, &c->entries[lru], dead, ndead);
        c->evictions++;
        evicted++;
    }
    return evicted;
}

static inline void gm_ioaccel_vram_invalidate_recycled_locked(gm_ioaccel_vram_cache_t *c,
                                                              const gm_ioaccel_vram_key_t *key,
                                                              gm_ioaccel_vram_val_t *dead,
                                                              uint32_t *ndead) {
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_ioaccel_vram_entry_t *e = &c->entries[i];
        if (!e->occupied || e->key.iosurface_id != key->iosurface_id) continue;
        if (gm_ioaccel_vram_surface_identity_eq(&e->key, key)) continue;
        c->invalidations++;
        if (e->refcnt == 0u) {
            gm_ioaccel_vram_detach_locked(c, e, dead, ndead);
            c->evictions++;
        } else {
            e->stale = true;
        }
    }
}

static inline void gm_ioaccel_vram_cache_init(gm_ioaccel_vram_cache_t *c,
                                              uint64_t vram_pool_bytes,
                                              bool is_ws,
                                              gm_ioaccel_vram_destroy_fn destroy_fn,
                                              void *destroy_ctx) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->cap = is_ws ? GM_IOACCEL_VRAM_WS_CAP : GM_IOACCEL_VRAM_APP_CAP;
    c->byte_cap = gm_ioaccel_vram_byte_cap_for_vram(vram_pool_bytes, is_ws);
    c->destroy_fn = destroy_fn;
    c->destroy_ctx = destroy_ctx;
    c->entries = (gm_ioaccel_vram_entry_t *)calloc(c->cap, sizeof(*c->entries));
    gm_mutex_init(&c->mu, GM_LOCK_RANK_CACHE, "ioaccel_vram_cache_mu");
}

static inline void gm_ioaccel_vram_cache_destroy(gm_ioaccel_vram_cache_t *c) {
    if (!c) return;
    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;
    gm_mutex_lock(&c->mu);
    if (c->entries) {
        for (uint32_t i = 0u; i < c->cap; ++i) {
            gm_ioaccel_vram_detach_locked(c, &c->entries[i], dead, &ndead);
        }
        free(c->entries);
        c->entries = NULL;
    }
    gm_mutex_unlock(&c->mu);
    if (c->destroy_fn) {
        for (uint32_t i = 0u; i < ndead; ++i) {
            c->destroy_fn(c->destroy_ctx, &dead[i]);
        }
    } else if (c->destroy_batch_fn && ndead > 0u) {
        c->destroy_batch_fn(c->destroy_batch_ctx, dead, ndead);
    }
    gm_mutex_destroy(&c->mu);
}

static inline bool gm_ioaccel_vram_cache_lookup(gm_ioaccel_vram_cache_t *c,
                                                const gm_ioaccel_vram_key_t *key,
                                                uint64_t now_ns,
                                                uint32_t pressure_level,
                                                gm_ioaccel_vram_val_t *out_val) {
    if (!c || !key || !c->entries || key->iosurface_id == 0u) return false;
    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;
    bool found = false;

    gm_mutex_lock(&c->mu);
    (void)gm_ioaccel_vram_sweep_idle_locked(c, now_ns, pressure_level, dead, &ndead);
    gm_ioaccel_vram_invalidate_recycled_locked(c, key, dead, &ndead);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_ioaccel_vram_entry_t *e = &c->entries[i];
        if (!e->occupied || e->stale) continue;
        if (gm_ioaccel_vram_key_eq(&e->key, key)) {
            e->refcnt++;
            e->last_used_ns = now_ns;
            c->hits++;
            c->consecutive_misses = 0u;
            if (out_val) *out_val = e->val;
            found = true;
            break;
        }
    }
    if (!found) {
        c->misses++;
        if (c->consecutive_misses < UINT32_MAX) c->consecutive_misses++;
        if (c->consecutive_misses >= GM_IOACCEL_VRAM_CHURN_MISS_THRESH) {
            (void)gm_ioaccel_vram_sweep_idle_locked(c, now_ns, pressure_level, dead, &ndead);
            const uint64_t churn_cap = gm_ioaccel_vram_effective_byte_cap(c, pressure_level);
            if (c->cached_bytes > churn_cap) {
                (void)gm_ioaccel_vram_evict_to_budget_locked(c, churn_cap, dead, &ndead);
            }
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ioaccel_vram_destroy_batch(c, dead, ndead);
    return found;
}

/* 2-hit admission filter: 1-shot resize surfaces are seen once and stay uncached
 * (zero dead VRAM / zero anchor pinning / zero eviction storms); steady-state
 * swapchain surfaces match on their 2nd sighting within the admission window and
 * promote into the cache. */
static inline bool gm_ioaccel_vram_cache_observe_miss(gm_ioaccel_vram_cache_t *c,
                                                      const gm_ioaccel_vram_key_t *key,
                                                      uint64_t now_ns) {
    if (!c || !key || key->iosurface_id == 0u) return false;
    bool promote = false;
    gm_mutex_lock(&c->mu);
    int recycle_slot = -1;
    int free_slot = -1;
    for (uint32_t i = 0u; i < GM_IOACCEL_VRAM_ADMIT_RING_CAP; ++i) {
        gm_ioaccel_vram_admit_slot_t *s = &c->admit_ring[i];
        if (!s->occupied) {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (now_ns >= s->seen_ns && (now_ns - s->seen_ns) >= GM_IOACCEL_VRAM_ADMIT_WINDOW_NS) {
            s->occupied = false;
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (s->key.iosurface_id == key->iosurface_id) {
            if (gm_ioaccel_vram_key_eq(&s->key, key)) {
                s->occupied = false;
                promote = true;
                c->admit_promoted++;
                break;
            }
            if (!gm_ioaccel_vram_surface_identity_eq(&s->key, key)) {
                s->occupied = false;
                if (recycle_slot < 0) recycle_slot = (int)i;
            }
        }
    }
    if (!promote) {
        int slot = (recycle_slot >= 0) ? recycle_slot : free_slot;
        if (slot < 0) {
            slot = (int)(c->admit_cursor % GM_IOACCEL_VRAM_ADMIT_RING_CAP);
            c->admit_cursor = (c->admit_cursor + 1u) % GM_IOACCEL_VRAM_ADMIT_RING_CAP;
        }
        c->admit_ring[slot] = (gm_ioaccel_vram_admit_slot_t){
            .key = *key,
            .seen_ns = now_ns,
            .occupied = true,
        };
        c->admit_filtered++;
    }
    gm_mutex_unlock(&c->mu);
    return promote;
}

static inline bool gm_ioaccel_vram_cache_insert(gm_ioaccel_vram_cache_t *c,
                                                const gm_ioaccel_vram_key_t *key,
                                                const gm_ioaccel_vram_val_t *val_in,
                                                uint64_t now_ns,
                                                uint32_t pressure_level,
                                                uint64_t *out_gen) {
    if (out_gen) *out_gen = 0ull;
    if (!c || !key || !val_in || !c->entries || key->iosurface_id == 0u) return false;
    if (val_in->vram_mem == VK_NULL_HANDLE || val_in->img == VK_NULL_HANDLE ||
        val_in->view == VK_NULL_HANDLE || val_in->bo_size == 0ull) {
        return false;
    }

    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;
    bool inserted = false;

    gm_mutex_lock(&c->mu);
    (void)gm_ioaccel_vram_sweep_idle_locked(c, now_ns, pressure_level, dead, &ndead);
    gm_ioaccel_vram_invalidate_recycled_locked(c, key, dead, &ndead);

    const uint64_t base_cap = gm_ioaccel_vram_base_byte_cap(c, pressure_level);
    uint64_t eff_cap = gm_ioaccel_vram_effective_byte_cap(c, pressure_level);
    /* Under miss-churn tightening, preserve a 1-entry floor up to base_cap so the
     * final settled post-resize surface still inserts and immediately hits next frame. */
    if (base_cap > 0ull && val_in->bo_size <= base_cap && eff_cap < val_in->bo_size) {
        eff_cap = val_in->bo_size;
    }
    if (eff_cap > 0ull && val_in->bo_size <= eff_cap) {
        bool duplicate = false;
        for (uint32_t i = 0u; i < c->cap; ++i) {
            gm_ioaccel_vram_entry_t *e = &c->entries[i];
            if (e->occupied && !e->stale && gm_ioaccel_vram_key_eq(&e->key, key)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            const uint64_t target = eff_cap - val_in->bo_size;
            (void)gm_ioaccel_vram_evict_to_budget_locked(c, target, dead, &ndead);
            int free_slot = -1;
            int lru_slot = -1;
            uint64_t oldest = UINT64_MAX;
            for (uint32_t i = 0u; i < c->cap; ++i) {
                gm_ioaccel_vram_entry_t *e = &c->entries[i];
                if (!e->occupied) {
                    if (free_slot < 0) free_slot = (int)i;
                    continue;
                }
                if (e->refcnt == 0u && e->last_used_ns < oldest) {
                    oldest = e->last_used_ns;
                    lru_slot = (int)i;
                }
            }
            int slot = free_slot;
            if (slot < 0 && lru_slot >= 0) {
                gm_ioaccel_vram_detach_locked(c, &c->entries[lru_slot], dead, &ndead);
                c->evictions++;
                slot = lru_slot;
            }
            if (slot >= 0 && (c->cached_bytes + val_in->bo_size) <= eff_cap) {
                gm_ioaccel_vram_val_t v = *val_in;
                v.pageon_done = false;
                v.generation = ++c->next_gen;
                c->entries[slot] = (gm_ioaccel_vram_entry_t){
                    .key = *key,
                    .val = v,
                    .refcnt = 1u,
                    .last_used_ns = now_ns,
                    .occupied = true,
                    .stale = false,
                };
                c->count++;
                c->cached_bytes += v.bo_size;
                if (out_gen) *out_gen = v.generation;
                inserted = true;
            }
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ioaccel_vram_destroy_batch(c, dead, ndead);
    return inserted;
}

static inline void gm_ioaccel_vram_cache_unref(gm_ioaccel_vram_cache_t *c,
                                               VkDeviceMemory vram_mem,
                                               uint64_t now_ns,
                                               uint32_t pressure_level) {
    if (!c || !c->entries || vram_mem == VK_NULL_HANDLE) return;
    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;

    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_ioaccel_vram_entry_t *e = &c->entries[i];
        if (!e->occupied || e->val.vram_mem != vram_mem) continue;
        if (e->refcnt > 0u) e->refcnt--;
        e->last_used_ns = now_ns;
        if (e->refcnt == 0u && (e->stale || pressure_level >= 2u)) {
            gm_ioaccel_vram_detach_locked(c, e, dead, &ndead);
            c->evictions++;
        }
        break;
    }
    const uint64_t eff_cap = gm_ioaccel_vram_effective_byte_cap(c, pressure_level);
    if (c->cached_bytes > eff_cap) {
        (void)gm_ioaccel_vram_evict_to_budget_locked(c, eff_cap, dead, &ndead);
    }
    gm_mutex_unlock(&c->mu);

    gm_ioaccel_vram_destroy_batch(c, dead, ndead);
}

static inline void gm_ioaccel_vram_cache_set_layout(gm_ioaccel_vram_cache_t *c,
                                                    VkDeviceMemory vram_mem,
                                                    VkImageLayout layout) {
    if (!c || !c->entries || vram_mem == VK_NULL_HANDLE) return;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].val.vram_mem == vram_mem) {
            c->entries[i].val.layout = layout;
            break;
        }
    }
    gm_mutex_unlock(&c->mu);
}

static inline uint64_t gm_ioaccel_vram_cache_note_write(gm_ioaccel_vram_cache_t *c,
                                                        VkDeviceMemory vram_mem) {
    if (!c || !c->entries || vram_mem == VK_NULL_HANDLE) return 0ull;
    uint64_t gen = 0ull;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].val.vram_mem == vram_mem) {
            gen = ++c->entries[i].val.write_gen;
            break;
        }
    }
    gm_mutex_unlock(&c->mu);
    return gen;
}

static inline bool gm_ioaccel_vram_cache_sync_state(gm_ioaccel_vram_cache_t *c,
                                                    VkDeviceMemory vram_mem,
                                                    VkImageLayout *out_layout,
                                                    uint64_t *out_write_gen) {
    if (!c || !c->entries || vram_mem == VK_NULL_HANDLE) return false;
    bool found = false;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].val.vram_mem == vram_mem) {
            if (out_layout) *out_layout = c->entries[i].val.layout;
            if (out_write_gen) *out_write_gen = c->entries[i].val.write_gen;
            found = true;
            break;
        }
    }
    gm_mutex_unlock(&c->mu);
    return found;
}

static inline uint32_t gm_ioaccel_vram_cache_invalidate_id(gm_ioaccel_vram_cache_t *c,
                                                           uint32_t iosurface_id) {
    if (!c || !c->entries || iosurface_id == 0u) return 0u;
    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;
    uint32_t affected = 0u;

    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_ioaccel_vram_entry_t *e = &c->entries[i];
        if (!e->occupied || e->key.iosurface_id != iosurface_id) continue;
        affected++;
        c->invalidations++;
        if (e->refcnt == 0u) {
            gm_ioaccel_vram_detach_locked(c, e, dead, &ndead);
            c->evictions++;
        } else {
            e->stale = true;
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ioaccel_vram_destroy_batch(c, dead, ndead);
    return affected;
}

static inline uint32_t gm_ioaccel_vram_cache_evict_idle(gm_ioaccel_vram_cache_t *c,
                                                        uint64_t now_ns,
                                                        uint32_t pressure_level) {
    if (!c || !c->entries) return 0u;
    gm_ioaccel_vram_val_t dead[GM_IOACCEL_VRAM_MAX_DEAD_BATCH];
    uint32_t ndead = 0u;
    gm_mutex_lock(&c->mu);
    uint32_t evicted = gm_ioaccel_vram_sweep_idle_locked(c, now_ns, pressure_level, dead, &ndead);
    gm_mutex_unlock(&c->mu);
    gm_ioaccel_vram_destroy_batch(c, dead, ndead);
    return evicted;
}

/* ---- Short-TTL Negative IOAccel VRAM Import Cache ---- */

/* Build a non-zero capability bucket key so usage-specific UNSUPPORTED rejections
 * (e.g. ShaderWrite / non-DCC storage client attaching to an existing DCC BO)
 * never poison DCC-capable ShaderRead/RenderTarget imports of the same IOSurface.
 * usage_key == 0u is reserved for surface-wide failures (e.g. BAD_ARG, NOT_PERM). */
static inline uint32_t gm_ioaccel_vram_neg_usage_key(uint32_t mtl_usage, bool want_storage) {
    uint32_t key = 1u; /* non-zero sentinel */
    if (want_storage) key |= (1u << 1);
    if ((mtl_usage & 0x02u) != 0u) key |= (1u << 2); /* MTLTextureUsageShaderWrite */
    if ((mtl_usage & 0x10u) != 0u) key |= (1u << 3); /* MTLTextureUsagePixelFormatView */
    if (mtl_usage == 0u) key |= (1u << 4);           /* MTLTextureUsageUnknown */
    return key;
}

typedef struct {
    uint32_t iosurface_id;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint32_t usage_key; /* 0 = all usages for this surface; non-zero = specific capability bucket */
    uint64_t ttl_ns;
    uint64_t recorded_ns;
    bool     occupied;
} gm_ioaccel_vram_neg_entry_t;

typedef struct {
    gm_mutex_t                  mu;
    gm_ioaccel_vram_neg_entry_t entries[GM_IOACCEL_VRAM_NEG_CAP];
} gm_ioaccel_vram_neg_cache_t;

static inline void gm_ioaccel_vram_neg_cache_init(gm_ioaccel_vram_neg_cache_t *nc) {
    if (!nc) return;
    memset(nc, 0, sizeof(*nc));
    gm_mutex_init(&nc->mu, GM_LOCK_RANK_CACHE, "ioaccel_vram_neg_mu");
}

static inline void gm_ioaccel_vram_neg_cache_destroy(gm_ioaccel_vram_neg_cache_t *nc) {
    if (!nc) return;
    gm_mutex_destroy(&nc->mu);
}

static inline bool gm_ioaccel_vram_neg_cache_contains_ex(gm_ioaccel_vram_neg_cache_t *nc,
                                                         uint32_t iosurface_id,
                                                         uint32_t width,
                                                         uint32_t height,
                                                         uint32_t bytes_per_row,
                                                         uint32_t usage_key,
                                                         uint64_t now_ns) {
    if (!nc || iosurface_id == 0u) return false;
    bool hit = false;
    gm_mutex_lock(&nc->mu);
    for (uint32_t i = 0u; i < GM_IOACCEL_VRAM_NEG_CAP; ++i) {
        gm_ioaccel_vram_neg_entry_t *e = &nc->entries[i];
        if (!e->occupied || e->iosurface_id != iosurface_id) continue;
        const uint64_t ttl = e->ttl_ns ? e->ttl_ns : GM_IOACCEL_VRAM_NEG_TTL_NS;
        if (now_ns >= e->recorded_ns && (now_ns - e->recorded_ns) >= ttl) {
            e->occupied = false;
            continue;
        }
        if (e->width != width || e->height != height || e->bytes_per_row != bytes_per_row) {
            /* Recycled iosurface_id with different geometry: clear stale negative record. */
            e->occupied = false;
            continue;
        }
        if (e->usage_key == 0u || usage_key == 0u || e->usage_key == usage_key) {
            hit = true;
            break;
        }
    }
    gm_mutex_unlock(&nc->mu);
    return hit;
}

static inline bool gm_ioaccel_vram_neg_cache_contains(gm_ioaccel_vram_neg_cache_t *nc,
                                                      uint32_t iosurface_id,
                                                      uint32_t width,
                                                      uint32_t height,
                                                      uint32_t bytes_per_row,
                                                      uint64_t now_ns) {
    return gm_ioaccel_vram_neg_cache_contains_ex(nc, iosurface_id, width, height,
                                                 bytes_per_row, 0u, now_ns);
}

static inline void gm_ioaccel_vram_neg_cache_record_ex(gm_ioaccel_vram_neg_cache_t *nc,
                                                       uint32_t iosurface_id,
                                                       uint32_t width,
                                                       uint32_t height,
                                                       uint32_t bytes_per_row,
                                                       uint32_t usage_key,
                                                       uint64_t ttl_ns,
                                                       uint64_t now_ns) {
    if (!nc || iosurface_id == 0u) return;
    const uint64_t eff_ttl = ttl_ns ? ttl_ns : GM_IOACCEL_VRAM_NEG_TTL_NS;
    gm_mutex_lock(&nc->mu);
    int slot = -1;
    int oldest_slot = 0;
    uint64_t oldest_ns = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_IOACCEL_VRAM_NEG_CAP; ++i) {
        gm_ioaccel_vram_neg_entry_t *e = &nc->entries[i];
        if (e->occupied && e->iosurface_id == iosurface_id) {
            if (e->width != width || e->height != height || e->bytes_per_row != bytes_per_row) {
                /* Recycled iosurface_id with different geometry: clear stale records. */
                e->occupied = false;
                if (slot < 0) slot = (int)i;
                continue;
            }
            if (e->usage_key == usage_key) {
                slot = (int)i;
                break;
            }
        }
        if (!e->occupied && slot < 0) {
            slot = (int)i;
        } else if (e->occupied && e->recorded_ns < oldest_ns) {
            oldest_ns = e->recorded_ns;
            oldest_slot = (int)i;
        }
    }
    if (slot < 0) slot = oldest_slot;
    nc->entries[slot] = (gm_ioaccel_vram_neg_entry_t){
        .iosurface_id = iosurface_id,
        .width = width,
        .height = height,
        .bytes_per_row = bytes_per_row,
        .usage_key = usage_key,
        .ttl_ns = eff_ttl,
        .recorded_ns = now_ns,
        .occupied = true,
    };
    gm_mutex_unlock(&nc->mu);
}

static inline void gm_ioaccel_vram_neg_cache_record(gm_ioaccel_vram_neg_cache_t *nc,
                                                    uint32_t iosurface_id,
                                                    uint32_t width,
                                                    uint32_t height,
                                                    uint32_t bytes_per_row,
                                                    uint64_t now_ns) {
    gm_ioaccel_vram_neg_cache_record_ex(nc, iosurface_id, width, height, bytes_per_row,
                                        0u, GM_IOACCEL_VRAM_NEG_TTL_NS, now_ns);
}

/* ---- Standin Zero-Copy Host-Imported IOSurface Staging Buffer Cache ---- */

typedef struct {
    uint32_t  iosurface_id;
    uint32_t  plane;
    uintptr_t host_ptr;
    uint64_t  stage_len;
    uint64_t  alloc_size;
} gm_ios_staging_key_t;

typedef struct {
    gm_ios_staging_key_t key;
    void                *buf_ref;
    uint64_t             bytes;
    uint64_t             last_used_ns;
    bool                 occupied;
} gm_ios_staging_entry_t;

typedef void *(*gm_ios_staging_retain_fn)(void *buf_ref);
typedef void  (*gm_ios_staging_release_fn)(void *buf_ref);
typedef void  (*gm_ios_staging_release_batch_fn)(void *ctx, void *const *refs, uint32_t count);

typedef struct {
    gm_ios_staging_key_t key;
    uint64_t             seen_ns;
    bool                 occupied;
} gm_ios_staging_admit_slot_t;

typedef struct {
    gm_mutex_t                      mu;
    uint32_t                        count;
    uint64_t                        byte_cap;
    uint64_t                        cached_bytes;
    uint64_t                        hits;
    uint64_t                        misses;
    uint64_t                        evictions;
    uint64_t                        admit_filtered;
    uint64_t                        admit_promoted;
    uint32_t                        consecutive_misses;
    uint32_t                        admit_cursor;
    gm_ios_staging_retain_fn        retain_fn;
    gm_ios_staging_release_fn       release_fn;
    gm_ios_staging_release_batch_fn release_batch_fn;
    void                           *release_batch_ctx;
    gm_ios_staging_entry_t          entries[GM_IOS_STAGING_CAP];
    gm_ios_staging_admit_slot_t     admit_ring[GM_IOS_STAGING_ADMIT_RING_CAP];
} gm_ios_staging_cache_t;

static inline bool gm_ios_staging_key_eq(const gm_ios_staging_key_t *a,
                                         const gm_ios_staging_key_t *b) {
    return a->iosurface_id == b->iosurface_id &&
           a->plane == b->plane &&
           a->host_ptr == b->host_ptr &&
           a->stage_len == b->stage_len &&
           a->alloc_size == b->alloc_size;
}

static inline uint64_t gm_ios_staging_effective_ttl(const gm_ios_staging_cache_t *c, bool aggressive) {
    if (aggressive) return 0ull;
    if (c && c->consecutive_misses >= GM_IOS_STAGING_CHURN_MISS_THRESH) {
        return GM_IOS_STAGING_CHURN_TTL_NS;
    }
    return GM_IOS_STAGING_IDLE_TTL_NS;
}

static inline uint64_t gm_ios_staging_effective_byte_cap(const gm_ios_staging_cache_t *c) {
    if (!c) return 0ull;
    if (c->consecutive_misses >= GM_IOS_STAGING_CHURN_MISS_THRESH) {
        return c->byte_cap / GM_IOS_STAGING_CHURN_CAP_DIV;
    }
    return c->byte_cap;
}

static inline void gm_ios_staging_cache_init(gm_ios_staging_cache_t *c,
                                             bool is_ws,
                                             gm_ios_staging_retain_fn retain_fn,
                                             gm_ios_staging_release_fn release_fn) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->byte_cap = is_ws ? GM_IOS_STAGING_WS_BYTES : GM_IOS_STAGING_APP_BYTES;
    c->retain_fn = retain_fn;
    c->release_fn = release_fn;
    gm_mutex_init(&c->mu, GM_LOCK_RANK_CACHE, "ios_staging_cache_mu");
}

static inline void gm_ios_staging_cache_set_batch_release(gm_ios_staging_cache_t *c,
                                                          gm_ios_staging_release_batch_fn batch_fn,
                                                          void *batch_ctx) {
    if (!c) return;
    gm_mutex_lock(&c->mu);
    c->release_batch_fn = batch_fn;
    c->release_batch_ctx = batch_ctx;
    gm_mutex_unlock(&c->mu);
}

static inline void gm_ios_staging_detach_locked(gm_ios_staging_cache_t *c,
                                                gm_ios_staging_entry_t *e,
                                                void **dead,
                                                uint32_t *ndead) {
    if (!e->occupied) return;
    const uint64_t sz = e->bytes;
    if (e->buf_ref && *ndead < GM_IOS_STAGING_CAP) {
        dead[(*ndead)++] = e->buf_ref;
    }
    memset(e, 0, sizeof(*e));
    if (c->count > 0u) c->count--;
    if (c->cached_bytes >= sz) c->cached_bytes -= sz;
    else c->cached_bytes = 0ull;
}

static inline void gm_ios_staging_evict_to_budget_locked(gm_ios_staging_cache_t *c,
                                                         uint64_t target_bytes,
                                                         void **dead,
                                                         uint32_t *ndead) {
    while (c->cached_bytes > target_bytes) {
        int lru = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
            gm_ios_staging_entry_t *e = &c->entries[i];
            if (e->occupied && e->last_used_ns < oldest) {
                oldest = e->last_used_ns;
                lru = (int)i;
            }
        }
        if (lru < 0) break;
        gm_ios_staging_detach_locked(c, &c->entries[lru], dead, ndead);
        c->evictions++;
    }
}

static inline void gm_ios_staging_release_batch(const gm_ios_staging_cache_t *c,
                                                void *const *dead,
                                                uint32_t ndead) {
    if (!c || ndead == 0u) return;
    if (c->release_batch_fn) {
        c->release_batch_fn(c->release_batch_ctx, dead, ndead);
        return;
    }
    if (!c->release_fn) return;
    for (uint32_t i = 0u; i < ndead; ++i) {
        c->release_fn(dead[i]);
    }
}

static inline void gm_ios_staging_cache_destroy(gm_ios_staging_cache_t *c) {
    if (!c) return;
    void *dead[GM_IOS_STAGING_CAP];
    uint32_t ndead = 0u;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
        gm_ios_staging_detach_locked(c, &c->entries[i], dead, &ndead);
    }
    gm_mutex_unlock(&c->mu);
    if (c->release_fn) {
        for (uint32_t i = 0u; i < ndead; ++i) {
            c->release_fn(dead[i]);
        }
    } else if (c->release_batch_fn && ndead > 0u) {
        c->release_batch_fn(c->release_batch_ctx, dead, ndead);
    }
    gm_mutex_destroy(&c->mu);
}

static inline uint32_t gm_ios_staging_cache_evict_idle(gm_ios_staging_cache_t *c,
                                                       uint64_t now_ns,
                                                       bool aggressive) {
    if (!c) return 0u;
    void *dead[GM_IOS_STAGING_CAP];
    uint32_t ndead = 0u;
    uint32_t evicted = 0u;

    gm_mutex_lock(&c->mu);
    const uint64_t ttl = gm_ios_staging_effective_ttl(c, aggressive);
    for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
        gm_ios_staging_entry_t *e = &c->entries[i];
        if (!e->occupied) continue;
        if (aggressive || (now_ns == UINT64_MAX) ||
            (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= ttl)) {
            gm_ios_staging_detach_locked(c, e, dead, &ndead);
            c->evictions++;
            evicted++;
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ios_staging_release_batch(c, dead, ndead);
    return evicted;
}

static inline void *gm_ios_staging_cache_lookup(gm_ios_staging_cache_t *c,
                                                const gm_ios_staging_key_t *key,
                                                uint64_t now_ns) {
    if (!c || !key || !c->retain_fn || key->iosurface_id == 0u || key->host_ptr == 0u) {
        return NULL;
    }
    void *dead[GM_IOS_STAGING_CAP];
    uint32_t ndead = 0u;
    void *hit = NULL;

    gm_mutex_lock(&c->mu);
    const uint64_t ttl = gm_ios_staging_effective_ttl(c, false);
    for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
        gm_ios_staging_entry_t *e = &c->entries[i];
        if (!e->occupied) continue;
        if (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= ttl) {
            gm_ios_staging_detach_locked(c, e, dead, &ndead);
            c->evictions++;
            continue;
        }
        if (e->key.iosurface_id == key->iosurface_id && e->key.plane == key->plane) {
            if (gm_ios_staging_key_eq(&e->key, key)) {
                e->last_used_ns = now_ns;
                c->hits++;
                c->consecutive_misses = 0u;
                hit = c->retain_fn(e->buf_ref);
            } else {
                /* Recycled iosurface_id with changed mapping/size: drop stale buffer. */
                gm_ios_staging_detach_locked(c, e, dead, &ndead);
                c->evictions++;
            }
        }
    }
    if (!hit) {
        c->misses++;
        if (c->consecutive_misses < UINT32_MAX) c->consecutive_misses++;
        if (c->consecutive_misses >= GM_IOS_STAGING_CHURN_MISS_THRESH) {
            const uint64_t churn_ttl = GM_IOS_STAGING_CHURN_TTL_NS;
            for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
                gm_ios_staging_entry_t *e = &c->entries[i];
                if (e->occupied && now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= churn_ttl) {
                    gm_ios_staging_detach_locked(c, e, dead, &ndead);
                    c->evictions++;
                }
            }
            const uint64_t churn_cap = gm_ios_staging_effective_byte_cap(c);
            if (c->cached_bytes > churn_cap) {
                gm_ios_staging_evict_to_budget_locked(c, churn_cap, dead, &ndead);
            }
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ios_staging_release_batch(c, dead, ndead);
    return hit;
}

/* 2-hit admission filter for standin host-imported _iosStaging buffers so
 * transient 1-shot resize IOSurfaces never pin dead GTT/staging buffers. */
static inline bool gm_ios_staging_cache_observe_miss(gm_ios_staging_cache_t *c,
                                                     const gm_ios_staging_key_t *key,
                                                     uint64_t now_ns) {
    if (!c || !key || key->iosurface_id == 0u || key->host_ptr == 0u) return false;
    bool promote = false;
    gm_mutex_lock(&c->mu);
    int recycle_slot = -1;
    int free_slot = -1;
    for (uint32_t i = 0u; i < GM_IOS_STAGING_ADMIT_RING_CAP; ++i) {
        gm_ios_staging_admit_slot_t *s = &c->admit_ring[i];
        if (!s->occupied) {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (now_ns >= s->seen_ns && (now_ns - s->seen_ns) >= GM_IOS_STAGING_ADMIT_WINDOW_NS) {
            s->occupied = false;
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (s->key.iosurface_id == key->iosurface_id && s->key.plane == key->plane) {
            if (gm_ios_staging_key_eq(&s->key, key)) {
                s->occupied = false;
                promote = true;
                c->admit_promoted++;
                break;
            }
            s->occupied = false;
            if (recycle_slot < 0) recycle_slot = (int)i;
        }
    }
    if (!promote) {
        int slot = (recycle_slot >= 0) ? recycle_slot : free_slot;
        if (slot < 0) {
            slot = (int)(c->admit_cursor % GM_IOS_STAGING_ADMIT_RING_CAP);
            c->admit_cursor = (c->admit_cursor + 1u) % GM_IOS_STAGING_ADMIT_RING_CAP;
        }
        c->admit_ring[slot] = (gm_ios_staging_admit_slot_t){
            .key = *key,
            .seen_ns = now_ns,
            .occupied = true,
        };
        c->admit_filtered++;
    }
    gm_mutex_unlock(&c->mu);
    return promote;
}

/* Adopts owned_buf_ref on true return; caller retains ownership on false return. */
static inline bool gm_ios_staging_cache_insert(gm_ios_staging_cache_t *c,
                                               const gm_ios_staging_key_t *key,
                                               void *owned_buf_ref,
                                               uint64_t now_ns) {
    if (!c || !key || !owned_buf_ref || key->iosurface_id == 0u ||
        key->host_ptr == 0u || key->stage_len == 0ull || key->stage_len > c->byte_cap) {
        return false;
    }
    void *dead[GM_IOS_STAGING_CAP];
    uint32_t ndead = 0u;
    bool inserted = false;

    gm_mutex_lock(&c->mu);
    const uint64_t ttl = gm_ios_staging_effective_ttl(c, false);
    bool dup = false;
    for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
        gm_ios_staging_entry_t *e = &c->entries[i];
        if (!e->occupied) continue;
        if (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= ttl) {
            gm_ios_staging_detach_locked(c, e, dead, &ndead);
            c->evictions++;
            continue;
        }
        if (e->key.iosurface_id == key->iosurface_id && e->key.plane == key->plane) {
            if (gm_ios_staging_key_eq(&e->key, key)) {
                e->last_used_ns = now_ns;
                dup = true;
            } else {
                gm_ios_staging_detach_locked(c, e, dead, &ndead);
                c->evictions++;
            }
        }
    }
    if (!dup) {
        uint64_t eff_cap = gm_ios_staging_effective_byte_cap(c);
        if (eff_cap < key->stage_len) eff_cap = key->stage_len;
        const uint64_t target = eff_cap - key->stage_len;
        gm_ios_staging_evict_to_budget_locked(c, target, dead, &ndead);
        int slot = -1;
        int lru = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < GM_IOS_STAGING_CAP; ++i) {
            gm_ios_staging_entry_t *e = &c->entries[i];
            if (!e->occupied) {
                if (slot < 0) slot = (int)i;
                continue;
            }
            if (e->last_used_ns < oldest) {
                oldest = e->last_used_ns;
                lru = (int)i;
            }
        }
        if (slot < 0 && lru >= 0) {
            gm_ios_staging_detach_locked(c, &c->entries[lru], dead, &ndead);
            c->evictions++;
            slot = lru;
        }
        if (slot >= 0) {
            c->entries[slot] = (gm_ios_staging_entry_t){
                .key = *key,
                .buf_ref = owned_buf_ref,
                .bytes = key->stage_len,
                .last_used_ns = now_ns,
                .occupied = true,
            };
            c->count++;
            c->cached_bytes += key->stage_len;
            inserted = true;
        }
    }
    gm_mutex_unlock(&c->mu);

    gm_ios_staging_release_batch(c, dead, ndead);
    return inserted;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_IOACCEL_VRAM_CACHE_H */
