#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "../../common/garnet_demo_common.h"
#include "../gi_nrc_common_pure.h"

static void test_hash_grid_collision_eviction_and_ema(void) {
    GiHashCache cache;
    assert(gi_cache_init(&cache, 64u, 0.25f)); // tiny 64-entry table to force collisions + evictions

    // Insert 200 distinct spatial cells across frames -> verify collisions & evictions trigger cleanly.
    for (uint32_t i = 0u; i < 200u; ++i) {
        GDemoVec3 p = gdemo_v3((float)(i % 10u) * 0.3f, (float)((i / 10u) % 10u) * 0.3f, (float)(i / 100u) * 0.3f);
        GDemoVec3 n = gdemo_v3(0.0f, 1.0f, 0.0f);
        gi_cache_update(&cache, p, n, gdemo_v3(1.0f, 0.5f, 0.25f), i / 5u);
    }
    uint64_t cols = cache.collision_count;
    uint64_t evicts = cache.evict_count;
    assert(cache.insert_count >= 64u);
    assert(cols > 0u);
    assert(evicts > 0u);

    // Verify temporal EMA tracks a step change smoothly (from 0.2 -> 1.0).
    GiHashCache ema_c;
    assert(gi_cache_init(&ema_c, 256u, 0.1f));
    GDemoVec3 p0 = gdemo_v3(0.25f, -0.5f, 0.0f), n0 = gdemo_v3(0.0f, 1.0f, 0.0f);
    for (uint32_t f = 0u; f < 8u; ++f) gi_cache_update(&ema_c, p0, n0, gdemo_v3(0.2f, 0.2f, 0.2f), f);
    GDemoVec3 q0;
    assert(gi_cache_query(&ema_c, p0, n0, &q0));
    assert(fabsf(q0.x - 0.2f) < 1e-4f);

    float prev_x = q0.x;
    for (uint32_t f = 8u; f < 24u; ++f) {
        gi_cache_update(&ema_c, p0, n0, gdemo_v3(1.0f, 1.0f, 1.0f), f);
        GDemoVec3 q;
        assert(gi_cache_query(&ema_c, p0, n0, &q));
        assert(q.x > prev_x);
        prev_x = q.x;
    }
    assert(prev_x > 0.95f);

    gi_cache_free(&cache);
    gi_cache_free(&ema_c);
    printf("PASS: gi_hash_grid_collision_eviction_and_ema (collisions=%llu evicts=%llu)\n",
           (unsigned long long)cols, (unsigned long long)evicts);
}

static void test_nrc_monotonic_loss_drop_after_light_jump(void) {
    NrcModel model;
    assert(nrc_model_init(&model));

    // Pre-train on Scene 0 (warm left light), then jump to Scene 1 (cool right light)
    // and verify online Adam reduces loss monotonically on a deterministic batch!
    GiNrcScene sc0 = ginrc_scene_make(false);
    GiNrcScene sc1 = ginrc_scene_make(true);

    NrcTrainSample batch0[128], batch1[128];
    uint64_t rng = UINT64_C(0xdeadbeef12345678);
    for (uint32_t i = 0u; i < 128u; ++i) {
        float x = gdemo_rand01(&rng) * 1.8f - 0.9f;
        float z = gdemo_rand01(&rng) * 1.8f - 0.9f;
        GiNrcHit h;
        h.hit = true; h.t = 1.0f;
        h.pos = gdemo_v3(x, -0.99f, z);
        h.normal = gdemo_v3(0.0f, 1.0f, 0.0f);
        h.albedo = gdemo_v3(0.72f, 0.70f, 0.66f);
        h.emission = gdemo_v3(0, 0, 0);
        h.roughness = 0.85f;

        batch0[i].pos = h.pos; batch0[i].normal = h.normal;
        batch0[i].view_dir = gdemo_v3(0, 0.7f, 0.7f);
        batch0[i].albedo = h.albedo; batch0[i].roughness = h.roughness;
        batch0[i].target_rad = ginrc_direct_light(&sc0, &h, &rng);

        batch1[i] = batch0[i];
        batch1[i].target_rad = ginrc_direct_light(&sc1, &h, &rng);
    }

    for (int s = 0; s < 15; ++s) (void)nrc_train_batch(&model, batch0, 128u);

    // Light jumps to sc1: verify monotonic loss decrease over 25 online Adam steps!
    double prev_loss = nrc_train_batch(&model, batch1, 128u);
    double first_loss = prev_loss;
    int drops = 0;
    for (int s = 1; s < 25; ++s) {
        double cur = nrc_train_batch(&model, batch1, 128u);
        assert(cur < prev_loss);
        prev_loss = cur;
        drops++;
    }
    printf("PASS: nrc_monotonic_loss_drop_after_light_jump (%.4f -> %.4f, %d/%d monotonic drops)\n",
           first_loss, prev_loss, drops, 24);
    assert(first_loss > 0.10);
    assert(drops == 24);
    assert(prev_loss < first_loss * 0.50);

    nrc_model_free(&model);
}

static void test_gi_vs_nrc_psnr_against_reference(void) {
    const uint32_t W = 48u, H = 48u;
    GiNrcScene sc = ginrc_scene_make(false);

    float *ref_hdr = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *gi_hdr  = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *nrc_hdr = (float *)malloc((size_t)W * H * 3u * sizeof(float));
    float *gi_acc  = (float *)calloc((size_t)W * H * 3u, sizeof(float));
    float *nrc_acc = (float *)calloc((size_t)W * H * 3u, sizeof(float));
    uint8_t *ref_u8 = (uint8_t *)malloc((size_t)W * H * 3u);
    uint8_t *gi_u8  = (uint8_t *)malloc((size_t)W * H * 3u);
    uint8_t *nrc_u8 = (uint8_t *)malloc((size_t)W * H * 3u);
    assert(ref_hdr && gi_hdr && nrc_hdr && gi_acc && nrc_acc && ref_u8 && gi_u8 && nrc_u8);

    ginrc_render_reference(&sc, W, H, 32u, ref_hdr);
    ginrc_tonemap_reinhard_u8(ref_hdr, W, H, ref_u8);

    GiHashCache gi;
    assert(gi_cache_init(&gi, 4096u, 0.12f));
    NrcModel nrc;
    assert(nrc_model_init(&nrc));

    // Warm up caches for 12 frames, then temporally integrate 8 frames to measure steady-state fidelity.
    for (uint32_t f = 0u; f < 20u; ++f) {
        gi_cache_render_frame(&gi, &sc, W, H, f, gi_hdr);
        (void)nrc_render_frame(&nrc, &sc, W, H, f, 512u, nrc_hdr);
        if (f >= 12u) {
            for (size_t i = 0u; i < (size_t)W * H * 3u; ++i) {
                gi_acc[i]  += gi_hdr[i] * (1.0f / 8.0f);
                nrc_acc[i] += nrc_hdr[i] * (1.0f / 8.0f);
            }
        }
    }
    ginrc_tonemap_reinhard_u8(gi_acc, W, H, gi_u8);
    ginrc_tonemap_reinhard_u8(nrc_acc, W, H, nrc_u8);

    GDemoQuality q_gi  = gdemo_quality_u8(ref_u8, gi_u8, (size_t)W * H * 3u);
    GDemoQuality q_nrc = gdemo_quality_u8(ref_u8, nrc_u8, (size_t)W * H * 3u);
    printf("INFO: shootout_48x48 GI-1.2=%.2fdB (MSE=%.5f) | OnlineNRC=%.2fdB (MSE=%.5f)\n",
           q_gi.psnr_db, q_gi.mse, q_nrc.psnr_db, q_nrc.mse);
    assert(q_gi.psnr_db > 24.0);
    assert(q_nrc.psnr_db > 23.0);

    gi_cache_free(&gi);
    nrc_model_free(&nrc);
    free(ref_hdr); free(gi_hdr); free(nrc_hdr); free(gi_acc); free(nrc_acc);
    free(ref_u8); free(gi_u8); free(nrc_u8);
    printf("PASS: gi_vs_nrc_psnr_against_reference\n");
}

int main(void) {
    test_hash_grid_collision_eviction_and_ema();
    test_nrc_monotonic_loss_drop_after_light_jump();
    test_gi_vs_nrc_psnr_against_reference();
    return 0;
}
