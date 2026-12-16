/*
 * gm_gate_policy.c - Implementation of process admission, Seatbelt latch,
 * denylist/kill-file checks, WindowServer M4EX06 isolation, 'GRNT' handshake probe,
 * CoreImage env overrides, and shader dump ACL enforcement.
 */
#include "gm_gate_policy.h"

#include <ctype.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static bool gm_str_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool gm_env_is_true(const char *v) {
    if (!v || !v[0]) return false;
    return strcmp(v, "1") == 0 || gm_str_eq_ci(v, "true") ||
           gm_str_eq_ci(v, "yes") || gm_str_eq_ci(v, "on");
}

static bool gm_env_is_false(const char *v) {
    if (!v || !v[0]) return false;
    return strcmp(v, "0") == 0 || gm_str_eq_ci(v, "false") ||
           gm_str_eq_ci(v, "no") || gm_str_eq_ci(v, "off");
}

static const char *gm_get_env(const gm_platform_ops_t *plat, const char *key) {
    if (plat && plat->getenv_fn) return plat->getenv_fn(plat->ctx, key);
    return getenv(key);
}

gm_proc_class_t gm_gate_classify_process(const char *exec_basename, uint32_t euid) {
    if (exec_basename && strcmp(exec_basename, "WindowServer") == 0)
        return GM_PROC_WS;
    if (euid < 501u)
        return GM_PROC_ROOT;
    return GM_PROC_OTHER;
}

void gm_gate_probe_seatbelt(gm_seatbelt_latch_t *latch, const gm_platform_ops_t *plat) {
    if (!latch) return;
    if (atomic_load_explicit(&latch->probed, memory_order_acquire) != 0) return;
    int s_den = 0, r_den = 0, w_den = 0;
    if (plat && plat->sandbox_check_fn) {
        s_den = plat->sandbox_check_fn(plat->ctx, "file-read-metadata", GM_PATH_KILL_PRIMARY) != 0 ? 1 : 0;
        r_den = plat->sandbox_check_fn(plat->ctx, "file-read-data",
                                       GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME) != 0 ? 1 : 0;
        w_den = plat->sandbox_check_fn(plat->ctx, "file-write-data", "/private/var/tmp") != 0 ? 1 : 0;
    }
    atomic_store_explicit(&latch->stat_denied, s_den, memory_order_relaxed);
    atomic_store_explicit(&latch->read_denied, r_den, memory_order_relaxed);
    atomic_store_explicit(&latch->write_denied, w_den, memory_order_relaxed);
    atomic_store_explicit(&latch->probed, 1, memory_order_release);
}

static gm_kill_state_t gm_probe_single_kill(const char *path) {
    if (!path || !path[0]) return GM_KILL_ABSENT;
    struct stat st;
    if (lstat(path, &st) == 0) return GM_KILL_PRESENT;
    if (errno == ENOENT || errno == ENOTDIR) return GM_KILL_ABSENT;
    return GM_KILL_UNREADABLE;
}

gm_kill_state_t gm_gate_check_kill_file(const char *primary_path,
                                        const char *legacy_path,
                                        bool sandbox_stat_denied,
                                        bool *used_legacy_out) {
    if (used_legacy_out) *used_legacy_out = false;
    if (sandbox_stat_denied) return GM_KILL_UNREADABLE;

    const char *p = primary_path ? primary_path : GM_PATH_KILL_PRIMARY;
    gm_kill_state_t st = gm_probe_single_kill(p);
    if (st == GM_KILL_PRESENT) return GM_KILL_PRESENT;

    const char *l = legacy_path ? legacy_path : GM_PATH_KILL_LEGACY;
    gm_kill_state_t lst = gm_probe_single_kill(l);
    if (lst == GM_KILL_PRESENT) {
        if (used_legacy_out) *used_legacy_out = true;
        return GM_KILL_PRESENT;
    }
    if (st == GM_KILL_UNREADABLE || lst == GM_KILL_UNREADABLE)
        return GM_KILL_UNREADABLE;
    return GM_KILL_ABSENT;
}

static bool gm_is_builtin_denied(const char *exec_basename, const char *bundle_id) {
    static const char *const k_builtin_procs[] = {
        "MTLCompilerService",
        "XPCCompilerService",
        "softwareupdated",
        "mdworker_shared",
        "mds_stores",
    };
    if (exec_basename) {
        for (size_t i = 0u; i < sizeof(k_builtin_procs) / sizeof(k_builtin_procs[0]); ++i) {
            if (strcmp(exec_basename, k_builtin_procs[i]) == 0) return true;
        }
    }
    if (bundle_id && strcmp(bundle_id, "com.apple.MTLCompilerService") == 0)
        return true;
    return false;
}

static gm_deny_kind_t gm_scan_denylist_file(const char *path,
                                            const char *exec_basename,
                                            const char *bundle_id,
                                            bool *opened_out) {
    if (opened_out) *opened_out = false;
    if (!path || !path[0]) return GM_DENY_NONE;

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return GM_DENY_NONE;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return GM_DENY_NONE;
    }
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return GM_DENY_NONE;
    }
    if (opened_out) *opened_out = true;

    char line[512];
    gm_deny_kind_t match = GM_DENY_NONE;
    while (fgets(line, (int)sizeof(line), fp) != NULL) {
        char *s = line;
        while (*s == ' ' || *s == '\t') ++s;
        if (*s == '\0' || *s == '#' || *s == '\r' || *s == '\n') continue;
        size_t n = strlen(s);
        while (n > 0u && (s[n - 1u] == '\n' || s[n - 1u] == '\r' ||
                          s[n - 1u] == ' ' || s[n - 1u] == '\t')) {
            s[--n] = '\0';
        }
        if (n == 0u) continue;
        if (strncmp(s, "bundle:", 7u) == 0) {
            const char *val = s + 7u;
            if (bundle_id && strcmp(val, bundle_id) == 0) {
                match = GM_DENY_BUNDLE;
                break;
            }
        } else if (strncmp(s, "proc:", 5u) == 0) {
            const char *val = s + 5u;
            if (exec_basename && strcmp(val, exec_basename) == 0) {
                match = GM_DENY_PROC;
                break;
            }
        } else if (strchr(s, '.') != NULL) {
            if (bundle_id && strcmp(s, bundle_id) == 0) {
                match = GM_DENY_BUNDLE;
                break;
            }
        } else {
            if (exec_basename && strcmp(s, exec_basename) == 0) {
                match = GM_DENY_PROC;
                break;
            }
        }
    }
    fclose(fp);
    return match;
}

gm_deny_kind_t gm_gate_check_denylist(const char *exec_basename,
                                      const char *bundle_id,
                                      const char *primary_file,
                                      const char *legacy_file,
                                      bool sandbox_read_denied,
                                      bool *used_legacy_out) {
    if (used_legacy_out) *used_legacy_out = false;
    if (gm_is_builtin_denied(exec_basename, bundle_id))
        return GM_DENY_BUILTIN;
    if (sandbox_read_denied)
        return GM_DENY_NONE;

    char def_primary[256];
    char def_legacy[256];
    if (!primary_file) {
        snprintf(def_primary, sizeof(def_primary), "%s/%s",
                 GM_PATH_DENY_DIR_PRIMARY, GM_PATH_DENY_FILENAME);
        primary_file = def_primary;
    }
    if (!legacy_file) {
        snprintf(def_legacy, sizeof(def_legacy), "%s/%s",
                 GM_PATH_DENY_DIR_LEGACY, GM_PATH_DENY_FILENAME);
        legacy_file = def_legacy;
    }

    bool opened = false;
    gm_deny_kind_t res = gm_scan_denylist_file(primary_file, exec_basename, bundle_id, &opened);
    if (opened) return res;

    res = gm_scan_denylist_file(legacy_file, exec_basename, bundle_id, &opened);
    if (opened && used_legacy_out) *used_legacy_out = true;
    return res;
}

void gm_gate_evaluate_admission(const gm_platform_ops_t *plat,
                                gm_seatbelt_latch_t *latch,
                                const char *exec_basename,
                                const char *bundle_id,
                                uint32_t euid,
                                const char *kill_primary,
                                const char *kill_legacy,
                                const char *deny_primary,
                                const char *deny_legacy,
                                gm_admission_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->proc_class = gm_gate_classify_process(exec_basename, euid);
    gm_gate_probe_seatbelt(latch, plat);

    const bool stat_denied = latch ? (atomic_load_explicit(&latch->stat_denied, memory_order_acquire) != 0) : false;
    const bool read_denied = latch ? (atomic_load_explicit(&latch->read_denied, memory_order_acquire) != 0) : false;
    const char *allow_env  = gm_get_env(plat, "GARNET_ALLOW");
    const char *metal4_env = gm_get_env(plat, "GARNET_METAL4");

    bool legacy_kill = false, legacy_deny = false;
    out->kill_state = gm_gate_check_kill_file(kill_primary, kill_legacy, stat_denied, &legacy_kill);
    out->deny_kind  = gm_gate_check_denylist(exec_basename, bundle_id, deny_primary, deny_legacy,
                                             read_denied, &legacy_deny);
    out->used_legacy_path = legacy_kill || legacy_deny;

    if (out->kill_state == GM_KILL_PRESENT) {
        out->admitted = false;
        snprintf(out->reason, sizeof(out->reason), "kill-file-present");
        return;
    }
    if (out->proc_class == GM_PROC_ROOT && !gm_env_is_true(allow_env)) {
        out->admitted = false;
        snprintf(out->reason, sizeof(out->reason), "root-daemon-declined");
        return;
    }
    if (out->deny_kind != GM_DENY_NONE) {
        out->admitted = false;
        snprintf(out->reason, sizeof(out->reason), "denylist-match-%d", (int)out->deny_kind);
        return;
    }

    out->admitted = true;
    if (out->proc_class == GM_PROC_WS) {
        /* M4EX06: WindowServer stays strictly on proven Metal 2/3 paths. */
        out->allow_metal4   = false;
        out->allow_metalfx  = false;
        out->allow_mps_wmma = false;
        snprintf(out->reason, sizeof(out->reason), "admitted-windowserver");
    } else {
        out->allow_metal4   = !gm_env_is_false(metal4_env);
        out->allow_metalfx  = true;
        out->allow_mps_wmma = true;
        snprintf(out->reason, sizeof(out->reason), "admitted-app");
    }
}

bool gm_gate_supports_family(gm_proc_class_t proc_class,
                             uint32_t mtl_gpu_family,
                             const char *metal4_env) {
    /* M4EX05: never advertise Apple1..10 (MTLGPUFamilyApple1 = 1001 .. Apple10 = 1010). */
    if (mtl_gpu_family >= 1001u && mtl_gpu_family <= 1010u) return false;
    /* Mac1..2 = 2001..2002, Common1..3 = 3001..3003, MacCatalyst1..2 = 4001..4002, Metal3 = 5001, Metal4 = 5002. */
    if ((mtl_gpu_family >= 2001u && mtl_gpu_family <= 2002u) ||
        (mtl_gpu_family >= 3001u && mtl_gpu_family <= 3003u) ||
        (mtl_gpu_family >= 4001u && mtl_gpu_family <= 4002u) ||
        mtl_gpu_family == 5001u) {
        return true;
    }
    if (mtl_gpu_family == 5002u) {
        if (proc_class == GM_PROC_WS) return false;
        return !gm_env_is_false(metal4_env);
    }
    return false;
}

gm_metalfx_mode_t gm_gate_metalfx_route(bool is_ws,
                                        const char *backend_env,
                                        const char *framegen_env) {
    if (is_ws) return GM_METALFX_OFF;
    if (backend_env && backend_env[0]) {
        if (gm_env_is_false(backend_env) || gm_str_eq_ci(backend_env, "none"))
            return GM_METALFX_OFF;
        if (gm_str_eq_ci(backend_env, "fsr3")) return GM_METALFX_FSR3;
        if (gm_str_eq_ci(backend_env, "fsr4")) return GM_METALFX_FSR4;
        if (gm_str_eq_ci(backend_env, "mlfg")) return GM_METALFX_MLFG;
        if (gm_str_eq_ci(backend_env, "auto")) return GM_METALFX_AUTO;
    }
    if (framegen_env && gm_env_is_false(framegen_env))
        return GM_METALFX_FSR3;
    return GM_METALFX_AUTO;
}

gm_fg_backend_t gm_gate_fg_select(gm_metalfx_mode_t mode,
                                  int has_external,
                                  int has_mlfg,
                                  int has_trained_weights,
                                  const char *mlfg_enable_env,
                                  int has_fsr3) {
    if (mode == GM_METALFX_OFF) return GM_FG_BACKEND_NONE;
    if (mode == GM_METALFX_FSR4)
        return has_external ? GM_FG_BACKEND_EXTERNAL : (has_fsr3 ? GM_FG_BACKEND_FSR3 : GM_FG_BACKEND_NONE);
    if (mode == GM_METALFX_MLFG) {
        if (has_mlfg && !gm_env_is_false(mlfg_enable_env)) return GM_FG_BACKEND_MLFG;
        return has_fsr3 ? GM_FG_BACKEND_FSR3 : GM_FG_BACKEND_NONE;
    }
    if (mode == GM_METALFX_FSR3)
        return has_fsr3 ? GM_FG_BACKEND_FSR3 : GM_FG_BACKEND_NONE;

    /* AUTO: external FSR4 provider -> trained MLFG (if enabled) -> built-in FSR3. */
    if (has_external) return GM_FG_BACKEND_EXTERNAL;
    if (has_mlfg && !gm_env_is_false(mlfg_enable_env) &&
        (has_trained_weights || gm_env_is_true(mlfg_enable_env))) {
        return GM_FG_BACKEND_MLFG;
    }
    return has_fsr3 ? GM_FG_BACKEND_FSR3 : GM_FG_BACKEND_NONE;
}

unsigned gm_gate_vulkan14_requests(bool is_ws,
                                   const char *metalfx_backend_env,
                                   const char *metalfx_framegen_env,
                                   const char *metal4_env) {
    if (is_ws) return 0u;
    unsigned mask = 0u;
    if (!gm_env_is_false(metal4_env))
        mask |= GM_VK14_REQ_METAL4;
    gm_metalfx_mode_t fx = gm_gate_metalfx_route(false, metalfx_backend_env, metalfx_framegen_env);
    if (fx != GM_METALFX_OFF)
        mask |= GM_VK14_REQ_FSR;
    return mask;
}

bool gm_gate_probe_grnt(const gm_platform_ops_t *plat, gm_grnt_probe_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!plat || !plat->grnt_call_fn) return false;

    uint64_t hello_in[2] = { GM_GRNT_ABI_VERSION, GM_GRNT_HELLO_MINOR_CAP };
    uint64_t hello_out[4] = { 0, 0, 0, 0 };
    uint32_t hello_cnt = 4u;
    if (plat->grnt_call_fn(plat->ctx, GM_GRNT_SEL_HELLO,
                           hello_in, 2u, hello_out, &hello_cnt, NULL, NULL) != 0) {
        return false;
    }
    if (hello_cnt < 4u) return false;

    const uint32_t abi_major = (uint32_t)(hello_out[0] & 0xFFFFu);
    const uint32_t abi_minor = (uint32_t)((hello_out[0] >> 16) & 0xFFFFu);
    const uint32_t kext_build = (uint32_t)hello_out[1];
    const uint64_t vmid = hello_out[3];
    if (abi_major != GM_GRNT_ABI_VERSION || vmid > 15ull) {
        return false;
    }
    if (kext_build != 0u && kext_build < GM_GRNT_MIN_KEXT_BUILD) {
        return false;
    }
    out->abi_major  = abi_major;
    out->abi_minor  = abi_minor;
    out->kext_build = kext_build;
    out->max_ibs    = (uint32_t)hello_out[2];
    out->vmid       = (uint32_t)vmid;

    uint8_t info_buf[GM_GRNT_QUERYINFO_BYTES];
    memset(info_buf, 0, sizeof(info_buf));
    size_t info_sz = sizeof(info_buf);
    if (plat->grnt_call_fn(plat->ctx, GM_GRNT_SEL_QUERYINFO,
                           NULL, 0u, NULL, NULL, info_buf, &info_sz) != 0) {
        return false;
    }
    if (info_sz != GM_GRNT_QUERYINFO_BYTES) return false;

    uint32_t info_abi = 0u;
    uint32_t flags = 0u;
    memcpy(&info_abi, info_buf + 0u, sizeof(info_abi));
    memcpy(&flags, info_buf + 8u, sizeof(flags));
    if (info_abi != GM_GRNT_ABI_VERSION) return false;

    out->info_flags            = flags;
    out->gpu_hung              = (flags & GM_GRNT_INFO_FLAG_HUNG) != 0u;
    out->gpu_ready             = (flags & GM_GRNT_INFO_FLAG_READY) != 0u;
    out->video_capable         = (flags & GM_GRNT_INFO_FLAG_VIDEO) != 0u;
    out->has_iosurf_shadow     = (flags & GM_GRNT_CAP_IOSURF_SHADOW) != 0u;
    out->has_seqno_ro_page     = (flags & GM_GRNT_CAP_SEQNO_RO_PAGE) != 0u;
    out->has_timeline_syncobj  = (flags & GM_GRNT_CAP_TIMELINE_SYNCOBJ) != 0u;
    out->has_iosurf_multi_cons = (flags & GM_GRNT_CAP_IOSURF_MULTI_CONS) != 0u;
    out->has_vram_pressure     = (flags & GM_GRNT_CAP_VRAM_PRESSURE) != 0u;
    out->has_mes_umq           = (flags & GM_GRNT_CAP_MES_UMQ) != 0u;

    uint32_t budget_flags = 0u;
    uint32_t budget_cap_lo = 0u;
    uint32_t budget_cap_hi = 0u;
    memcpy(&budget_flags, info_buf + GM_GRNT_INFO_OFF_BUDGET_FLAGS, sizeof(budget_flags));
    memcpy(&budget_cap_lo, info_buf + GM_GRNT_INFO_OFF_BUDGET_CAP_LO, sizeof(budget_cap_lo));
    memcpy(&budget_cap_hi, info_buf + GM_GRNT_INFO_OFF_BUDGET_CAP_HI, sizeof(budget_cap_hi));
    out->budget_flags         = budget_flags;
    out->app_budget_cap_bytes = ((uint64_t)budget_cap_hi << 32) | (uint64_t)budget_cap_lo;
    out->has_app_budget_cap   = ((budget_flags & GM_GRNT_BUDGET_VALID) != 0u &&
                                 out->app_budget_cap_bytes > 0ull);

    uint32_t pressure_lvl = 0u;
    uint32_t util_permille = 0u;
    uint64_t vram_free = 0ull;
    uint64_t vram_budget = 0ull;
    memcpy(&pressure_lvl, info_buf + 192u, sizeof(pressure_lvl));
    memcpy(&util_permille, info_buf + 196u, sizeof(util_permille));
    memcpy(&vram_free, info_buf + 200u, sizeof(vram_free));
    memcpy(&vram_budget, info_buf + 208u, sizeof(vram_budget));
    /* Fail closed on unknown pressure enum values. */
    if (pressure_lvl > GM_GRNT_VRAM_PRESSURE_CRITICAL) {
        pressure_lvl = GM_GRNT_VRAM_PRESSURE_CRITICAL;
    }
    out->vram_pressure_level         = pressure_lvl;
    out->vram_pressure_util_permille = util_permille;
    out->vram_free_bytes             = vram_free;
    out->vram_budget_bytes           = vram_budget;

    out->ok = out->gpu_ready && !out->gpu_hung;
    return out->ok;
}

int gm_cienv_apply(const gm_platform_ops_t *plat, bool gpu_active) {
    if (!gpu_active) return 0;
    const char *key = "CI_USE_MTL_DAG_FOR_CIKL_SRC";
    if (gm_get_env(plat, key)) return 0;
    if (plat && plat->setenv_fn)
        return plat->setenv_fn(plat->ctx, key, "0", 0);
    return setenv(key, "0", 0);
}

int gm_dumpacl_prepare_dir(const char *path, uint32_t expected_uid, uint32_t mode_mask) {
    if (!path || !path[0]) return -EINVAL;
    uint32_t safe_mode = (mode_mask ? mode_mask : 0700u) & 0750u;
    if (safe_mode == 0u) safe_mode = 0700u;

    struct stat st;
    if (lstat(path, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -ELOOP;
        if ((uint32_t)st.st_uid != expected_uid) return -EACCES;
        if (chmod(path, (mode_t)safe_mode) != 0) return -errno;
        return 0;
    }
    if (errno != ENOENT) return -errno;
    if (mkdir(path, (mode_t)safe_mode) != 0) return -errno;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -ELOOP;
    if ((uint32_t)st.st_uid != expected_uid) return -EACCES;
    if (chmod(path, (mode_t)safe_mode) != 0) return -errno;
    return 0;
}
