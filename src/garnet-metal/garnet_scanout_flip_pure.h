/*
 * garnet_scanout_flip_pure.h - state, geometry, slot selection, and
 * fail-closed fallback decisions for zero-copy DCN scanout flips via
 * radv_darwin_scanout_*.
 */
#ifndef GARNET_SCANOUT_FLIP_PURE_H
#define GARNET_SCANOUT_FLIP_PURE_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "GarnetNativeABI.h"

#define GM_SCAN_FOURCC_BGRA 0x42475241u /* 'BGRA' */
#define GM_SCAN_FOURCC_L10R 0x6C313072u /* 'l10r' ARGB2101010LEPacked */
#define GM_SCAN_FOURCC_AB30 0x41423330u /* 'AB30' ABGR2101010 */
#define GM_SCAN_FOURCC_RGHA 0x52476841u /* 'RGhA' RGBA16Float */
#define GM_SCAN_FOURCC_W30R 0x77333072u /* 'w30r' BGR10_XR */

#define GM_SCAN_MAX_TRANSIENT_ACQUIRE 60u

#ifndef RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE
#define RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE (1u << 4)
#endif

static inline bool gm_scanout_primary_write(bool window_server, bool render_target,
                                             bool capture, uint32_t sync_flags) {
    return window_server && render_target && !capture &&
           (sync_flags & RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE) != 0u;
}

static inline bool gm_scanout_secondary_write(uint32_t sync_flags) {
    return (sync_flags & RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE) != 0u;
}

/* Metal treats MTLTextureUsageUnknown (0) as allowing all usages including RenderTarget/ShaderWrite. */
static inline bool gm_scanout_rt_usage_allows_primary(uint32_t mtl_usage) {
    return mtl_usage == 0u || (mtl_usage & 4u /* MTLTextureUsageRenderTarget */) != 0u;
}

static inline bool gm_mtl_usage_allows_write(uint32_t mtl_usage) {
    return mtl_usage == 0u ||
           (mtl_usage & (4u /* MTLTextureUsageRenderTarget */ |
                         2u /* MTLTextureUsageShaderWrite */)) != 0u;
}

/* Emergency triage opt-in for legacy sideband scanout (GARNET_LEGACY_SIDEBAND_SCANOUT=1);
 * default OFF now that DisplayPipe zero-copy linear VRAM flips own 'BGRA', 'l10r',
 * 'AB30', 'w30r', and 8-BPP FP16 'RGhA' across all heads. */
static inline bool gm_scanout_legacy_sideband_opt_in(const char *env_val) {
    return env_val != NULL && env_val[0] == '1' && env_val[1] == '\0';
}

/* Default sideband FourCC predicate: false for all display formats once native
 * DisplayPipe linear VRAM flips handle both SDR/10-bit and linear FP16 ('RGhA'). */
static inline bool gm_scanout_sideband_fourcc_allowed(uint32_t surf_fourcc) {
    (void)surf_fourcc;
    return false;
}

/* Allow legacy sideband scanout only under explicit test mode or emergency triage
 * opt-in (GARNET_LEGACY_SIDEBAND_SCANOUT=1 for 'RGhA'/'w30r'). */
static inline bool gm_scanout_sideband_allowed(uint32_t surf_fourcc,
                                               bool legacy_opt_in,
                                               bool test_mode) {
    if (test_mode) return true;
    if (!legacy_opt_in) return false;
    return surf_fourcc == GM_SCAN_FOURCC_RGHA || surf_fourcc == GM_SCAN_FOURCC_W30R;
}

/* Choose whether an IOSurface texture wrap should take shared-VRAM ioaccel_vram
 * (GarnetSharedVramBo) instead of standin (g_vsCache / host_import).
 * - Preserve backing affinity whenever the IOSurfaceID is already resident in either
 *   cache so two wraps of the same IOSurfaceID never split-brain across allocations.
 * - By default, route ALL DisplayPipe-native formats ('BGRA', 'l10r'/'AB30', 'w30r',
 *   and 8-BPP FP16 'RGhA') onto single authoritative ioaccel_vram for both disp=true
 *   and disp=false wraps; keep fresh disp=true 'RGhA'/'w30r' on standin only under
 *   explicit emergency triage opt-in. */
static inline bool gm_iosurface_prefer_ioaccel_vram_ex(bool disp,
                                                       uint32_t surf_fourcc,
                                                       bool in_vs_cache,
                                                       bool in_ioaccel_vram_cache,
                                                       bool legacy_sideband_opt_in) {
    if (in_vs_cache) return false;
    if (in_ioaccel_vram_cache) return true;
    if (disp && gm_scanout_sideband_allowed(surf_fourcc, legacy_sideband_opt_in, false)) {
        return false;
    }
    return true;
}

static inline bool gm_iosurface_prefer_ioaccel_vram(bool disp,
                                                    uint32_t surf_fourcc,
                                                    bool in_vs_cache,
                                                    bool in_ioaccel_vram_cache) {
    return gm_iosurface_prefer_ioaccel_vram_ex(disp, surf_fourcc, in_vs_cache,
                                               in_ioaccel_vram_cache, false);
}

/* Even when a display write skips sideband flip (dfSlot == -2), a non-ioaccel_vram
 * WindowServer OPTIMAL VRAM surface must still flush to IOSurface DRAM whenever
 * DisplayPipe owns presentation of that surface. */
static inline bool gm_disp_publish_needs_vs_flush(bool ioaccel_shared_vram,
                                                  bool vs_owned,
                                                  uint64_t vs_id,
                                                  bool surf_needs_flush) {
    return !ioaccel_shared_vram && vs_owned && vs_id != 0ull && surf_needs_flush;
}

/* Reject an ioaccel_vram texture from primary scanout only when kernel DisplayPipe confirmed
 * it belongs to a secondary head, or when dual-head shares identical geometry without
 * confirmed primary ownership. Never block single-display or distinct-geometry primary
 * swapchains whose _primaryPlane has not latched yet (e.g. post-modeset). */
static inline bool gm_scanout_ioaccel_vram_reject(bool ioaccel_shared_vram,
                                                  bool primary_plane,
                                                  bool secondary_plane,
                                                  bool dual_same_geom) {
    if (!ioaccel_shared_vram) return false;
    if (secondary_plane) return true;
    if (dual_same_geom && !primary_plane) return true;
    return false;
}
#ifndef GM_SCAN_SLOT_TRANSIENT_BUSY
#define GM_SCAN_SLOT_TRANSIENT_BUSY (-2)
#endif

typedef enum {
    GM_SCANOUT_UNBOUND = 0,
    GM_SCANOUT_ACTIVE  = 1,
    GM_SCANOUT_OFF     = 2,
} gm_scanout_state_t;

typedef enum {
    GM_SCANOUT_ACQ_OK          = 0,
    GM_SCANOUT_ACQ_RETRY       = 1,
    GM_SCANOUT_ACQ_FAIL_CLOSED = 2,
} gm_scanout_acq_verdict_t;

typedef enum {
    GM_SCANOUT_ST_OK          = 0,
    GM_SCANOUT_ST_MODE_CHANGE = 1,
    GM_SCANOUT_ST_FAIL_CLOSED = 2,
} gm_scanout_status_verdict_t;

typedef enum {
    GM_SCANOUT_PRES_OK           = 0,
    GM_SCANOUT_PRES_BUSY         = 1,
    GM_SCANOUT_PRES_CHECK_STATUS = 2,
    GM_SCANOUT_PRES_FAIL_CLOSED  = 3,
} gm_scanout_present_verdict_t;

/* Scanout flip runs only for WindowServer (or explicit test mode) unless opted out. */
static inline bool gm_scanout_enabled(bool is_ws,
                                      bool test_mode,
                                      bool noflip_file_exists,
                                      const char *env_val) {
    if (!is_ws && !test_mode) return false;
    if (noflip_file_exists) return false;
    if (env_val && strcmp(env_val, "0") == 0) return false;
    return true;
}

/* Validates live DCN plane geometry from radv_darwin_scanout_query and computes
 * byte pitch and 64 KiB-aligned slot size. ARGB2101010 requires raw selector 11
 * registration because radv_darwin_scanout_register hardcodes ARGB8888. */
static inline bool gm_scanout_query_valid(const struct rdna4n_scan_query *q,
                                          bool has_raw_reg,
                                          uint32_t *out_pitch_bytes,
                                          uint64_t *out_slot_bytes) {
    if (!q) return false;
    if ((q->flags & RDNA4N_SCANQ_GEOM_OK) == 0u) return false;
    if (q->plane_w == 0u || q->plane_h == 0u || q->pitch_px < q->plane_w) return false;
    if (q->pitch_px > UINT32_MAX / 4u) return false;
    if (q->hubp_format != RDNA4N_SCAN_FMT_ARGB8888 &&
        !(q->hubp_format == RDNA4N_SCAN_FMT_ARGB2101010 && has_raw_reg)) {
        return false;
    }
    const uint32_t pitch = q->pitch_px * 4u;
    uint64_t raw_bytes = 0ull;
    if (__builtin_mul_overflow((uint64_t)pitch, (uint64_t)q->plane_h, &raw_bytes)) return false;
    if (raw_bytes > UINT64_MAX - 65535ull) return false;
    const uint64_t slot_bytes = (raw_bytes + 65535ull) & ~UINT64_C(65535);
    if (slot_bytes == 0ull) return false;
    if (out_pitch_bytes) *out_pitch_bytes = pitch;
    if (out_slot_bytes) *out_slot_bytes = slot_bytes;
    return true;
}

/* Matches an IOSurface against the active DCN plane so offscreen or format-mismatched
 * surfaces never trigger scanout acquisition or corrupt the live plane. */
static inline bool gm_scanout_surface_matches(uint32_t plane_w,
                                              uint32_t plane_h,
                                              uint32_t plane_pitch,
                                              uint32_t plane_fmt,
                                              uint32_t surf_w,
                                              uint32_t surf_h,
                                              uint32_t surf_bpr,
                                              size_t surf_alloc,
                                              uint32_t surf_fourcc) {
    if (plane_w == 0u || plane_h == 0u || plane_pitch == 0u) return false;
    if (surf_w != plane_w || surf_h != plane_h || surf_bpr != plane_pitch) return false;
    uint64_t need = 0ull;
    if (__builtin_mul_overflow((uint64_t)surf_bpr, (uint64_t)surf_h, &need)) return false;
    if ((uint64_t)surf_alloc < need) return false;
    if (plane_fmt == RDNA4N_SCAN_FMT_ARGB8888) return surf_fourcc == GM_SCAN_FOURCC_BGRA;
    if (plane_fmt == RDNA4N_SCAN_FMT_ARGB2101010) return surf_fourcc == GM_SCAN_FOURCC_L10R;
    return false;
}

static inline gm_scanout_acq_verdict_t gm_scanout_acquire_verdict(int rc,
                                                                  uint32_t *transient_fails,
                                                                  uint32_t max_transient) {
    if (rc == 0) {
        if (transient_fails) *transient_fails = 0u;
        return GM_SCANOUT_ACQ_OK;
    }
    if ((rc == -EBUSY || rc == -ENODEV) && transient_fails && max_transient > 0u) {
        if (++(*transient_fails) <= max_transient) {
            return GM_SCANOUT_ACQ_RETRY;
        }
    }
    if (transient_fails) *transient_fails = 0u;
    return GM_SCANOUT_ACQ_FAIL_CLOSED;
}

static inline gm_scanout_status_verdict_t gm_scanout_status_verdict(
    int rc,
    const struct rdna4n_scan_status *st) {
    if (rc != 0 || !st) return GM_SCANOUT_ST_FAIL_CLOSED;
    if ((st->flags & (RDNA4N_SCANST_STORM | RDNA4N_SCANST_WANT_RESTORE)) != 0u ||
        st->watchdog_restores != 0u) {
        return GM_SCANOUT_ST_FAIL_CLOSED;
    }
    if ((st->flags & RDNA4N_SCANST_MODE_CHANGE) != 0u) {
        return GM_SCANOUT_ST_MODE_CHANGE;
    }
    /* A clean non-storm, non-fault, non-watchdog restore in flight (e.g. DPMS or
     * display transition) should rebind cleanly rather than permanently latching OFF. */
    if ((st->flags & RDNA4N_SCANST_RESTORING) != 0u) {
        return GM_SCANOUT_ST_MODE_CHANGE;
    }
    if (!st->acquired) {
        return GM_SCANOUT_ST_FAIL_CLOSED;
    }
    return GM_SCANOUT_ST_OK;
}

static inline gm_scanout_present_verdict_t gm_scanout_present_verdict(int rc) {
    if (rc == 0) return GM_SCANOUT_PRES_OK;
    if (rc == -EBUSY) return GM_SCANOUT_PRES_BUSY;
    if (rc == -ENODEV || rc == -EAGAIN) return GM_SCANOUT_PRES_CHECK_STATUS;
    return GM_SCANOUT_PRES_FAIL_CLOSED;
}

/* Picks the next registered slot the kernel reports as REUSABLE and not busy locally. */
static inline int gm_scanout_pick_reusable_slot(const struct rdna4n_scan_status *st,
                                                const uint32_t kslots[RDNA4N_SCAN_MAX_SLOTS],
                                                const bool local_busy[RDNA4N_SCAN_MAX_SLOTS],
                                                uint32_t num_slots,
                                                uint32_t rr_cursor) {
    if (!st || !kslots || num_slots == 0u || num_slots > RDNA4N_SCAN_MAX_SLOTS) return -1;
    for (uint32_t step = 0u; step < num_slots; ++step) {
        const uint32_t idx = (rr_cursor + step) % num_slots;
        if (local_busy && local_busy[idx]) continue;
        const uint32_t k = kslots[idx];
        if (k >= RDNA4N_SCAN_MAX_SLOTS) continue;
        const struct rdna4n_scan_slot *s = &st->slot[k];
        if (!s->used) continue;
        if ((s->flags & RDNA4N_SCANSLOT_REUSABLE) == 0u) continue;
        if ((s->flags & (RDNA4N_SCANSLOT_PENDING | RDNA4N_SCANSLOT_INUSE)) != 0u) continue;
        return (int)idx;
    }
    return -1;
}

/* Returns true if present_serial is still the newest retired frame eligible to flip.
 * Any frame older than last_presented_serial or latest_ready_serial is dropped immediately
 * instead of flipping stale pixels or colliding with a newer frame. */
static inline bool gm_scanout_serial_is_current(uint64_t present_serial,
                                                uint64_t last_presented_serial,
                                                uint64_t latest_ready_serial) {
    if (present_serial == 0ull) return true;
    if (present_serial <= last_presented_serial) return false;
    if (latest_ready_serial != 0ull && present_serial < latest_ready_serial) return false;
    return true;
}

/* Picks an idle reusable slot first; if none are free, reclaims a reusable slot whose
 * GPU copy already completed and is only sleeping on a stale kBusy present retry. */
static inline int gm_scanout_pick_reusable_or_retry_slot(const struct rdna4n_scan_status *st,
                                                         const uint32_t kslots[RDNA4N_SCAN_MAX_SLOTS],
                                                         const bool local_busy[RDNA4N_SCAN_MAX_SLOTS],
                                                         const bool retry_busy[RDNA4N_SCAN_MAX_SLOTS],
                                                         uint32_t num_slots,
                                                         uint32_t rr_cursor,
                                                         bool *out_reclaimed_retry) {
    if (out_reclaimed_retry) *out_reclaimed_retry = false;
    int idx = gm_scanout_pick_reusable_slot(st, kslots, local_busy, num_slots, rr_cursor);
    if (idx >= 0 || !local_busy || !retry_busy) return idx;
    if (num_slots == 0u || num_slots > RDNA4N_SCAN_MAX_SLOTS) return -1;
    bool effective_busy[RDNA4N_SCAN_MAX_SLOTS];
    for (uint32_t i = 0u; i < num_slots; ++i) {
        effective_busy[i] = local_busy[i] && !retry_busy[i];
    }
    idx = gm_scanout_pick_reusable_slot(st, kslots, effective_busy, num_slots, rr_cursor);
    if (idx >= 0 && out_reclaimed_retry) *out_reclaimed_retry = true;
    return idx;
}

/* Releases locally held scanout slots whose older commit for the same sid has been
 * superseded by newer_serial, incrementing slot_retry_gen so the waking hold task
 * exits without touching slot_busy. Returns the number of slots reclaimed. */
static inline uint32_t gm_scanout_reclaim_superseded_hold_slots(
    bool slot_busy[RDNA4N_SCAN_MAX_SLOTS],
    bool slot_hold[RDNA4N_SCAN_MAX_SLOTS],
    uint32_t slot_hold_sid[RDNA4N_SCAN_MAX_SLOTS],
    uint64_t slot_hold_serial[RDNA4N_SCAN_MAX_SLOTS],
    uint64_t slot_retry_gen[RDNA4N_SCAN_MAX_SLOTS],
    uint32_t num_slots,
    uint32_t sid,
    uint64_t newer_serial) {
    if (!slot_busy || !slot_hold || !slot_hold_sid || !slot_hold_serial || !slot_retry_gen ||
        sid == 0u || newer_serial == 0ull || num_slots == 0u || num_slots > RDNA4N_SCAN_MAX_SLOTS) {
        return 0u;
    }
    uint32_t reclaimed = 0u;
    for (uint32_t i = 0u; i < num_slots; ++i) {
        if (slot_hold[i] && slot_hold_sid[i] == sid && slot_hold_serial[i] < newer_serial) {
            slot_hold[i] = false;
            slot_hold_sid[i] = 0u;
            slot_hold_serial[i] = 0ull;
            slot_retry_gen[i]++;
            slot_busy[i] = false;
            reclaimed++;
        }
    }
    return reclaimed;
}

/* Rate-limits kernel scanStatus mode-change probes on secondary 'BGRA' commits while
 * native 10-bit 'l10r' is latched: zero ioctls in steady-state dual-format rendering
 * (when 'l10r' was seen recently), while still rebinding promptly after depth=1 -> depth=0. */
static inline bool gm_scanout_should_poll_bgra_status(uint64_t now_ns,
                                                      uint64_t last_l10r_ns,
                                                      uint64_t last_poll_ns,
                                                      uint64_t cooldown_ns) {
    if (cooldown_ns == 0ull) return true;
    if (last_l10r_ns != 0ull && now_ns >= last_l10r_ns && (now_ns - last_l10r_ns) < cooldown_ns)
        return false;
    if (last_poll_ns != 0ull && now_ns >= last_poll_ns && (now_ns - last_poll_ns) < cooldown_ns)
        return false;
    return true;
}

#endif /* GARNET_SCANOUT_FLIP_PURE_H */
