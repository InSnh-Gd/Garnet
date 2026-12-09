/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure C11/C++11 shared contract, ABI payloads, zero-trust page ownership
 * fingerprint helpers, WindowServer-only consumer policy, and bounded LRU
 * state machine for Garnet v0.2.1 Tier 2 IOSurface Shared VRAM Shadows.
 */
#ifndef GARNET_IOSURFACE_SHADOW_PURE_H
#define GARNET_IOSURFACE_SHADOW_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define GARNET_SHADOW_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GARNET_SHADOW_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* ---- Append-only Native ABI contract (mirrors GarnetNativeABI.h conventions) ---- */

#ifndef RDNA4N_CAP_IOSURF_SHADOW
#define RDNA4N_CAP_IOSURF_SHADOW        (1u << 16)
#endif
#ifndef GARNET_CAP_IOSURF_SHADOW
#define GARNET_CAP_IOSURF_SHADOW        RDNA4N_CAP_IOSURF_SHADOW
#endif

#ifndef RDNA4N_SEL_IOSURF_SHADOW_BIND
#define RDNA4N_SEL_IOSURF_SHADOW_BIND   44u
#endif
#ifndef RDNA4N_SEL_IOSURF_SHADOW_SEED
#define RDNA4N_SEL_IOSURF_SHADOW_SEED   45u
#endif
#ifndef GARNET_SEL_IOSURF_SHADOW_BIND
#define GARNET_SEL_IOSURF_SHADOW_BIND   RDNA4N_SEL_IOSURF_SHADOW_BIND
#endif
#ifndef GARNET_SEL_IOSURF_SHADOW_SEED
#define GARNET_SEL_IOSURF_SHADOW_SEED   RDNA4N_SEL_IOSURF_SHADOW_SEED
#endif

/* Bind selector flags (PRODUCER/CONSUMER_WS/UNBIND/CONSUMER action + optional REFAULT_OK modifier on PRODUCER). */
#define GARNET_SHADOW_F_PRODUCER        1u
#define GARNET_SHADOW_F_CONSUMER_WS     2u
#define GARNET_SHADOW_F_UNBIND          4u
#define GARNET_SHADOW_F_CONSUMER        8u  /* Zero-trust non-WS consumer (must pass page-ownership proof) */
#define GARNET_SHADOW_F_REFAULT_OK      16u /* Producer modifier: allow purge/re-fault fingerprint refresh */
#define GARNET_SHADOW_F_ACTION_MASK     (GARNET_SHADOW_F_PRODUCER | GARNET_SHADOW_F_CONSUMER_WS | GARNET_SHADOW_F_UNBIND | GARNET_SHADOW_F_CONSUMER)
#define GARNET_SHADOW_F_MASK            (GARNET_SHADOW_F_ACTION_MASK | GARNET_SHADOW_F_REFAULT_OK)

/* Seed selector flags (action bits + optional WITH_FENCE modifier on BUMP). */
#define GARNET_SHADOW_SEED_F_BUMP        1u
#define GARNET_SHADOW_SEED_F_QUERY       2u
#define GARNET_SHADOW_SEED_F_DRAM_SYNCED 4u
#define GARNET_SHADOW_SEED_F_WITH_FENCE  8u /* Producer BUMP modifier: attach timeline fence metadata */
#define GARNET_SHADOW_SEED_F_ACTION_MASK (GARNET_SHADOW_SEED_F_BUMP | GARNET_SHADOW_SEED_F_QUERY | GARNET_SHADOW_SEED_F_DRAM_SYNCED)
#define GARNET_SHADOW_SEED_F_MASK        (GARNET_SHADOW_SEED_F_ACTION_MASK | GARNET_SHADOW_SEED_F_WITH_FENCE)

/* ---- Architectural limits & policy constants ---- */

#define GARNET_SHADOW_MAX_GLOBAL        32u
#define GARNET_SHADOW_MAX_PER_SESSION   8u
#define GARNET_SHADOW_MAX_CONSUMERS     8u
#define GARNET_SHADOW_PAGE_BYTES        4096ull
#define GARNET_SHADOW_MIN_BYTES         4096ull
#define GARNET_SHADOW_MAX_BYTES         (256ull << 20)    /* 256 MiB per shadow */
#define GARNET_SHADOW_MIN_HEADROOM      (512ull << 20)    /* 512 MiB free VRAM required */
#define GARNET_SHADOW_VRAM_ALIGN        65536ull          /* 64 KiB VRAM BO alignment */
#define GARNET_SHADOW_USER_VA_MAX       (1ull << 47)      /* x86_64 user canonical half */
#define GARNET_SHADOW_IDLE_FLUSH_NS     50000000ull       /* 50 ms quiescence threshold */
#define GARNET_SHADOW_MAX_DIM           32768u
#define GARNET_SHADOW_SLOT_NONE         0xFFFFFFFFu

/* Mirror of rdna4native::policy::Route (native_open_policy_pure.h). */
#define GARNET_SHADOW_ROUTE_BRINGUP     0u
#define GARNET_SHADOW_ROUTE_ACCELERATOR 1u

/* Canonical IOReturn codes (matching IOKit/IOReturn.h & sdma_user_ring_pure.h). */
enum {
    GARNET_SHADOW_OK            = 0u,
    GARNET_SHADOW_ERR_NO_MEMORY = 0xe00002bdu,
    GARNET_SHADOW_ERR_NO_RES    = 0xe00002beu,
    GARNET_SHADOW_ERR_NO_SPACE  = 0xe00002dbu,
    GARNET_SHADOW_ERR_NOT_PRIV  = 0xe00002c1u,
    GARNET_SHADOW_ERR_BAD_ARG   = 0xe00002c2u,
    GARNET_SHADOW_ERR_UNSUPP    = 0xe00002c7u,
    GARNET_SHADOW_ERR_BUSY      = 0xe00002d5u,
    GARNET_SHADOW_ERR_TIMEOUT   = 0xe00002d6u,
    GARNET_SHADOW_ERR_NOT_READY = 0xe00002d8u,
    GARNET_SHADOW_ERR_NOT_PERM  = 0xe00002e2u,
    GARNET_SHADOW_ERR_ABORTED   = 0xe00002ebu,
    GARNET_SHADOW_ERR_NOT_FOUND = 0xe00002f0u,
    GARNET_SHADOW_ERR_IO        = 0xe00002cau,
};

/* ---- Native ABI wire structs (8-byte natural alignment, zero implicit padding) ---- */

struct garnet_iosurf_shadow_bind_in {
    uint32_t iosurface_id;  /* 0: non-zero IOSurfaceID */
    uint32_t width;         /* 4: surface width in pixels (PRODUCER) */
    uint32_t height;        /* 8: surface height in pixels (PRODUCER) */
    uint32_t pitch_bytes;   /* 12: row stride in bytes (PRODUCER) */
    uint32_t mtl_format;    /* 16: MTLPixelFormat identifier (PRODUCER) */
    uint32_t flags;         /* 20: GARNET_SHADOW_F_PRODUCER=1, CONSUMER_WS=2, UNBIND=4 */
    uint64_t host_va;       /* 24: 4 KiB-aligned caller-mapped backing VA (PRODUCER) */
    uint64_t alloc_size;    /* 32: 4 KiB..256 MiB backing allocation bytes (PRODUCER) */
    uint64_t reserved;      /* 40: must be 0 */
};
GARNET_SHADOW_STATIC_ASSERT(sizeof(struct garnet_iosurf_shadow_bind_in) == 48u,
                            "garnet_iosurf_shadow_bind_in must be 48 B");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_in, flags) == 20u,
                            "bind_in.flags at 20");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_in, host_va) == 24u,
                            "bind_in.host_va at 24");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_in, alloc_size) == 32u,
                            "bind_in.alloc_size at 32");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_in, reserved) == 40u,
                            "bind_in.reserved at 40");

#define GARNET_SHADOW_BIND_OUT_V1_BYTES 32u

struct garnet_iosurf_shadow_bind_out {
    uint32_t bo_handle;            /* 0: session-scoped BO handle for shadow VRAM backing */
    uint32_t status;               /* 4: 0 on success, canonical GARNET_SHADOW_ERR_* on failure */
    uint64_t shadow_seed;          /* 8: current monotonic global shadow seed (>= 1 when active) */
    uint64_t bo_size;              /* 16: aligned VRAM BO size in bytes */
    uint64_t generation;           /* 24: monotonic generation (bumped on refault/resize/S3) */
    uint64_t fence_export_token;   /* 32: kernel timeline syncobj export token (0 if none) */
    uint64_t fence_timeline_value; /* 40: timeline value signaled by producer copy (0 if none) */
    uint64_t last_submit_ns;       /* 48: host monotonic timestamp of last producer seed */
    uint32_t pitch_bytes;          /* 56: canonical 256B-aligned linear row pitch in bytes */
    uint32_t dram_coherent;        /* 60: 1 if host IOSurface DRAM already mirrors VRAM */
};
GARNET_SHADOW_STATIC_ASSERT(sizeof(struct garnet_iosurf_shadow_bind_out) == 64u,
                            "garnet_iosurf_shadow_bind_out must be 64 B");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, shadow_seed) == 8u,
                            "bind_out.shadow_seed at 8");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, bo_size) == 16u,
                            "bind_out.bo_size at 16");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, generation) == 24u,
                            "bind_out.generation at 24");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, fence_export_token) == 32u,
                            "bind_out.fence_export_token at 32");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, fence_timeline_value) == 40u,
                            "bind_out.fence_timeline_value at 40");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, last_submit_ns) == 48u,
                            "bind_out.last_submit_ns at 48");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, pitch_bytes) == 56u,
                            "bind_out.pitch_bytes at 56");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_bind_out, dram_coherent) == 60u,
                            "bind_out.dram_coherent at 60");

struct garnet_iosurf_shadow_seed_in {
    uint32_t iosurface_id;   /* 0: non-zero IOSurfaceID */
    uint32_t flags;          /* 4: BUMP=1, QUERY=2, DRAM_SYNCED=4 (+ WITH_FENCE=8 on BUMP) */
    uint64_t seqno;          /* 8: GPU submit seqno (BUMP / DRAM_SYNCED); 0 for QUERY */
    uint32_t syncobj_handle; /* 16: producer timeline syncobj handle when WITH_FENCE */
    uint32_t reserved0;      /* 20: must be 0 */
    uint64_t timeline_value; /* 24: producer timeline value when WITH_FENCE */
};
GARNET_SHADOW_STATIC_ASSERT(sizeof(struct garnet_iosurf_shadow_seed_in) == 32u,
                            "garnet_iosurf_shadow_seed_in must be 32 B");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_in, seqno) == 8u,
                            "seed_in.seqno at 8");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_in, syncobj_handle) == 16u,
                            "seed_in.syncobj_handle at 16");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_in, timeline_value) == 24u,
                            "seed_in.timeline_value at 24");

struct garnet_iosurf_shadow_seed_out {
    uint64_t shadow_seed;          /* 0: current monotonic shadow seed */
    uint64_t last_submit_ns;       /* 8: monotonic timestamp (ns) of last producer BUMP */
    uint32_t dram_coherent;        /* 16: 1 if DRAM IOSurface has been synced up to current seed, else 0 */
    uint32_t status;               /* 20: 0 on success, canonical GARNET_SHADOW_ERR_* on failure */
    uint64_t fence_export_token;   /* 24: timeline export token (0 if none) */
    uint64_t fence_timeline_value; /* 32: target timeline value for producer->consumer sync */
};
GARNET_SHADOW_STATIC_ASSERT(sizeof(struct garnet_iosurf_shadow_seed_out) == 40u,
                            "garnet_iosurf_shadow_seed_out must be 40 B");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_out, last_submit_ns) == 8u,
                            "seed_out.last_submit_ns at 8");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_out, dram_coherent) == 16u,
                            "seed_out.dram_coherent at 16");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_out, status) == 20u,
                            "seed_out.status at 20");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_out, fence_export_token) == 24u,
                            "seed_out.fence_export_token at 24");
GARNET_SHADOW_STATIC_ASSERT(offsetof(struct garnet_iosurf_shadow_seed_out, fence_timeline_value) == 32u,
                            "seed_out.fence_timeline_value at 32");

/* ---- Zero-Trust Physical Page Ownership Fingerprint ---- */

struct GarnetShadowPageFingerprint {
    uint64_t first_pa;
    uint64_t mid_pa;
    uint64_t last_pa;
    uint64_t page_count;
    uint64_t digest;
};

static inline uint64_t garnet_shadow_fnv1a_u64(uint64_t h, uint64_t v) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        h ^= (v >> (i * 8u)) & 0xFFull;
        h *= 1099511628211ull;
    }
    return h;
}

static inline bool garnet_shadow_fingerprint_offsets(uint64_t alloc_size,
                                                     uint64_t *out_first,
                                                     uint64_t *out_mid,
                                                     uint64_t *out_last,
                                                     uint64_t *out_pages) {
    if (alloc_size < GARNET_SHADOW_MIN_BYTES ||
        alloc_size > GARNET_SHADOW_MAX_BYTES ||
        (alloc_size & (GARNET_SHADOW_PAGE_BYTES - 1ull)) != 0ull) {
        return false;
    }
    const uint64_t pages = alloc_size / GARNET_SHADOW_PAGE_BYTES;
    if (out_first) *out_first = 0ull;
    if (out_mid)   *out_mid   = (pages / 2ull) * GARNET_SHADOW_PAGE_BYTES;
    if (out_last)  *out_last  = (pages - 1ull) * GARNET_SHADOW_PAGE_BYTES;
    if (out_pages) *out_pages = pages;
    return true;
}

static inline bool garnet_shadow_fingerprint_make(uint64_t first_pa,
                                                  uint64_t mid_pa,
                                                  uint64_t last_pa,
                                                  uint64_t page_count,
                                                  struct GarnetShadowPageFingerprint *out) {
    if (!out) return false;
    const uint64_t max_pages = GARNET_SHADOW_MAX_BYTES / GARNET_SHADOW_PAGE_BYTES;
    if (page_count == 0ull || page_count > max_pages) return false;
    if (first_pa == 0ull || mid_pa == 0ull || last_pa == 0ull) return false;
    if (((first_pa | mid_pa | last_pa) & (GARNET_SHADOW_PAGE_BYTES - 1ull)) != 0ull) return false;
    if (page_count == 1ull && (first_pa != mid_pa || first_pa != last_pa)) return false;

    uint64_t h = 14695981039346656037ull;
    h = garnet_shadow_fnv1a_u64(h, first_pa);
    h = garnet_shadow_fnv1a_u64(h, mid_pa);
    h = garnet_shadow_fnv1a_u64(h, last_pa);
    h = garnet_shadow_fnv1a_u64(h, page_count);

    out->first_pa   = first_pa;
    out->mid_pa     = mid_pa;
    out->last_pa    = last_pa;
    out->page_count = page_count;
    out->digest     = h;
    return true;
}

static inline bool garnet_shadow_fingerprint_valid(const struct GarnetShadowPageFingerprint *fp) {
    if (!fp) return false;
    struct GarnetShadowPageFingerprint check;
    if (!garnet_shadow_fingerprint_make(fp->first_pa, fp->mid_pa, fp->last_pa,
                                        fp->page_count, &check)) {
        return false;
    }
    return check.digest == fp->digest;
}

static inline bool garnet_shadow_fingerprint_equal(const struct GarnetShadowPageFingerprint *a,
                                                   const struct GarnetShadowPageFingerprint *b) {
    if (!garnet_shadow_fingerprint_valid(a) || !garnet_shadow_fingerprint_valid(b)) return false;
    return a->first_pa == b->first_pa &&
           a->mid_pa == b->mid_pa &&
           a->last_pa == b->last_pa &&
           a->page_count == b->page_count &&
           a->digest == b->digest;
}

/* ---- Alignment, Argument & Role Enforcement ---- */

static inline uint64_t garnet_shadow_align_bo_size(uint64_t alloc_size) {
    if (alloc_size == 0ull || alloc_size > GARNET_SHADOW_MAX_BYTES) return 0ull;
    const uint64_t mask = GARNET_SHADOW_VRAM_ALIGN - 1ull;
    if (alloc_size > UINT64_MAX - mask) return 0ull;
    return (alloc_size + mask) & ~mask;
}

static inline bool garnet_shadow_bind_flags_valid(uint32_t flags) {
    if ((flags & ~GARNET_SHADOW_F_MASK) != 0u) return false;
    const uint32_t action = flags & GARNET_SHADOW_F_ACTION_MASK;
    if (action == GARNET_SHADOW_F_PRODUCER) return true;
    /* REFAULT_OK modifier is only permitted with PRODUCER. */
    if ((flags & GARNET_SHADOW_F_REFAULT_OK) != 0u) return false;
    return action == GARNET_SHADOW_F_CONSUMER_WS ||
           action == GARNET_SHADOW_F_UNBIND ||
           action == GARNET_SHADOW_F_CONSUMER;
}

static inline bool garnet_shadow_seed_flags_valid(uint32_t flags) {
    if ((flags & ~GARNET_SHADOW_SEED_F_MASK) != 0u) return false;
    const uint32_t action = flags & GARNET_SHADOW_SEED_F_ACTION_MASK;
    if (action == GARNET_SHADOW_SEED_F_BUMP) return true;
    if ((flags & GARNET_SHADOW_SEED_F_WITH_FENCE) != 0u) return false;
    return action == GARNET_SHADOW_SEED_F_QUERY ||
           action == GARNET_SHADOW_SEED_F_DRAM_SYNCED;
}

/*
 * WindowServer-only privileged consumer gate: strictly restricted to kRouteBringup
 * with WindowServer or administrator privilege. Ordinary/sandboxed APP clients
 * on kRouteAccelerator can NEVER satisfy this gate; they must use GARNET_SHADOW_F_CONSUMER
 * with mandatory physical page-ownership proof.
 */
static inline bool garnet_shadow_can_consume_ws(uint32_t route, bool is_ws_or_admin) {
    return route == GARNET_SHADOW_ROUTE_BRINGUP && is_ws_or_admin;
}

static inline uint32_t garnet_shadow_validate_host_range(uint64_t host_va, uint64_t alloc_size) {
    if (host_va == 0ull || (host_va & (GARNET_SHADOW_PAGE_BYTES - 1ull)) != 0ull) {
        return GARNET_SHADOW_ERR_BAD_ARG;
    }
    if (alloc_size < GARNET_SHADOW_MIN_BYTES ||
        alloc_size > GARNET_SHADOW_MAX_BYTES ||
        (alloc_size & (GARNET_SHADOW_PAGE_BYTES - 1ull)) != 0ull) {
        return GARNET_SHADOW_ERR_BAD_ARG;
    }
    if (host_va >= GARNET_SHADOW_USER_VA_MAX ||
        alloc_size > (GARNET_SHADOW_USER_VA_MAX - host_va)) {
        return GARNET_SHADOW_ERR_BAD_ARG;
    }
    return GARNET_SHADOW_OK;
}

static inline uint32_t garnet_shadow_validate_bind_in(const struct garnet_iosurf_shadow_bind_in *in) {
    if (!in) return GARNET_SHADOW_ERR_BAD_ARG;
    if (in->reserved != 0ull) return GARNET_SHADOW_ERR_BAD_ARG;
    if (in->iosurface_id == 0u) return GARNET_SHADOW_ERR_BAD_ARG;
    if (!garnet_shadow_bind_flags_valid(in->flags)) return GARNET_SHADOW_ERR_BAD_ARG;

    const uint32_t action = in->flags & GARNET_SHADOW_F_ACTION_MASK;
    if (action == GARNET_SHADOW_F_PRODUCER) {
        if (in->width == 0u || in->height == 0u || in->pitch_bytes == 0u) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
        if (in->width > GARNET_SHADOW_MAX_DIM || in->height > GARNET_SHADOW_MAX_DIM) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
        const uint32_t rrc = garnet_shadow_validate_host_range(in->host_va, in->alloc_size);
        if (rrc != GARNET_SHADOW_OK) return rrc;
        if (in->pitch_bytes < in->width) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
        /* Allow 256B-aligned linear VRAM stride over 64B-aligned host IOSurface backing
         * while bounding VRAM amplification to at most 256 B per row and 256 MiB total. */
        const uint64_t linear_bytes = (uint64_t)in->pitch_bytes * (uint64_t)in->height;
        const uint64_t max_linear = in->alloc_size + 256ull * (uint64_t)in->height;
        if (linear_bytes > GARNET_SHADOW_MAX_BYTES || linear_bytes > max_linear) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
    } else if (action == GARNET_SHADOW_F_CONSUMER) {
        /* Zero-trust rule: non-WS consumers MUST prove ownership of mapped IOSurface pages. */
        const uint32_t rrc = garnet_shadow_validate_host_range(in->host_va, in->alloc_size);
        if (rrc != GARNET_SHADOW_OK) return rrc;
    }
    return GARNET_SHADOW_OK;
}

static inline uint32_t garnet_shadow_validate_seed_in(const struct garnet_iosurf_shadow_seed_in *in) {
    if (!in) return GARNET_SHADOW_ERR_BAD_ARG;
    if (in->reserved0 != 0u) return GARNET_SHADOW_ERR_BAD_ARG;
    if (in->iosurface_id == 0u) return GARNET_SHADOW_ERR_BAD_ARG;
    if (!garnet_shadow_seed_flags_valid(in->flags)) return GARNET_SHADOW_ERR_BAD_ARG;
    if ((in->flags & GARNET_SHADOW_SEED_F_WITH_FENCE) != 0u) {
        if (in->syncobj_handle == 0u || in->timeline_value == 0ull) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
    } else {
        if (in->syncobj_handle != 0u || in->timeline_value != 0ull) {
            return GARNET_SHADOW_ERR_BAD_ARG;
        }
    }
    return GARNET_SHADOW_OK;
}

/* Guardrail #4: 50 ms quiescence gate before background DRAM writeback. */
static inline bool garnet_shadow_quiescence_elapsed(uint64_t last_submit_ns,
                                                    uint64_t now_ns,
                                                    uint64_t threshold_ns) {
    if (threshold_ns == 0ull) threshold_ns = GARNET_SHADOW_IDLE_FLUSH_NS;
    if (now_ns < last_submit_ns) return false;
    return (now_ns - last_submit_ns) >= threshold_ns;
}

/* ---- Bounded LRU Shadow Table State Machine (32 global, 8 per session) ---- */

struct GarnetShadowConsumerSlot {
    bool     active;
    bool     is_ws;
    uint32_t bo_handle;
    uint64_t session_token;
};

struct GarnetShadowEntry {
    bool     occupied;
    uint32_t iosurface_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_bytes;
    uint32_t mtl_format;
    uint64_t alloc_size;
    uint64_t bo_size;
    uint64_t vram_gpu_va;
    uint32_t producer_bo_handle;
    uint32_t consumer_bo_handle;  /* Primary WS consumer handle mirror */
    uint64_t owner_session;
    uint64_t consumer_session;    /* Primary WS consumer session mirror */
    uint32_t consumer_refcnt;
    uint32_t dram_coherent;
    uint64_t shadow_seed;
    uint64_t generation;
    uint64_t last_submit_ns;
    uint64_t last_seqno;
    uint64_t lru_tick;
    uint64_t fence_export_token;
    uint64_t fence_timeline_value;
    struct GarnetShadowPageFingerprint fingerprint;
    struct GarnetShadowConsumerSlot    consumers[GARNET_SHADOW_MAX_CONSUMERS];
};

static inline void garnet_shadow_clear_consumers(struct GarnetShadowEntry *e) {
    if (!e) return;
    e->consumer_bo_handle = 0u;
    e->consumer_session   = 0ull;
    e->consumer_refcnt    = 0u;
    for (uint32_t c = 0u; c < GARNET_SHADOW_MAX_CONSUMERS; ++c) {
        e->consumers[c].active        = false;
        e->consumers[c].is_ws         = false;
        e->consumers[c].bo_handle     = 0u;
        e->consumers[c].session_token = 0ull;
    }
}

static inline uint32_t garnet_shadow_find_consumer(const struct GarnetShadowEntry *e,
                                                   uint64_t session_token) {
    if (!e || session_token == 0ull) return GARNET_SHADOW_SLOT_NONE;
    for (uint32_t c = 0u; c < GARNET_SHADOW_MAX_CONSUMERS; ++c) {
        if (e->consumers[c].active && e->consumers[c].session_token == session_token) {
            return c;
        }
    }
    return GARNET_SHADOW_SLOT_NONE;
}

static inline bool garnet_shadow_is_bound_consumer(const struct GarnetShadowEntry *e,
                                                   uint64_t session_token) {
    return garnet_shadow_find_consumer(e, session_token) != GARNET_SHADOW_SLOT_NONE;
}

struct GarnetShadowTable {
    bool     full_bar_enabled;
    bool     quarantined;
    bool     s3_quiesced;
    uint32_t active_count;
    uint32_t next_bo_handle;
    uint64_t lru_clock;
    uint64_t generation;
    uint64_t next_seed;
    uint64_t total_evictions;
    uint64_t total_refusals_headroom;
    uint64_t total_refusals_perm;
    struct GarnetShadowEntry entries[GARNET_SHADOW_MAX_GLOBAL];
};

static inline void garnet_shadow_table_init(struct GarnetShadowTable *t, bool full_bar_enabled) {
    if (!t) return;
    t->full_bar_enabled        = full_bar_enabled;
    t->quarantined             = false;
    t->s3_quiesced             = false;
    t->active_count            = 0u;
    t->next_bo_handle          = 0x40000001u;
    t->lru_clock               = 0ull;
    t->generation              = 1ull;
    t->next_seed               = 0ull;
    t->total_evictions         = 0ull;
    t->total_refusals_headroom = 0ull;
    t->total_refusals_perm     = 0ull;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        t->entries[i].occupied           = false;
        t->entries[i].iosurface_id       = 0u;
        t->entries[i].width              = 0u;
        t->entries[i].height             = 0u;
        t->entries[i].pitch_bytes        = 0u;
        t->entries[i].mtl_format         = 0u;
        t->entries[i].alloc_size         = 0ull;
        t->entries[i].bo_size            = 0ull;
        t->entries[i].vram_gpu_va        = 0ull;
        t->entries[i].producer_bo_handle   = 0u;
        t->entries[i].owner_session        = 0ull;
        t->entries[i].dram_coherent        = 0u;
        t->entries[i].shadow_seed          = 0ull;
        t->entries[i].generation           = 0ull;
        t->entries[i].last_submit_ns       = 0ull;
        t->entries[i].last_seqno           = 0ull;
        t->entries[i].lru_tick             = 0ull;
        t->entries[i].fence_export_token   = 0ull;
        t->entries[i].fence_timeline_value = 0ull;
        t->entries[i].fingerprint.first_pa   = 0ull;
        t->entries[i].fingerprint.mid_pa     = 0ull;
        t->entries[i].fingerprint.last_pa    = 0ull;
        t->entries[i].fingerprint.page_count = 0ull;
        t->entries[i].fingerprint.digest     = 0ull;
        garnet_shadow_clear_consumers(&t->entries[i]);
    }
}

static inline uint32_t garnet_shadow_alloc_handle(struct GarnetShadowTable *t) {
    if (!t) return 0u;
    uint32_t h = t->next_bo_handle++;
    if (t->next_bo_handle == 0u || t->next_bo_handle < 0x40000001u) {
        t->next_bo_handle = 0x40000001u;
    }
    return h;
}

static inline uint64_t garnet_shadow_next_seed(struct GarnetShadowTable *t) {
    if (!t) return 1ull;
    if (++t->next_seed == 0ull) t->next_seed = 1ull;
    return t->next_seed;
}

static inline uint32_t garnet_shadow_find_by_iosurface(const struct GarnetShadowTable *t,
                                                       uint32_t iosurface_id) {
    if (!t || iosurface_id == 0u) return GARNET_SHADOW_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        if (t->entries[i].occupied && t->entries[i].iosurface_id == iosurface_id) {
            return i;
        }
    }
    return GARNET_SHADOW_SLOT_NONE;
}

static inline uint32_t garnet_shadow_session_count(const struct GarnetShadowTable *t,
                                                   uint64_t session_token) {
    if (!t || session_token == 0ull) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        if (t->entries[i].occupied && t->entries[i].owner_session == session_token) {
            ++n;
        }
    }
    return n;
}

static inline uint32_t garnet_shadow_find_free_slot(const struct GarnetShadowTable *t) {
    if (!t) return GARNET_SHADOW_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        if (!t->entries[i].occupied) return i;
    }
    return GARNET_SHADOW_SLOT_NONE;
}

/*
 * Selects an LRU eviction victim when either the per-session cap (8) or global cap (32)
 * is reached. Returns GARNET_SHADOW_SLOT_NONE if no eviction is required.
 */
static inline uint32_t garnet_shadow_select_victim(const struct GarnetShadowTable *t,
                                                   uint64_t session_token) {
    if (!t || session_token == 0ull) return GARNET_SHADOW_SLOT_NONE;

    const uint32_t sess_cnt = garnet_shadow_session_count(t, session_token);
    const bool need_sess_evict = (sess_cnt >= GARNET_SHADOW_MAX_PER_SESSION);
    const bool need_global_evict = (!need_sess_evict && t->active_count >= GARNET_SHADOW_MAX_GLOBAL);
    if (!need_sess_evict && !need_global_evict) return GARNET_SHADOW_SLOT_NONE;

    uint32_t victim_unconsumed = GARNET_SHADOW_SLOT_NONE;
    uint64_t oldest_unconsumed = UINT64_MAX;
    uint32_t victim_any = GARNET_SHADOW_SLOT_NONE;
    uint64_t oldest_any = UINT64_MAX;

    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        const struct GarnetShadowEntry *e = &t->entries[i];
        if (!e->occupied) continue;
        if (need_sess_evict && e->owner_session != session_token) continue;

        if (e->lru_tick < oldest_any) {
            oldest_any = e->lru_tick;
            victim_any = i;
        }
        if (e->consumer_refcnt == 0u && e->lru_tick < oldest_unconsumed) {
            oldest_unconsumed = e->lru_tick;
            victim_unconsumed = i;
        }
    }
    return (victim_unconsumed != GARNET_SHADOW_SLOT_NONE) ? victim_unconsumed : victim_any;
}

/*
 * Checks Full-BAR and 512 MiB free-VRAM headroom gate before admitting a new shadow BO.
 * `reclaimable_bytes` is the BO size of an entry that will be evicted/replaced in the same bind.
 */
static inline uint32_t garnet_shadow_check_admission(const struct GarnetShadowTable *t,
                                                     uint64_t free_vram_bytes,
                                                     uint64_t needed_bo_bytes,
                                                     uint64_t reclaimable_bytes) {
    if (!t) return GARNET_SHADOW_ERR_BAD_ARG;
    if (t->quarantined) return GARNET_SHADOW_ERR_ABORTED;
    if (t->s3_quiesced) return GARNET_SHADOW_ERR_NOT_READY;
    if (!t->full_bar_enabled) return GARNET_SHADOW_ERR_UNSUPP;
    if (needed_bo_bytes == 0ull || needed_bo_bytes > GARNET_SHADOW_MAX_BYTES) {
        return GARNET_SHADOW_ERR_BAD_ARG;
    }

    uint64_t effective_free = free_vram_bytes;
    if (reclaimable_bytes > UINT64_MAX - effective_free) {
        effective_free = UINT64_MAX;
    } else {
        effective_free += reclaimable_bytes;
    }
    if (effective_free < GARNET_SHADOW_MIN_HEADROOM) {
        return GARNET_SHADOW_ERR_NO_MEMORY;
    }
    if (effective_free - GARNET_SHADOW_MIN_HEADROOM < needed_bo_bytes) {
        return GARNET_SHADOW_ERR_NO_MEMORY;
    }
    return GARNET_SHADOW_OK;
}

static inline void garnet_shadow_clear_slot(struct GarnetShadowTable *t, uint32_t slot) {
    if (!t || slot >= GARNET_SHADOW_MAX_GLOBAL) return;
    if (t->entries[slot].occupied && t->active_count > 0u) {
        t->active_count--;
    }
    struct GarnetShadowEntry *e = &t->entries[slot];
    e->occupied           = false;
    e->iosurface_id       = 0u;
    e->width              = 0u;
    e->height             = 0u;
    e->pitch_bytes        = 0u;
    e->mtl_format         = 0u;
    e->alloc_size         = 0ull;
    e->bo_size            = 0ull;
    e->vram_gpu_va        = 0ull;
    e->producer_bo_handle   = 0u;
    e->owner_session        = 0ull;
    e->dram_coherent        = 0u;
    e->shadow_seed          = 0ull;
    e->generation           = 0ull;
    e->last_submit_ns       = 0ull;
    e->last_seqno           = 0ull;
    e->lru_tick             = 0ull;
    e->fence_export_token   = 0ull;
    e->fence_timeline_value = 0ull;
    e->fingerprint.first_pa   = 0ull;
    e->fingerprint.mid_pa     = 0ull;
    e->fingerprint.last_pa    = 0ull;
    e->fingerprint.page_count = 0ull;
    e->fingerprint.digest     = 0ull;
    garnet_shadow_clear_consumers(e);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_IOSURFACE_SHADOW_PURE_H */
