/*
 * gm_gate_policy.h - process admission, Seatbelt latch, denylist/kill-file
 * evaluation, WindowServer M4EX06 isolation, 'GRNT' handshake probe, CoreImage env,
 * and shader dump ACL policy.
 */
#ifndef GARNET_METAL_CORE_GM_GATE_POLICY_H
#define GARNET_METAL_CORE_GM_GATE_POLICY_H

#include "gm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Process classes for device admission and isolation policy. */
typedef enum {
    GM_PROC_WS    = 0,
    GM_PROC_ROOT  = 1,
    GM_PROC_OTHER = 2,
} gm_proc_class_t;

/* Denylist match provenance. */
typedef enum {
    GM_DENY_NONE    = 0,
    GM_DENY_BUILTIN = 1,
    GM_DENY_BUNDLE  = 2,
    GM_DENY_PROC    = 3,
} gm_deny_kind_t;

/* Kill-file probe status. */
typedef enum {
    GM_KILL_ABSENT     = 0,
    GM_KILL_PRESENT    = 1,
    GM_KILL_UNREADABLE = 2,
} gm_kill_state_t;

/* MetalFX backend routing modes (shared with garnet_metalfx.m / garnet_fsr3_metal.m). */
typedef enum {
    GM_METALFX_OFF  = 0,
    GM_METALFX_AUTO = 1,
    GM_METALFX_FSR3 = 2,
    GM_METALFX_FSR4 = 3,
    GM_METALFX_MLFG = 4,
} gm_metalfx_mode_t;

/* Frame-generation backend selection. */
typedef enum {
    GM_FG_BACKEND_NONE     = 0,
    GM_FG_BACKEND_FSR3     = 1,
    GM_FG_BACKEND_MLFG     = 2,
    GM_FG_BACKEND_EXTERNAL = 3,
} gm_fg_backend_t;

/* Vulkan 1.4 request mask returned by gm_gate_vulkan14_requests(). */
enum {
    GM_VK14_REQ_METAL4 = (1u << 0),
    GM_VK14_REQ_FSR    = (1u << 1),
};

/* Primary and legacy compatibility paths. */
#define GM_PATH_KILL_PRIMARY     "/private/tmp/garnet-off"
#define GM_PATH_KILL_LEGACY      "/private/tmp/rdna4m-off"
#define GM_PATH_DENY_DIR_PRIMARY "/Library/Application Support/Garnet/native"
#define GM_PATH_DENY_DIR_LEGACY  "/Library/Application Support/RDNA4/native"
#define GM_PATH_DENY_FILENAME    "app-denylist.txt"

/* 'GRNT' user-client handshake constants (ABI 2.0). */
#define GM_GRNT_MAGIC                  0x47524E54u
#define GM_GRNT_ABI_VERSION            2u
/* Minimum kernel build with IOAccelDisplayPipe kernel-driven scanout (0.2.7b1 = 207;
 * 0.2.6b3 = 206 relied on retired userspace scanout flip selectors). */
#define GM_GRNT_MIN_KEXT_BUILD         207u
#define GM_GRNT_SEL_HELLO              0u
#define GM_GRNT_SEL_QUERYINFO          1u
#define GM_GRNT_HELLO_MINOR_CAP        (1ull << 8)
#define GM_GRNT_QUERYINFO_BYTES        224u
#define GM_GRNT_INFO_FLAG_HUNG         (1u << 0)
#define GM_GRNT_INFO_FLAG_VIDEO        (1u << 7)
#define GM_GRNT_INFO_FLAG_READY        (1u << 8)
#define GM_GRNT_INFO_FLAG_DISPLAY_ACTIVE (1u << 9)
#define GM_GRNT_CAP_IOSURF_SHADOW      (1u << 16)
#define GM_GRNT_CAP_SEQNO_RO_PAGE      (1u << 17)
#define GM_GRNT_CAP_TIMELINE_SYNCOBJ   (1u << 18)
#define GM_GRNT_CAP_IOSURF_MULTI_CONS  (1u << 19)
#define GM_GRNT_CAP_VRAM_PRESSURE      (1u << 20)
#define GM_GRNT_CAP_MES_UMQ            (1u << 21)
#define GM_GRNT_CAP_VCN5_MULTI_SUBMIT  (1u << 22)

#define GM_GRNT_VRAM_PRESSURE_NORMAL   0u
#define GM_GRNT_VRAM_PRESSURE_WARN     1u
#define GM_GRNT_VRAM_PRESSURE_CRITICAL 2u

#define GM_GRNT_INFO_OFF_BUDGET_FLAGS  172u
#define GM_GRNT_INFO_OFF_BUDGET_CAP_LO 176u
#define GM_GRNT_INFO_OFF_BUDGET_CAP_HI 180u
#define GM_GRNT_BUDGET_VALID           (1u << 0)
#define GM_GRNT_BUDGET_APP             (1u << 1)

/* Compare (major, minor) cleanly so ABI 2.0 (major == 2, minor == 0) satisfies minor >= N checks. */
static inline bool gm_gate_abi_at_least(uint32_t major, uint32_t minor,
                                        uint32_t req_major, uint32_t req_minor) {
    return (major > req_major) || (major == req_major && minor >= req_minor);
}

/* Fail closed when GarnetMetal.bundle is loaded against an incompatible older kext
 * (e.g. BootKC EFI still carrying 0.2.6b3 build 206 after upgrading Data-volume bundles).
 * Declining lets WindowServer stay on visible software compositing instead of a black screen. */
static inline bool gm_gate_kext_build_compatible(bool has_build,
                                                 uint32_t kext_build,
                                                 bool is_ws,
                                                 bool display_active,
                                                 bool has_disp_pipe_scanout) {
    if (has_build && kext_build < GM_GRNT_MIN_KEXT_BUILD) {
        return false;
    }
    if (is_ws && display_active && !has_disp_pipe_scanout) {
        return false;
    }
    return true;
}

/* Process-scoped Seatbelt latch state. */
typedef struct {
    _Atomic int probed;
    _Atomic int stat_denied;
    _Atomic int read_denied;
    _Atomic int write_denied;
} gm_seatbelt_latch_t;

/* Result of probing the 'GRNT' kernel user-client handshake. */
typedef struct {
    bool     ok;
    bool     gpu_hung;
    bool     gpu_ready;
    bool     video_capable;
    bool     has_iosurf_shadow;
    bool     has_seqno_ro_page;
    bool     has_timeline_syncobj;
    bool     has_iosurf_multi_cons;
    bool     has_vram_pressure;
    bool     has_mes_umq;
    bool     has_app_budget_cap;
    uint32_t abi_major;
    uint32_t abi_minor;
    uint32_t kext_build;
    uint32_t max_ibs;
    uint32_t vmid;
    uint32_t info_flags;
    uint32_t budget_flags;
    uint32_t vram_pressure_level;
    uint32_t vram_pressure_util_permille;
    uint64_t app_budget_cap_bytes;
    uint64_t vram_free_bytes;
    uint64_t vram_budget_bytes;
} gm_grnt_probe_t;

/* Align non-WindowServer VRAM working-set/allocation budget with kernel QueryInfo BUDGET_CAP
 * across Full-BAR and Small-BAR GPUs, while preserving full VRAM for WindowServer. */
static inline uint64_t gm_gate_effective_vram_budget(bool is_ws,
                                                     uint64_t vram_bytes,
                                                     const gm_grnt_probe_t *probe) {
    if (is_ws) return vram_bytes;
    const uint64_t fallback = (vram_bytes * 3ull) / 4ull;
    if (probe && probe->ok && probe->has_app_budget_cap &&
        probe->app_budget_cap_bytes > 0ull) {
        if (fallback == 0ull || probe->app_budget_cap_bytes < fallback) {
            return probe->app_budget_cap_bytes;
        }
    }
    return fallback;
}

/* Full evaluated admission decision for the current process. */
typedef struct {
    gm_proc_class_t proc_class;
    bool            admitted;
    bool            allow_metal4;
    bool            allow_metalfx;
    bool            allow_mps_wmma;
    bool            used_legacy_path;
    gm_deny_kind_t  deny_kind;
    gm_kill_state_t kill_state;
    char            reason[96];
} gm_admission_t;

/* Classify process from executable basename and effective UID. */
gm_proc_class_t gm_gate_classify_process(const char *exec_basename, uint32_t euid);

/* Probe Seatbelt once and latch stat/read/write denials. */
void gm_gate_probe_seatbelt(gm_seatbelt_latch_t *latch, const gm_platform_ops_t *plat);

/* Probe primary kill file with legacy fallback. */
gm_kill_state_t gm_gate_check_kill_file(const char *primary_path,
                                        const char *legacy_path,
                                        bool sandbox_stat_denied,
                                        bool *used_legacy_out);

/* Evaluate built-in denylist + file denylist (primary dir with legacy fallback). */
gm_deny_kind_t gm_gate_check_denylist(const char *exec_basename,
                                      const char *bundle_id,
                                      const char *primary_file,
                                      const char *legacy_file,
                                      bool sandbox_read_denied,
                                      bool *used_legacy_out);

/* Evaluate full process admission and M4EX06 / M4EX05 isolation policy. */
void gm_gate_evaluate_admission(const gm_platform_ops_t *plat,
                                gm_seatbelt_latch_t *latch,
                                const char *exec_basename,
                                const char *bundle_id,
                                uint32_t euid,
                                const char *kill_primary,
                                const char *kill_legacy,
                                const char *deny_primary,
                                const char *deny_legacy,
                                gm_admission_t *out);

/* Metal GPU family policy: never advertise Apple1..10 (M4EX05); WS excludes Metal4 (M4EX06). */
bool gm_gate_supports_family(gm_proc_class_t proc_class,
                             uint32_t mtl_gpu_family,
                             const char *metal4_env);

/* MetalFX & Frame Generation routing (WS always returns OFF). */
gm_metalfx_mode_t gm_gate_metalfx_route(bool is_ws,
                                        const char *backend_env,
                                        const char *framegen_env);

gm_fg_backend_t gm_gate_fg_select(gm_metalfx_mode_t mode,
                                  int has_external,
                                  int has_mlfg,
                                  int has_trained_weights,
                                  const char *mlfg_enable_env,
                                  int has_fsr3);

/* Vulkan 1.4 feature request mask (WindowServer strictly returns 0 per M4EX06). */
unsigned gm_gate_vulkan14_requests(bool is_ws,
                                   const char *metalfx_backend_env,
                                   const char *metalfx_framegen_env,
                                   const char *metal4_env);

/* Probe 'GRNT' kernel handshake (2-scalar HELLO + QUERYINFO 224-byte ABI 2.0 info struct). */
bool gm_gate_probe_grnt(const gm_platform_ops_t *plat, gm_grnt_probe_t *out);

/* VideoToolbox bridge / VCN queue opt-out policy shared by GarnetMetal and libgarnetvt. */
static inline bool gm_gate_vt_env_disabled(const char *garnet_vt_env,
                                           const char *garnet_no_vt_env) {
    if (garnet_no_vt_env && strcmp(garnet_no_vt_env, "1") == 0) return true;
    if (garnet_vt_env && strcmp(garnet_vt_env, "0") == 0) return true;
    return false;
}

static inline bool gm_gate_vt_proc_denied(const char *proc_name) {
    if (!proc_name || !proc_name[0]) return false;
    const char *slash = strrchr(proc_name, '/');
    const char *base = (slash && slash[1]) ? (slash + 1) : proc_name;
    static const char *const k_vt_denied_procs[] = {
        "wineloader",
        "wineloader64",
        "wine64-preloader",
        "wine-preloader",
        "wine64",
        "wine",
        "wineserver",
    };
    for (size_t i = 0u; i < sizeof(k_vt_denied_procs) / sizeof(k_vt_denied_procs[0]); ++i) {
        if (strcmp(base, k_vt_denied_procs[i]) == 0) return true;
    }
    return false;
}

static inline bool gm_gate_video_bridge_allowed(bool is_ws,
                                                uint32_t euid,
                                                const char *proc_name,
                                                const char *garnet_vt_env,
                                                const char *garnet_no_vt_env) {
    if (is_ws) return false;
    if (euid == 0u) return false;
    if (gm_gate_vt_env_disabled(garnet_vt_env, garnet_no_vt_env)) return false;
    if (gm_gate_vt_proc_denied(proc_name)) return false;
    return true;
}

/* CoreImage GPU environment policy helper. */
int gm_cienv_apply(const gm_platform_ops_t *plat, bool gpu_active);

/* Shader dump directory ACL validation: rejects symlinks, validates owner, clamps mode. */
int gm_dumpacl_prepare_dir(const char *path, uint32_t expected_uid, uint32_t mode_mask);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_GATE_POLICY_H */
