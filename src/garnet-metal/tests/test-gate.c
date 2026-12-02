/*
 * test-gate.c - Clean-room C11 behavioral tests for gm_gate_policy:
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
    uint32_t    grnt_magic;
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
    (void)in_s; (void)in_cnt;
    fake_gate_ctx_t *c = (fake_gate_ctx_t *)ctx;
    if (sel == GM_GRNT_SEL_HELLO) {
        if (!out_s || !out_cnt || *out_cnt < 2u) return -1;
        out_s[0] = 1ull;
        out_s[1] = GM_GRNT_HELLO_MINOR_CAP | 1ull;
        *out_cnt = 2u;
        return 0;
    }
    if (sel == GM_GRNT_SEL_QUERYINFO) {
        if (!out_struct || !out_struct_sz || *out_struct_sz < GM_GRNT_QUERYINFO_BYTES) return -1;
        memset(out_struct, 0, GM_GRNT_QUERYINFO_BYTES);
        uint32_t *u = (uint32_t *)out_struct;
        u[0] = c->grnt_magic;
        u[1] = 1u;
        u[2] = c->grnt_flags;
        *out_struct_sz = GM_GRNT_QUERYINFO_BYTES;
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
    assert(gm_gate_supports_family(GM_PROC_WS, 5001u, "1")); /* Metal3 stays supported */
    assert(!gm_gate_supports_family(GM_PROC_OTHER, 1001u, "1")); /* Never Apple1..10 (M4EX05) */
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

    /* 'GRNT' handshake / QUERYINFO gates. */
    fake_gate_ctx_t ctx = {
        .grnt_magic = GM_GRNT_MAGIC,
        .grnt_flags = GM_GRNT_INFO_FLAG_READY | GM_GRNT_INFO_FLAG_VIDEO,
    };
    gm_platform_ops_t plat = { .ctx = &ctx, .grnt_call_fn = fake_grnt_call };
    gm_grnt_probe_t probe;
    assert(gm_gate_probe_grnt(&plat, &probe));
    assert(probe.ok && probe.gpu_ready && probe.video_capable && !probe.gpu_hung);

    ctx.grnt_flags = GM_GRNT_INFO_FLAG_HUNG;
    assert(!gm_gate_probe_grnt(&plat, &probe));
    assert(probe.gpu_hung);

    unlink(primary_kill);
    unlink(deny_path);
    rmdir(dir);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    test_process_classification_and_root_gate();
    test_seatbelt_latch_and_ws_m4ex06_lockout();
    test_killfile_denylist_and_grnt_probe();
    printf("PASS test-gate\n");
    return 0;
}
