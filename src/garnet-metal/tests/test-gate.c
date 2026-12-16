/*
 * test-gate.c - C11 behavioral tests for gm_gate_policy:
 * process classification, root UID decline unless GARNET_ALLOW=1, Seatbelt
 * latch, denylist & kill-file primary + legacy fallback, WindowServer M4EX06
 * lock-out, MetalFX/FG routing, Vulkan 1.4 request gating, and 'GRNT' probe.
 */
#include "core/gm_gate_policy.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *allow_env;
    const char *metal4_env;
    int         sandbox_denied;
    int         probe_calls;
    uint32_t    grnt_flags;
    uint32_t    grnt_abi_major;
    uint32_t    grnt_abi_minor;
    uint32_t    grnt_kext_build;
    uint32_t    grnt_vmid;
    uint32_t    grnt_pressure_level;
    uint32_t    grnt_pressure_permille;
    uint32_t    grnt_budget_flags;
    uint64_t    grnt_app_budget_cap;
    uint64_t    grnt_vram_free;
    uint64_t    grnt_vram_budget;
    size_t      grnt_query_override_sz;
    uint32_t    last_hello_in_cnt;
    uint64_t    last_hello_in[2];
} fake_gate_ctx_t;

static const char *fake_getenv(void *ctx, const char *name) {
    fake_gate_ctx_t *c = (fake_gate_ctx_t *)ctx;
    if (strcmp(name, "GARNET_ALLOW") == 0) return c->allow_env;
    if (strcmp(name, "GARNET_METAL4") == 0) return c->metal4_env;
    return NULL;
}

static int fake_sandbox_check(void *ctx, const char *op, const char *path) {
    (void)op;
    (void)path;
    fake_gate_ctx_t *c = (fake_gate_ctx_t *)ctx;
    c->probe_calls++;
    return c->sandbox_denied ? -1 : 0;
}

static int fake_grnt_call(void *ctx, uint32_t sel,
                          const uint64_t *in_s, uint32_t in_cnt,
                          uint64_t *out_s, uint32_t *out_cnt,
                          void *out_struct, size_t *out_struct_sz) {
    fake_gate_ctx_t *c = (fake_gate_ctx_t *)ctx;
    if (sel == GM_GRNT_SEL_HELLO) {
        c->last_hello_in_cnt = in_cnt;
        if (in_cnt >= 2u && in_s) {
            c->last_hello_in[0] = in_s[0];
            c->last_hello_in[1] = in_s[1];
        }
        if (!in_s || in_cnt != 2u || in_s[0] != GM_GRNT_ABI_VERSION ||
            in_s[1] != GM_GRNT_HELLO_MINOR_CAP) {
            return -1;
        }
        if (!out_s || !out_cnt || *out_cnt < 4u) return -1;
        uint32_t maj = c->grnt_abi_major ? c->grnt_abi_major : GM_GRNT_ABI_VERSION;
        uint32_t build = c->grnt_kext_build ? c->grnt_kext_build : 2026u;
        out_s[0] = (uint64_t)maj | ((uint64_t)c->grnt_abi_minor << 16);
        out_s[1] = build;
        out_s[2] = 64u;
        out_s[3] = c->grnt_vmid;
        *out_cnt = 4u;
        return 0;
    }
    if (sel == GM_GRNT_SEL_QUERYINFO) {
        size_t reply_sz = c->grnt_query_override_sz ? c->grnt_query_override_sz : GM_GRNT_QUERYINFO_BYTES;
        if (!out_struct || !out_struct_sz || *out_struct_sz < reply_sz) return -1;
        memset(out_struct, 0, reply_sz);
        uint8_t *b = (uint8_t *)out_struct;
        uint32_t maj = c->grnt_abi_major ? c->grnt_abi_major : GM_GRNT_ABI_VERSION;
        uint32_t build = 2026u;
        memcpy(b + 0u, &maj, sizeof(maj));
        memcpy(b + 4u, &build, sizeof(build));
        memcpy(b + 8u, &c->grnt_flags, sizeof(c->grnt_flags));
        if (reply_sz >= GM_GRNT_QUERYINFO_BYTES) {
            uint32_t cap_lo = (uint32_t)(c->grnt_app_budget_cap & 0xFFFFFFFFull);
            uint32_t cap_hi = (uint32_t)(c->grnt_app_budget_cap >> 32);
            memcpy(b + GM_GRNT_INFO_OFF_BUDGET_FLAGS, &c->grnt_budget_flags, sizeof(c->grnt_budget_flags));
            memcpy(b + GM_GRNT_INFO_OFF_BUDGET_CAP_LO, &cap_lo, sizeof(cap_lo));
            memcpy(b + GM_GRNT_INFO_OFF_BUDGET_CAP_HI, &cap_hi, sizeof(cap_hi));
            memcpy(b + 192u, &c->grnt_pressure_level, sizeof(c->grnt_pressure_level));
            memcpy(b + 196u, &c->grnt_pressure_permille, sizeof(c->grnt_pressure_permille));
            memcpy(b + 200u, &c->grnt_vram_free, sizeof(c->grnt_vram_free));
            memcpy(b + 208u, &c->grnt_vram_budget, sizeof(c->grnt_vram_budget));
        }
        *out_struct_sz = reply_sz;
        return 0;
    }
    return -1;
}

static void test_process_classification_and_root_gate(void) {
    assert(gm_gate_classify_process("WindowServer", 88u) == GM_PROC_WS);
    assert(gm_gate_classify_process("launchd", 0u) == GM_PROC_ROOT);
    assert(gm_gate_classify_process("Safari", 501u) == GM_PROC_OTHER);

    fake_gate_ctx_t ctx = { .allow_env = NULL };
    gm_platform_ops_t plat = { .ctx = &ctx, .getenv_fn = fake_getenv, .sandbox_check_fn = fake_sandbox_check };
    gm_seatbelt_latch_t latch = { 0 };
    gm_admission_t adm;

    /* Non-WS root declines unless GARNET_ALLOW=1. */
    gm_gate_evaluate_admission(&plat, &latch, "launchd", "com.apple.daemon", 0u,
                               "/nonexistent/k1", "/nonexistent/k2",
                               "/nonexistent/d1", "/nonexistent/d2", &adm);
    assert(!adm.admitted && adm.proc_class == GM_PROC_ROOT);

    ctx.allow_env = "1";
    gm_gate_evaluate_admission(&plat, &latch, "launchd", "com.apple.daemon", 0u,
                               "/nonexistent/k1", "/nonexistent/k2",
                               "/nonexistent/d1", "/nonexistent/d2", &adm);
    assert(adm.admitted);
}

static void test_seatbelt_latch_and_ws_m4ex06_lockout(void) {
    fake_gate_ctx_t ctx = { .sandbox_denied = 1 };
    gm_platform_ops_t plat = { .ctx = &ctx, .getenv_fn = fake_getenv, .sandbox_check_fn = fake_sandbox_check };
    gm_seatbelt_latch_t latch = { 0 };

    gm_gate_probe_seatbelt(&latch, &plat);
    int first_calls = ctx.probe_calls;
    assert(first_calls > 0);
    assert(atomic_load(&latch.stat_denied) != 0);

    /* Second call is latched (zero additional probes). */
    gm_gate_probe_seatbelt(&latch, &plat);
    assert(ctx.probe_calls == first_calls);

    /* WindowServer M4EX06 lock-out: Metal4 (5002)=0, MetalFX=0, vk14=0. */
    assert(!gm_gate_supports_family(GM_PROC_WS, 5002u, "1"));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 5002u, "1"));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 5002u, NULL));
    assert(!gm_gate_supports_family(GM_PROC_OTHER, 5002u, "0"));
    assert(gm_gate_supports_family(GM_PROC_WS, 5001u, "1")); /* Metal3 stays supported */
    assert(gm_gate_supports_family(GM_PROC_OTHER, 5001u, "0"));
    /* Mac1/Mac2, Common1..3, and MacCatalyst1..2 are supported for both WS and apps. */
    assert(gm_gate_supports_family(GM_PROC_WS, 2001u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 2001u, NULL));
    assert(gm_gate_supports_family(GM_PROC_WS, 2002u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 2002u, NULL));
    assert(gm_gate_supports_family(GM_PROC_WS, 3001u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 3002u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 3003u, NULL));
    assert(gm_gate_supports_family(GM_PROC_WS, 4001u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 4001u, NULL));
    assert(gm_gate_supports_family(GM_PROC_WS, 4002u, NULL));
    assert(gm_gate_supports_family(GM_PROC_OTHER, 4002u, NULL));
    assert(!gm_gate_supports_family(GM_PROC_OTHER, 1001u, "1")); /* Never Apple1..10 (M4EX05) */
    assert(!gm_gate_supports_family(GM_PROC_OTHER, 1010u, "1"));
    assert(!gm_gate_supports_family(GM_PROC_OTHER, 9999u, "1"));
    assert(gm_gate_metalfx_route(true, "fsr4", "1") == GM_METALFX_OFF);
    assert(gm_gate_metalfx_route(false, "fsr4", "1") == GM_METALFX_FSR4);
    assert(gm_gate_vulkan14_requests(true, "fsr4", "1", "1") == 0u);
    assert((gm_gate_vulkan14_requests(false, "fsr4", "1", "1") & GM_VK14_REQ_METAL4) != 0u);
}

static void test_killfile_denylist_and_grnt_probe(void) {
    char dir_tpl[] = "/tmp/gm_gate_test_XXXXXX";
    char *dir = mkdtemp(dir_tpl);
    assert(dir != NULL);

    char primary_kill[256], legacy_kill[256], deny_path[256];
    snprintf(primary_kill, sizeof(primary_kill), "%s/garnet-off", dir);
    snprintf(legacy_kill, sizeof(legacy_kill), "%s/rdna4m-off", dir);
    snprintf(deny_path, sizeof(deny_path), "%s/denylist.txt", dir);

    FILE *f = fopen(deny_path, "w");
    assert(f != NULL);
    fprintf(f, "# comment\ncom.blocked.app\nBadTool\n");
    fclose(f);

    bool used_legacy = false;
    assert(gm_gate_check_denylist("App", "com.blocked.app", deny_path, NULL, false, &used_legacy) == GM_DENY_BUNDLE);
    assert(gm_gate_check_denylist("BadTool", "com.other", deny_path, NULL, false, &used_legacy) == GM_DENY_PROC);
    assert(gm_gate_check_denylist("GoodTool", "com.good.app", deny_path, NULL, false, &used_legacy) == GM_DENY_NONE);

    assert(gm_gate_check_kill_file(primary_kill, legacy_kill, false, &used_legacy) == GM_KILL_ABSENT);
    f = fopen(legacy_kill, "w");
    assert(f != NULL);
    fclose(f);
    assert(gm_gate_check_kill_file(primary_kill, legacy_kill, false, &used_legacy) == GM_KILL_PRESENT);
    assert(used_legacy);
    unlink(legacy_kill);

    f = fopen(primary_kill, "w");
    assert(f != NULL);
    fclose(f);
    assert(gm_gate_check_kill_file(primary_kill, legacy_kill, false, &used_legacy) == GM_KILL_PRESENT);
    assert(!used_legacy);

    /* 'GRNT' ABI 2.0 handshake (2-scalar HELLO + 224-byte QUERYINFO) & version comparison. */
    assert(gm_gate_abi_at_least(2u, 0u, 1u, 16u));
    assert(gm_gate_abi_at_least(2u, 0u, 2u, 0u));
    assert(!gm_gate_abi_at_least(1u, 17u, 2u, 0u));
    assert(!gm_gate_abi_at_least(2u, 0u, 2u, 1u));

    fake_gate_ctx_t ctx = {
        .grnt_abi_major = GM_GRNT_ABI_VERSION,
        .grnt_abi_minor = 0u,
        .grnt_vmid = 0u, /* MES dynamic unbound VMID 0 is valid */
        .grnt_flags = GM_GRNT_INFO_FLAG_READY | GM_GRNT_INFO_FLAG_VIDEO |
                      GM_GRNT_CAP_SEQNO_RO_PAGE | GM_GRNT_CAP_TIMELINE_SYNCOBJ |
                      GM_GRNT_CAP_IOSURF_MULTI_CONS | GM_GRNT_CAP_VRAM_PRESSURE |
                      GM_GRNT_CAP_MES_UMQ,
        .grnt_pressure_level = GM_GRNT_VRAM_PRESSURE_WARN,
        .grnt_pressure_permille = 825u,
        .grnt_budget_flags = GM_GRNT_BUDGET_VALID | GM_GRNT_BUDGET_APP,
        .grnt_app_budget_cap = 11664ull << 20,
        .grnt_vram_free = 2ull << 30,
        .grnt_vram_budget = 12ull << 30,
    };
    gm_platform_ops_t plat = { .ctx = &ctx, .grnt_call_fn = fake_grnt_call };
    gm_grnt_probe_t probe;
    assert(gm_gate_probe_grnt(&plat, &probe));
    assert(ctx.last_hello_in_cnt == 2u);
    assert(ctx.last_hello_in[0] == GM_GRNT_ABI_VERSION);
    assert(ctx.last_hello_in[1] == GM_GRNT_HELLO_MINOR_CAP);
    assert(probe.ok && probe.gpu_ready && probe.video_capable && !probe.gpu_hung);
    assert(probe.abi_major == 2u && probe.abi_minor == 0u && probe.vmid == 0u);
    assert(probe.has_seqno_ro_page && probe.has_timeline_syncobj &&
           probe.has_iosurf_multi_cons && probe.has_vram_pressure && probe.has_mes_umq);
    assert(probe.vram_pressure_level == GM_GRNT_VRAM_PRESSURE_WARN);
    assert(probe.vram_pressure_util_permille == 825u);
    assert(probe.has_app_budget_cap && probe.app_budget_cap_bytes == (11664ull << 20));
    assert(probe.vram_free_bytes == (2ull << 30) && probe.vram_budget_bytes == (12ull << 30));

    /* Effective VRAM budget aligns non-WS with kernel BUDGET_CAP (Full-BAR & Small-BAR)
     * while preserving full VRAM for WindowServer and safe 75% fallback when absent/oversized. */
    const uint64_t vram16 = 16ull << 30;
    assert(gm_gate_effective_vram_budget(true, vram16, &probe) == vram16);
    assert(gm_gate_effective_vram_budget(false, vram16, &probe) == (11664ull << 20));
    gm_grnt_probe_t smallBarProbe = probe;
    smallBarProbe.app_budget_cap_bytes = 64ull << 20;
    assert(gm_gate_effective_vram_budget(false, vram16, &smallBarProbe) == (64ull << 20));
    gm_grnt_probe_t noCapProbe = probe;
    noCapProbe.has_app_budget_cap = false;
    assert(gm_gate_effective_vram_budget(false, vram16, &noCapProbe) == (12ull << 30));
    gm_grnt_probe_t oversizedProbe = probe;
    oversizedProbe.app_budget_cap_bytes = 15ull << 30;
    assert(gm_gate_effective_vram_budget(false, vram16, &oversizedProbe) == (12ull << 30));
    assert(gm_gate_effective_vram_budget(false, vram16, NULL) == (12ull << 30));

    /* Fail closed on hung GPU, ABI 1.x major mismatch, short 192 B QUERYINFO, or bad VMID. */
    ctx.grnt_flags = GM_GRNT_INFO_FLAG_HUNG;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    assert(probe.gpu_hung);

    ctx.grnt_flags = GM_GRNT_INFO_FLAG_READY;
    ctx.grnt_abi_major = 1u;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    ctx.grnt_abi_major = GM_GRNT_ABI_VERSION;

    ctx.grnt_query_override_sz = 192u;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    ctx.grnt_query_override_sz = 0u;

    ctx.grnt_vmid = 16u;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    ctx.grnt_vmid = 1u;
    ctx.grnt_pressure_level = 99u; /* unknown level clamps fail-closed to CRITICAL */
    assert(gm_gate_probe_grnt(&plat, &probe));
    assert(probe.vram_pressure_level == GM_GRNT_VRAM_PRESSURE_CRITICAL);

    /* Fail closed on stale 0.2.6b3 (build 206) kext or stale GarnetAccel without DisplayPipe scanout. */
    ctx.grnt_kext_build = 206u;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    ctx.grnt_kext_build = GM_GRNT_MIN_KEXT_BUILD;
    assert(gm_gate_probe_grnt(&plat, &probe));
    assert(probe.kext_build == GM_GRNT_MIN_KEXT_BUILD);
    assert(!gm_gate_kext_build_compatible(true, 206u, true, true, true));
    assert(!gm_gate_kext_build_compatible(true, 206u, false, false, false));
    assert(!gm_gate_kext_build_compatible(true, 207u, true, true, false));
    assert(gm_gate_kext_build_compatible(true, 207u, true, true, true));
    assert(gm_gate_kext_build_compatible(true, 207u, false, true, false));
    assert(gm_gate_kext_build_compatible(false, 0u, true, false, false));

    unlink(primary_kill);
    unlink(deny_path);
    rmdir(dir);
}

typedef struct {
    bool saw_exact_deny_file;
    bool deny_only_file;
} exact_deny_probe_ctx_t;

static int fake_sandbox_deny_exact_denylist_file(void *ctx, const char *op, const char *path) {
    exact_deny_probe_ctx_t *c = (exact_deny_probe_ctx_t *)ctx;
    if (op && strcmp(op, "file-read-data") == 0 && path &&
        strcmp(path, GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME) == 0) {
        c->saw_exact_deny_file = true;
        return c->deny_only_file ? 1 : 0;
    }
    return 0;
}

static void test_seatbelt_probes_exact_denylist_file(void) {
    exact_deny_probe_ctx_t ctx = { .saw_exact_deny_file = false, .deny_only_file = true };
    gm_platform_ops_t plat = {
        .ctx = &ctx,
        .sandbox_check_fn = fake_sandbox_deny_exact_denylist_file,
    };
    gm_seatbelt_latch_t latch = { 0 };
    gm_gate_probe_seatbelt(&latch, &plat);
    assert(ctx.saw_exact_deny_file);
    assert(atomic_load(&latch.read_denied) == 1);
    assert(atomic_load(&latch.stat_denied) == 0);
    assert(atomic_load(&latch.write_denied) == 0);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    test_process_classification_and_root_gate();
    test_seatbelt_latch_and_ws_m4ex06_lockout();
    test_killfile_denylist_and_grnt_probe();
    test_seatbelt_probes_exact_denylist_file();
    printf("PASS test-gate\n");
    return 0;
}
