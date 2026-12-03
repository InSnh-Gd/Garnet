/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Dynamic VRAM pressure watermark classifier with hysteresis for arbitrary
 * VRAM capacities (8 / 12 / 16 / 32 GB SKUs, Full-BAR and Small-BAR).
 */
#ifndef GARNET_VRAM_PRESSURE_PURE_H
#define GARNET_VRAM_PRESSURE_PURE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RDNA4N_VRAM_PRESSURE_NORMAL
#define RDNA4N_VRAM_PRESSURE_NORMAL   0u
#define RDNA4N_VRAM_PRESSURE_WARN     1u
#define RDNA4N_VRAM_PRESSURE_CRITICAL 2u
#endif

#define GARNET_VRAM_PRESSURE_WARN_ENTER_PM     800u  /* 80.0% used */
#define GARNET_VRAM_PRESSURE_WARN_EXIT_PM      750u  /* 75.0% used */
#define GARNET_VRAM_PRESSURE_CRIT_ENTER_PM     920u  /* 92.0% used */
#define GARNET_VRAM_PRESSURE_CRIT_EXIT_PM      870u  /* 87.0% used */
#define GARNET_VRAM_SMALL_BAR_LIMIT_BYTES      (512ull << 20)

struct GarnetVramPressureConfig {
    uint64_t warn_min_free_bytes;
    uint64_t crit_min_free_bytes;
    uint64_t hyst_free_bytes;
    uint64_t vis_warn_min_free_bytes;
    uint64_t vis_crit_min_free_bytes;
    uint64_t vis_hyst_free_bytes;
    bool     small_bar;
};

struct GarnetVramPressureEval {
    uint32_t level;
    uint32_t util_permille;
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t budget_bytes;
};

static inline uint64_t garnet_vram_clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline struct GarnetVramPressureConfig garnet_vram_pressure_config(uint64_t vis_total,
                                                                          uint64_t hi_total) {
    struct GarnetVramPressureConfig cfg;
    const uint64_t total = (hi_total > UINT64_MAX - vis_total) ? UINT64_MAX : (vis_total + hi_total);
    cfg.small_bar = (vis_total > 0ull && hi_total > 0ull &&
                     vis_total <= GARNET_VRAM_SMALL_BAR_LIMIT_BYTES);

    /* Scale absolute floors cleanly across 8/12/16/32 GB SKUs without over-restricting large SKUs. */
    if (total == 0ull) {
        cfg.warn_min_free_bytes     = 0ull;
        cfg.crit_min_free_bytes     = 0ull;
        cfg.hyst_free_bytes         = 0ull;
        cfg.vis_warn_min_free_bytes = 0ull;
        cfg.vis_crit_min_free_bytes = 0ull;
        cfg.vis_hyst_free_bytes     = 0ull;
        return cfg;
    }

    const uint64_t warn_floor_lo = (total < (1536ull << 20)) ? (total / 5ull) : (1536ull << 20);
    const uint64_t crit_floor_lo = (total < (512ull << 20))  ? (total / 12ull) : (512ull << 20);
    cfg.warn_min_free_bytes = garnet_vram_clamp_u64(total / 6ull, warn_floor_lo, 4096ull << 20);
    cfg.crit_min_free_bytes = garnet_vram_clamp_u64(total / 16ull, crit_floor_lo, 1536ull << 20);
    if (cfg.crit_min_free_bytes >= cfg.warn_min_free_bytes) {
        cfg.crit_min_free_bytes = cfg.warn_min_free_bytes / 2ull;
    }

    const uint64_t hyst_lo = (total < (2048ull << 20)) ? (total / 32ull) : (256ull << 20);
    cfg.hyst_free_bytes = garnet_vram_clamp_u64(total / 32ull, hyst_lo, 512ull << 20);

    if (cfg.small_bar) {
        /* Small-BAR: visible aperture (e.g. 256 MiB) is scarce and must not starve CPU-mappable BOs. */
        cfg.vis_warn_min_free_bytes = vis_total / 4ull;   /* 25.0% visible free */
        cfg.vis_crit_min_free_bytes = vis_total / 8ull;   /* 12.5% visible free */
        cfg.vis_hyst_free_bytes     = vis_total / 16ull;  /* 6.25% hysteresis band */
    } else {
        cfg.vis_warn_min_free_bytes = 0ull;
        cfg.vis_crit_min_free_bytes = 0ull;
        cfg.vis_hyst_free_bytes     = 0ull;
    }
    return cfg;
}

static inline uint32_t garnet_vram_util_permille(uint64_t total, uint64_t free_bytes) {
    if (total == 0ull) return 1000u;
    const uint64_t clamped_free = (free_bytes > total) ? total : free_bytes;
    const uint64_t used = total - clamped_free;
    /* Overflow-safe integer permille: divide before multiply when used is very large. */
    if (used > UINT64_MAX / 1000ull) {
        const uint64_t pm = (used / (total / 1000ull));
        return (pm > 1000ull) ? 1000u : (uint32_t)pm;
    }
    const uint64_t pm = (used * 1000ull) / total;
    return (pm > 1000ull) ? 1000u : (uint32_t)pm;
}

/*
 * Evaluates live VRAM pressure level with hysteresis from `prev_level`.
 * Protects 8/12/16/32 GB SKUs against thrashing around thresholds and
 * guards Small-BAR visible aperture headroom independently.
 */
static inline struct GarnetVramPressureEval garnet_vram_pressure_eval(uint32_t prev_level,
                                                                      uint64_t vis_total,
                                                                      uint64_t vis_free,
                                                                      uint64_t hi_total,
                                                                      uint64_t hi_free,
                                                                      uint64_t app_budget_bytes,
                                                                      bool is_ws) {
    struct GarnetVramPressureEval out;
    const uint64_t total = (hi_total > UINT64_MAX - vis_total) ? UINT64_MAX : (vis_total + hi_total);
    const uint64_t vfree = (vis_free > vis_total) ? vis_total : vis_free;
    const uint64_t hfree = (hi_free > hi_total) ? hi_total : hi_free;
    const uint64_t free_total = (hfree > UINT64_MAX - vfree) ? UINT64_MAX : (vfree + hfree);

    out.total_bytes   = total;
    out.free_bytes    = free_total;
    out.util_permille = garnet_vram_util_permille(total, free_total);

    if (total == 0ull) {
        out.level        = RDNA4N_VRAM_PRESSURE_CRITICAL;
        out.budget_bytes = 0ull;
        return out;
    }

    const struct GarnetVramPressureConfig cfg = garnet_vram_pressure_config(vis_total, hi_total);
    const uint64_t warn_exit_free = (cfg.hyst_free_bytes > UINT64_MAX - cfg.warn_min_free_bytes)
                                        ? UINT64_MAX
                                        : (cfg.warn_min_free_bytes + cfg.hyst_free_bytes);
    const uint64_t crit_exit_free = (cfg.hyst_free_bytes > UINT64_MAX - cfg.crit_min_free_bytes)
                                        ? UINT64_MAX
                                        : (cfg.crit_min_free_bytes + cfg.hyst_free_bytes);
    const uint64_t vis_warn_exit  = cfg.vis_warn_min_free_bytes + cfg.vis_hyst_free_bytes;
    const uint64_t vis_crit_exit  = cfg.vis_crit_min_free_bytes + cfg.vis_hyst_free_bytes;

    const bool crit_enter = (out.util_permille >= GARNET_VRAM_PRESSURE_CRIT_ENTER_PM) ||
                            (free_total < cfg.crit_min_free_bytes) ||
                            (cfg.small_bar && vfree < cfg.vis_crit_min_free_bytes);
    const bool crit_stay  = (out.util_permille > GARNET_VRAM_PRESSURE_CRIT_EXIT_PM) ||
                            (free_total < crit_exit_free) ||
                            (cfg.small_bar && vfree < vis_crit_exit);

    const bool warn_enter = (out.util_permille >= GARNET_VRAM_PRESSURE_WARN_ENTER_PM) ||
                            (free_total < cfg.warn_min_free_bytes) ||
                            (cfg.small_bar && vfree < cfg.vis_warn_min_free_bytes);
    const bool warn_stay  = (out.util_permille > GARNET_VRAM_PRESSURE_WARN_EXIT_PM) ||
                            (free_total < warn_exit_free) ||
                            (cfg.small_bar && vfree < vis_warn_exit);

    uint32_t level = RDNA4N_VRAM_PRESSURE_NORMAL;
    if (prev_level == RDNA4N_VRAM_PRESSURE_CRITICAL) {
        if (crit_enter || crit_stay) {
            level = RDNA4N_VRAM_PRESSURE_CRITICAL;
        } else if (warn_enter || warn_stay) {
            level = RDNA4N_VRAM_PRESSURE_WARN;
        } else {
            level = RDNA4N_VRAM_PRESSURE_NORMAL;
        }
    } else if (prev_level == RDNA4N_VRAM_PRESSURE_WARN) {
        if (crit_enter) {
            level = RDNA4N_VRAM_PRESSURE_CRITICAL;
        } else if (warn_enter || warn_stay) {
            level = RDNA4N_VRAM_PRESSURE_WARN;
        } else {
            level = RDNA4N_VRAM_PRESSURE_NORMAL;
        }
    } else {
        if (crit_enter) {
            level = RDNA4N_VRAM_PRESSURE_CRITICAL;
        } else if (warn_enter) {
            level = RDNA4N_VRAM_PRESSURE_WARN;
        } else {
            level = RDNA4N_VRAM_PRESSURE_NORMAL;
        }
    }
    out.level = level;

    /* Effective session budget: WindowServer gets full pool; apps get configured cap clamped to pool,
     * stepped down under Warn/Critical pressure so well-behaved clients shed transient caches early. */
    uint64_t base_budget = is_ws ? total : ((app_budget_bytes > 0ull && app_budget_bytes < total)
                                                ? app_budget_bytes
                                                : ((total * 3ull) / 4ull));
    if (!is_ws) {
        if (level == RDNA4N_VRAM_PRESSURE_CRITICAL) {
            base_budget = (base_budget * 3ull) / 4ull;
        } else if (level == RDNA4N_VRAM_PRESSURE_WARN) {
            base_budget = (base_budget * 7ull) / 8ull;
        }
    }
    out.budget_bytes = base_budget;
    return out;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_VRAM_PRESSURE_PURE_H */
