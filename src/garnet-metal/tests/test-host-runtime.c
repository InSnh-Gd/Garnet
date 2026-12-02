// test-host-runtime.c: consolidated host C11 tests for GarnetMetal runtime policies,
// capabilities, T1 telemetry/cache header, async compute, CB ordering, draw cache,
// queue pipelining, and shader pipeline hot-swap.
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_query_caps.h"
#include "garnet_t1.h"
#include "garnet_async_compute.h"
#include "garnet_cblog.h"
#include "garnet_drawcache.h"
#include "garnet_queue_pipe.h"
#include "garnet_hotswap.h"
#include "garnet_devcaps.h"
#include "garnet_res_complete.h"
#include "garnet_ioalias.h"
#include "garnet_managed_dirty.h"
#include "garnet_render_pso_cache.h"
#include "garnet_xlate_inflight.h"
#include "garnet_xlate_pool.h"
#include "garnet_xlate_v4.h"
#include "garnet_gpl.h"
#include "garnet_gpl_cache.h"
#include "garnet_msl_cache.h"
#include "garnet_async_pso.h"
#define GARNET_COMMANDS_BARRIER_PURE_ONLY 1
#include "garnet_commands_internal.h"

static unsigned g_checks, g_fails;

#define CHECK(name, cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL [%s:%d] %s\n", __FILE__, __LINE__, (name)); \
    } \
} while (0)

static void suite_query_caps(void) {
    rdna4x_backend_capabilities c = rdna4x_query_caps(1, 1, 32, 0x10, 0x80);
    CHECK("qcaps supported+quad", rdna4x_query_supported(&c) && rdna4x_query_uses_quad(&c));
    c.subgroup_size = 3; CHECK("qcaps subgroup<4 no quad", rdna4x_query_supported(&c) && !rdna4x_query_uses_quad(&c));
    c.subgroup_size = 4; c.subgroup_supported_stages = 0x20; CHECK("qcaps wrong stage", !rdna4x_query_uses_quad(&c));
    c.subgroup_supported_stages = 0x10; c.subgroup_supported_operations = 0; CHECK("qcaps zero ops", !rdna4x_query_uses_quad(&c));
    c = rdna4x_query_caps(0, 1, 32, 0x10, 0x80); CHECK("qcaps missing language", !rdna4x_query_supported(&c));
    c = rdna4x_query_caps(1, 0, 32, 0x10, 0x80); CHECK("qcaps missing device", !rdna4x_query_supported(&c));
    c = rdna4x_query_caps(1, 1, 0, 0, 0); CHECK("qcaps zero subgroup", rdna4x_query_supported(&c) && !rdna4x_query_uses_quad(&c));
    c.flags |= 4; CHECK("qcaps unknown flags", !rdna4x_query_caps_valid(&c));
    c = rdna4x_query_caps(1, 1, 32, 0x10, 0x80); c.version++; CHECK("qcaps bad version", !rdna4x_query_caps_valid(&c));
    c.version--; c.struct_size--; CHECK("qcaps bad struct_size", !rdna4x_query_caps_valid(&c));
    CHECK("qcaps NULL", !rdna4x_query_supported(NULL));
}

static rdna4t_hist g_t1_hist;
static void *t1_worker(void *a) {
    (void)a;
    for (int i = 0; i < 100000; i++) rdna4t_add(&g_t1_hist, 1000 + (uint64_t)(i % 7));
    return NULL;
}

static void suite_t1(void) {
    CHECK("t1 bucket edges",
          rdna4t_bucket(0) == 0 && rdna4t_bucket(99999) == 0 && rdna4t_bucket(100000) == 1 &&
          rdna4t_bucket(399999) == 1 && rdna4t_bucket(400000) == 2 &&
          rdna4t_bucket(409599999ULL) == 6 && rdna4t_bucket(409600000ULL) == 7 && rdna4t_bucket(~0ULL) == 7);
    rdna4t_snap s; rdna4t_take(&g_t1_hist, &s);
    CHECK("t1 empty", s.n == 0 && s.min == 0 && s.max == 0);
    char buf[512];
    CHECK("t1 empty fmt", rdna4t_fmt("x", &s, buf, sizeof buf) == 0);
    rdna4t_add(&g_t1_hist, 2000000); rdna4t_add(&g_t1_hist, 500000); rdna4t_add(&g_t1_hist, 30000000);
    rdna4t_take(&g_t1_hist, &s);
    CHECK("t1 three samples",
          s.n == 3 && s.sum == 32500000 && s.min == 500000 && s.max == 30000000 &&
          s.b[2] == 1 && s.b[3] == 1 && s.b[5] == 1 && s.b[0] + s.b[1] + s.b[4] + s.b[6] + s.b[7] == 0);
    rdna4t_fmt("pipe", &s, buf, sizeof buf);
    CHECK("t1 fmt content", strstr(buf, "T1 pipe n=3 avg=10.833ms min=0.500ms max=30.000ms") != NULL);
    rdna4t_take(&g_t1_hist, &s); CHECK("t1 drained", s.n == 0);
    rdna4t_add(&g_t1_hist, 0); rdna4t_take(&g_t1_hist, &s); CHECK("t1 zero-ns min 0", s.n == 1 && s.min == 0 && s.max == 0);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, t1_worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    rdna4t_take(&g_t1_hist, &s);
    CHECK("t1 4 threads", s.n == 400000 && s.min == 1000 && s.max == 1006 && s.b[0] == 400000);

    uint8_t key[32], uuid[16], key2[32], uuid2[16];
    for (int i = 0; i < 32; i++) { key[i] = (uint8_t)i; key2[i] = (uint8_t)(i ^ 0x55); }
    for (int i = 0; i < 16; i++) { uuid[i] = (uint8_t)(0xA0 + i); uuid2[i] = (uint8_t)i; }
    size_t plen = 1000; uint8_t *pay = malloc(plen);
    assert(pay);
    for (size_t i = 0; i < plen; i++) pay[i] = (uint8_t)(i * 7);
    uint32_t vk[4] = { 32, 1, 0x1002, 0x7550 }; memcpy(pay, vk, 16); memcpy(pay + 16, uuid, 16);
    size_t flen = sizeof(rdna4pc_hdr) + plen; uint8_t *f = malloc(flen);
    assert(f);
    rdna4pc_hdr h; rdna4pc_fill(&h, key, uuid, 0x1002, 0x7550, pay, plen);
    memcpy(f, &h, sizeof h); memcpy(f + sizeof h, pay, plen);
    const void *pp = NULL; size_t pl = 0;
    CHECK("t1 pc hdr size 88", sizeof(rdna4pc_hdr) == 88);
    CHECK("t1 pc valid", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_OK && pl == plen && pp == f + sizeof h);
    CHECK("t1 pc truncated", rdna4pc_check(f, flen - 1, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_LEN);
    CHECK("t1 pc short", rdna4pc_check(f, sizeof h - 1, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_SHORT);
    CHECK("t1 pc empty", rdna4pc_check(f, 0, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_SHORT);
    CHECK("t1 pc key mismatch", rdna4pc_check(f, flen, key2, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_KEY);
    CHECK("t1 pc uuid mismatch", rdna4pc_check(f, flen, key, uuid2, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_UUID);
    CHECK("t1 pc devid mismatch", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7551, &pp, &pl) == RDNA4PC_UUID);
    f[sizeof h + 500] ^= 1; CHECK("t1 pc payload bitflip", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_HASH); f[sizeof h + 500] ^= 1;
    f[0] = 'X'; CHECK("t1 pc bad magic", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_MAGIC); f[0] = 'N';
    f[8] = 2; CHECK("t1 pc bad version", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_VERSION_BAD); f[8] = 1;
    pay[8] = 9; rdna4pc_fill(&h, key, uuid, 0x1002, 0x7550, pay, plen); memcpy(f, &h, sizeof h); memcpy(f + sizeof h, pay, plen);
    CHECK("t1 pc inner vk vendor", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_VKHDR);
    pay[8] = 0x02; pay[9] = 0x10; pay[10] = 0; pay[11] = 0; memcpy(pay + 16, uuid2, 16);
    rdna4pc_fill(&h, key, uuid, 0x1002, 0x7550, pay, plen); memcpy(f, &h, sizeof h); memcpy(f + sizeof h, pay, plen);
    CHECK("t1 pc inner vk uuid", rdna4pc_check(f, flen, key, uuid, 0x1002, 0x7550, &pp, &pl) == RDNA4PC_VKHDR);
    free(f); free(pay);

    CHECK("t1 max payload bounds", rdna4pc_max_payload(1) == (64ULL << 20) && rdna4pc_max_payload(0) == (256ULL << 20));
    CHECK("t1 over_cap ws 64 MiB and app 256 MiB boundaries",
          rdna4pc_over_cap(64ULL << 20, rdna4pc_max_payload(1)) == 0 &&
          rdna4pc_over_cap((64ULL << 20) + 1ULL, rdna4pc_max_payload(1)) == 1 &&
          rdna4pc_over_cap(256ULL << 20, rdna4pc_max_payload(0)) == 0 &&
          rdna4pc_over_cap((256ULL << 20) + 1ULL, rdna4pc_max_payload(0)) == 1);
    {
        // Key v3: determinism, every single-field flip, fail-closed args, and rejection of v2-keyed files.
        uint8_t lu1[16], lu2[16], pu1[16], pu2[16];
        for (int i = 0; i < 16; i++) {
            lu1[i] = (uint8_t)(0x10 + i);
            lu2[i] = (uint8_t)(0x10 + i);
            pu1[i] = (uint8_t)(0x80 + i);
            pu2[i] = (uint8_t)(0x80 + i);
        }
        lu2[15] ^= 1u;
        pu2[0] ^= 1u;
        uint8_t kA[32], kB[32], kLibUuid[32], kLibSize[32], kPcUuid[32], kVendor[32], kDevice[32];
        CHECK("t1 key v3 fail closed on null/zero size",
              rdna4pc_derive_key_v3(NULL, lu1, 4096, pu1, 0x1002u, 0x7590u) == 0 &&
              rdna4pc_derive_key_v3(kA, NULL, 4096, pu1, 0x1002u, 0x7590u) == 0 &&
              rdna4pc_derive_key_v3(kA, lu1, 0, pu1, 0x1002u, 0x7590u) == 0 &&
              rdna4pc_derive_key_v3(kA, lu1, 4096, NULL, 0x1002u, 0x7590u) == 0);
        CHECK("t1 key v3 deterministic",
              rdna4pc_derive_key_v3(kA, lu1, 123456789ULL, pu1, 0x1002u, 0x7590u) == 1 &&
              rdna4pc_derive_key_v3(kB, lu1, 123456789ULL, pu1, 0x1002u, 0x7590u) == 1 &&
              memcmp(kA, kB, 32) == 0);
        CHECK("t1 key v3 flips on libUuid",
              rdna4pc_derive_key_v3(kLibUuid, lu2, 123456789ULL, pu1, 0x1002u, 0x7590u) == 1 &&
              memcmp(kA, kLibUuid, 32) != 0);
        CHECK("t1 key v3 flips on libSize",
              rdna4pc_derive_key_v3(kLibSize, lu1, 123456790ULL, pu1, 0x1002u, 0x7590u) == 1 &&
              memcmp(kA, kLibSize, 32) != 0);
        CHECK("t1 key v3 flips on pcUuid",
              rdna4pc_derive_key_v3(kPcUuid, lu1, 123456789ULL, pu2, 0x1002u, 0x7590u) == 1 &&
              memcmp(kA, kPcUuid, 32) != 0);
        CHECK("t1 key v3 flips on vendor",
              rdna4pc_derive_key_v3(kVendor, lu1, 123456789ULL, pu1, 0x1003u, 0x7590u) == 1 &&
              memcmp(kA, kVendor, 32) != 0);
        CHECK("t1 key v3 flips on device",
              rdna4pc_derive_key_v3(kDevice, lu1, 123456789ULL, pu1, 0x1002u, 0x7591u) == 1 &&
              memcmp(kA, kDevice, 32) != 0);
        // A v2-keyed cache file is cleanly rejected with RDNA4PC_KEY under v3.
        uint8_t v2Key[32];
        memset(v2Key, 0x22, sizeof v2Key);
        uint8_t pay3[64]; memset(pay3, 0x5A, sizeof pay3);
        uint32_t vk3[4] = { 32, 1, 0x1002u, 0x7590u }; memcpy(pay3, vk3, 16); memcpy(pay3 + 16, pu1, 16);
        uint8_t f3[sizeof(rdna4pc_hdr) + sizeof pay3];
        rdna4pc_hdr h3; rdna4pc_fill(&h3, v2Key, pu1, 0x1002u, 0x7590u, pay3, sizeof pay3);
        memcpy(f3, &h3, sizeof h3); memcpy(f3 + sizeof h3, pay3, sizeof pay3);
        CHECK("t1 v2-keyed file rejected by v3 key with RDNA4PC_KEY",
              rdna4pc_check_bounded(f3, sizeof f3, kA, pu1, 0x1002u, 0x7590u, rdna4pc_max_payload(1), &pp, &pl) == RDNA4PC_KEY);
    }
    {
        uint8_t pay2[128]; memset(pay2, 0x3C, sizeof pay2);
        uint32_t vk2[4] = { 32, 1, 0x1002, 0x7590 }; memcpy(pay2, vk2, 16); memcpy(pay2 + 16, uuid, 16);
        size_t fl2 = sizeof(rdna4pc_hdr) + sizeof pay2; uint8_t f2[sizeof(rdna4pc_hdr) + sizeof pay2];
        rdna4pc_hdr h2; rdna4pc_fill(&h2, key, uuid, 0x1002, 0x7590, pay2, sizeof pay2);
        memcpy(f2, &h2, sizeof h2); memcpy(f2 + sizeof h2, pay2, sizeof pay2);
        CHECK("t1 bounded accepts <= max", rdna4pc_check_bounded(f2, fl2, key, uuid, 0x1002, 0x7590, 128, &pp, &pl) == RDNA4PC_OK);
        CHECK("t1 bounded rejects > max", rdna4pc_check_bounded(f2, fl2, key, uuid, 0x1002, 0x7590, 64, &pp, &pl) == RDNA4PC_LEN);
    }
    const uint64_t sec = 1000000000ULL;
    CHECK("t1 inc save no new pipes", rdna4pc_should_incremental_save(900 * 1000000ULL, 4, 4, 20 * sec, 10 * sec) == 0);
    CHECK("t1 inc save slow first", rdna4pc_should_incremental_save(500 * 1000000ULL, 1, 0, 1 * sec, 0) == 1);
    CHECK("t1 inc save debounce <5s", rdna4pc_should_incremental_save(900 * 1000000ULL, 20, 5, 14 * sec, 10 * sec) == 0);
    CHECK("t1 inc save debounce >=5s", rdna4pc_should_incremental_save(500 * 1000000ULL, 6, 5, 15 * sec, 10 * sec) == 1);
    CHECK("t1 inc save fast <8", rdna4pc_should_incremental_save(10 * 1000000ULL, 12, 5, 20 * sec, 10 * sec) == 0);
    CHECK("t1 inc save batch >=8", rdna4pc_should_incremental_save(10 * 1000000ULL, 13, 5, 20 * sec, 10 * sec) == 1);
    CHECK("t1 fsync ok on 0 and Seatbelt/FS denials",
          rdna4pc_fsync_ok(0, 0) == 1 &&
          rdna4pc_fsync_ok(0, EIO) == 1 &&
          rdna4pc_fsync_ok(-1, EPERM) == 1 &&
          rdna4pc_fsync_ok(-1, EACCES) == 1 &&
          rdna4pc_fsync_ok(-1, ENOTSUP) == 1);
    CHECK("t1 fsync fails closed on real I/O errors",
          rdna4pc_fsync_ok(-1, EIO) == 0 &&
          rdna4pc_fsync_ok(-1, ENOSPC) == 0 &&
          rdna4pc_fsync_ok(-1, EBADF) == 0 &&
          rdna4pc_fsync_ok(-1, EROFS) == 0);
}

static void suite_async_compute(void) {
    CHECK("async device enable", garnet_async_compute_device_enable(1, 1, 0, 0) == 1);
    CHECK("async no dedicated qf", garnet_async_compute_device_enable(0, 1, 0, 0) == 0);
    CHECK("async no timeline", garnet_async_compute_device_enable(1, 0, 0, 0) == 0);
    CHECK("async ws pinned gfx", garnet_async_compute_device_enable(1, 1, 1, 0) == 0);
    CHECK("async kill switch", garnet_async_compute_device_enable(1, 1, 0, 1) == 0);

    CHECK("async switch pristine", garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0) == 1);
    CHECK("async switch disabled", garnet_async_compute_can_switch_segment(0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0) == 0);
    CHECK("async switch already compute", garnet_async_compute_can_switch_segment(1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0) == 0);
    CHECK("async switch seg!=1", garnet_async_compute_can_switch_segment(1, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0) == 0);
    CHECK("async switch blocked flags 1..8",
          garnet_async_compute_can_switch_segment(1, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0) == 0 &&
          garnet_async_compute_can_switch_segment(1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1) == 0);

    CHECK("async texture ok",
          garnet_async_compute_texture_ok(0, 0, 0) == 1 &&
          garnet_async_compute_texture_ok(1, 0, 0) == 0 &&
          garnet_async_compute_texture_ok(0, 1, 0) == 0 &&
          garnet_async_compute_texture_ok(0, 0, 1) == 0);
    CHECK("async gfx fallback",
          garnet_async_compute_needs_gfx_fallback(0, 1, 1, 1) == 0 &&
          garnet_async_compute_needs_gfx_fallback(1, 0, 0, 0) == 0 &&
          garnet_async_compute_needs_gfx_fallback(1, 1, 0, 0) == 1 &&
          garnet_async_compute_needs_gfx_fallback(1, 0, 1, 0) == 1 &&
          garnet_async_compute_needs_gfx_fallback(1, 0, 0, 1) == 1);

    garnet_async_qorder_t q = { 0, 0 };
    garnet_async_submit_order_t o = garnet_async_qorder_next(&q, 0);
    CHECK("async qorder gfx1", o.wait_value == 0u && o.signal_value == 1u &&
          garnet_async_qorder_cross_wait(&q, 0) == 0u && garnet_async_qorder_cross_wait(&q, 1) == 1u);
    o = garnet_async_qorder_next(&q, 0);
    CHECK("async qorder gfx2", o.wait_value == 0u && o.signal_value == 2u && garnet_async_qorder_cross_wait(&q, 1) == 2u);
    o = garnet_async_qorder_next(&q, 1);
    CHECK("async qorder comp1", o.wait_value == 2u && o.signal_value == 3u &&
          garnet_async_qorder_cross_wait(&q, 1) == 0u && garnet_async_qorder_cross_wait(&q, 0) == 3u);
    o = garnet_async_qorder_next(&q, 1); CHECK("async qorder comp2", o.wait_value == 0u && o.signal_value == 4u);
    o = garnet_async_qorder_next(&q, 0); CHECK("async qorder gfx3", o.wait_value == 4u && o.signal_value == 5u);
    o = garnet_async_qorder_next(&q, 1); CHECK("async qorder comp3", o.wait_value == 5u && o.signal_value == 6u);

    garnet_async_qorder_t q2 = { 0, 0 };
    o = garnet_async_qorder_next(&q2, 1); CHECK("async q2 comp1", o.wait_value == 0u && o.signal_value == 1u);
    o = garnet_async_qorder_next(&q2, 1); CHECK("async q2 comp2", o.wait_value == 0u && o.signal_value == 2u);
    o = garnet_async_qorder_next(&q2, 0); CHECK("async q2 gfx1", o.wait_value == 2u && o.signal_value == 3u);

    CHECK("async concurrent buffer",
          garnet_async_compute_use_concurrent_buffer(0, 0, 1) == 0 &&
          garnet_async_compute_use_concurrent_buffer(1, 0, 0) == 0 &&
          garnet_async_compute_use_concurrent_buffer(1, 0, 1) == 1);
    CHECK("async concurrent image",
          garnet_async_compute_use_concurrent_image(0, 0, 1, 0) == 0 &&
          garnet_async_compute_use_concurrent_image(1, 0, 0, 0) == 0 &&
          garnet_async_compute_use_concurrent_image(1, 0, 1, 0) == 1 &&
          garnet_async_compute_use_concurrent_image(1, 0, 1, 1) == 0);
    CHECK("async blit try-compute policy",
          garnet_async_compute_blit_try_compute(0, 0, 0) == 0 &&
          garnet_async_compute_blit_try_compute(1, 0, 0) == 1 &&
          garnet_async_compute_blit_try_compute(0, 1, 0) == 1 &&
          garnet_async_compute_blit_try_compute(1, 1, 0) == 1 &&
          garnet_async_compute_blit_try_compute(1, 1, 1) == 0 &&
          garnet_async_compute_blit_try_compute(0, 1, 1) == 0);

    const char *res_paths[2][2] = {
        { "src/garnet-metal/garnet_resources.m", "garnet_resources.m" },
        { "src/garnet-metal/garnet_textures.m", "garnet_textures.m" },
    };
    size_t imgCreates = 0, bufCreates = 0, concAssign = 0;
    int sawDrmSharing = 0;
    for (size_t fi = 0; fi < 2; fi++) {
        FILE *rf = fopen(res_paths[fi][0], "rb");
        if (!rf) rf = fopen(res_paths[fi][1], "rb");
        CHECK("async resources file readable", rf != NULL);
        if (rf) {
            fseek(rf, 0, SEEK_END);
            long sz = ftell(rf);
            fseek(rf, 0, SEEK_SET);
            char *buf = malloc((size_t)sz + 1);
            CHECK("async resources alloc", buf != NULL);
            if (buf) {
                CHECK("async resources read", fread(buf, 1, (size_t)sz, rf) == (size_t)sz);
                buf[sz] = 0;
                for (const char *p = buf; (p = strstr(p, "VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO")) != NULL; p += 35) imgCreates++;
                for (const char *p = buf; (p = strstr(p, "VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO")) != NULL; p += 36) bufCreates++;
                for (const char *p = buf; (p = strstr(p, "VK_SHARING_MODE_CONCURRENT")) != NULL; p += 26) concAssign++;
                if (strstr(buf, ".sharingMode = ic.sharingMode") != NULL) sawDrmSharing = 1;
                free(buf);
            }
            fclose(rf);
        }
    }
    CHECK("async resources concurrent count", imgCreates == 5u && bufCreates == 4u && concAssign == imgCreates + bufCreates);
    CHECK("async resources drm sharingMode", sawDrmSharing);
}

static rdna4cb_t g_cb_tab;
static uint32_t cb_sub(uint64_t id, uint64_t q, uint64_t now, uint32_t nr, const uint32_t *r,
                       rdna4cb_inv_t *inv, uint32_t mx, uint64_t *sq) {
    return rdna4cb_submit(&g_cb_tab, id, q, now, NULL, 0, r, nr, inv, mx, sq);
}

static void suite_cblog(void) {
    rdna4cb_inv_t inv[RDNA4CB_MAXINV]; uint64_t sq; uint32_t w1[] = { 5 }, r1[] = { 5 }, none[] = { 0 };
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1, 0xA1, 10, w1, 1, none, 0); rdna4cb_commit(&g_cb_tab, 2, 0xB2, 20, none, 0, r1, 1);
    uint32_t n = cb_sub(2, 0xB2, 30, 1, r1, inv, 32, &sq);
    CHECK("cblog B before A", n == 1 && inv[0].sid == 5 && inv[0].writer_id == 1 && inv[0].reader_id == 2 &&
          inv[0].writer_queue == 0xA1 && inv[0].reader_queue == 0xB2 && inv[0].reader_sub == 1 && sq == 1);
    n = cb_sub(1, 0xA1, 31, 0, none, inv, 32, &sq);
    CHECK("cblog A afterwards", n == 0 && sq == 2 && g_cb_tab.inv_total == 1 && g_cb_tab.inv_cbs == 1);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1, 1, 10, w1, 1, none, 0); rdna4cb_commit(&g_cb_tab, 2, 2, 20, none, 0, r1, 1);
    cb_sub(1, 1, 25, 0, none, inv, 32, &sq); n = cb_sub(2, 2, 26, 1, r1, inv, 32, &sq);
    CHECK("cblog in order", n == 0 && g_cb_tab.inv_total == 0);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 2, 2, 20, none, 0, r1, 1); rdna4cb_commit(&g_cb_tab, 1, 1, 30, w1, 1, none, 0);
    CHECK("cblog later writer ignored", cb_sub(2, 2, 40, 1, r1, inv, 32, &sq) == 0);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 3, 1, 10, w1, 1, r1, 1);
    CHECK("cblog self read-write", cb_sub(3, 1, 11, 1, r1, inv, 32, &sq) == 0);
    rdna4cb_init(&g_cb_tab);
    uint32_t wa[] = { 7, 8 }, rr[] = { 7, 8 };
    rdna4cb_commit(&g_cb_tab, 1, 1, 1, wa, 2, none, 0);
    rdna4cb_commit(&g_cb_tab, 2, 2, 2, wa, 2, none, 0);
    rdna4cb_commit(&g_cb_tab, 9, 3, 5, none, 0, rr, 2);
    n = cb_sub(9, 3, 6, 2, rr, inv, 3, &sq);
    CHECK("cblog capped list exact count", n == 4 && inv[2].sid != 0 && g_cb_tab.inv_total == 4 && g_cb_tab.iv_inv == 4);
    uint64_t s_, i_; rdna4cb_take_interval(&g_cb_tab, &s_, &i_);
    CHECK("cblog interval", s_ == 1 && i_ == 4 && g_cb_tab.iv_submits == 0 && g_cb_tab.iv_inv == 0);

    rdna4cba_t activity; int idle;
    rdna4cba_init(&activity);
    rdna4cba_t interval = rdna4cba_take_interval(&activity, &idle);
    CHECK("cblog idle interval", interval.submits == 0 && interval.writebacks == 0 && interval.presents == 0 && interval.skips == 0 && idle);
    rdna4cba_submit(&activity); rdna4cba_writeback(&activity); rdna4cba_present(&activity, 0); rdna4cba_present(&activity, 1); rdna4cba_skip(&activity);
    interval = rdna4cba_take_interval(&activity, &idle);
    CHECK("cblog active interval", interval.submits == 1 && interval.writebacks == 1 && interval.presents == 1 && interval.present_calls == 2 && interval.skips == 1 && !idle);
    rdna4cba_result(&activity, 0);
    interval = rdna4cba_take_interval(&activity, &idle);
    CHECK("cblog failure-only active", interval.submits == 0 && interval.completed == 0 && interval.failed == 1 && !idle);
    rdna4cba_result(&activity, 1);
    interval = rdna4cba_take_interval(&activity, &idle);
    CHECK("cblog completion-only active", interval.submits == 0 && interval.completed == 1 && interval.failed == 0 && !idle);
    interval = rdna4cba_take_interval(&activity, &idle);
    CHECK("cblog terminal reset", interval.completed == 0 && interval.failed == 0 && idle);

    uint32_t a[4]; uint32_t c = 0;
    c = rdna4cb_addsid(a, c, 4, 3); c = rdna4cb_addsid(a, c, 4, 3); c = rdna4cb_addsid(a, c, 4, 0); c = rdna4cb_addsid(a, c, 4, 4);
    CHECK("cblog addsid dedupe", c == 2 && a[0] == 3 && a[1] == 4);
    c = rdna4cb_addsid(a, c, 4, 5); c = rdna4cb_addsid(a, c, 4, 6); c = rdna4cb_addsid(a, c, 4, 7);
    CHECK("cblog addsid cap", c == 4);

    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1, 1, 1, w1, 1, none, 0); rdna4cb_commit(&g_cb_tab, 2, 2, 2, none, 0, r1, 1); rdna4cb_drop(&g_cb_tab, 1);
    CHECK("cblog drop", cb_sub(2, 2, 3, 1, r1, inv, 32, &sq) == 0 && g_cb_tab.drops == 1);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1, 1, 1, w1, 1, none, 0);
    CHECK("cblog unregistered commit", cb_sub(2, 2, 3, 1, r1, inv, 32, &sq) == 1 && g_cb_tab.no_commit == 1);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1000, 1, 1, w1, 1, none, 0);
    for (int i = 0; i < RDNA4CB_TAB; i++) rdna4cb_commit(&g_cb_tab, 1 + i, 1, 100 + i, none, 0, none, 0);
    CHECK("cblog evicted oldest", g_cb_tab.evicted == 1 && rdna4cb_find(&g_cb_tab, 1000) == NULL);
    rdna4cb_init(&g_cb_tab);
    rdna4cb_commit(&g_cb_tab, 1, 1, 1, w1, 1, none, 0); rdna4cb_commit(&g_cb_tab, 1, 1, 2, none, 0, none, 0); rdna4cb_commit(&g_cb_tab, 2, 2, 3, none, 0, r1, 1);
    CHECK("cblog re-commit replaces", cb_sub(2, 2, 4, 1, r1, inv, 32, &sq) == 0);

    srand(12345); int bad = 0;
    for (int round = 0; round < 2000 && !bad; round++) {
        rdna4cb_init(&g_cb_tab); struct { int live; uint64_t c; uint32_t w[3], r[3]; } m[24]; memset(m, 0, sizeof m);
        int cnt = 2 + rand() % 22;
        for (int i = 0; i < cnt; i++) {
            uint32_t wl[3], rl[3], nw = rand() % 3, nr = rand() % 3;
            for (uint32_t k = 0; k < nw; k++) wl[k] = 1 + rand() % 5;
            for (uint32_t k = 0; k < nr; k++) rl[k] = 1 + rand() % 5;
            uint32_t dw[3], dr[3], cw = 0, cr = 0;
            for (uint32_t k = 0; k < nw; k++) cw = rdna4cb_addsid(dw, cw, 3, wl[k]);
            for (uint32_t k = 0; k < nr; k++) cr = rdna4cb_addsid(dr, cr, 3, rl[k]);
            m[i].live = 1; m[i].c = 100 + i; memcpy(m[i].w, dw, sizeof dw); memcpy(m[i].r, dr, sizeof dr);
            m[i].w[2] = cw; m[i].r[2] = cr;
            if (cw > 2) cw = m[i].w[2] = 2;
            if (cr > 2) cr = m[i].r[2] = 2;
            rdna4cb_commit(&g_cb_tab, 1 + i, 1, 100 + i, dw, cw, dr, cr);
        }
        for (int step = 0; step < cnt; step++) {
            int k; do { k = rand() % cnt; } while (!m[k].live);
            uint32_t exp = 0;
            for (uint32_t j = 0; j < m[k].r[2]; j++)
                for (int e = 0; e < cnt; e++)
                    if (e != k && m[e].live && m[e].c < m[k].c)
                        for (uint32_t q = 0; q < m[e].w[2]; q++)
                            if (m[e].w[q] == m[k].r[j]) exp++;
            uint32_t got = rdna4cb_submit(&g_cb_tab, 1 + k, 1, 1000 + step, NULL, 0, m[k].r, m[k].r[2], NULL, 0, &sq);
            m[k].live = 0;
            if (got != exp) bad = 1;
        }
    }
    CHECK("cblog model check 2000 rounds", !bad);
}

static void dc_mk(rdna4dc_sig *s, uint64_t layout, uint64_t dsl, uint64_t buf, uint64_t off, uint64_t tex, uint64_t view, uint64_t smp) {
    rdna4dc_sig_begin(s, layout, dsl); rdna4dc_sig_push(s, buf); rdna4dc_sig_push(s, off);
    rdna4dc_sig_push(s, tex); rdna4dc_sig_push(s, view); rdna4dc_sig_push(s, smp);
}

static rdna4dc_rpkey dc_rk(uint32_t na, uint32_t fetch) {
    rdna4dc_rpkey k; memset(&k, 0, sizeof k); k.na = na; k.fetch = fetch;
    for (uint32_t i = 0; i < na; i++) k.a[i] = (rdna4dc_att){ 44, 1, 2, 0, 2, 1, 0, 2 };
    return k;
}

static void suite_drawcache(void) {
    rdna4dc_enc e; rdna4dc_sig a, b; uint64_t set;
    rdna4dc_enc_init(&e);
    dc_mk(&a, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0);
    CHECK("dc empty stage", !rdna4dc_stage_match(&e.st[0], &a, &set));
    rdna4dc_stage_store(&e.st[0], &a, 0x5E7);
    dc_mk(&b, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0); CHECK("dc identical bindings", rdna4dc_stage_match(&e.st[0], &b, &set) && set == 0x5E7);
    dc_mk(&b, 1, 10, 0xB0, 256, 0xE0, 0xF0, 0xA0); CHECK("dc offset change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 1, 11, 0xB0, 0, 0xE0, 0xF0, 0xA0); CHECK("dc dsl change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 2, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0); CHECK("dc layout change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 1, 10, 0xB0, 0, 0xE1, 0xF0, 0xA0); CHECK("dc tex change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 1, 10, 0xB0, 0, 0xE0, 0xF1, 0xA0); CHECK("dc view change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA1); CHECK("dc sampler change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    dc_mk(&b, 1, 10, 0xB1, 0, 0xE0, 0xF0, 0xA0); CHECK("dc buffer change", !rdna4dc_stage_match(&e.st[0], &b, &set));
    rdna4dc_sig_begin(&b, 1, 10); rdna4dc_sig_push(&b, 0xB0);
    CHECK("dc shorter sig", !rdna4dc_stage_match(&e.st[0], &b, &set));
    CHECK("dc independent stage", !rdna4dc_stage_match(&e.st[1], &a, &set));
    { rdna4dc_sig big; rdna4dc_sig_begin(&big, 1, 10); for (int i = 0; i < RDNA4DC_MAXW + 5; i++) rdna4dc_sig_push(&big, 7);
      rdna4dc_stage_store(&e.st[1], &big, 0x99);
      CHECK("dc over-long sig", big.over && !e.st[1].valid && !rdna4dc_stage_match(&e.st[1], &big, &set)); }

    dc_mk(&a, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0);
    rdna4dc_enc_init(&e); rdna4dc_enc_layout(&e, 1); rdna4dc_stage_store(&e.st[0], &a, 0x5E7);
    CHECK("dc same layout keeps set", (rdna4dc_enc_layout(&e, 1), rdna4dc_stage_match(&e.st[0], &a, &set)));
    rdna4dc_enc_layout(&e, 2);
    CHECK("dc new layout drops sets", !e.st[0].valid && !e.st[1].valid);
    rdna4dc_stage_store(&e.st[0], &a, 0x5E7); e.lastPipe = 5;
    rdna4dc_enc_reset_bound(&e);
    CHECK("dc reset bound", !e.st[0].valid && e.lastPipe == 0 && e.layout == 0);
    { rdna4dc_enc f; rdna4dc_enc_init(&f); CHECK("dc fresh enc", !f.st[0].valid && !f.st[1].valid && f.lastPipe == 0 && !f.pcValid); }

    rdna4dc_enc_init(&e);
    CHECK("dc first pipe bind", !rdna4dc_enc_pipe_same(&e, 0x77));
    CHECK("dc same pipe skip", rdna4dc_enc_pipe_same(&e, 0x77));
    CHECK("dc other pipe bind", !rdna4dc_enc_pipe_same(&e, 0x78));
    CHECK("dc back to first bind", !rdna4dc_enc_pipe_same(&e, 0x77));
    rdna4dc_enc_reset_bound(&e);
    CHECK("dc after reset bind", !rdna4dc_enc_pipe_same(&e, 0x77));
    CHECK("dc pipe counters", e.pipesSkipped == 1 && e.pipesBound == 4);

    { uint64_t p; int dummy1 = 1, dummy2 = 2;
      rdna4dc_enc_init(&e);
      CHECK("dc pc miss", !rdna4dc_enc_pc_get(&e, 3, 0, 1, &dummy1, &p));
      rdna4dc_enc_pc_put(&e, 3, 0, 1, &dummy1, 0xAA);
      CHECK("dc pc hit", rdna4dc_enc_pc_get(&e, 3, 0, 1, &dummy1, &p) && p == 0xAA);
      CHECK("dc pc diffs", !rdna4dc_enc_pc_get(&e, 4, 0, 1, &dummy1, &p) &&
            !rdna4dc_enc_pc_get(&e, 3, 1, 1, &dummy1, &p) &&
            !rdna4dc_enc_pc_get(&e, 3, 0, 0, &dummy1, &p) &&
            !rdna4dc_enc_pc_get(&e, 3, 0, 1, &dummy2, &p));
      rdna4dc_enc_pc_put(&e, 3, 0, 1, &dummy1, 0);
      CHECK("dc pc null not cached", !rdna4dc_enc_pc_get(&e, 3, 0, 1, &dummy1, &p));
      int psos[10]; rdna4dc_enc_init(&e);
      for (int i = 0; i < (int)RDNA4DC_PC_CAP; i++) rdna4dc_enc_pc_put(&e, 3, 0, 1, &psos[i], 0x1000u + (uint64_t)i);
      int allHit = 1;
      for (int i = 0; i < (int)RDNA4DC_PC_CAP; i++)
          if (!rdna4dc_enc_pc_get(&e, 3, 0, 1, &psos[i], &p) || p != 0x1000u + (uint64_t)i) allHit = 0;
      CHECK("dc pc 8-slot all hit", allHit && e.pcValid == (int)RDNA4DC_PC_CAP);
      rdna4dc_enc_pc_put(&e, 3, 0, 1, &psos[8], 0x2000u);
      CHECK("dc pc 9th evicts slot 0",
            !rdna4dc_enc_pc_get(&e, 3, 0, 1, &psos[0], &p) &&
            rdna4dc_enc_pc_get(&e, 3, 0, 1, &psos[8], &p) && p == 0x2000u &&
            rdna4dc_enc_pc_get(&e, 3, 0, 1, &psos[7], &p) && p == 0x1007u); }

    { rdna4dc_cbcache cb; rdna4dc_enc e1, e2; rdna4dc_sig sa, sb, slong; uint64_t s, p; int pso1 = 1, pso2 = 2;
      rdna4dc_cb_init(&cb); rdna4dc_enc_init(&e1); rdna4dc_enc_init(&e2);
      rdna4dc_cb_pc_put(&cb, 3, 0, 1, &pso1, 0xA1); rdna4dc_cb_pc_put(&cb, 3, 0, 1, &pso2, 0xA2);
      CHECK("dc cb pc cross-enc",
            rdna4dc_cb_pc_get(&cb, 3, 0, 1, &pso1, &p) && p == 0xA1 &&
            rdna4dc_cb_pc_get(&cb, 3, 0, 1, &pso2, &p) && p == 0xA2);
      rdna4dc_cb_pc_put(&cb, 3, 0, 1, &pso1, 0);
      CHECK("dc cb pc null invalidate",
            !rdna4dc_cb_pc_get(&cb, 3, 0, 1, &pso1, &p) && rdna4dc_cb_pc_get(&cb, 3, 0, 1, &pso2, &p) && p == 0xA2);
      dc_mk(&sa, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0); dc_mk(&sb, 2, 20, 0xB1, 64, 0xE1, 0xF1, 0xA1);
      rdna4dc_enc_layout(&e1, 1); rdna4dc_stage_store(&e1.st[0], &sa, 0x501); rdna4dc_cb_lru_put(&cb, 0, &sa, 0x501);
      rdna4dc_enc_layout(&e1, 2); rdna4dc_stage_store(&e1.st[0], &sb, 0x502); rdna4dc_cb_lru_put(&cb, 0, &sb, 0x502);
      CHECK("dc cb lru cross-enc",
            !rdna4dc_stage_match(&e2.st[0], &sa, &s) && rdna4dc_cb_lru_find(&cb, 0, &sa, &s) && s == 0x501 &&
            rdna4dc_cb_lru_find(&cb, 0, &sb, &s) && s == 0x502);
      CHECK("dc cb lru stage indep", !rdna4dc_cb_lru_find(&cb, 1, &sa, &s));
      rdna4dc_cb_reset_segment(&cb);
      CHECK("dc cb reset segment",
            !rdna4dc_cb_lru_find(&cb, 0, &sa, &s) && !rdna4dc_cb_lru_find(&cb, 0, &sb, &s) &&
            rdna4dc_cb_pc_get(&cb, 3, 0, 1, &pso2, &p) && p == 0xA2);
      for (uint32_t i = 0; i <= RDNA4DC_LRU_CAP; i++) { dc_mk(&sa, 1, 10, 0xB0 + i, 0, 0xE0, 0xF0, 0xA0); rdna4dc_cb_lru_put(&cb, 0, &sa, 0x700u + i); }
      dc_mk(&sa, 1, 10, 0xB0, 0, 0xE0, 0xF0, 0xA0); dc_mk(&sb, 1, 10, 0xB0 + RDNA4DC_LRU_CAP, 0, 0xE0, 0xF0, 0xA0);
      CHECK("dc cb lru eviction", !rdna4dc_cb_lru_find(&cb, 0, &sa, &s) && rdna4dc_cb_lru_find(&cb, 0, &sb, &s) && s == 0x700u + RDNA4DC_LRU_CAP);
      rdna4dc_sig_begin(&slong, 1, 10);
      for (uint32_t i = 0; i < RDNA4DC_LRU_MAXW; i++) rdna4dc_sig_push(&slong, 0x100u + i);
      rdna4dc_cb_lru_put(&cb, 0, &slong, 0x999);
      CHECK("dc cb lru long sig skipped", !rdna4dc_cb_lru_find(&cb, 0, &slong, &s)); }

    { rdna4dc_rpcache *c = (rdna4dc_rpcache *)calloc(1, sizeof *c); rdna4dc_rpkey k = dc_rk(2, 0), k2;
      assert(c);
      CHECK("dc rp miss", rdna4dc_rp_find(c, &k) == 0);
      CHECK("dc rp add", rdna4dc_rp_add(c, &k, 0x100) && c->created == 1);
      k2 = dc_rk(2, 0); CHECK("dc rp hit", rdna4dc_rp_find(c, &k2) == 0x100 && c->hits == 1);
      k2 = dc_rk(2, 1); CHECK("dc rp fetch diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(3, 0); CHECK("dc rp na diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[1].format++; CHECK("dc rp fmt diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[0].samples++; CHECK("dc rp samples diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[1].loadOp++; CHECK("dc rp loadOp diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[0].storeOp++; CHECK("dc rp storeOp diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[0].stencilLoadOp++; CHECK("dc rp stLoad diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[0].stencilStoreOp++; CHECK("dc rp stStore diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[1].initialLayout++; CHECK("dc rp initLayout diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[1].finalLayout++; CHECK("dc rp finalLayout diff", rdna4dc_rp_find(c, &k2) == 0);
      k2 = dc_rk(2, 0); k2.a[5].format = 99; CHECK("dc rp tail ignored", rdna4dc_rp_find(c, &k2) == 0x100);
      for (uint32_t i = 1; i < RDNA4DC_RP_CAP; i++) { k2 = dc_rk(1, 0); k2.a[0].format = 1000 + i; rdna4dc_rp_add(c, &k2, 0x200 + i); }
      k2 = dc_rk(1, 1); CHECK("dc rp cap", c->n == RDNA4DC_RP_CAP && !rdna4dc_rp_add(c, &k2, 0x999) && c->uncached == 1);
      k2 = dc_rk(1, 0); k2.a[0].format = 1000 + 7; CHECK("dc rp full lookup", rdna4dc_rp_find(c, &k2) == 0x207);
      free(c); }

    CHECK("dc stage skip allowed",
          rdna4dc_stage_can_skip(1, GARNET_DRAW_DIRTY_FSTAGE, GARNET_DRAW_DIRTY_VSTAGE, 0) == 1 &&
          rdna4dc_stage_can_skip(1, GARNET_DRAW_DIRTY_VSTAGE, GARNET_DRAW_DIRTY_FSTAGE, 0) == 1);
    CHECK("dc stage skip blocked",
          rdna4dc_stage_can_skip(0, 0u, GARNET_DRAW_DIRTY_VSTAGE, 0) == 0 &&
          rdna4dc_stage_can_skip(1, GARNET_DRAW_DIRTY_VSTAGE, GARNET_DRAW_DIRTY_VSTAGE, 0) == 0 &&
          rdna4dc_stage_can_skip(1, GARNET_DRAW_DIRTY_PASS, GARNET_DRAW_DIRTY_VSTAGE, 0) == 0 &&
          rdna4dc_stage_can_skip(1, 0u, GARNET_DRAW_DIRTY_VSTAGE, 1) == 0);
    CHECK("dc clean draw ready",
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 1, 0, 0, 0, 1) == 1 &&
          rdna4dc_clean_draw_ready(0, 0u, 0u, 1, 1, 0, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, GARNET_DRAW_DIRTY_PIPE, 0u, 1, 1, 0, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 1u, 1, 1, 0, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 0, 1, 0, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 0, 0, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 1, 1, 0, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 1, 0, 1, 0, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 1, 0, 0, 1, 1) == 0 &&
          rdna4dc_clean_draw_ready(1, 0u, 0u, 1, 1, 0, 0, 0, 0) == 0);
    CHECK("dc tex walk gated",
          rdna4dc_stage_needs_tex(GARNET_DRAW_DIRTY_FSTAGE, GARNET_DRAW_DIRTY_FTEX, GARNET_DRAW_DIRTY_FSTAGE, 0) == 0 &&
          rdna4dc_stage_needs_tex(GARNET_DRAW_DIRTY_FSTAGE, GARNET_DRAW_DIRTY_FTEX, GARNET_DRAW_DIRTY_FSTAGE, 1) == 1 &&
          rdna4dc_stage_needs_tex(GARNET_DRAW_DIRTY_FTEX, GARNET_DRAW_DIRTY_FTEX, GARNET_DRAW_DIRTY_FSTAGE, 0) == 1 &&
          rdna4dc_stage_needs_tex(GARNET_DRAW_DIRTY_PASS, GARNET_DRAW_DIRTY_VTEX, GARNET_DRAW_DIRTY_VSTAGE, 0) == 1);
}

static void suite_queue_pipe(void) {
    CHECK("qp eligible simple", garnet_qp_eligible(0, 1, 0, 0, 1, 0) == 1);
    CHECK("qp ineligible matrix",
          garnet_qp_eligible(1, 1, 0, 0, 1, 0) == 0 &&
          garnet_qp_eligible(0, 2, 0, 0, 1, 0) == 0 &&
          garnet_qp_eligible(0, 0, 0, 0, 1, 0) == 0 &&
          garnet_qp_eligible(0, 1, 1, 0, 1, 0) == 0 &&
          garnet_qp_eligible(0, 1, 0, 1, 1, 0) == 0 &&
          garnet_qp_eligible(0, 1, 0, 0, 0, 0) == 0 &&
          garnet_qp_eligible(0, 1, 0, 0, 1, 1) == 0);

    garnet_qp_t qp; garnet_qp_init(&qp, GARNET_QP_DEFAULT_MAX_INFLIGHT);
    CHECK("qp init default 4", qp.max_inflight == 4u && qp.inflight_count == 0u);
    for (unsigned i = 0; i < 4; i++) { CHECK("qp launch up to 4", garnet_qp_can_launch(&qp, 1) == 1); garnet_qp_on_launch(&qp, 1); }
    CHECK("qp 5th blocked", garnet_qp_can_launch(&qp, 1) == 0 && garnet_qp_can_launch(&qp, 0) == 0);
    CHECK("qp stats", qp.max_observed_depth == 4u && qp.pipelined_submits == 3u);
    garnet_qp_on_complete(&qp, 0, 0); garnet_qp_on_complete(&qp, 0, 0); garnet_qp_on_complete(&qp, 0, 0);
    CHECK("qp 1 in flight", qp.inflight_count == 1u && garnet_qp_can_launch(&qp, 1) == 1 && garnet_qp_can_launch(&qp, 0) == 0);
    garnet_qp_on_complete(&qp, 0, 0);
    CHECK("qp 0 in flight barrier ok", qp.inflight_count == 0u && garnet_qp_can_launch(&qp, 0) == 1);
    garnet_qp_on_launch(&qp, 0);
    CHECK("qp barrier active", qp.barrier_active == 1 && garnet_qp_can_launch(&qp, 1) == 0 && garnet_qp_can_launch(&qp, 0) == 0);
    garnet_qp_on_complete(&qp, 1, 0);
    CHECK("qp barrier done", qp.barrier_active == 0 && qp.inflight_count == 0u && garnet_qp_can_launch(&qp, 1) == 1);

    garnet_qp_t sq; garnet_qp_init(&sq, GARNET_QP_SERIAL_MAX_INFLIGHT);
    CHECK("qp serial", garnet_qp_can_launch(&sq, 1) == 1);
    garnet_qp_on_launch(&sq, 1);
    CHECK("qp serial blocks 2nd", garnet_qp_can_launch(&sq, 1) == 0);
    garnet_qp_on_complete(&sq, 0, 0);
    CHECK("qp serial reopens", garnet_qp_can_launch(&sq, 1) == 1);

    garnet_qp_t fq; garnet_qp_init(&fq, GARNET_QP_DEFAULT_MAX_INFLIGHT);
    garnet_qp_on_launch(&fq, 1); garnet_qp_on_launch(&fq, 1);
    garnet_qp_on_complete(&fq, 0, 1);
    CHECK("qp faulted blocks", fq.faulted == 1 && garnet_qp_can_launch(&fq, 1) == 0);
    garnet_qp_on_complete(&fq, 0, 0);
    CHECK("qp faulted drained", fq.inflight_count == 0u && garnet_qp_can_launch(&fq, 1) == 1);

    CHECK("qp elide dcopy",
          garnet_qp_should_elide_dcopy(1, 0, 0, 1, 0) == 1 &&
          garnet_qp_should_elide_dcopy(1, 2, 0, 0, 1) == 1 &&
          garnet_qp_should_elide_dcopy(1, 1, 0, 0, 0) == 0 &&
          garnet_qp_should_elide_dcopy(0, 1, 0, 1, 1) == 0 &&
          garnet_qp_should_elide_dcopy(1, -1, 0, 1, 1) == 0 &&
          garnet_qp_should_elide_dcopy(1, 1, 1, 1, 1) == 0);

    srand(42);
    garnet_qp_t sim; garnet_qp_init(&sim, GARNET_QP_DEFAULT_MAX_INFLIGHT);
    unsigned next_submit = 0, next_deliver = 0, inflight_ids[4] = {0}, inflight_n = 0;
    int inflight_ready[4] = {0}, order_ok = 1;
    while (next_deliver < 1000) {
        while (next_submit < 1000 && garnet_qp_can_launch(&sim, 1)) {
            garnet_qp_on_launch(&sim, 1);
            inflight_ids[inflight_n] = next_submit++;
            inflight_ready[inflight_n] = 0;
            inflight_n++;
        }
        if (inflight_n > 0) {
            unsigned pick = (unsigned)(rand() % (int)inflight_n);
            inflight_ready[pick] = 1;
            while (inflight_n > 0 && inflight_ready[0]) {
                if (inflight_ids[0] != next_deliver) order_ok = 0;
                next_deliver++;
                garnet_qp_on_complete(&sim, 0, 0);
                for (unsigned k = 1; k < inflight_n; k++) {
                    inflight_ids[k - 1] = inflight_ids[k];
                    inflight_ready[k - 1] = inflight_ready[k];
                }
                inflight_n--;
            }
        }
    }
    CHECK("qp 1000 FIFO completions", order_ok && next_deliver == 1000 && sim.inflight_count == 0u && sim.max_observed_depth == 4u);

    CHECK("qp choose max inflight (WS=4, compute=16, serial=1)",
          garnet_qp_choose_max_inflight(0, 1) == GARNET_QP_DEFAULT_MAX_INFLIGHT &&
          garnet_qp_choose_max_inflight(0, 0) == GARNET_QP_COMPUTE_MAX_INFLIGHT &&
          garnet_qp_choose_max_inflight(1, 0) == GARNET_QP_SERIAL_MAX_INFLIGHT &&
          garnet_qp_choose_max_inflight(1, 1) == GARNET_QP_SERIAL_MAX_INFLIGHT);
    {
        garnet_qp_t csim;
        garnet_qp_init(&csim, garnet_qp_choose_max_inflight(0, 0));
        unsigned launched = 0u;
        while (garnet_qp_can_launch(&csim, 1)) {
            garnet_qp_on_launch(&csim, 1);
            launched++;
        }
        CHECK("qp compute queue launches 16 deep in flight",
              launched == 16u && csim.inflight_count == 16u && csim.max_observed_depth == 16u);
    }
    CHECK("qp coalesced timeline waiter gate",
          garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 1ULL, 0) == 1 &&
          garnet_qp_can_use_timeline_waiter(0, 1, 1, 0, 0, 1ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 0, 1, 0, 0, 1ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 1, 0, 0, 0, 1ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 1, 1, 1, 0, 1ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 1, 1ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 0ULL, 0) == 0 &&
          garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 1ULL, 1) == 0);
    // Timeline waiter drain policy: success batching, out-of-order late arrival on timeout,
    // no cascading timeouts across queued entries, and immediate full drain on device-lost.
    CHECK("qp timeline drain: normal success batches <= completed_seq only",
          garnet_qp_tl_entry_action(0, 0, 2ULL, 4ULL, 1ULL) == 1 &&
          garnet_qp_tl_entry_action(0, 0, 2ULL, 4ULL, 2ULL) == 1 &&
          garnet_qp_tl_entry_action(0, 0, 2ULL, 4ULL, 4ULL) == 1 &&
          garnet_qp_tl_entry_action(0, 0, 2ULL, 4ULL, 5ULL) == 0);
    CHECK("qp timeline drain: timeout completes late completed seq=1 and fails head_seq..16 in one batch",
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 1ULL, 1ULL) == 1 &&
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 1ULL, 2ULL) == 2 &&
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 1ULL, 16ULL) == 2);
    CHECK("qp timeline drain: timeout never fails an earlier uncompleted out-of-order seq < head_seq",
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 0ULL, 1ULL) == 0 &&
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 0ULL, 2ULL) == 2 &&
          garnet_qp_tl_entry_action(VK_TIMEOUT, 1, 2ULL, 0ULL, 8ULL) == 2);
    CHECK("qp timeline drain: device-lost drains all remaining queued entries immediately",
          garnet_qp_tl_entry_action(VK_ERROR_DEVICE_LOST, 0, 2ULL, 0ULL, 1ULL) == 2 &&
          garnet_qp_tl_entry_action(VK_ERROR_DEVICE_LOST, 0, 2ULL, 0ULL, 2ULL) == 2 &&
          garnet_qp_tl_entry_action(VK_ERROR_DEVICE_LOST, 0, 2ULL, 0ULL, 16ULL) == 2 &&
          garnet_qp_tl_entry_action(VK_ERROR_DEVICE_LOST, 0, 2ULL, 1ULL, 1ULL) == 1);

    CHECK("qp final defer default", garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 0, 0, 1000000ULL, 1050000ULL) == 200000ULL);
    CHECK("qp final defer adaptive",
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 200000ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 0, 400000ULL, 1000000ULL, 1050000ULL) == 500000ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 0, 2000000ULL, 1000000ULL, 1100000ULL) == 700000ULL);
    CHECK("qp final defer elapsed", garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1210000ULL) == 0ULL);
    CHECK("qp final defer zero cases",
          garnet_qp_final_defer_ns(0, 1, 1, 0, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 0, 1, 0, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 0, 0, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 1, 1, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 0, 0, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 1, 0, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 1, 0, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL &&
          garnet_qp_final_defer_ns(1, 1, 1, 0, 1, 0, 0, 1, 60000ULL, 1000000ULL, 1010000ULL) == 0ULL);

    CHECK("qp ws wait policy",
          garnet_qp_ws_needs_completion_wait(0, 0, 1, 1, 0, 1) == 0 &&
          garnet_qp_ws_needs_completion_wait(1, 1, 1, 1, 0, 1) == 0 &&
          garnet_qp_ws_needs_completion_wait(1, 0, 0, 1, 0, 0) == 1 &&
          garnet_qp_ws_needs_completion_wait(1, 0, 0, 0, 0, 0) == 0 &&
          garnet_qp_ws_needs_completion_wait(1, 0, 0, 1, 1, 0) == 0 &&
          garnet_qp_ws_needs_completion_wait(1, 0, 0, 1, 1, 1) == 1 &&
          garnet_qp_ws_needs_completion_wait(1, 0, 1, 0, 1, 0) == 1);

    CHECK("qp comp barrier policy",
          garnet_comp_norm_dispatch_type(0) == GARNET_COMP_DISPATCH_SERIAL &&
          garnet_comp_norm_dispatch_type(1) == GARNET_COMP_DISPATCH_CONCURRENT &&
          garnet_comp_norm_dispatch_type(2) == GARNET_COMP_DISPATCH_SERIAL &&
          garnet_comp_norm_dispatch_type(99) == GARNET_COMP_DISPATCH_SERIAL &&
          garnet_comp_needs_pre_barrier(GARNET_COMP_DISPATCH_SERIAL, 0, 0) == 0 &&
          garnet_comp_needs_pre_barrier(GARNET_COMP_DISPATCH_SERIAL, 1, 0) == 1 &&
          garnet_comp_needs_pre_barrier(GARNET_COMP_DISPATCH_SERIAL, 1, 1) == 0 &&
          garnet_comp_needs_pre_barrier(GARNET_COMP_DISPATCH_CONCURRENT, 1, 0) == 0 &&
          garnet_comp_needs_pre_barrier(GARNET_COMP_DISPATCH_CONCURRENT, 0, 0) == 0 &&
          garnet_comp_scope_needs_full_barrier(0) == 0 &&
          garnet_comp_scope_needs_full_barrier(1) == 0 &&
          garnet_comp_scope_needs_full_barrier(2) == 0 &&
          garnet_comp_scope_needs_full_barrier(3) == 0 &&
          garnet_comp_scope_needs_full_barrier(4) == 1 &&
          garnet_comp_scope_needs_full_barrier(5) == 1 &&
          garnet_comp_scope_needs_full_barrier(8) == 1);
}

#define HS_SEC 1000000000LL
static rdna4hs_key_obs hs_mk(int spv, uint64_t sz, int64_t mt, int meta) {
    rdna4hs_key_obs k = { { spv, sz, mt }, { meta, meta ? 100 : 0, meta ? mt : 0 } };
    return k;
}
static _Atomic uintptr_t g_hs_slot;
static _Atomic int g_hs_winners, g_hs_bad;
static void *hs_racer(void *arg) {
    uintptr_t v = (uintptr_t)arg;
    if (rdna4hs_install(&g_hs_slot, v)) atomic_fetch_add(&g_hs_winners, 1);
    return NULL;
}
static void *hs_reader(void *arg) {
    (void)arg; uintptr_t seen = 0;
    for (int i = 0; i < 2000000; i++) {
        uintptr_t v = rdna4hs_load(&g_hs_slot);
        if (v && !seen) seen = v;
        if (seen && v != seen) atomic_fetch_add(&g_hs_bad, 1);
        if (!v && seen) atomic_fetch_add(&g_hs_bad, 1);
    }
    return NULL;
}

static void suite_hotswap(void) {
    { rdna4hs_entry e; rdna4hs_init(&e, 2, 1);
      rdna4hs_key_obs none[2] = { hs_mk(0, 0, 0, 0), hs_mk(0, 0, 0, 0) };
      rdna4hs_key_obs one[2] = { hs_mk(1, 400, 10 * HS_SEC, 1), hs_mk(0, 0, 0, 0) };
      rdna4hs_key_obs both[2] = { hs_mk(1, 400, 10 * HS_SEC, 1), hs_mk(1, 800, 13 * HS_SEC, 1) };
      CHECK("hs basic wait",
            rdna4hs_tick(&e, 10 * HS_SEC, none) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 11 * HS_SEC, one) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 12 * HS_SEC, one) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 13 * HS_SEC + 100, both) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 13 * HS_SEC + 10000000, both) == RDNA4HS_NONE);
      CHECK("hs basic build+swap",
            rdna4hs_tick(&e, 14 * HS_SEC, both) == RDNA4HS_BUILD && e.st == RDNA4HS_BUILDING && e.attempts == 1 &&
            rdna4hs_tick(&e, 15 * HS_SEC, both) == RDNA4HS_NONE &&
            rdna4hs_build_done(&e, 1, 15 * HS_SEC) == 1 && e.st == RDNA4HS_SWAPPED &&
            rdna4hs_tick(&e, 16 * HS_SEC, both) == RDNA4HS_NONE &&
            rdna4hs_build_done(&e, 1, 16 * HS_SEC) == 0); }

    { const int64_t registered = 20 * HS_SEC, published = registered + 101000000LL;
      rdna4hs_entry entry; rdna4hs_init(&entry, 2, 1);
      rdna4hs_key_obs modules[2] = { hs_mk(1, 2008, 19 * HS_SEC, 1), hs_mk(1, 16944, published, 1) };
      int64_t eligible = 0;
      for (int64_t time = registered + RDNA4HS_POLL_NS; time <= registered + 2 * HS_SEC; time += RDNA4HS_POLL_NS) {
          rdna4hs_key_obs current[2] = { modules[0], time >= published ? modules[1] : hs_mk(0, 0, 0, 0) };
          if (rdna4hs_tick(&entry, time, current) == RDNA4HS_BUILD) { eligible = time; break; }
      }
      CHECK("hs cold pair poll delay", eligible - published >= RDNA4HS_MIN_AGE_NS && eligible - published <= 45000000LL); }

    { rdna4hs_entry e; rdna4hs_init(&e, 1, 1);
      rdna4hs_key_obs a = hs_mk(1, 400, 10 * HS_SEC, 1), b = hs_mk(1, 800, 11 * HS_SEC, 1), odd = hs_mk(1, 402, 10 * HS_SEC, 1), tiny = hs_mk(1, 16, 10 * HS_SEC, 1);
      CHECK("hs partial/odd/tiny",
            rdna4hs_tick(&e, 20 * HS_SEC, &a) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 21 * HS_SEC, &b) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, 22 * HS_SEC, &b) == RDNA4HS_BUILD);
      rdna4hs_entry f; rdna4hs_init(&f, 1, 1);
      CHECK("hs malformed sizes",
            rdna4hs_tick(&f, 20 * HS_SEC, &odd) == RDNA4HS_NONE && rdna4hs_tick(&f, 21 * HS_SEC, &odd) == RDNA4HS_NONE && f.st == RDNA4HS_WAIT &&
            rdna4hs_tick(&f, 22 * HS_SEC, &tiny) == RDNA4HS_NONE && rdna4hs_tick(&f, 23 * HS_SEC, &tiny) == RDNA4HS_NONE); }

    { rdna4hs_entry c; rdna4hs_init(&c, 1, 1);
      rdna4hs_key_obs nm = hs_mk(1, 400, 10 * HS_SEC, 0), wm = hs_mk(1, 400, 10 * HS_SEC, 1);
      int ok = 1; for (int i = 0; i < 20; i++) if (rdna4hs_tick(&c, (20 + i) * HS_SEC, &nm) != RDNA4HS_NONE) ok = 0;
      wm.meta.mtime_ns = 10 * HS_SEC;
      CHECK("hs compute meta required", ok && rdna4hs_tick(&c, 50 * HS_SEC, &wm) == RDNA4HS_NONE && rdna4hs_tick(&c, 51 * HS_SEC, &wm) == RDNA4HS_BUILD);
      rdna4hs_entry r; rdna4hs_init(&r, 1, 0);
      CHECK("hs render meta grace",
            rdna4hs_tick(&r, 11 * HS_SEC, &nm) == RDNA4HS_NONE && rdna4hs_tick(&r, 12 * HS_SEC, &nm) == RDNA4HS_NONE &&
            rdna4hs_tick(&r, 14 * HS_SEC, &nm) == RDNA4HS_NONE && rdna4hs_tick(&r, 16 * HS_SEC, &nm) == RDNA4HS_BUILD); }

    { rdna4hs_entry e; rdna4hs_init(&e, 1, 1); rdna4hs_key_obs a = hs_mk(1, 400, 10 * HS_SEC, 1);
      int64_t t = 20 * HS_SEC; rdna4hs_tick(&e, t, &a);
      CHECK("hs backoff",
            rdna4hs_tick(&e, t += HS_SEC, &a) == RDNA4HS_BUILD &&
            rdna4hs_build_done(&e, 0, t) == 0 && e.st == RDNA4HS_WAIT && e.attempts == 1 && e.next_try_ns == t + 2 * HS_SEC &&
            rdna4hs_tick(&e, t += HS_SEC, &a) == RDNA4HS_NONE &&
            rdna4hs_tick(&e, t += HS_SEC, &a) == RDNA4HS_BUILD && rdna4hs_build_done(&e, 0, t) == 0);
      for (int i = 0; i < 20 && e.st == RDNA4HS_WAIT; i++)
          if (rdna4hs_tick(&e, t += HS_SEC, &a) == RDNA4HS_BUILD) rdna4hs_build_done(&e, 0, t);
      CHECK("hs gaveup", e.st == RDNA4HS_GAVEUP && e.attempts == RDNA4HS_MAX_ATTEMPTS && rdna4hs_tick(&e, t += 100 * HS_SEC, &a) == RDNA4HS_NONE);
      rdna4hs_entry g; rdna4hs_init(&g, 1, 1); int64_t u = 20 * HS_SEC; rdna4hs_tick(&g, u, &a);
      CHECK("hs file change resets budget",
            rdna4hs_tick(&g, u += HS_SEC, &a) == RDNA4HS_BUILD && (rdna4hs_build_done(&g, 0, u), g.attempts == 1));
      rdna4hs_key_obs b = hs_mk(1, 800, 30 * HS_SEC, 1);
      rdna4hs_tick(&g, u += 5 * HS_SEC, &b);
      CHECK("hs budget reset", g.attempts == 0 && g.next_try_ns == 0); }

    { rdna4hs_entry e; rdna4hs_init(&e, 1, 1); rdna4hs_key_obs a = hs_mk(1, 400, 10 * HS_SEC, 1);
      int g1 = rdna4hs_acquire(&e), g2 = rdna4hs_acquire(&e);
      CHECK("hs acquire fallback", g1 == 0 && g2 == 0 && e.users[0] == 2 && rdna4hs_destroy_ok(&e) == 0);
      rdna4hs_tick(&e, 20 * HS_SEC, &a);
      CHECK("hs swap in-flight", rdna4hs_tick(&e, 21 * HS_SEC, &a) == RDNA4HS_BUILD && rdna4hs_build_done(&e, 1, 21 * HS_SEC) == 1 && rdna4hs_destroy_ok(&e) == 0);
      int g3 = rdna4hs_acquire(&e);
      CHECK("hs new gen", g3 == 1 && e.users[0] == 2 && e.users[1] == 1);
      rdna4hs_release(&e, g1); CHECK("hs still busy", rdna4hs_destroy_ok(&e) == 0);
      rdna4hs_release(&e, g2); CHECK("hs destroy once", e.users[0] == 0 && rdna4hs_destroy_ok(&e) == 1 && rdna4hs_destroy_ok(&e) == 0);
      rdna4hs_release(&e, g3); rdna4hs_release(&e, g3); CHECK("hs over-release clamp", e.users[1] == 0);
      rdna4hs_release(&e, 7); rdna4hs_release(&e, -1);
      rdna4hs_entry f; rdna4hs_init(&f, 1, 1); rdna4hs_tick(&f, 20 * HS_SEC, &a); rdna4hs_tick(&f, 21 * HS_SEC, &a); rdna4hs_build_done(&f, 1, 21 * HS_SEC);
      CHECK("hs empty fallback destroys immediately", rdna4hs_destroy_ok(&f) == 1);
      rdna4hs_entry h; rdna4hs_init(&h, 1, 1); rdna4hs_tick(&h, 20 * HS_SEC, &a); rdna4hs_tick(&h, 21 * HS_SEC, &a); rdna4hs_build_done(&h, 0, 21 * HS_SEC);
      CHECK("hs failed build keeps fallback", rdna4hs_destroy_ok(&h) == 0); }

    { int race_ok = 1;
      for (int round = 0; round < 50; round++) {
          atomic_store(&g_hs_slot, 0); atomic_store(&g_hs_winners, 0); atomic_store(&g_hs_bad, 0);
          pthread_t r[4], w[4];
          for (int i = 0; i < 4; i++) pthread_create(&r[i], NULL, hs_reader, NULL);
          for (int i = 0; i < 4; i++) pthread_create(&w[i], NULL, hs_racer, (void *)(uintptr_t)(0x1000 + 0x10 * (i + 1)));
          for (int i = 0; i < 4; i++) { pthread_join(w[i], NULL); pthread_join(r[i], NULL); }
          uintptr_t val = rdna4hs_load(&g_hs_slot);
          if (atomic_load(&g_hs_winners) != 1 || atomic_load(&g_hs_bad) != 0 || val < 0x1010 || val > 0x1040) race_ok = 0;
      }
      CHECK("hs publish race 50 rounds", race_ok); }
}

static void suite_devcaps(void) {
    const uint64_t MIB = UINT64_C(1) << 20, GIB = UINT64_C(1) << 30;
    rdna4dc_caps fallback = rdna4dc_fallback();
    CHECK("devcaps pre-open identity", !strstr(fallback.name, "9070") && !strstr(fallback.name, "9060"));
    CHECK("devcaps pre-open buffer limit", fallback.buffer_length == 128 * MIB && fallback.working_set == 256 * MIB);
    CHECK("devcaps pre-open compute", fallback.workgroup_size[0] == 128 && fallback.workgroup_size[1] == 128 &&
          fallback.workgroup_size[2] == 64 && fallback.invocations == 128 && fallback.shared_memory == 16384 &&
          rdna4dc_workgroup_ok(&fallback, 128, 1, 1) && !rdna4dc_workgroup_ok(&fallback, 128, 2, 1));

    rdna4dc_native_memory native = { .version = RDNA4DC_MEMORY_CAPS_VERSION,
        .physical = 16 * GIB, .pool = 15 * GIB, .visible = 217 * MIB,
        .application_budget = 14 * GIB - 64 * MIB, .max_buffer = UINT64_C(0xfffffffc) };
    rdna4dc_caps cold = rdna4dc_from_native_memory(&native, 0);
    CHECK("devcaps cold native",
          cold.buffer_length == UINT64_C(0xfffffffc) && cold.allocation_budget == 14 * GIB - 64 * MIB &&
          cold.working_set == 14 * GIB - 64 * MIB && rdna4dc_heap_available(&cold, 12 * GIB) == 2 * GIB - 64 * MIB &&
          rdna4dc_from_native_memory(&native, 1).allocation_budget == 15 * GIB &&
          rdna4dc_from_native_memory(&native, 1).working_set == 15 * GIB &&
          cold.invocations == fallback.invocations && cold.shared_memory == fallback.shared_memory);
    const rdna4dc_native_memory malformed[] = {
        {0}, {2, 16 * GIB, 15 * GIB, 217 * MIB, 14 * GIB, GIB, 0},
        {1, GIB, 2 * GIB, MIB, GIB, GIB, 0}, {1, GIB, GIB, 2 * GIB, GIB, GIB, 0},
        {1, GIB, GIB, MIB, 2 * GIB, GIB, 0}, {1, GIB, GIB, MIB, GIB, 0, 0},
        {1, GIB, GIB, MIB, GIB, 2 * GIB, 0}, {1, UINT64_MAX, 0, 0, 0, GIB, 0}
    };
    for (size_t i = 0; i < sizeof malformed / sizeof malformed[0]; i++)
        CHECK("devcaps malformed native", !rdna4dc_native_memory_valid(&malformed[i]) &&
              rdna4dc_from_native_memory(&malformed[i], 0).buffer_length == fallback.buffer_length);

    native.application_budget = 0; cold = rdna4dc_from_native_memory(&native, 0);
    CHECK("devcaps exhausted native", cold.buffer_length == native.max_buffer && !cold.allocation_budget && !cold.working_set);
    native.max_buffer = 8 * GIB; native.application_budget = 2 * GIB; cold = rdna4dc_from_native_memory(&native, 0);
    CHECK("devcaps independent logical length", cold.buffer_length == 8 * GIB && cold.allocation_budget == 2 * GIB);
    native.max_buffer = UINT64_C(0xfffffffc); native.composite_max_buffer = 8 * GIB; cold = rdna4dc_from_native_memory(&native, 0);
    CHECK("devcaps composite discovery", cold.buffer_length == 8 * GIB && native.max_buffer == UINT64_C(0xfffffffc));
    native.application_budget = 0;
    CHECK("devcaps composite zero budget", rdna4dc_from_native_memory(&native, 0).buffer_length == 8 * GIB && !rdna4dc_from_native_memory(&native, 0).allocation_budget);
    const uint64_t invalid_composite[] = {UINT64_MAX, 16 * GIB, 15 * GIB + 1, GIB};
    for (size_t i = 0; i < sizeof invalid_composite / sizeof invalid_composite[0]; i++) {
        native.composite_max_buffer = invalid_composite[i];
        CHECK("devcaps invalid composite", rdna4dc_from_native_memory(&native, 0).buffer_length == native.max_buffer);
    }
    native.composite_max_buffer = 0; native.max_buffer = 8 * GIB; native.application_budget = 2 * GIB;
    cold = rdna4dc_from_native_memory(&native, 0);

    rdna4dc_heap heaps[] = {{32 * GIB, 0}, {8 * GIB, 1}, {256 * MIB, 1}};
    char name[] = "AMD Radeon RX 9060 XT (RADV GFX1200)";
    rdna4dc_properties p = { .name = name, .storage_buffer_range = UINT32_MAX,
        .allocation_size = 8 * GIB, .heaps = heaps, .heap_count = 3,
        .workgroup_size = {1024, 1024, 1024}, .invocations = 1024, .shared_memory = 65536, .subgroup_size = 64 };
    rdna4dc_caps c = rdna4dc_from_properties(&p);
    CHECK("devcaps name copy", !strcmp(c.name, name));
    name[0] = 'X'; CHECK("devcaps owned name", c.name[0] == 'A');
    CHECK("devcaps heaps & buffer bounds",
          c.working_set == 8 * GIB + 256 * MIB && c.allocation_budget == 8 * GIB + 256 * MIB &&
          c.buffer_length == UINT32_MAX && rdna4dc_buffer_ok(&c, UINT32_MAX) &&
          !rdna4dc_buffer_ok(&c, UINT64_C(1) << 32) && !rdna4dc_buffer_ok(&c, 0));
    CHECK("devcaps lds/subgroup/workgroup",
          c.shared_memory == 32768 && c.subgroup_size == 64 &&
          rdna4dc_thread_execution_width(&fallback) == 32 && rdna4dc_thread_execution_width(&c) == 32 &&
          rdna4dc_thread_execution_width(&(rdna4dc_caps){ .subgroup_size = 32 }) == 32 &&
          rdna4dc_thread_execution_width(&(rdna4dc_caps){ .subgroup_size = 16 }) == 16 &&
          rdna4dc_workgroup_ok(&c, 32, 32, 1) && !rdna4dc_workgroup_ok(&c, 1, 0, 1) &&
          !rdna4dc_workgroup_ok(&c, 1025, 1, 1) && !rdna4dc_workgroup_ok(&c, 32, 32, 2));

    p.allocation_size = 64 * MIB; c = rdna4dc_from_properties(&p);
    CHECK("devcaps m3 cap", c.buffer_length == 64 * MIB && rdna4dc_buffer_ok(&c, 64 * MIB) && !rdna4dc_buffer_ok(&c, 64 * MIB + 1));
    p.allocation_size = 0; p.storage_buffer_range = 16 * MIB; c = rdna4dc_from_properties(&p);
    CHECK("devcaps storage range cap", c.buffer_length == 16 * MIB);
    p.storage_buffer_range = UINT64_MAX; heaps[1].size = 16 * GIB; c = rdna4dc_from_properties(&p);
    CHECK("devcaps 16G working set", c.working_set == 16 * GIB + 256 * MIB && c.allocation_budget == 16 * GIB + 256 * MIB && c.buffer_length == UINT32_MAX);
    p.budget_valid = 1; p.allocation_budget = 9 * GIB; c = rdna4dc_from_properties(&p);
    CHECK("devcaps budget clamp", c.allocation_budget == 9 * GIB && c.working_set == 9 * GIB && heaps[1].size == 16 * GIB);
    p.allocation_budget = UINT64_MAX; CHECK("devcaps oversized budget", rdna4dc_from_properties(&p).allocation_budget == 16 * GIB + 256 * MIB);
    p.allocation_budget = 0; c = rdna4dc_from_properties(&p); CHECK("devcaps zero budget", c.allocation_budget == 0 && c.working_set == 0);
    p.budget_valid = 0;

    p.logical_buffer_size = 8 * GIB; p.allocation_size = 8 * GIB; p.storage_buffer_range = 128 * MIB;
    CHECK("devcaps needs bda64", rdna4dc_from_properties(&p).buffer_length == 128 * MIB);
    p.addressing64 = 1; c = rdna4dc_from_properties(&p);
    CHECK("devcaps bda64 8G", c.buffer_length == 8 * GIB && rdna4dc_buffer_ok(&c, 8 * GIB));
    p.budget_valid = 1; p.allocation_budget = 2 * GIB; c = rdna4dc_from_properties(&p);
    CHECK("devcaps matches cold", c.buffer_length == cold.buffer_length && c.allocation_budget == cold.allocation_budget);
    p.budget_valid = 0; p.logical_buffer_size = 6 * GIB; CHECK("devcaps m4 cap", rdna4dc_from_properties(&p).buffer_length == 6 * GIB);
    p.allocation_size = 5 * GIB; CHECK("devcaps m3+m4 cap", rdna4dc_from_properties(&p).buffer_length == 5 * GIB);
    p.logical_buffer_size = 0; CHECK("devcaps missing m4", rdna4dc_from_properties(&p).buffer_length == 128 * MIB);
    p.addressing64 = 0; p.logical_buffer_size = 0; p.allocation_size = 0; p.storage_buffer_range = UINT64_MAX;

    heaps[1].size = 128 * MIB; heaps[2].size = 0;
    p.workgroup_size[0] = 512; p.workgroup_size[1] = 128; p.workgroup_size[2] = 64;
    p.invocations = 256; p.shared_memory = 8192; p.subgroup_size = 32;
    c = rdna4dc_from_properties(&p);
    CHECK("devcaps small heap & heap rounding",
          c.buffer_length == 128 * MIB && c.working_set == 128 * MIB &&
          c.workgroup_size[0] == 256 && c.shared_memory == 8192 && c.subgroup_size == 32 &&
          rdna4dc_heap_available(&c, 127 * MIB) == MIB && rdna4dc_heap_available(&c, 128 * MIB) == 0 &&
          rdna4dc_heap_available(&c, fallback.working_set) == 0 && rdna4dc_heap_available(&c, UINT64_MAX) == 0 &&
          rdna4dc_heap_size(128 * MIB, c.allocation_budget) == 128 * MIB &&
          rdna4dc_heap_size(128 * MIB - 1, c.allocation_budget) == 128 * MIB &&
          rdna4dc_heap_size(128 * MIB + 1, c.allocation_budget) == 0 &&
          !rdna4dc_heap_size(UINT64_MAX, UINT64_MAX) && !rdna4dc_heap_size(UINT64_MAX - RDNA4DC_HEAP_PAGE + 2, UINT64_MAX) &&
          !rdna4dc_heap_size(0, UINT64_MAX) && rdna4dc_heap_size(1, RDNA4DC_HEAP_PAGE) == RDNA4DC_HEAP_PAGE);

    p.workgroup_size[0] = p.workgroup_size[1] = p.workgroup_size[2] = UINT32_MAX; p.invocations = UINT32_MAX;
    c = rdna4dc_from_properties(&p);
    CHECK("devcaps metal ceiling & overflow",
          c.invocations == 1024 && c.workgroup_size[0] == 1024 &&
          !rdna4dc_workgroup_ok(&c, UINT64_MAX, UINT64_MAX, UINT64_MAX) && !rdna4dc_workgroup_ok(&c, 1024, 1024, 1024));

    heaps[0].device_local = heaps[1].device_local = heaps[2].device_local = 0; c = rdna4dc_from_properties(&p);
    CHECK("devcaps missing local", c.buffer_length == 0 && c.working_set == 0 && !rdna4dc_buffer_ok(&c, 1));
    p.heaps = NULL; p.heap_count = 0; p.invocations = 0; p.shared_memory = 0; c = rdna4dc_from_properties(&p);
    CHECK("devcaps fail closed", !rdna4dc_workgroup_ok(&c, 1, 1, 1) && !rdna4dc_heap_size(1, c.working_set) && c.shared_memory == 0);
    char long_name[300]; memset(long_name, 'Q', sizeof long_name); long_name[299] = 0;
    p.name = long_name; c = rdna4dc_from_properties(&p); CHECK("devcaps long name", strlen(c.name) == 255 && c.name[255] == 0);
    p.name = ""; c = rdna4dc_from_properties(&p); CHECK("devcaps empty name", !strcmp(c.name, fallback.name));

    unsigned violations = 0;
    for (uint32_t inv = 1; inv <= 1024; inv *= 2) {
        p.invocations = inv; p.workgroup_size[0] = 127; p.workgroup_size[1] = 63; p.workgroup_size[2] = 31;
        c = rdna4dc_from_properties(&p);
        for (uint64_t x = 1; x <= 128; x++)
            for (uint64_t y = 1; y <= 64; y++)
                for (uint64_t z = 1; z <= 32; z++)
                    if (rdna4dc_workgroup_ok(&c, x, y, z) != (x <= 127 && y <= 63 && z <= 31 && x * y * z <= inv)) violations++;
    }
    CHECK("devcaps 2.88M workgroup sweep", violations == 0);

    { rdna4dc_metal3_caps zero = rdna4dc_metal3_fallback();
      CHECK("devcaps m3 fallback off",
            memcmp(&fallback.metal3, &zero, sizeof zero) == 0 && memcmp(&cold.metal3, &zero, sizeof zero) == 0 &&
            !rdna4dc_metal3_barycentric_ok(&fallback.metal3) && !rdna4dc_metal3_pull_model_ok(&fallback.metal3) &&
            !rdna4dc_metal3_atomic_float_ok(&fallback.metal3) && !rdna4dc_metal3_atomic_int64_ok(&fallback.metal3) &&
            !rdna4dc_metal3_mesh_supported(&fallback.metal3) && !rdna4dc_metal3_mesh_payload_ok(&fallback.metal3, 0) &&
            !rdna4dc_metal3_mesh_grid_ok(&fallback.metal3, 1, 1, 1) && !rdna4dc_metal3_object_grid_ok(&fallback.metal3, 1, 1, 1) &&
            !rdna4dc_metal3_raytracing_supported(&fallback.metal3) && !rdna4dc_metal3_timestamps_supported(&fallback.metal3) &&
            !rdna4dc_metal3_sparse_buffer_ok(&fallback.metal3) && !rdna4dc_metal3_sparse_texture_ok(&fallback.metal3) &&
            !rdna4dc_metal3_mesh_supported(NULL) && !rdna4dc_metal3_raytracing_supported(NULL) &&
            !rdna4dc_metal3_timestamps_supported(NULL) && !rdna4dc_metal3_sparse_texture_ok(NULL) &&
            memcmp(&c.metal3, &zero, sizeof zero) == 0);

      rdna4dc_metal3_probe mp = {
          .api_1_2 = 1, .shader_int64 = 1, .buffer_device_address = 1, .sample_rate_shading = 1,
          .ext_barycentric = 1, .feat_barycentric = 1,
          .ext_atomic_float = 1, .feat_atomic_float_buffer = 1, .feat_atomic_float_buffer_add = 1,
          .feat_atomic_float_shared = 1, .feat_atomic_float_shared_add = 1,
          .feat_atomic_float_image = 1, .feat_atomic_float_image_add = 1,
          .ext_atomic_float2 = 1, .feat_atomic_float_buffer_minmax = 1, .feat_atomic_float_shared_minmax = 1,
          .ext_atomic_int64 = 1, .feat_atomic_int64_buffer = 1, .feat_atomic_int64_shared = 1,
          .ext_mesh_shader = 1, .feat_task_shader = 1, .feat_mesh_shader = 1,
          .mesh_max_payload_bytes = 65536u,
          .object_max_workgroup_count = { 65535u, 65535u, 65535u },
          .object_max_workgroup_total_count = 4194304u, .object_max_workgroup_invocations = 2048u,
          .mesh_max_workgroup_count = { 65535u, 65535u, 65535u },
          .mesh_max_workgroup_total_count = 4194304u, .mesh_max_workgroup_invocations = 2048u,
          .mesh_max_output_vertices = 512u, .mesh_max_output_primitives = 1024u,
          .ext_deferred_host_ops = 1, .ext_accel_struct = 1, .feat_accel_struct = 1,
          .feat_accel_indirect_build = 1, .feat_accel_uab = 1,
          .rt_min_scratch_alignment = 128u, .rt_max_geometries = 1u << 24,
          .rt_max_instances = 1u << 24, .rt_max_primitives = 1u << 29,
          .ext_ray_query = 1, .feat_ray_query = 1,
          .ext_ray_tracing_position_fetch = 1, .feat_ray_tracing_position_fetch = 1,
          .timestamp_query_funcs = 1, .timestamp_compute_and_graphics = 1,
          .timestamp_period_ns = 10.0f, .timestamp_valid_bits = 64u,
          .sparse_queue = 1, .sparse_bind_func = 1,
          .sparse_binding = 1, .sparse_residency_buffer = 1,
          .sparse_residency_image_2d = 1, .sparse_residency_image_3d = 1,
          .sparse_residency_2_samples = 1, .sparse_residency_4_samples = 1,
          .sparse_residency_8_samples = 1, .sparse_residency_aliased = 1
      };
      p.metal3 = &mp;
      rdna4dc_caps m3c = rdna4dc_from_properties(&p);
      const rdna4dc_metal3_caps *m = &m3c.metal3;
      CHECK("devcaps m3 probed on",
            rdna4dc_metal3_barycentric_ok(m) && rdna4dc_metal3_pull_model_ok(m) &&
            rdna4dc_metal3_atomic_float_ok(m) && m->atomic_float_image && m->atomic_float_minmax &&
            rdna4dc_metal3_atomic_int64_ok(m) && rdna4dc_metal3_mesh_supported(m) &&
            rdna4dc_metal3_raytracing_supported(m) && m->accel_indirect_build && m->accel_uab &&
            m->rt_min_scratch_alignment == 128u && rdna4dc_metal3_timestamps_supported(m) &&
            m->timestamp_compute_and_graphics && m->timestamp_valid_bits == 64u &&
            m->timestamp_period_ns == 10.0f && rdna4dc_metal3_sparse_buffer_ok(m) &&
            rdna4dc_metal3_sparse_texture_ok(m) && m->sparse_residency_image_3d && m->sparse_residency_aliased &&
            m->ray_tracing_position_fetch && rdna4dc_metal3_rt_position_fetch_supported(m));
      CHECK("devcaps m3 mesh clamp & edges",
            m->mesh_max_payload_bytes == RDNA4DC_MESH_MAX_PAYLOAD_BYTES &&
            m->object_max_workgroup_invocations == RDNA4DC_MESH_MAX_INVOCATIONS &&
            m->mesh_max_workgroup_invocations == RDNA4DC_MESH_MAX_INVOCATIONS &&
            m->mesh_max_output_vertices == RDNA4DC_MESH_MAX_VERTICES &&
            m->mesh_max_output_primitives == RDNA4DC_MESH_MAX_PRIMITIVES &&
            rdna4dc_metal3_mesh_payload_ok(m, 0) &&
            rdna4dc_metal3_mesh_payload_ok(m, RDNA4DC_MESH_MAX_PAYLOAD_BYTES) &&
            !rdna4dc_metal3_mesh_payload_ok(m, RDNA4DC_MESH_MAX_PAYLOAD_BYTES + 1u) &&
            rdna4dc_metal3_mesh_grid_ok(m, 1024, 1, 1) && rdna4dc_metal3_object_grid_ok(m, 64, 64, 1024) &&
            !rdna4dc_metal3_mesh_grid_ok(m, 0, 1, 1) && !rdna4dc_metal3_mesh_grid_ok(m, 65536, 1, 1) &&
            !rdna4dc_metal3_mesh_grid_ok(m, UINT64_MAX, UINT64_MAX, UINT64_MAX));

      rdna4dc_metal3_probe sub = mp; sub.mesh_max_payload_bytes = 8192u; rdna4dc_metal3_caps mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 undersized payload", mc.mesh_max_payload_bytes == 8192u && !rdna4dc_metal3_mesh_supported(&mc) &&
            rdna4dc_metal3_mesh_payload_ok(&mc, 8192u) && !rdna4dc_metal3_mesh_payload_ok(&mc, 8193u));
      sub = mp; sub.mesh_max_workgroup_total_count = 512u; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 mesh axis clamp", mc.mesh_max_workgroup_count[0] == 512u && !rdna4dc_metal3_mesh_supported(&mc) &&
            rdna4dc_metal3_mesh_grid_ok(&mc, 512, 1, 1) && !rdna4dc_metal3_mesh_grid_ok(&mc, 513, 1, 1));
      sub = mp; sub.feat_task_shader = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 missing taskShader", mc.mesh_shader && !mc.object_shader && !mc.mesh_max_payload_bytes &&
            !mc.object_max_workgroup_total_count && !rdna4dc_metal3_mesh_supported(&mc) && rdna4dc_metal3_mesh_grid_ok(&mc, 1024, 1, 1));
      sub = mp; sub.ext_mesh_shader = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 missing mesh ext", !mc.mesh_shader && !mc.object_shader && !mc.mesh_max_payload_bytes && !mc.mesh_max_output_vertices);

      sub = mp; sub.ext_deferred_host_ops = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 rt no deferred_host", !mc.deferred_host_ops && !mc.acceleration_structure && !mc.ray_query && !rdna4dc_metal3_raytracing_supported(&mc));
      sub = mp; sub.buffer_device_address = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 rt no bda", !mc.acceleration_structure && !mc.ray_query && !rdna4dc_metal3_raytracing_supported(&mc));
      sub = mp; sub.feat_accel_struct = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 rt no accel", !mc.acceleration_structure && !mc.ray_query && !mc.ray_tracing_position_fetch);
      sub = mp; sub.feat_ray_query = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 pos_fetch no rq", !rdna4dc_metal3_rt_position_fetch_supported(&mc));
      sub = mp; sub.ext_ray_tracing_position_fetch = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 pos_fetch no ext", !rdna4dc_metal3_rt_position_fetch_supported(&mc));
      sub = mp; sub.feat_ray_tracing_position_fetch = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 pos_fetch no feat", !rdna4dc_metal3_rt_position_fetch_supported(&mc));

      sub = mp; sub.ext_barycentric = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 no bary", !rdna4dc_metal3_barycentric_ok(&mc));
      sub = mp; sub.feat_atomic_float_buffer_add = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 no atomic_f", !mc.atomic_float_buffer && !rdna4dc_metal3_atomic_float_ok(&mc));
      sub = mp; sub.ext_atomic_float = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 no atomic_f2", !mc.atomic_float_minmax && !rdna4dc_metal3_atomic_float_ok(&mc));
      sub = mp; sub.shader_int64 = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 no int64", !rdna4dc_metal3_atomic_int64_ok(&mc));

      const float bad_periods[] = { 0.0f, -1.0f, 1e9f, (float)NAN, (float)INFINITY };
      int bad_ts_ok = 1;
      for (size_t i = 0; i < sizeof bad_periods / sizeof bad_periods[0]; i++) {
          sub = mp; sub.timestamp_period_ns = bad_periods[i]; mc = rdna4dc_metal3_from_probe(&sub);
          if (rdna4dc_metal3_timestamps_supported(&mc) || mc.timestamp_valid_bits) bad_ts_ok = 0;
      }
      sub = mp; sub.timestamp_valid_bits = 0u; mc = rdna4dc_metal3_from_probe(&sub); bad_ts_ok &= !rdna4dc_metal3_timestamps_supported(&mc);
      sub = mp; sub.timestamp_valid_bits = 65u; mc = rdna4dc_metal3_from_probe(&sub); bad_ts_ok &= !rdna4dc_metal3_timestamps_supported(&mc);
      sub = mp; sub.timestamp_query_funcs = 0; mc = rdna4dc_metal3_from_probe(&sub); bad_ts_ok &= !rdna4dc_metal3_timestamps_supported(&mc);
      CHECK("devcaps m3 bad timestamps fail closed", bad_ts_ok);

      sub = mp; sub.sparse_binding = 0; mc = rdna4dc_metal3_from_probe(&sub);
      CHECK("devcaps m3 sparse no binding", !mc.sparse_binding && !mc.sparse_residency_buffer && !mc.sparse_residency_image_2d && !mc.sparse_residency_image_3d && !mc.sparse_residency_aliased);
      sub = mp; sub.sparse_queue = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 sparse no queue", !rdna4dc_metal3_sparse_texture_ok(&mc));
      sub = mp; sub.sparse_bind_func = 0; mc = rdna4dc_metal3_from_probe(&sub); CHECK("devcaps m3 sparse no func", !rdna4dc_metal3_sparse_buffer_ok(&mc));
      p.metal3 = NULL; }
}

typedef struct {
    garnet_res_waiter_t *w;
    _Atomic uint32_t *in_flight;
    int rounds;
    _Atomic int *woken;
} res_complete_ctx_t;

static void *res_complete_finisher(void *arg) {
    res_complete_ctx_t *c = (res_complete_ctx_t *)arg;
    for (int i = 0; i < c->rounds; i++) {
        while (atomic_load_explicit(c->in_flight, memory_order_acquire) == 0u) sched_yield();
        garnet_res_end(c->w, c->in_flight);
    }
    return NULL;
}

static void *res_complete_waiter(void *arg) {
    res_complete_ctx_t *c = (res_complete_ctx_t *)arg;
    garnet_res_wait(c->w, c->in_flight);
    atomic_fetch_add_explicit(c->woken, 1, memory_order_release);
    return NULL;
}

static void suite_res_complete(void) {
    garnet_res_waiter_t w;
    garnet_res_waiter_init(&w);
    _Atomic uint32_t r1 = 0u, r2 = 0u;
    CHECK("res_complete idle is complete", garnet_res_is_complete(&r1) == 1);
    garnet_res_wait(&w, &r1);
    garnet_res_end(&w, &r1); // underflow guard
    CHECK("res_complete underflow guard keeps zero", garnet_res_is_complete(&r1) == 1);

    // Out-of-order 2 CBs on same resource + independent resource R2.
    garnet_res_begin(&r1);
    garnet_res_begin(&r1);
    garnet_res_begin(&r2);
    CHECK("res_complete both in flight", !garnet_res_is_complete(&r1) && !garnet_res_is_complete(&r2));
    garnet_res_end(&w, &r2);
    CHECK("res_complete R2 completes independently of R1", garnet_res_is_complete(&r2) && !garnet_res_is_complete(&r1));
    garnet_res_wait(&w, &r2);
    garnet_res_end(&w, &r1);
    CHECK("res_complete R1 still incomplete with 1 CB left", !garnet_res_is_complete(&r1));

    // Blocking waiter wakes cleanly when final CB finishes.
    _Atomic int woken = 0;
    res_complete_ctx_t wctx = { &w, &r1, 0, &woken };
    pthread_t wt;
    pthread_create(&wt, NULL, res_complete_waiter, &wctx);
    while (atomic_load_explicit(&w.waiters, memory_order_acquire) == 0u) sched_yield();
    CHECK("res_complete waiter blocked while in flight", atomic_load_explicit(&woken, memory_order_acquire) == 0);
    garnet_res_end(&w, &r1);
    pthread_join(wt, NULL);
    CHECK("res_complete waiter woke on final end", atomic_load_explicit(&woken, memory_order_acquire) == 1 && garnet_res_is_complete(&r1));

    // Stress Dekker wakeup across 500 begin/wait/end cycles.
    _Atomic uint32_t rs = 0u;
    res_complete_ctx_t fctx = { &w, &rs, 500, NULL };
    pthread_t ft;
    pthread_create(&ft, NULL, res_complete_finisher, &fctx);
    for (int i = 0; i < 500; i++) {
        garnet_res_begin(&rs);
        garnet_res_wait(&w, &rs);
    }
    pthread_join(ft, NULL);
    CHECK("res_complete 500-round Dekker wakeup stress", garnet_res_is_complete(&rs) == 1);
    garnet_res_waiter_destroy(&w);
}

static void suite_seg_barrier(void) {
    garnet_seg_barrier_state_t s;
    garnet_seg_barrier_reset(&s);

    // Clean segment emits no barriers for any consumer.
    CHECK("seg_barrier clean no flush",
          !garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_COMPUTE) &&
          !garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_TRANSFER) &&
          !garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_GRAPHICS) &&
          !garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_SEGMENT_END));
    garnet_seg_barrier_plan_t p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_SEGMENT_END, 0, 0);
    CHECK("seg_barrier clean segment end noop", p.emit == 0);

    // Compute -> Compute stays strictly in COMPUTE_SHADER (no CB/DB or ALL_COMMANDS stall).
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_COMPUTE);
    CHECK("seg_barrier compute dirty needs flush",
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_COMPUTE) == 1);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 0);
    CHECK("seg_barrier compute->compute narrow",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.dst_access == (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT));
    // Second compute consume without new write is a no-op unless forced.
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 0);
    CHECK("seg_barrier compute repeat clean", p.emit == 0);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 1);
    CHECK("seg_barrier compute forced serial",
          p.emit == 1 && p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT);

    // Compute -> Transfer (read-only) -> Compute chains availability through TRANSFER for L0/L1 visibility.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_COMPUTE);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_TRANSFER, 0, 0);
    CHECK("seg_barrier compute->transfer",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.dst_access == (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));
    CHECK("seg_barrier compute still stale after transfer-only flush",
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_COMPUTE) == 1 &&
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_TRANSFER) == 0);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 0);
    CHECK("seg_barrier visibility chain transfer->compute",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.src_access == 0 &&
          p.dst_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          (p.dst_access & VK_ACCESS_SHADER_READ_BIT) != 0);

    // Transfer -> Transfer (mipgen / multi-slice copy) stays transfer-only.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_TRANSFER);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_TRANSFER, 0, 0);
    CHECK("seg_barrier transfer->transfer",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.src_access == VK_ACCESS_TRANSFER_WRITE_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.dst_access == (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));

    // Transfer -> Graphics flushes to ALL_GRAPHICS without ALL_COMMANDS.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_TRANSFER);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_GRAPHICS, 0, 0);
    CHECK("seg_barrier transfer->graphics",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT &&
          (p.dst_access & (VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT)) != 0);

    // Compute queue segment-end never emits graphics-only stages.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_COMPUTE);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_SEGMENT_END, 1, 0);
    CHECK("seg_barrier compute-queue segment end valid stages",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          p.dst_stage == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT) &&
          (p.dst_access & VK_ACCESS_HOST_READ_BIT) != 0 &&
          (p.dst_stage & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) == 0);
    CHECK("seg_barrier segment end clears all state",
          !garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_SEGMENT_END));

    // GFX queue compute-only segment-end keeps narrow COMPUTE src (avoids CB/DB flush).
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_COMPUTE);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_SEGMENT_END, 0, 0);
    CHECK("seg_barrier gfx-queue compute segment end narrow src",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          p.dst_stage == (VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT) &&
          (p.dst_access & VK_ACCESS_HOST_READ_BIT) != 0);

    // Full dirty on compute queue clamps src stages cleanly.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_FULL);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_COMPUTE, 1, 0);
    CHECK("seg_barrier full on compute queue clamped",
          p.emit == 1 &&
          p.src_stage == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) &&
          (p.src_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0);

    // Concurrent compute dispatch tracking: zero barrier between independent concurrent dispatches,
    // while mid-encoder checkpoints/transfers/barriers and subsequent encoders always synchronize.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_CONCURRENT_COMPUTE);
    CHECK("seg_barrier concurrent compute skips flush for next concurrent dispatch",
          garnet_seg_barrier_needs_flush_ex(&s, GARNET_SEG_CONSUME_COMPUTE, 1) == 0);
    p = garnet_seg_barrier_consume_ex(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 0, 1);
    CHECK("seg_barrier concurrent compute consume noop preserves dirty bit",
          p.emit == 0 && (s.dirty_src & GARNET_SEG_DIRTY_CONCURRENT_COMPUTE) != 0u);
    CHECK("seg_barrier concurrent compute triggers flush for transfer/graphics/segment_end/serial",
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_TRANSFER) == 1 &&
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_GRAPHICS) == 1 &&
          garnet_seg_barrier_needs_flush(&s, GARNET_SEG_CONSUME_SEGMENT_END) == 1 &&
          garnet_seg_barrier_needs_flush_ex(&s, GARNET_SEG_CONSUME_COMPUTE, 0) == 1);
    p = garnet_seg_barrier_consume(&s, GARNET_SEG_CONSUME_SEGMENT_END, 0, 0);
    CHECK("seg_barrier concurrent compute flushes on mid-encoder checkpoint/all",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          (p.dst_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0 &&
          (p.dst_access & VK_ACCESS_HOST_READ_BIT) != 0);
    // Encoder-end promotion from concurrent compute to serial compute orders next concurrent encoder.
    garnet_seg_barrier_reset(&s);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_CONCURRENT_COMPUTE);
    garnet_seg_barrier_note_write(&s, GARNET_SEG_DIRTY_COMPUTE);
    CHECK("seg_barrier encoder-end promotion flushes next concurrent encoder",
          garnet_seg_barrier_needs_flush_ex(&s, GARNET_SEG_CONSUME_COMPUTE, 1) == 1);
    p = garnet_seg_barrier_consume_ex(&s, GARNET_SEG_CONSUME_COMPUTE, 0, 0, 1);
    CHECK("seg_barrier encoder-end promoted barrier is compute->compute",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT &&
          p.src_access == VK_ACCESS_SHADER_WRITE_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    // Managed pre/post transfer barrier plans: always emit WAR/WAW protection on both GFX and compute queues.
    p = garnet_managed_pre_transfer_barrier_plan(0);
    CHECK("managed pre-transfer barrier gfx covers WAR/WAW",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT &&
          p.src_access == (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT) &&
          p.dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.dst_access == (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));
    p = garnet_managed_post_transfer_barrier_plan(0);
    CHECK("managed post-transfer barrier gfx publishes writes",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          p.src_access == VK_ACCESS_TRANSFER_WRITE_BIT &&
          p.dst_stage == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT &&
          p.dst_access == (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));
    p = garnet_managed_pre_transfer_barrier_plan(1);
    CHECK("managed pre-transfer barrier compute clamps to compute/transfer/indirect",
          p.emit == 1 &&
          (p.src_stage & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) == 0 &&
          (p.src_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0 &&
          (p.src_stage & (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)) ==
              (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT) &&
          (p.src_access & (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT)) ==
              (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) &&
          p.dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
    p = garnet_managed_post_transfer_barrier_plan(1);
    CHECK("managed post-transfer barrier compute clamps to compute/transfer/indirect",
          p.emit == 1 &&
          p.src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
          (p.dst_stage & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) == 0 &&
          (p.dst_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0 &&
          (p.dst_stage & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) != 0);

    // Pure-compute barrier narrowing: GFX queue narrows to compute scope until first render/RT pass.
    CHECK("managed barrier scope narrowing policy",
          garnet_managed_barrier_use_compute_scope(0, 0) == 1 &&
          garnet_managed_barrier_use_compute_scope(0, 1) == 0 &&
          garnet_managed_barrier_use_compute_scope(1, 0) == 1 &&
          garnet_managed_barrier_use_compute_scope(1, 1) == 1);
    p = garnet_managed_pre_transfer_barrier_plan(garnet_managed_barrier_use_compute_scope(0, 0));
    CHECK("managed pre-transfer gfx-queue compute-only skips ALL_COMMANDS",
          p.emit == 1 &&
          (p.src_stage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0 &&
          (p.src_stage & VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) != 0);
    p = garnet_managed_pre_transfer_barrier_plan(garnet_managed_barrier_use_compute_scope(0, 1));
    CHECK("managed pre-transfer gfx-queue after render/RT keeps ALL_COMMANDS",
          p.emit == 1 && p.src_stage == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    // Intra-CB buffer-backed copy-path-b texture <-> buffer aliasing (RAW 410 scenarios).
    rdna4ia ia;
    rdna4ia_init(&ia);
    const uintptr_t texA = 0x1001u, texB = 0x1002u, bufA = 0x2001u, bufB = 0x2002u;
    const uint64_t offA = 0x100000u, offB = 0x200000u;
    // Scenario 1 (Texture write -> Buffer read): texB writes, then bufB reads -> must flush texB now.
    rdna4ia_act a = rdna4ia_touch(&ia, 0, offB, texB, 1, 1, 1);
    CHECK("raw410 texB first touch uploads", a.flush == 0 && a.upload == 1);
    a = rdna4ia_touch(&ia, 0, offB, bufB, 0, 1, 0);
    CHECK("raw410 bufB read flushes dirty texB", a.flush == texB);
    uintptr_t dirty[4] = {0};
    CHECK("raw410 texB no longer dirty after flush", rdna4ia_dirty(&ia, dirty, 4) == 0);
    // Scenario 2 (Ping-pong clobber): texA touched writable, then bufA overwritten -> flushes texA and clears dirty.
    a = rdna4ia_touch(&ia, 0, offA, texA, 1, 1, 1);
    CHECK("raw410 texA dirty before bufA write", rdna4ia_dirty(&ia, dirty, 4) == 1 && dirty[0] == texA);
    a = rdna4ia_touch(&ia, 0, offA, bufA, 0, 1, 1);
    CHECK("raw410 bufA overwrite flushes texA and clears dirty",
          a.flush == texA && rdna4ia_dirty(&ia, dirty, 4) == 0);
    // Scenario 3 (Buffer write -> Texture re-read): texA must re-upload after bufA write.
    a = rdna4ia_touch(&ia, 0, offA, texA, 1, 1, 0);
    CHECK("raw410 texA re-read after bufA write forces re-upload",
          a.flush == 0 && a.upload == 1 && a.reupload == 1);
    // Repeated read of texA without intervening bufA write does not re-upload.
    a = rdna4ia_touch(&ia, 0, offA, texA, 1, 1, 0);
    CHECK("raw410 texA repeated read skips re-upload", a.flush == 0 && a.upload == 0);
    rdna4ia_destroy(&ia);
}

static void suite_managed_dualcopy(void) {
    // Eligibility policy: Managed standalone only, separate VRAM + cached host types, [64 KiB, 256 MiB].
    CHECK("managed dualcopy rejects tiny < 64 KiB Managed buffers",
          garnet_managed_dualcopy_eligible(1u, 0, 0, 84ULL, 0, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, 4096ULL, 0, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, 34816ULL, 0, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN - 1ULL, 0, 0, 2) == 0);
    CHECK("managed dualcopy eligible at exact 64 KiB floor",
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, 2) == 1);
    CHECK("managed dualcopy eligible for 87 MiB Managed buffer",
          garnet_managed_dualcopy_eligible(1u, 0, 0, 87ULL << 20, 0, 0, 2) == 1);
    CHECK("managed dualcopy eligible at exact 256 MiB cap",
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MAX, 0, 0, 2) == 1);
    CHECK("managed dualcopy rejects > 256 MiB",
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MAX + 1ULL, 0, 0, 2) == 0);
    CHECK("managed dualcopy rejects Shared (sm=0)",
          garnet_managed_dualcopy_eligible(0u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, 2) == 0);
    CHECK("managed dualcopy rejects Private (sm=2)",
          garnet_managed_dualcopy_eligible(2u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, 2) == 0);
    CHECK("managed dualcopy rejects heap/imported/disabled/zero",
          garnet_managed_dualcopy_eligible(1u, 1, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 1, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 1, 0, 2) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, 0ULL, 0, 0, 2) == 0);
    CHECK("managed dualcopy rejects missing/identical memory types",
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, -1, 0) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 0, -1) == 0 &&
          garnet_managed_dualcopy_eligible(1u, 0, 0, GARNET_MANAGED_DUALCOPY_MIN, 0, 2, 2) == 0);

    // Submit-time preamble & cross-queue timeline coordination policy.
    CHECK("managed submit flush skipped when clean+idle or host-only or no gpu segment",
          garnet_managed_submit_flush_needed(0u, 0u, 1, 0) == 0 &&
          garnet_managed_submit_flush_needed(1u, 0u, 0, 0) == 0 &&
          garnet_managed_submit_flush_needed(2u, 1u, 1, 1) == 0 &&
          garnet_managed_commit_flush_needed(0u, 1, 0) == 0);
    CHECK("managed submit flush fires when dirty or in-flight prep active",
          garnet_managed_submit_flush_needed(1u, 0u, 1, 0) == 1 &&
          garnet_managed_submit_flush_needed(0u, 1u, 1, 0) == 1 &&
          garnet_managed_commit_flush_needed(5u, 1, 0) == 1);
    CHECK("managed compute queue always waits once GFX has published any upload seq",
          garnet_managed_compute_wait_needed(0ULL) == 0 &&
          garnet_managed_compute_wait_needed(1ULL) == 1 &&
          garnet_managed_compute_wait_needed(4ULL) == 1);
    CHECK("managed compute wait elided once published seq has completed",
          garnet_managed_compute_wait_needed_ex(0ULL, 0ULL) == 0 &&
          garnet_managed_compute_wait_needed_ex(3ULL, 0ULL) == 1 &&
          garnet_managed_compute_wait_needed_ex(3ULL, 2ULL) == 1 &&
          garnet_managed_compute_wait_needed_ex(3ULL, 3ULL) == 0 &&
          garnet_managed_compute_wait_needed_ex(3ULL, 5ULL) == 0);

    // Dynamic VRAM headroom cap: reserves max(2 GiB, working_set/4) and scales above 256 MiB.
    const uint64_t MIB = 1ULL << 20;
    const uint64_t GIB = 1ULL << 30;
    CHECK("managed dualcopy headroom cap 8 GiB & 16 GiB & reserve floor",
          garnet_managed_dualcopy_headroom_cap(2ULL * GIB, 0ULL) == 0ULL &&
          garnet_managed_dualcopy_headroom_cap(6400ULL * MIB, 0ULL) == 2176ULL * MIB &&
          garnet_managed_dualcopy_headroom_cap(14ULL * GIB, 0ULL) == 5376ULL * MIB &&
          garnet_managed_dualcopy_headroom_cap(14ULL * GIB, 10ULL * GIB) == 512ULL * MIB &&
          garnet_managed_dualcopy_headroom_cap(14ULL * GIB, 11ULL * GIB) == 0ULL);
    CHECK("managed dualcopy headroom accepts >256 MiB Feature Matching matrix & rejects OOM",
          garnet_managed_dualcopy_eligible_headroom(1u, 0, 0, 384ULL * MIB, 0, 0, 2, 6400ULL * MIB, 512ULL * MIB) == 1 &&
          garnet_managed_dualcopy_eligible_headroom(1u, 0, 0, 384ULL * MIB, 0, 0, 2, 14ULL * GIB, 1ULL * GIB) == 1 &&
          garnet_managed_dualcopy_eligible_headroom(1u, 0, 0, 600ULL * MIB, 0, 0, 2, 14ULL * GIB, 10ULL * GIB) == 0 &&
          garnet_managed_dualcopy_eligible_headroom(0u, 0, 0, 384ULL * MIB, 0, 0, 2, 14ULL * GIB, 0ULL) == 0 &&
          garnet_managed_dualcopy_eligible_headroom(1u, 0, 0, 32ULL << 10, 0, 0, 2, 14ULL * GIB, 0ULL) == 0 &&
          garnet_managed_dualcopy_eligible_headroom(1u, 0, 0, 384ULL * MIB, 1, 0, 2, 14ULL * GIB, 0ULL) == 0);

    // Copy-path-b writeback host visibility policy: only host-visible backings sync immediately.
    CHECK("ios writeback host sync deferred for Managed dual-copy only",
          garnet_ios_writeback_needs_host_sync(0) == 1 &&
          garnet_ios_writeback_needs_host_sync(1) == 0);

    // Linear VRAM image alias eligibility for buffer-backed Managed textures across
    // representative high-resolution landscape, portrait, and 1080p dimensions.
    CHECK("buf_tex_linear accepts representative high-res and 1080p dual-copy Managed views",
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u,
                                         16896ULL, 16896ULL, 0ULL, 0, 0x1u,
                                         65536ULL, 52715520ULL, 0ULL, 256ULL, 1ULL, 52715520ULL) == 1 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u,
                                         15616ULL, 15616ULL, 0ULL, 0, 0x3u,
                                         0ULL, 87700000ULL, 0ULL, 256ULL, 256ULL, 87699456ULL) == 1 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u,
                                         7680ULL, 7680ULL, 0ULL, 1, 0x2u,
                                         4096ULL, 16ULL * MIB, 4096ULL, 256ULL, 4096ULL, 8294400ULL) == 1);
    CHECK("buf_tex_linear rejects Shared, disabled, BC/DS/non-2D/mip/array/MSAA",
          garnet_buf_tex_linear_eligible(0, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 1, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 1, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 1, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 0, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 2u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 2u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 4u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0);
    CHECK("buf_tex_linear rejects layout/memType/alignment/bounds/overflow mismatches",
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 17152ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 256ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, -1, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 1, 0x1u, 0ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 128ULL, 64ULL * MIB, 0ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 64ULL * MIB, 256ULL, 256ULL, 4096ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, 0ULL, 52715520ULL, 256ULL, 256ULL, 1ULL, 52715520ULL) == 0 &&
          garnet_buf_tex_linear_eligible(1, 0, 0, 0, 1, 1u, 1u, 1u, 16896ULL, 16896ULL, 0ULL, 0, 0x1u, UINT64_MAX - 16ULL, 64ULL * MIB, 256ULL, 256ULL, 1ULL, 4096ULL) == 0);

    // Dirty-range coalescer: clamping, overflow, adjacent/overlap merge, 8-range cap, drain, full coverage.
    garnet_managed_dirty_t d;
    memset(&d, 0, sizeof d);
    garnet_managed_range_t out[GARNET_MANAGED_MAX_RANGES];
    CHECK("managed dirty empty drain and not full",
          garnet_managed_dirty_drain(&d, out, GARNET_MANAGED_MAX_RANGES) == 0u &&
          garnet_managed_dirty_covers_full(&d, 1024ULL) == 0);
    CHECK("managed dirty ignores zero/oob",
          garnet_managed_dirty_add(&d, 1024ULL, 0ULL, 0ULL) == 0 &&
          garnet_managed_dirty_add(&d, 1024ULL, 1024ULL, 16ULL) == 0 &&
          d.count == 0u);

    // Clamping + overflow safety
    CHECK("managed dirty clamps overflow cleanly",
          garnet_managed_dirty_add(&d, 1024ULL, 900ULL, UINT64_MAX) == 1 &&
          d.count == 1u && d.ranges[0].offset == 900ULL && d.ranges[0].length == 124ULL &&
          garnet_managed_dirty_covers_full(&d, 1024ULL) == 0);
    CHECK("managed dirty drain clears and reports range",
          garnet_managed_dirty_drain(&d, out, GARNET_MANAGED_MAX_RANGES) == 1u &&
          out[0].offset == 900ULL && out[0].length == 124ULL && d.count == 0u);

    // Full coverage clears lazy VRAM zero requirement once [0, buf_len) is covered.
    CHECK("managed dirty partial then full covers_full",
          garnet_managed_dirty_add(&d, 65536ULL, 0ULL, 32768ULL) == 1 &&
          garnet_managed_dirty_covers_full(&d, 65536ULL) == 0 &&
          garnet_managed_dirty_add(&d, 65536ULL, 32768ULL, 32768ULL) == 0 &&
          garnet_managed_dirty_covers_full(&d, 65536ULL) == 1 &&
          garnet_managed_dirty_drain(&d, out, GARNET_MANAGED_MAX_RANGES) == 1u &&
          out[0].offset == 0ULL && out[0].length == 65536ULL);

    // Adjacent + overlapping + out-of-order merge
    CHECK("managed dirty first add returns 1",
          garnet_managed_dirty_add(&d, 1024ULL, 200ULL, 100ULL) == 1);
    CHECK("managed dirty second add returns 0",
          garnet_managed_dirty_add(&d, 1024ULL, 0ULL, 50ULL) == 0);
    CHECK("managed dirty adjacent merge",
          garnet_managed_dirty_add(&d, 1024ULL, 50ULL, 50ULL) == 0 &&
          d.count == 2u && d.ranges[0].offset == 0ULL && d.ranges[0].length == 100ULL &&
          d.ranges[1].offset == 200ULL && d.ranges[1].length == 100ULL);
    CHECK("managed dirty bridge merge collapses both",
          garnet_managed_dirty_add(&d, 1024ULL, 90ULL, 120ULL) == 0 &&
          d.count == 1u && d.ranges[0].offset == 0ULL && d.ranges[0].length == 300ULL);
    CHECK("managed dirty drain after merge",
          garnet_managed_dirty_drain(&d, out, GARNET_MANAGED_MAX_RANGES) == 1u &&
          out[0].offset == 0ULL && out[0].length == 300ULL && d.count == 0u);

    // 40 disjoint ranges (well past inline capacity) stay exact with ZERO unmodified gap synthesis.
    const uint32_t many = 40u;
    for (uint32_t i = 0u; i < many; i++) {
        const uint64_t off = (uint64_t)(many - 1u - i) * 100ULL + 10ULL;
        const int first = garnet_managed_dirty_add(&d, 65536ULL, off, 20ULL);
        CHECK("managed dirty 40 disjoint sorted insert", first == (i == 0u ? 1 : 0));
    }
    const garnet_managed_range_t *cur = garnet_managed_dirty_data(&d);
    CHECK("managed dirty spills cleanly to heap with zero gap synthesis",
          d.count == many && d.heap_ranges != NULL && cur == d.heap_ranges &&
          cur[0].offset == 10ULL && cur[0].length == 20ULL &&
          cur[many - 1u].offset == 3910ULL && cur[many - 1u].length == 20ULL);
    int allExact = 1;
    for (uint32_t i = 0u; i < many; i++) {
        if (cur[i].offset != (uint64_t)i * 100ULL + 10ULL || cur[i].length != 20ULL) allExact = 0;
    }
    CHECK("managed dirty all 40 spilled ranges exact and sorted", allExact == 1);
    garnet_managed_range_t *drained = NULL;
    int heapOwned = 0;
    const uint32_t drainedN = garnet_managed_dirty_drain_exact(&d, out, GARNET_MANAGED_MAX_RANGES, &drained, &heapOwned);
    CHECK("managed dirty exact drain transfers heap array cleanly",
          drainedN == many && heapOwned == 1 && drained != NULL &&
          d.count == 0u && d.heap_ranges == NULL && d.heap_cap == 0u &&
          drained[0].offset == 10ULL && drained[many - 1u].offset == 3910ULL);
    free(drained);

    // Ring wrap + interior disjoint ranges never clobber untouched middle gaps.
    CHECK("managed dirty ring wrap + interior ranges stay exact",
          garnet_managed_dirty_add(&d, 65536ULL, 0ULL, 64ULL) == 1 &&
          garnet_managed_dirty_add(&d, 65536ULL, 65472ULL, 64ULL) == 0);
    for (uint32_t i = 1u; i <= 20u; i++) {
        (void)garnet_managed_dirty_add(&d, 65536ULL, (uint64_t)i * 2048ULL, 32ULL);
    }
    drained = NULL; heapOwned = 0;
    const uint32_t ringN = garnet_managed_dirty_drain_exact(&d, out, GARNET_MANAGED_MAX_RANGES, &drained, &heapOwned);
    uint64_t totalBytes = 0ULL;
    for (uint32_t i = 0u; i < ringN; i++) totalBytes += drained[i].length;
    CHECK("managed dirty ring wrap uploads exact bytes only (zero middle gap)",
          ringN == 22u && heapOwned == 1 && totalBytes == (64ULL + 64ULL + 20ULL * 32ULL) &&
          drained[0].offset == 0ULL && drained[ringN - 1u].offset == 65472ULL);
    free(drained);

    // Inline drain stays zero-malloc and clean destroy frees spilled storage.
    CHECK("managed dirty inline drain stays stack-backed",
          garnet_managed_dirty_add(&d, 4096ULL, 100ULL, 10ULL) == 1 &&
          garnet_managed_dirty_add(&d, 4096ULL, 500ULL, 25ULL) == 0);
    drained = NULL; heapOwned = 0;
    const uint32_t inlineN = garnet_managed_dirty_drain_exact(&d, out, GARNET_MANAGED_MAX_RANGES, &drained, &heapOwned);
    CHECK("managed dirty inline drain zero heap alloc",
          inlineN == 2u && heapOwned == 0 && drained == out &&
          out[0].offset == 100ULL && out[0].length == 10ULL &&
          out[1].offset == 500ULL && out[1].length == 25ULL && d.count == 0u);

    // Explicit destroy frees spilled heap storage without leaking.
    for (uint32_t i = 0u; i < 24u; i++)
        (void)garnet_managed_dirty_add(&d, 65536ULL, (uint64_t)i * 256ULL, 16ULL);
    CHECK("managed dirty destroy frees spilled array", d.count == 24u && d.heap_ranges != NULL);
    garnet_managed_dirty_destroy(&d);
    CHECK("managed dirty destroyed state is empty", d.count == 0u && d.heap_ranges == NULL && d.heap_cap == 0u);

    // Defensive small max_out drain on fixed-buffer API
    CHECK("managed dirty two ranges small-out collapse",
          garnet_managed_dirty_add(&d, 4096ULL, 100ULL, 10ULL) == 1 &&
          garnet_managed_dirty_add(&d, 4096ULL, 500ULL, 25ULL) == 0 &&
          garnet_managed_dirty_drain(&d, out, 1u) == 1u &&
          out[0].offset == 100ULL && out[0].length == 425ULL && d.count == 0u);
}

static void rpso_make_base_key(garnet_render_pso_key_t *k, uint32_t seed) {
    garnet_render_pso_key_init(k, 0x1000ULL + (uint64_t)seed);
    memset(k->vsha, 'a', 64u);
    k->vsha[0] = (char)('a' + (seed % 16u));
    memset(k->fsha, 'b', 64u);
    k->fsha[0] = (char)('a' + ((seed + 3u) % 16u));
    k->has_frag = 1u;
    garnet_render_pso_copy_str(k->vname, sizeof k->vname, "vs_main");
    garnet_render_pso_copy_str(k->fname, sizeof k->fname, "fs_main");
    k->raster_enabled = 1u;
    k->sample_count = 1u;
    k->max_amp = 1u;
    k->depth_pf = 252u;
    k->stencil_pf = 0u;
    garnet_render_pso_set_color(k, 0u, 80u, 0xFu, 1u, 4u, 5u, 0u, 1u, 5u, 0u);
    k->nattrs = 1u;
    k->attrs[0] = (garnet_rpso_vattr_t){ .format = 30u, .offset = 0u, .attribute_index = 0u, .buffer_index = 0u };
    k->nlayouts = 1u;
    k->layouts[0] = (garnet_rpso_vlayout_t){ .stride = 32u, .step_rate = 1u, .buffer_index = 0u, .step_function = 1u };
    garnet_render_pso_key_finalize(k);
}

static void suite_render_pso_cache(void) {
    garnet_render_pso_cache_t *c = calloc(1, sizeof *c);
    CHECK("rpso cache alloc", c != NULL);
    if (!c) return;

    garnet_render_pso_key_t base;
    rpso_make_base_key(&base, 0u);
    void *evicted = (void *)0x1;
    CHECK("rpso miss on empty", garnet_render_pso_cache_get(c, &base) == NULL);
    garnet_render_pso_cache_put(c, &base, (void *)(uintptr_t)0xA001u, &evicted);
    CHECK("rpso hit after put and no eviction",
          evicted == NULL && garnet_render_pso_cache_get(c, &base) == (void *)(uintptr_t)0xA001u);

    // Every pipeline-affecting field must produce a miss when mutated.
    garnet_render_pso_key_t mod;
    mod = base; mod.dev_ptr ^= 1ULL; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso dev_ptr sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.vsha[63] ^= 1; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso vsha sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.fsha[63] ^= 1; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso fsha sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.vlsha[0] = '9'; mod.vlink_flags = 1u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso vlink sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.flsha[0] = '9'; mod.flink_flags = 1u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso flink sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.vname[0] = 'V'; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso vname sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.fname[0] = 'F'; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso fname sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.has_label = 1u; garnet_render_pso_copy_str(mod.label, sizeof mod.label, "ui"); garnet_render_pso_key_finalize(&mod);
    CHECK("rpso label sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.raster_enabled = 0u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso raster_enabled sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.alpha_to_coverage = 1u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso alpha_to_coverage sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.alpha_to_one = 1u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso alpha_to_one sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.sample_count = 4u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso sample_count sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.max_amp = 2u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso max_amp sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.input_topology = 3u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso input_topology sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.depth_pf = 260u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso depth_pf sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.stencil_pf = 253u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso stencil_pf sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; garnet_render_pso_set_color(&mod, 0u, 80u, 0x7u, 1u, 4u, 5u, 0u, 1u, 5u, 0u); garnet_render_pso_key_finalize(&mod);
    CHECK("rpso write_mask sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; garnet_render_pso_set_color(&mod, 0u, 80u, 0xFu, 1u, 1u, 5u, 0u, 1u, 5u, 0u); garnet_render_pso_key_finalize(&mod);
    CHECK("rpso blend factor sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.attrs[0].offset = 16u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso vattr sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);
    mod = base; mod.layouts[0].stride = 64u; garnet_render_pso_key_finalize(&mod);
    CHECK("rpso vlayout sensitive", garnet_render_pso_cache_get(c, &mod) == NULL);

    // Hash-collision safety: distinct keys forced to identical hash must never false-hit.
    mod = base; mod.sample_count = 8u; mod.hash = base.hash;
    CHECK("rpso hash collision rejected by exact compare", garnet_render_pso_cache_get(c, &mod) == NULL);

    // Disabled blend normalizes blend factors so irrelevant blend factor fields do not miss.
    garnet_render_pso_key_t nb1 = base, nb2 = base;
    garnet_render_pso_set_color(&nb1, 0u, 80u, 0xFu, 0u, 1u, 2u, 3u, 4u, 5u, 6u);
    garnet_render_pso_set_color(&nb2, 0u, 80u, 0xFu, 0u, 9u, 8u, 7u, 6u, 5u, 4u);
    garnet_render_pso_key_finalize(&nb1);
    garnet_render_pso_key_finalize(&nb2);
    garnet_render_pso_cache_put(c, &nb1, (void *)(uintptr_t)0xB002u, &evicted);
    CHECK("rpso disabled blend normalizes factors",
          garnet_render_pso_cache_get(c, &nb2) == (void *)(uintptr_t)0xB002u);

    // Overwrite same key returns displaced handle for safe release outside lock.
    garnet_render_pso_cache_put(c, &base, (void *)(uintptr_t)0xA002u, &evicted);
    CHECK("rpso overwrite returns old handle",
          evicted == (void *)(uintptr_t)0xA001u &&
          garnet_render_pso_cache_get(c, &base) == (void *)(uintptr_t)0xA002u);

    // Fill cache beyond GARNET_RPSO_CACHE_CAP and verify LRU eviction.
    memset(c, 0, sizeof *c);
    for (uint32_t i = 0; i < GARNET_RPSO_CACHE_CAP; i++) {
        garnet_render_pso_key_t k;
        rpso_make_base_key(&k, i + 100u);
        garnet_render_pso_cache_put(c, &k, (void *)(uintptr_t)(0x10000u + i), &evicted);
        CHECK("rpso fill no premature eviction", evicted == NULL);
    }
    // Touch entry 0 so entry 1 becomes the LRU victim.
    garnet_render_pso_key_t k0, k1, kNew;
    rpso_make_base_key(&k0, 100u);
    rpso_make_base_key(&k1, 101u);
    rpso_make_base_key(&kNew, 999u);
    CHECK("rpso touch entry 0 hits", garnet_render_pso_cache_get(c, &k0) == (void *)(uintptr_t)0x10000u);
    garnet_render_pso_cache_put(c, &kNew, (void *)(uintptr_t)0x20000u, &evicted);
    CHECK("rpso evicts LRU victim entry 1 and keeps touched entry 0",
          evicted == (void *)(uintptr_t)0x10001u &&
          garnet_render_pso_cache_get(c, &k1) == NULL &&
          garnet_render_pso_cache_get(c, &k0) == (void *)(uintptr_t)0x10000u &&
          garnet_render_pso_cache_get(c, &kNew) == (void *)(uintptr_t)0x20000u);

    // Set-0 dirty-mask and push-constant dedupe helpers in garnet_drawcache.h.
    CHECK("dc v4 set0 skips when only BDA-only slot changed",
          rdna4dc_v4_set0_needs_bind(1, 0x10u, 0x10u, GARNET_DRAW_DIRTY_VSTAGE,
                                     (1u << 2), 0u, (1u << 0), (1u << 1), 0) == 0);
    CHECK("dc v4 set0 binds when set0 slot changed or layout/pipe/pass dirty",
          rdna4dc_v4_set0_needs_bind(1, 0x10u, 0x10u, GARNET_DRAW_DIRTY_VSTAGE,
                                     (1u << 0), 0u, (1u << 0), (1u << 1), 0) == 1 &&
          rdna4dc_v4_set0_needs_bind(1, 0x10u, 0x20u, 0u, 0u, 0u, (1u << 0), 0u, 0) == 1 &&
          rdna4dc_v4_set0_needs_bind(1, 0x10u, 0x10u, GARNET_DRAW_DIRTY_PIPE, 0u, 0u, (1u << 0), 0u, 0) == 1 &&
          rdna4dc_v4_set0_needs_bind(1, 0x10u, 0x10u, GARNET_DRAW_DIRTY_PASS, 0u, 0u, 0u, 0u, 1) == 1);
    const uint8_t pb1[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    const uint8_t pb2[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,99 };
    CHECK("dc push_same matches identical and rejects diffs",
          rdna4dc_push_same(1, 0x10u, 0x10u, 3u, 3u, 0u, 0u, 16u, 16u, pb1, pb1) == 1 &&
          rdna4dc_push_same(0, 0x10u, 0x10u, 3u, 3u, 0u, 0u, 16u, 16u, pb1, pb1) == 0 &&
          rdna4dc_push_same(1, 0x10u, 0x11u, 3u, 3u, 0u, 0u, 16u, 16u, pb1, pb1) == 0 &&
          rdna4dc_push_same(1, 0x10u, 0x10u, 3u, 3u, 0u, 0u, 16u, 16u, pb1, pb2) == 0);
    free(c);
}

typedef struct {
    garnet_xlate_inflight_t *tbl;
    const char *sha;
    int role;
    char err[GARNET_XLATE_ERR_MAX];
} xlate_follower_arg_t;

static void *xlate_follower_worker(void *opaque) {
    xlate_follower_arg_t *a = (xlate_follower_arg_t *)opaque;
    uint32_t slot = UINT32_MAX;
    a->role = garnet_xlate_inflight_begin(a->tbl, 'S', a->sha, a->err, sizeof a->err, &slot);
    if (a->role == GARNET_XLATE_LEADER) {
        garnet_xlate_inflight_finish(a->tbl, slot, 1, NULL);
    }
    return NULL;
}

static void suite_xlate_inflight(void) {
    garnet_xlate_inflight_t tbl;
    garnet_xlate_inflight_init(&tbl);
    const char *shaA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char *shaBad = "short";
    uint32_t slot = UINT32_MAX, slotR = UINT32_MAX;
    char err[GARNET_XLATE_ERR_MAX];

    // Invalid/short key bypasses cleanly.
    CHECK("inflight short key bypass",
          garnet_xlate_inflight_begin(&tbl, 'S', shaBad, err, sizeof err, &slot) == GARNET_XLATE_BYPASS);

    // Stage ('S') and render ('R') keys with identical SHA do not coalesce.
    CHECK("inflight S and R tags isolated",
          garnet_xlate_inflight_begin(&tbl, 'S', shaA, err, sizeof err, &slot) == GARNET_XLATE_LEADER &&
          garnet_xlate_inflight_begin(&tbl, 'R', shaA, err, sizeof err, &slotR) == GARNET_XLATE_LEADER &&
          slot != slotR);
    garnet_xlate_inflight_finish(&tbl, slot, 1, NULL);
    garnet_xlate_inflight_finish(&tbl, slotR, 1, NULL);

    // Fill all 64 slots -> 65th fails open as GARNET_XLATE_BYPASS (no deadlock).
    uint32_t held[GARNET_XLATE_INFLIGHT_CAP];
    char shas[GARNET_XLATE_INFLIGHT_CAP + 1u][65];
    for (uint32_t i = 0; i <= GARNET_XLATE_INFLIGHT_CAP; i++) {
        memset(shas[i], '0', 64u);
        shas[i][0] = (char)('a' + (i / 16u));
        shas[i][1] = (char)('a' + (i % 16u));
        shas[i][64] = '\0';
    }
    int allLeaders = 1;
    for (uint32_t i = 0; i < GARNET_XLATE_INFLIGHT_CAP; i++) {
        if (garnet_xlate_inflight_begin(&tbl, 'S', shas[i], err, sizeof err, &held[i]) != GARNET_XLATE_LEADER)
            allLeaders = 0;
    }
    uint32_t overflowSlot = UINT32_MAX;
    CHECK("inflight 64 active leaders + 65th bypass",
          allLeaders &&
          garnet_xlate_inflight_begin(&tbl, 'S', shas[GARNET_XLATE_INFLIGHT_CAP], err, sizeof err, &overflowSlot) == GARNET_XLATE_BYPASS);
    for (uint32_t i = 0; i < GARNET_XLATE_INFLIGHT_CAP; i++)
        garnet_xlate_inflight_finish(&tbl, held[i], 1, NULL);

    // Deterministic multi-threaded coalescing: 1 leader + 7 concurrent followers (both OK and FAIL).
    for (int mode = 0; mode < 2; mode++) {
        uint32_t lslot = UINT32_MAX;
        CHECK("inflight wave leader acquired",
              garnet_xlate_inflight_begin(&tbl, 'S', shaA, err, sizeof err, &lslot) == GARNET_XLATE_LEADER);
        pthread_t th[7];
        xlate_follower_arg_t args[7];
        for (int i = 0; i < 7; i++) {
            args[i] = (xlate_follower_arg_t){ &tbl, shaA, -1, "" };
            pthread_create(&th[i], NULL, xlate_follower_worker, &args[i]);
        }
        // Wait until all 7 followers have registered on the leader's slot.
        for (;;) {
            pthread_mutex_lock(&tbl.mu);
            const uint32_t w = tbl.slots[lslot].waiters;
            pthread_mutex_unlock(&tbl.mu);
            if (w == 7u) break;
            sched_yield();
        }
        garnet_xlate_inflight_finish(&tbl, lslot, mode == 0 ? 1 : 0,
                                     mode == 0 ? NULL : "synthetic translate fail");
        for (int i = 0; i < 7; i++) pthread_join(th[i], NULL);
        int followersOk = 0, followersFail = 0, errMatch = 1;
        for (int i = 0; i < 7; i++) {
            if (args[i].role == GARNET_XLATE_FOLLOWER_OK) followersOk++;
            else if (args[i].role == GARNET_XLATE_FOLLOWER_FAIL) {
                followersFail++;
                if (strcmp(args[i].err, "synthetic translate fail") != 0) errMatch = 0;
            }
        }
        if (mode == 0) {
            CHECK("inflight 7 followers coalesce on leader success", followersOk == 7 && followersFail == 0);
        } else {
            CHECK("inflight 7 followers receive leader error", followersFail == 7 && followersOk == 0 && errMatch);
        }
    }

    // Verify all slots reclaimed cleanly after waves.
    int anyActive = 0;
    for (uint32_t i = 0; i < GARNET_XLATE_INFLIGHT_CAP; i++)
        if (tbl.slots[i].active) anyActive = 1;
    CHECK("inflight all slots reclaimed after drain", !anyActive);
    garnet_xlate_inflight_destroy(&tbl);
}

static void suite_t1_cache_controls(void) {
    CHECK("fsync ok on success and sandbox denials",
          rdna4pc_fsync_ok(0, 0) == 1 &&
          rdna4pc_fsync_ok(-1, EPERM) == 1 &&
          rdna4pc_fsync_ok(-1, EACCES) == 1 &&
          rdna4pc_fsync_ok(-1, ENOTSUP) == 1 &&
          rdna4pc_fsync_ok(-1, EIO) == 0 &&
          rdna4pc_fsync_ok(-1, ENOSPC) == 0);

    CHECK("disk cache disable env parsing",
          rdna4pc_disk_cache_disabled(NULL) == 0 &&
          rdna4pc_disk_cache_disabled("") == 0 &&
          rdna4pc_disk_cache_disabled("0") == 0 &&
          rdna4pc_disk_cache_disabled("1") == 1 &&
          rdna4pc_disk_cache_disabled("10") == 0);

    rdna4pc_async_save_t save = {0};
    CHECK("async save schedules first and coalesces duplicates",
          rdna4pc_async_save_try_schedule(&save) == 1 &&
          rdna4pc_async_save_try_schedule(&save) == 0 &&
          rdna4pc_async_save_try_schedule(&save) == 0 &&
          atomic_load(&save.scheduled) == 1u &&
          atomic_load(&save.coalesced) == 2u);
    rdna4pc_async_save_begin_drain(&save);
    CHECK("async save accepts new schedule once drain starts",
          rdna4pc_async_save_try_schedule(&save) == 1 &&
          atomic_load(&save.scheduled) == 2u);

    rdna4t_pipe_fb_t fb = {0};
    rdna4t_pipe_fb_snap_t snap;
    rdna4t_pipe_fb_take(&fb, &snap);
    char buf[256];
    CHECK("pipe feedback empty formats zero",
          snap.valid == 0u && rdna4t_pipe_fb_fmt("gfx", &snap, buf, sizeof buf) == 0);

    CHECK("pipe feedback invalid flags ignored",
          rdna4t_pipe_fb_record(&fb, 0u, 100ull, 50ull) == -1);
    CHECK("pipe feedback records exact hit and miss",
          rdna4t_pipe_fb_record(&fb, RDNA4T_FB_VALID_BIT | RDNA4T_FB_CACHE_HIT_BIT, 200000ull, 150000ull) == 1 &&
          rdna4t_pipe_fb_record(&fb, RDNA4T_FB_VALID_BIT | RDNA4T_FB_BASE_ACCEL_BIT, 12500000ull, 12000000ull) == 0);
    rdna4t_pipe_fb_take(&fb, &snap);
    CHECK("pipe feedback aggregates hits misses and ns",
          snap.valid == 2u && snap.hits == 1u && snap.misses == 1u && snap.base_hits == 1u &&
          snap.pipe_ns == 12700000ull && snap.stage_ns == 12150000ull &&
          rdna4t_pipe_fb_fmt("gfx", &snap, buf, sizeof buf) > 0 &&
          strstr(buf, "hit=1") != NULL && strstr(buf, "miss=1") != NULL);
    rdna4t_pipe_fb_take(&fb, &snap);
    CHECK("pipe feedback drained after take", snap.valid == 0u);
}

typedef struct {
    garnet_xlate_pool_t *pool;
    _Atomic int *counter;
    _Atomic int *order_pos;
    int *order_out;
    int id;
    int nest;
} xlate_pool_job_t;

static void *xlate_pool_nested_leaf(void *arg) {
    _Atomic int *c = (_Atomic int *)arg;
    atomic_fetch_add_explicit(c, 10, memory_order_acq_rel);
    return NULL;
}

static void *xlate_pool_job_fn(void *arg) {
    xlate_pool_job_t *j = (xlate_pool_job_t *)arg;
    atomic_fetch_add_explicit(j->counter, 1, memory_order_acq_rel);
    if (j->order_out && j->order_pos) {
        int pos = atomic_fetch_add_explicit(j->order_pos, 1, memory_order_acq_rel);
        j->order_out[pos] = j->id;
    }
    if (j->nest) {
        (void)garnet_xlate_pool_run(j->pool, xlate_pool_nested_leaf, j->counter);
    }
    return NULL;
}

typedef struct {
    garnet_xlate_pool_t *pool;
    _Atomic int *counter;
    int count;
} xlate_pool_caller_t;

static void *xlate_pool_caller_thread(void *arg) {
    xlate_pool_caller_t *c = (xlate_pool_caller_t *)arg;
    for (int i = 0; i < c->count; i++) {
        xlate_pool_job_t job = { c->pool, c->counter, NULL, NULL, i, (i == 0) };
        (void)garnet_xlate_pool_run(c->pool, xlate_pool_job_fn, &job);
    }
    return NULL;
}

static void suite_xlate_pool(void) {
    CHECK("xlate pool worker count clamping",
          garnet_xlate_pool_worker_count(0) == 1u &&
          garnet_xlate_pool_worker_count(1) == 1u &&
          garnet_xlate_pool_worker_count(4) == 4u &&
          garnet_xlate_pool_worker_count(6) == 6u &&
          garnet_xlate_pool_worker_count(32) == 6u);

    garnet_xlate_pool_t pool;
    CHECK("xlate pool init lazy zero workers",
          garnet_xlate_pool_init(&pool, 3u, 2u * 1024u * 1024u) == 0 &&
          pool.spawned == 0u && pool.max_workers == 3u);

    _Atomic int counter = 0;
    pthread_t callers[4];
    xlate_pool_caller_t cargs[4];
    for (int i = 0; i < 4; i++) {
        cargs[i] = (xlate_pool_caller_t){ &pool, &counter, 8 };
        pthread_create(&callers[i], NULL, xlate_pool_caller_thread, &cargs[i]);
    }
    for (int i = 0; i < 4; i++) pthread_join(callers[i], NULL);
    // 4 callers * 8 jobs = 32 + 4 nested leaf jobs * 10 = 72
    CHECK("xlate pool concurrent execution and nested inline call",
          atomic_load(&counter) == 72 && pool.spawned >= 1u && pool.spawned <= 3u);

    garnet_xlate_pool_shutdown(&pool);
    CHECK("xlate pool shutdown rejects new work",
          pool.spawned == 0u && garnet_xlate_pool_run(&pool, xlate_pool_nested_leaf, &counter) != 0);
}

static void suite_xlate_v4_helpers(void) {
    const char *plain = "{\"abi_version\":4,\"stages\":[{\"entry\":\"main0\"}]}";
    const char *with_vft = "{\"abi_version\":4,\"visible_function_tables\":[{}]}";
    const char *with_rt = "{\"abi_version\":4,\"acceleration_structures\":[{}]}";
    CHECK("v4 meta json bypass skips plain bind_plan",
          rdna4x_v4_meta_needs_json_dict(NULL, 0u) == 0 &&
          rdna4x_v4_meta_needs_json_dict(plain, strlen(plain)) == 0 &&
          rdna4x_v4_meta_needs_json_dict(with_vft, strlen(with_vft)) == 1 &&
          rdna4x_v4_meta_needs_json_dict(with_rt, strlen(with_rt)) == 1);

    rdna4x_v4_xlib lib;
    memset(&lib, 0, sizeof lib);
    CHECK("v4 module handles absent when symbols null", rdna4x_v4_has_module_handles(&lib) == 0);
    *(void **)&lib.module_create = (void *)(uintptr_t)1;
    *(void **)&lib.module_destroy = (void *)(uintptr_t)1;
    *(void **)&lib.translate_stage_modules = (void *)(uintptr_t)1;
    CHECK("v4 module handles partial symbols stay disabled", rdna4x_v4_has_module_handles(&lib) == 0);
    *(void **)&lib.translate_render_modules = (void *)(uintptr_t)1;
    CHECK("v4 module handles active when all symbols loaded", rdna4x_v4_has_module_handles(&lib) == 1);
}

typedef struct {
    uint32_t destroyed;
    uint32_t last_kind;
    uintptr_t last_handle;
    uintptr_t last_aux;
} gpl_retire_log_t;

static void gpl_test_destroy_cb(uint32_t kind, uintptr_t handle, uintptr_t aux_handle, void *ctx) {
    gpl_retire_log_t *log = (gpl_retire_log_t *)ctx;
    log->destroyed++;
    log->last_kind = kind;
    log->last_handle = handle;
    log->last_aux = aux_handle;
}

static void suite_gpl_cache(void) {
    CHECK("gpl disabled env kill-switch",
          garnet_gpl_disabled_env(NULL) == 0 &&
          garnet_gpl_disabled_env("1") == 0 &&
          garnet_gpl_disabled_env("0") == 1);

    CHECK("gpl eligibility includes binary archive pipelines",
          garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 0, 1, 0) == 1 &&
          garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 0, 1, 1) == 0 &&
          garnet_gpl_eligible(1, 0, 0, 0, 0, 0, 0, 0, 0) == 0);

    garnet_gpl_cache_t *c = (garnet_gpl_cache_t *)calloc(1u, sizeof(*c));
    assert(c != NULL);
    garnet_gpl_cache_init(c);

    // Canonical render pass key uniqueness and ref-counted LRU eviction.
    garnet_gpl_rp_key_t rpKey;
    memset(&rpKey, 0, sizeof rpKey);
    rpKey.color_count = 1u;
    rpKey.color_vk_fmt[0] = 44u;
    rpKey.samples = 1u;
    uint64_t rpId1 = 0u, rpIdHit = 0u;
    CHECK("gpl rp miss then put then hit",
          garnet_gpl_rp_get(c, &rpKey, &rpId1) == 0u &&
          garnet_gpl_rp_put(c, &rpKey, (uintptr_t)0x1001u, 10u, &rpId1) == 1 &&
          garnet_gpl_rp_get(c, &rpKey, &rpIdHit) == (uintptr_t)0x1001u &&
          rpIdHit == rpId1 && c->hits_rp == 1u && c->misses_rp == 1u);

    // Fill all RP slots pinned -> next insert fails closed; release slot 0 -> evicts to retire ring.
    for (uint32_t i = 1u; i < GARNET_GPL_RP_CAP; i++) {
        garnet_gpl_rp_key_t k = rpKey;
        k.color_vk_fmt[0] = 100u + i;
        uint64_t id = 0u;
        assert(garnet_gpl_rp_put(c, &k, (uintptr_t)(0x2000u + i), 10u, &id) == 1);
    }
    garnet_gpl_rp_key_t overflowKey = rpKey;
    overflowKey.color_vk_fmt[0] = 999u;
    uint64_t ovId = 0u;
    CHECK("gpl rp refuses eviction while all entries pinned",
          garnet_gpl_rp_put(c, &overflowKey, (uintptr_t)0x9999u, 20u, &ovId) == 0);

    // Release 0x1001 twice (put ref + get ref) so refs == 0.
    garnet_gpl_rp_release(c, (uintptr_t)0x1001u);
    garnet_gpl_rp_release(c, (uintptr_t)0x1001u);
    CHECK("gpl rp evicts unpinned entry into deferred retire ring",
          garnet_gpl_rp_put(c, &overflowKey, (uintptr_t)0x9999u, 25u, &ovId) == 1 &&
          c->evictions == 1u && c->retired_count == 1u);

    gpl_retire_log_t rlog = {0};
    CHECK("gpl retire ring holds handle until completed_epoch >= retire_epoch",
          garnet_gpl_cache_drain_retired(c, 24u, gpl_test_destroy_cb, &rlog) == 0u &&
          rlog.destroyed == 0u && c->retired_count == 1u);
    CHECK("gpl retire ring destroys handle once epoch completes",
          garnet_gpl_cache_drain_retired(c, 25u, gpl_test_destroy_cb, &rlog) == 1u &&
          rlog.destroyed == 1u && rlog.last_kind == GARNET_GPL_HANDLE_RENDER_PASS &&
          rlog.last_handle == (uintptr_t)0x1001u && c->retired_count == 0u);

    // Canonical pipeline layout + paired set0 DSL.
    garnet_gpl_layout_key_t lk;
    memset(&lk, 0, sizeof lk);
    lk.nset0 = 1u;
    lk.set0[0] = (garnet_gpl_set0_sig_t){ 0u, 7u, 1u, 0x11u };
    lk.push_range_size = 64u;
    lk.uses_push_desc = 1u;
    lk.is_gfx = 1u;
    uint64_t lid = 0u, lidHit = 0u;
    uintptr_t dslHit = 0u;
    CHECK("gpl layout put and hit returns paired set0 dsl",
          garnet_gpl_layout_put(c, &lk, (uintptr_t)0x3001u, (uintptr_t)0x4001u, 30u, &lid) == 1 &&
          garnet_gpl_layout_get(c, &lk, &dslHit, &lidHit) == (uintptr_t)0x3001u &&
          dslHit == (uintptr_t)0x4001u && lidHit == lid);

    // FS, VS, FO library keys isolate layout_id and rp_id.
    garnet_gpl_fs_key_t fsk;
    memset(&fsk, 0, sizeof fsk);
    memcpy(fsk.fsha, "abcdef", 6u);
    memcpy(fsk.entry, "frag0", 5u);
    fsk.layout_id = lid;
    fsk.rp_id = rpId1;
    fsk.samples = 1u;
    garnet_gpl_fs_key_t fsk2 = fsk;
    fsk2.rp_id = ovId;
    CHECK("gpl fs lib cache keys isolate render pass id",
          garnet_gpl_fs_put(c, &fsk, (uintptr_t)0x5001u, 30u) == 1 &&
          garnet_gpl_fs_get(c, &fsk) == (uintptr_t)0x5001u &&
          garnet_gpl_fs_get(c, &fsk2) == 0u);

    garnet_gpl_vs_key_t vsk;
    memset(&vsk, 0, sizeof vsk);
    memcpy(vsk.vsha, "123456", 6u);
    vsk.layout_id = lid;
    vsk.rp_id = rpId1;
    CHECK("gpl vs lib put and hit",
          garnet_gpl_vs_put(c, &vsk, (uintptr_t)0x6001u, 30u) == 1 &&
          garnet_gpl_vs_get(c, &vsk) == (uintptr_t)0x6001u);

    garnet_gpl_fo_key_t fok;
    memset(&fok, 0, sizeof fok);
    fok.cba_hash = 0x12345678ULL;
    fok.rp_id = rpId1;
    fok.na = 1u;
    fok.samples = 1u;
    CHECK("gpl fo lib put and hit",
          garnet_gpl_fo_put(c, &fok, (uintptr_t)0x7001u, 30u) == 1 &&
          garnet_gpl_fo_get(c, &fok) == (uintptr_t)0x7001u);

    free(c);
}

typedef struct {
    _Atomic int retains;
    _Atomic int releases;
} msl_ref_stats_t;

static void msl_test_retain(uintptr_t handle, void *ctx) {
    (void)handle;
    msl_ref_stats_t *st = (msl_ref_stats_t *)ctx;
    atomic_fetch_add_explicit(&st->retains, 1, memory_order_relaxed);
}

static void msl_test_release(uintptr_t handle, void *ctx) {
    (void)handle;
    msl_ref_stats_t *st = (msl_ref_stats_t *)ctx;
    atomic_fetch_add_explicit(&st->releases, 1, memory_order_relaxed);
}

typedef struct {
    garnet_msl_cache_t *cache;
    const char *key;
    garnet_msl_acquire_t status;
    uintptr_t handle;
    _Atomic int *entered;
} msl_follower_arg_t;

static void *msl_follower_thread(void *arg) {
    msl_follower_arg_t *a = (msl_follower_arg_t *)arg;
    atomic_fetch_add_explicit(a->entered, 1, memory_order_release);
    a->status = garnet_msl_cache_acquire(a->cache, a->key, &a->handle);
    return NULL;
}

static void suite_msl_cache(void) {
    const char *src = "kernel void k(device float *a [[buffer(0)]]) { a[0] = 1.0f; }";
    garnet_msl_options_t base;
    memset(&base, 0, sizeof base);
    base.language_version = 0x30001u;
    base.fast_math_enabled = 1u;
    base.os_version = "25A354";
    base.arch_tag = "x86_64";
    base.device_tag = "reg:42";

    garnet_msl_macro_t m1[2] = { { "B", "2" }, { "A", "1" } };
    garnet_msl_macro_t m2[2] = { { "A", "1" }, { "B", "2" } };
    garnet_msl_macro_t m3[2] = { { "A", "9" }, { "B", "2" } };
    char k1[65], k2[65], k3[65], kOpt[65];

    CHECK("msl key deterministic and macro-order invariant",
          garnet_msl_compute_key(src, strlen(src), &base, m1, 2u, k1) &&
          garnet_msl_compute_key(src, strlen(src), &base, m2, 2u, k2) &&
          strcmp(k1, k2) == 0 &&
          garnet_msl_compute_key(src, strlen(src), &base, m3, 2u, k3) &&
          strcmp(k1, k3) != 0);

    // Every behavior-affecting option field must perturb the cache key.
    garnet_msl_options_t mod = base;
    mod.fast_math_enabled = 0u;
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to fast_math_enabled", strcmp(k1, kOpt) != 0);

    mod = base; mod.preserve_invariance = 1u;
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to preserve_invariance", strcmp(k1, kOpt) != 0);

    mod = base; mod.optimization_level = 1u;
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to optimization_level", strcmp(k1, kOpt) != 0);

    mod = base; mod.os_version = "25B100";
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to os_version", strcmp(k1, kOpt) != 0);

    mod = base; mod.arch_tag = "arm64";
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to arch_tag", strcmp(k1, kOpt) != 0);

    mod = base; mod.max_total_threads_per_threadgroup = 512u;
    garnet_msl_compute_key(src, strlen(src), &mod, m1, 2u, kOpt);
    CHECK("msl key sensitive to max_total_threads_per_threadgroup", strcmp(k1, kOpt) != 0);

    // Bounded in-memory LRU eviction + refcount balance + leader/follower coalescing.
    msl_ref_stats_t refs = {0};
    garnet_msl_cache_t cache;
    CHECK("msl cache init cap 2", garnet_msl_cache_init(&cache, 2u, msl_test_retain, msl_test_release, &refs) == 1);

    uintptr_t h = 0u;
    CHECK("msl acquire k1 leader", garnet_msl_cache_acquire(&cache, k1, &h) == GARNET_MSL_ACQUIRE_COMPILE_LEADER);

    // Launch 4 concurrent followers while k1 is in-flight.
    pthread_t fth[4];
    msl_follower_arg_t fargs[4];
    _Atomic int entered = 0;
    for (int i = 0; i < 4; i++) {
        fargs[i] = (msl_follower_arg_t){ &cache, k1, GARNET_MSL_ACQUIRE_FAILED, 0u, &entered };
        pthread_create(&fth[i], NULL, msl_follower_thread, &fargs[i]);
    }
    while (atomic_load_explicit(&entered, memory_order_acquire) < 4) sched_yield();
    // Brief yield to let followers enter pthread_cond_wait before leader completes.
    for (int i = 0; i < 64; i++) sched_yield();
    garnet_msl_cache_complete(&cache, k1, (uintptr_t)0xAA01u, 1);
    for (int i = 0; i < 4; i++) pthread_join(fth[i], NULL);

    int allCoalescedHit = 1;
    for (int i = 0; i < 4; i++) {
        if (fargs[i].status != GARNET_MSL_ACQUIRE_HIT || fargs[i].handle != (uintptr_t)0xAA01u)
            allCoalescedHit = 0;
        if (fargs[i].handle) msl_test_release(fargs[i].handle, &refs);
    }
    CHECK("msl 4 followers coalesce on leader compile", allCoalescedHit && cache.hits == 4u);

    // Insert k3 and kOpt into capacity-2 LRU -> k1 evicted when k3 touched after k1.
    CHECK("msl insert k3", garnet_msl_cache_acquire(&cache, k3, &h) == GARNET_MSL_ACQUIRE_COMPILE_LEADER);
    garnet_msl_cache_complete(&cache, k3, (uintptr_t)0xAA02u, 1);
    CHECK("msl insert kOpt evicts oldest",
          garnet_msl_cache_acquire(&cache, kOpt, &h) == GARNET_MSL_ACQUIRE_COMPILE_LEADER &&
          cache.evictions == 1u);
    garnet_msl_cache_complete(&cache, kOpt, (uintptr_t)0xAA03u, 1);
    CHECK("msl evicted k1 misses again", garnet_msl_cache_acquire(&cache, k1, &h) == GARNET_MSL_ACQUIRE_COMPILE_LEADER);
    garnet_msl_cache_complete(&cache, k1, 0u, 0); // failure clears in-flight slot

    garnet_msl_cache_destroy(&cache);
    CHECK("msl retain/release balanced on destroy",
          atomic_load(&refs.retains) == atomic_load(&refs.releases));

    // Disk cache path validation, round-trip, and O_NOFOLLOW symlink rejection.
    char dir[1024];
    CHECK("msl disk cache disable env and path validation",
          garnet_msl_disk_cache_disabled("1") == 1 &&
          garnet_msl_disk_cache_disabled("0") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "/tmp", "25A354") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "/private/tmp/x", "25A354") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "/var/tmp/x", "25A354") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "relative/cache", "25A354") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "/Users/test/../etc", "25A354") == 0 &&
          garnet_msl_disk_dir(dir, sizeof dir, "/Users/test/Library/Caches", "25A354") == 1);

    const char *tmpRoot = getenv("TMPDIR");
    if (!tmpRoot || tmpRoot[0] != '/' || strncmp(tmpRoot, "/tmp", 4) == 0)
        tmpRoot = ".";
    char tmpl[512];
    if (tmpRoot[0] == '/') {
        snprintf(tmpl, sizeof tmpl, "%s/garnet-msl-test-XXXXXX", tmpRoot);
        char *td = mkdtemp(tmpl);
        if (td) {
            const uint8_t sample[] = { 'M', 'T', 'L', 'B', 1, 2, 3, 4 };
            uint8_t *rd = NULL;
            size_t rdlen = 0u;
            char cdir[1024];
            CHECK("msl disk write and read round-trip",
                  garnet_msl_disk_write_entry(td, "25A354", k1, sample, sizeof sample) == 1 &&
                  garnet_msl_disk_dir(cdir, sizeof cdir, td, "25A354") == 1 &&
                  garnet_msl_disk_read_entry(cdir, k1, &rd, &rdlen, 1024u) == 1 &&
                  rdlen == sizeof sample && memcmp(rd, sample, sizeof sample) == 0);
            free(rd);

            // Symlink entry must be rejected by O_NOFOLLOW.
            char target[1200], linkp[1200];
            snprintf(target, sizeof target, "%s/%s.metallib", cdir, k1);
            snprintf(linkp, sizeof linkp, "%s/%s.metallib", cdir, k3);
            if (symlink(target, linkp) == 0) {
                uint8_t *symRd = NULL;
                size_t symLen = 0u;
                CHECK("msl disk read rejects symlink via O_NOFOLLOW",
                      garnet_msl_disk_read_entry(cdir, k3, &symRd, &symLen, 1024u) == 0 && symRd == NULL);
                (void)unlink(linkp);
            }
            (void)unlink(target);
            (void)rmdir(cdir);
            char parent[1200];
            snprintf(parent, sizeof parent, "%s/org.garnet.msl-air", td);
            (void)rmdir(parent);
            (void)rmdir(td);
        }
    }
}

static void suite_async_pso_and_killswitches(void) {
    // Default is strictly synchronous exact rendering.
    CHECK("async pso off by default",
          garnet_async_pso_enabled(0, 0, 0, 0, 0, 0, NULL) == 0 &&
          garnet_async_pso_enabled(0, 0, 0, 0, 0, 0, "") == 0 &&
          garnet_async_pso_enabled(0, 0, 0, 0, 0, 0, "0") == 0);

    // Opt-in graphics-only when GARNET_APP_ASYNC_PSO=1; compute/CoreML/MPS NEVER intercepted.
    CHECK("async pso opt-in graphics-only and compute-sync invariant",
          garnet_async_pso_enabled(0, 0, 0, 0, 0, 0, "1") == 1 &&
          garnet_async_pso_enabled(0, 1, 0, 0, 0, 0, "1") == 0 &&
          garnet_async_pso_enabled(1, 0, 0, 0, 0, 0, "1") == 0 &&
          garnet_async_pso_enabled(0, 0, 1, 0, 0, 0, "1") == 0 &&
          garnet_async_pso_enabled(0, 0, 0, 1, 0, 0, "1") == 0 &&
          garnet_async_pso_enabled(0, 0, 0, 0, 1, 0, "1") == 0 &&
          garnet_async_pso_enabled(0, 0, 0, 0, 0, 1, "1") == 0);

    // Probe classification.
    CHECK("vk probe classify hit compile_required error",
          garnet_vk_probe_classify(0) == GARNET_PROBE_HIT &&
          garnet_vk_probe_classify(GARNET_VK_PIPELINE_COMPILE_REQUIRED) == GARNET_PROBE_COMPILE_REQUIRED &&
          garnet_vk_probe_classify(-1) == GARNET_PROBE_ERROR);

    // Atomic state machine transitions.
    garnet_async_pso_t st;
    garnet_async_pso_init_sync(&st);
    CHECK("async pso sync state",
          garnet_async_pso_state(&st) == GARNET_ASYNC_PSO_SYNC &&
          garnet_async_pso_should_skip_draw(&st) == 0 &&
          garnet_async_pso_load_real(&st) == 0u);

    garnet_async_pso_init_pending(&st);
    CHECK("async pso pending skips draws until ready",
          garnet_async_pso_state(&st) == GARNET_ASYNC_PSO_PENDING &&
          garnet_async_pso_should_skip_draw(&st) == 1 &&
          garnet_async_pso_load_real(&st) == 0u);

    CHECK("async pso publish ready once and expose real ptr",
          garnet_async_pso_publish_ready(&st, (uintptr_t)0xBEEFu) == 1 &&
          garnet_async_pso_publish_ready(&st, (uintptr_t)0xCAFEu) == 0 &&
          garnet_async_pso_state(&st) == GARNET_ASYNC_PSO_READY &&
          garnet_async_pso_should_skip_draw(&st) == 0 &&
          garnet_async_pso_load_real(&st) == (uintptr_t)0xBEEFu);

    garnet_async_pso_t stFail;
    garnet_async_pso_init_pending(&stFail);
    garnet_async_pso_mark_failed(&stFail);
    CHECK("async pso failed state stays skipped",
          garnet_async_pso_state(&stFail) == GARNET_ASYNC_PSO_FAILED &&
          garnet_async_pso_should_skip_draw(&stFail) == 1 &&
          garnet_async_pso_load_real(&stFail) == 0u);

    // All four kill-switches verified.
    CHECK("all four cold-cache kill-switches",
          garnet_async_prewarm_disabled_env("0") == 1 &&
          garnet_async_prewarm_disabled_env("1") == 0 &&
          garnet_gpl_disabled_env("0") == 1 &&
          rdna4pc_disk_cache_disabled("1") == 1 &&
          garnet_app_async_pso_disabled_env("0") == 1 &&
          garnet_app_async_pso_disabled_env("1") == 0);
}

int main(void) {
    suite_query_caps();
    suite_t1();
    suite_async_compute();
    suite_cblog();
    suite_drawcache();
    suite_queue_pipe();
    suite_hotswap();
    suite_devcaps();
    suite_res_complete();
    suite_seg_barrier();
    suite_managed_dualcopy();
    suite_render_pso_cache();
    suite_xlate_inflight();
    suite_t1_cache_controls();
    suite_xlate_pool();
    suite_xlate_v4_helpers();
    suite_gpl_cache();
    suite_msl_cache();
    suite_async_pso_and_killswitches();
    printf("test-host-runtime: %s (%u checks, %u failed)\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails);
    return g_fails != 0;
}
