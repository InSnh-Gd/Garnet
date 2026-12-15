/*
 * test-core-pipeline-core.c - Linux ASan+UBSan regression tests for
 * gm_pipeline_core's process-wide refcounted compute VkPipeline variant cache
 * (hits, duplicate-race destroy, LRU eviction with active caller pin,
 * multithreaded contention, and GARNET_NO_COMP_PSO_CACHE=1 kill-switch).
 */
#include "mock_vk_device.h"
#include "core/gm_pipeline_core.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void make_pipe_key(gm_comp_pipe_key_t *k, VkDevice dev, uint32_t id, uint32_t lx) {
    memset(k, 0, sizeof(*k));
    k->dev = dev;
    k->spv_sha[0] = (uint8_t)(id & 0xffu);
    k->spv_sha[1] = (uint8_t)((id >> 8) & 0xffu);
    k->layout_hash = UINT64_C(0x1000) + (uint64_t)id;
    k->pipeline_flags = 0ull;
    k->stage_flags = 0u;
    k->req_subgroup_size = 32u;
    k->local[0] = lx;
    k->local[1] = 1u;
    k->local[2] = 1u;
    k->spec_count = 1u;
    k->spec_vals[0] = id * 7u;
}

static VkPipeline make_mock_pipe(const gm_vk_dispatch_t *vk, VkDevice dev) {
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
    };
    VkPipeline p = VK_NULL_HANDLE;
    assert(vk->create_compute_pipelines(dev, VK_NULL_HANDLE, 1u, &ci, NULL, &p) == VK_SUCCESS);
    assert(p != VK_NULL_HANDLE);
    return p;
}

static void test_comp_pipe_cache_hits_race_eviction_and_killswitch(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(mgr.comp_pso_cache_on);

    /* 1. Miss -> insert -> lookup hit -> caller release. */
    gm_comp_pipe_key_t k0;
    make_pipe_key(&k0, vkd.dev, 1u, 64u);
    assert(gm_comp_pipe_cache_lookup(&mgr, &k0) == NULL);
    assert(mgr.comp_pipe_cache.misses == 1u);

    VkPipeline p0 = make_mock_pipe(&vk, vkd.dev);
    bool inserted = false;
    gm_comp_pipe_entry_t *e0 = gm_comp_pipe_cache_insert_or_get(&mgr, &k0, p0, &inserted);
    assert(e0 != NULL && inserted && e0->pipeline == p0);
    assert(atomic_load(&e0->refcnt) == 2u); /* 1 cache + 1 caller */

    gm_comp_pipe_entry_t *e0_hit = gm_comp_pipe_cache_lookup(&mgr, &k0);
    assert(e0_hit == e0 && mgr.comp_pipe_cache.hits == 1u);
    assert(atomic_load(&e0->refcnt) == 3u);
    gm_comp_pipe_entry_release(e0_hit, true);

    /* 2. Duplicate-race insert returns existing entry with out_inserted=false so caller destroys p_dup. */
    VkPipeline p_dup = make_mock_pipe(&vk, vkd.dev);
    inserted = true;
    gm_comp_pipe_entry_t *e0_dup = gm_comp_pipe_cache_insert_or_get(&mgr, &k0, p_dup, &inserted);
    assert(e0_dup == e0 && !inserted && e0_dup->pipeline == p0);
    vk.destroy_pipeline(vkd.dev, p_dup, NULL);
    gm_comp_pipe_entry_release(e0_dup, true);

    /* Keep e0 retained across LRU eviction so it survives eviction without UAF until caller releases. */
    for (uint32_t i = 2u; i <= GM_COMP_PIPE_CACHE_CAP + 12u; ++i) {
        gm_comp_pipe_key_t ki;
        make_pipe_key(&ki, vkd.dev, i, 32u + (i & 31u));
        VkPipeline pi = make_mock_pipe(&vk, vkd.dev);
        bool ins = false;
        gm_comp_pipe_entry_t *ei = gm_comp_pipe_cache_insert_or_get(&mgr, &ki, pi, &ins);
        assert(ei != NULL && ins);
        gm_comp_pipe_entry_release(ei, true);
    }
    assert(mgr.comp_pipe_cache.count == GM_COMP_PIPE_CACHE_CAP);
    assert(mgr.comp_pipe_cache.evictions >= 12u);

    /* e0 was evicted from cache slots, yet caller still safely owns p0 until final release. */
    assert(gm_comp_pipe_cache_lookup(&mgr, &k0) == NULL);
    assert(atomic_load(&e0->refcnt) == 1u);
    assert(e0->pipeline == p0);
    gm_comp_pipe_entry_release(e0, true);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);

    /* 3. Verify GARNET_NO_COMP_PSO_CACHE=1 disables the shared variant cache. */
    mock_vk_init(&mock);
    mock_vk_set_env(&mock, "GARNET_NO_COMP_PSO_CACHE", "1");
    mock_vk_bind_current(&mock);
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);
    gm_pipeline_mgr_init(&mgr, &vkd, 8);
    assert(!mgr.comp_pso_cache_on);

    VkPipeline p_ks = make_mock_pipe(&vk, vkd.dev);
    inserted = true;
    assert(gm_comp_pipe_cache_insert_or_get(&mgr, &k0, p_ks, &inserted) == NULL);
    assert(!inserted);
    assert(gm_comp_pipe_cache_lookup(&mgr, &k0) == NULL);
    vk.destroy_pipeline(vkd.dev, p_ks, NULL);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

typedef struct {
    gm_pipeline_mgr_t      *mgr;
    const gm_vk_dispatch_t *vk;
    VkDevice                dev;
    uint32_t                tid;
} comp_pipe_thr_arg_t;

static void *comp_pipe_worker(void *arg) {
    comp_pipe_thr_arg_t *a = (comp_pipe_thr_arg_t *)arg;
    for (uint32_t i = 0u; i < 48u; ++i) {
        gm_comp_pipe_key_t k;
        make_pipe_key(&k, a->dev, i % 16u, 64u);
        gm_comp_pipe_entry_t *e = gm_comp_pipe_cache_lookup(a->mgr, &k);
        if (!e) {
            VkPipeline p = make_mock_pipe(a->vk, a->dev);
            bool ins = false;
            e = gm_comp_pipe_cache_insert_or_get(a->mgr, &k, p, &ins);
            assert(e != NULL);
            if (!ins) a->vk->destroy_pipeline(a->dev, p, NULL);
        }
        assert(e->pipeline != VK_NULL_HANDLE);
        gm_comp_pipe_entry_release(e, true);
    }
    return NULL;
}

static void test_comp_pipe_cache_multithreaded(void) {
    mock_vk_state_t mock;
    mock_vk_init(&mock);
    mock_vk_bind_current(&mock);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mock, &plat);

    gm_vk_device_t vkd;
    assert(gm_vk_device_open(&vkd, &vk, &plat, false) == VK_SUCCESS);

    gm_pipeline_mgr_t mgr;
    gm_pipeline_mgr_init(&mgr, &vkd, 8);

    pthread_t th[4];
    comp_pipe_thr_arg_t args[4];
    for (uint32_t t = 0u; t < 4u; ++t) {
        args[t].mgr = &mgr;
        args[t].vk = &vk;
        args[t].dev = vkd.dev;
        args[t].tid = t;
        assert(pthread_create(&th[t], NULL, comp_pipe_worker, &args[t]) == 0);
    }
    for (uint32_t t = 0u; t < 4u; ++t) pthread_join(th[t], NULL);

    assert(mgr.comp_pipe_cache.count == 16u);
    assert(mgr.comp_pipe_cache.hits > 0u);

    gm_pipeline_mgr_destroy(&mgr);
    gm_vk_device_close(&vkd);
    assert(mock_vk_assert_no_leaks(&mock));
    mock_vk_destroy(&mock);
}

int main(void) {
    test_comp_pipe_cache_hits_race_eviction_and_killswitch();
    test_comp_pipe_cache_multithreaded();
    puts("PASS test-core-pipeline-core");
    return 0;
}
