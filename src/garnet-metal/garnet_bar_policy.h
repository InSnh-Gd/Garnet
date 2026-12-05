// garnet_bar_policy.h — Pure C dual-BAR policy (256 MiB Small-BAR vs >= 4 GiB Full-BAR).
// No macOS/ObjC/Vulkan runtime dependencies; host test: test-bar-policy.c.
#ifndef GARNET_BAR_POLICY_H
#define GARNET_BAR_POLICY_H

#include <stdint.h>

#define GARNET_BAR_FULL_MIN_MB            4096ULL
#define GARNET_VRAM_SURF_CAP_SMALL_BAR  (512ULL << 20)
#define GARNET_VRAM_SURF_CAP_FULL_BAR_MIN (512ULL << 20)
#define GARNET_VRAM_SURF_CAP_FULL_BAR_MAX (2048ULL << 20)

typedef struct {
    int full_bar;                 // 1 when BAR0,FullMode=true and BAR0 >= 4096 MiB
    int enable_nosam;             // 1 => set RADV_PERFTEST=nosam (Small-BAR default; Full-BAR off)
    uint64_t vram_surf_cap_bytes; // WindowServer OPTIMAL VRAM surface cache cap
} garnet_bar_policy_t;

// Scale Full-BAR surface cache to 10% of VRAM clamped to [512 MiB, 2048 MiB] so 8 GiB cards aren't starved.
static inline uint64_t garnet_bar_vram_surf_cap(int full_bar, uint64_t vram_bytes) {
    if (!full_bar) return GARNET_VRAM_SURF_CAP_SMALL_BAR;
    const uint64_t scaled = vram_bytes / 10ULL;
    if (scaled < GARNET_VRAM_SURF_CAP_FULL_BAR_MIN) return GARNET_VRAM_SURF_CAP_FULL_BAR_MIN;
    if (scaled > GARNET_VRAM_SURF_CAP_FULL_BAR_MAX) return GARNET_VRAM_SURF_CAP_FULL_BAR_MAX;
    return scaled;
}

// Decide BAR-dependent knobs from IORegistry probe + user file overrides.
// Fail-closed: if IORegistry probe fails (0, 0), treat as Small-BAR (nosam ON, 512 MiB cap).
// Precedence for nosam: force_nosam (/private/tmp/garnet-nosam) > force_nosam_off (/private/tmp/garnet-nosam-off) > auto.
static inline garnet_bar_policy_t garnet_bar_choose_policy(int bar0_full_mode,
                                                           uint64_t bar0_mb,
                                                           uint64_t vram_bytes,
                                                           int force_nosam,
                                                           int force_nosam_off) {
    const int full = (bar0_full_mode != 0 && bar0_mb >= GARNET_BAR_FULL_MIN_MB) ? 1 : 0;
    const int nosam = force_nosam ? 1 : (force_nosam_off ? 0 : (full ? 0 : 1));
    const uint64_t effective_vram = vram_bytes ? vram_bytes
        : (bar0_mb <= (UINT64_MAX >> 20) ? (bar0_mb << 20) : UINT64_MAX);
    const uint64_t cap = garnet_bar_vram_surf_cap(full, effective_vram);
    return (garnet_bar_policy_t){ full, nosam, cap };
}

#define GARNET_SHARED_VRAM_AUTO_THRESHOLD (4ULL << 20)

/* Pick primary and OOM-spill Vulkan memory types for Shared/Managed buffers.
 * env_mode: -1 = auto, 0 = force GTT primary, 1 = force BAR0 VRAM primary.
 * In auto mode on Full-BAR non-WindowServer processes, buffers >= 4 MiB prefer
 * CPU-visible BAR0 VRAM with GTT OOM fallback, while smaller buffers stay in
 * cached GTT to avoid uncached WC BAR0 CPU reads and spill to BAR0 VRAM on GTT OOM. */
static inline void garnet_bar_choose_shared_memtypes_tiered(int full_bar,
                                                            int is_ws,
                                                            int nozero,
                                                            int env_mode,
                                                            uint64_t size_bytes,
                                                            int host_mt,
                                                            int vram_host_mt,
                                                            int *primary_out,
                                                            int *fallback_out) {
    const int eff_vram = full_bar ? vram_host_mt : -1;
    const int auto_vram = (!is_ws && env_mode < 0 && size_bytes >= GARNET_SHARED_VRAM_AUTO_THRESHOLD) ? 1 : 0;
    const int want_vram = (env_mode > 0) || nozero || auto_vram;
    int primary = -1, fallback = -1;
    if (eff_vram >= 0 && want_vram) {
        primary = eff_vram;
        if (host_mt >= 0 && host_mt != eff_vram) fallback = host_mt;
    } else {
        primary = host_mt >= 0 ? host_mt : eff_vram;
        if (eff_vram >= 0 && eff_vram != primary && !is_ws) fallback = eff_vram;
    }
    if (primary_out) *primary_out = primary;
    if (fallback_out) *fallback_out = fallback;
}

static inline void garnet_bar_choose_shared_memtypes(int full_bar,
                                                     int nozero,
                                                     int force_shared_vram,
                                                     int host_mt,
                                                     int vram_host_mt,
                                                     int *primary_out,
                                                     int *fallback_out) {
    garnet_bar_choose_shared_memtypes_tiered(full_bar, 0, nozero,
                                             force_shared_vram ? 1 : 0, 0ULL,
                                             host_mt, vram_host_mt,
                                             primary_out, fallback_out);
}

#endif
