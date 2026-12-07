/*
 * test-core-timeline-sync.c - ASan+UBSan behavioral unit tests for core/gm_timeline_sync:
 *   - 64-bit timeline syncobj create/signal/query/export/import, sliced wait > 5s,
 *     IRQ async Mach notify arm/immediate-signaled, poisoned fail-closed & fallback
 *   - Per-session 4 KiB RO WB seqno page (0x80000001) lock-free reads, magic/size check,
 *     and unconditional refusal of BAR2 Page 0 (0x80000002)
 *   - VRAM pressure watermark evaluation (NORMAL/WARN/CRITICAL + unknown clamp)
 *   - MES UMQ create/destroy + BAR2 Page 0 refusal
 */
#include "core/gm_timeline_sync.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t now_ns;
    uint64_t step_ns;
    uint64_t timeline_val;
    uint32_t timeline_state;
    uint32_t wait_calls;
    uint32_t satisfy_on_wait_call;
    bool     async_already_signaled;
    int      force_rc;
    uint32_t last_map_handle;
    bool     last_map_ro;
    uint32_t unmap_calls;
    uint32_t umq_destroy_calls;
    uint32_t umq_reply_page_idx;
    uint32_t umq_reply_map_handle;
    struct rdna4n_session_seqno_page seqno_page;
    uint8_t  umq_doorbell_buf[4096];
    void (*armed_cb)(void *, int, uint64_t);
    void *armed_refcon;
} fake_tier_ctx_t;

static uint64_t fake_now(void *ctx) {
    return ((fake_tier_ctx_t *)ctx)->now_ns;
}

static int fake_call(void *ctx, uint32_t sel,
                     const uint64_t *sin, uint32_t nsin,
                     const void *stin, size_t stinsz,
                     uint64_t *sout, uint32_t *nsout,
                     void *stout, size_t *stoutsz) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    (void)nsin;
    if (f->force_rc != 0) return f->force_rc;

    switch (sel) {
    case RDNA4N_SEL_TIMELINE_CREATE: {
        assert(stinsz == sizeof(struct rdna4n_timeline_create_in));
        const struct rdna4n_timeline_create_in *in = (const struct rdna4n_timeline_create_in *)stin;
        f->timeline_val = in->initial_value;
        struct rdna4n_timeline_create_out out = {
            .handle = 7u,
            .status = 0u,
            .value = in->initial_value,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_TIMELINE_DESTROY:
        assert(sin && sin[0] == 7u);
        return 0;
    case RDNA4N_SEL_TIMELINE_QUERY:
        sout[0] = f->timeline_val;
        sout[1] = f->timeline_state;
        *nsout = 2u;
        return 0;
    case RDNA4N_SEL_TIMELINE_SIGNAL:
        if (sin[1] > f->timeline_val) f->timeline_val = sin[1];
        sout[0] = f->timeline_val;
        *nsout = 1u;
        return 0;
    case RDNA4N_SEL_TIMELINE_EXPORT:
        sout[0] = UINT64_C(0xCAFEBABE12345678);
        *nsout = 1u;
        return 0;
    case RDNA4N_SEL_TIMELINE_IMPORT:
        assert(sin[0] == UINT64_C(0xCAFEBABE12345678));
        sout[0] = 9u;
        sout[1] = f->timeline_val;
        *nsout = 2u;
        return 0;
    case RDNA4N_SEL_TIMELINE_WAIT: {
        const struct rdna4n_timeline_wait_in *in = (const struct rdna4n_timeline_wait_in *)stin;
        assert(stinsz == sizeof(*in));
        assert(in->timeout_ns <= RDNA4N_WAIT_CAP_NS);
        f->wait_calls++;
        f->now_ns += f->step_ns;
        if (f->satisfy_on_wait_call && f->wait_calls >= f->satisfy_on_wait_call) {
            f->timeline_val = in->target_value;
        }
        struct rdna4n_timeline_wait_out out = {
            .current_value = f->timeline_val,
            .satisfied = (f->timeline_val >= in->target_value) ? 1u : 0u,
            .status = (f->timeline_state & RDNA4N_TIMELINE_STATE_POISONED) ? 0xe00002ebu : 0u,
            .reserved = 0ull,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_UMQ_CREATE: {
        assert(stinsz == sizeof(struct rdna4n_umq_create_in));
        const struct rdna4n_umq_create_in *uin = (const struct rdna4n_umq_create_in *)stin;
        uint32_t pidx = f->umq_reply_page_idx;
        uint32_t in_page = (uin->queue_type == RDNA4N_UMQ_TYPE_GFX) ? 0x480u : 0u;
        struct rdna4n_umq_create_out out = {
            .queue_id = 3u,
            .status = 0u,
            .doorbell_page_index = pidx,
            .doorbell_dword_offset = pidx * 1024u + (in_page >> 2),
            .doorbell_bar2_byte_offset = (uint64_t)pidx * 4096ull,
            .doorbell_in_page_offset = in_page,
            .map_handle = f->umq_reply_map_handle,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_UMQ_DESTROY:
        f->umq_destroy_calls++;
        return 0;
    default:
        return -1;
    }
}

static int fake_async(void *ctx, uint32_t sel,
                      const uint64_t *sin, uint32_t nsin,
                      uint64_t *sout, uint32_t *nsout,
                      void (*cb)(void *, int, uint64_t), void *refcon) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    assert(sel == RDNA4N_SEL_TIMELINE_WAIT_ASYNC && nsin == 3u && sin);
    if (f->force_rc != 0) return f->force_rc;
    f->armed_cb = cb;
    f->armed_refcon = refcon;
    sout[0] = f->async_already_signaled ? 1ull : 0ull;
    *nsout = 1u;
    return 0;
}

static int fake_map(void *ctx, uint32_t handle, bool ro, void **addr, size_t *sz) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    f->last_map_handle = handle;
    f->last_map_ro = ro;
    if (handle == RDNA4N_MEM_SEQNO_RO_PAGE) {
        *addr = &f->seqno_page;
        *sz = sizeof(f->seqno_page);
        return 0;
    }
    if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
        *addr = f->umq_doorbell_buf;
        *sz = sizeof(f->umq_doorbell_buf);
        return 0;
    }
    return -1;
}

static int fake_unmap(void *ctx, uint32_t handle, void *addr) {
    (void)handle; (void)addr;
    ((fake_tier_ctx_t *)ctx)->unmap_calls++;
    return 0;
}

static void dummy_async_cb(void *refcon, int kr, uint64_t val) {
    (void)kr;
    *(uint64_t *)refcon = val;
}

static void test_timeline_syncobj_and_async_notify(void) {
    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    f.now_ns = 1000ull;
    f.step_ns = RDNA4N_WAIT_CAP_NS;

    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .call_method = fake_call,
        .call_async_method = fake_async,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
        .now_ns = fake_now,
    };

    /* Fallback cleanly when capability bit is absent. */
    gm_timeline_sync_t no_cap;
    gm_timeline_sync_init(&no_cap, &ops, 0u);
    assert(!no_cap.capable && !no_cap.async_capable);
    uint32_t h = 0u;
    assert(!gm_timeline_create(&no_cap, 0ull, true, &h));
    assert(gm_timeline_wait_sync(&no_cap, 1u, 1ull, 1000ull, NULL) == GM_TL_WAIT_FALLBACK);

    /* Full ABI 2.0 timeline lifecycle + sliced wait > 5s (eliminating 5s polling timeout). */
    gm_timeline_sync_t ts;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.capable && ts.async_capable);
    assert(gm_timeline_create(&ts, 1ull, true, &h) && h == 7u);

    uint64_t cur = 0ull;
    uint32_t st = 0u;
    assert(gm_timeline_signal(&ts, h, 3ull, &cur) && cur == 3ull);
    assert(gm_timeline_query(&ts, h, &cur, &st) && cur == 3ull && st == 0u);

    uint64_t tok = 0ull;
    uint32_t imp_h = 0u;
    assert(gm_timeline_export(&ts, h, &tok) && tok == UINT64_C(0xCAFEBABE12345678));
    assert(gm_timeline_import(&ts, tok, &imp_h, &cur) && imp_h == 9u && cur == 3ull);

    /* 7 s total wait slices across 2s kernel cap -> satisfies on 4th slice (> 5s). */
    f.satisfy_on_wait_call = 4u;
    assert(gm_timeline_wait_sync(&ts, h, 10ull, 8000000000ull, &cur) == GM_TL_WAIT_SATISFIED);
    assert(f.wait_calls == 4u && cur == 10ull);

    /* Async IRQ Mach notify: armed vs already-signaled vs poisoned. */
    uint64_t cb_val = 0ull;
    f.async_already_signaled = false;
    assert(gm_timeline_wait_async(&ts, h, 20ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_ARMED);
    assert(f.armed_cb == dummy_async_cb);
    f.armed_cb(f.armed_refcon, 0, 20ull);
    assert(cb_val == 20ull);

    f.async_already_signaled = true;
    assert(gm_timeline_wait_async(&ts, h, 20ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_SATISFIED);

    f.force_rc = (int)0xe00002ebu;
    assert(gm_timeline_wait_async(&ts, h, 25ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_POISONED);
    f.force_rc = 0;

    assert(gm_timeline_destroy(&ts, h));
}

static void test_seqno_ro_page_and_bar2_deny(void) {
    /* Zero-trust map-handle policy: NEVER permit BAR2 Page 0 (0x80000002). */
    assert(gm_grnt_map_handle_allowed(RDNA4N_MEM_SEQNO_RO_PAGE));
    assert(gm_grnt_map_handle_allowed(RDNA4N_MEM_UMQ_DOORBELL_PAGE));
    assert(!gm_grnt_map_handle_allowed(RDNA4N_MEM_BAR2_DOORBELL_DENY));
    assert(!gm_grnt_map_handle_allowed(0x80000004u));
    assert(!gm_grnt_map_handle_allowed(0u));

    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
    };

    /* Bad magic fails closed and unmaps immediately. */
    gm_seqno_page_t sp;
    assert(!gm_seqno_page_attach(&sp, &ops, RDNA4N_CAP_SEQNO_RO_PAGE));
    assert(f.unmap_calls == 1u);

    /* Valid RO WB seqno page supports lock-free multi-ring reads and fault flags. */
    f.seqno_page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
    f.seqno_page.version = RDNA4N_SEQNO_PAGE_VERSION;
    f.seqno_page.gfx_retired = 42ull;
    f.seqno_page.compute_retired = 17ull;
    f.seqno_page.sdma_retired = 9ull;
    f.seqno_page.vcn_retired = 5ull;
    assert(gm_seqno_page_attach(&sp, &ops, RDNA4N_CAP_SEQNO_RO_PAGE));
    assert(f.last_map_handle == RDNA4N_MEM_SEQNO_RO_PAGE && f.last_map_ro);
    assert(gm_seqno_page_is_retired(&sp, 42ull));
    assert(!gm_seqno_page_is_retired(&sp, 43ull));
    assert(gm_seqno_page_is_retired(&sp, 17ull | RDNA4N_SEQ_RING_COMPUTE));
    assert(gm_seqno_page_is_retired(&sp, 9ull | RDNA4N_SEQ_RING_SDMA));
    assert(gm_seqno_page_is_retired(&sp, 5ull | RDNA4N_SEQ_RING_VCN));
    assert(!gm_seqno_page_is_retired(&sp, RDNA4N_SEQ_LAST));

    bool hung = false, poisoned = false;
    assert(!gm_seqno_page_is_faulted(&sp, &hung, &poisoned));
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_POISONED;
    assert(gm_seqno_page_is_faulted(&sp, &hung, &poisoned) && !hung && poisoned);
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_HUNG;
    assert(gm_seqno_page_is_faulted(&sp, &hung, &poisoned) && hung && !poisoned);

    uint32_t sh_cnt = 99u;
    uint64_t sh_gen = 99ull;
    assert(!gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 0u && sh_gen == 0ull);
    f.seqno_page.shadow_state = (7ull << 16) | 2ull;
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_SHADOW_STATE;
    assert(gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 2u && sh_gen == 7ull);
    f.seqno_page.shadow_state = (8ull << 16) | 0ull;
    assert(gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 0u && sh_gen == 8ull);

    gm_seqno_page_detach(&sp);
    assert(f.unmap_calls == 2u);
}

static void test_vram_pressure_and_mes_umq(void) {
    gm_vram_pressure_state_t vp;
    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    info.flags = RDNA4N_CAP_VRAM_PRESSURE;
    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_NORMAL;
    info.vram_free_bytes = 10ull << 30;
    info.vram_budget_bytes = 14ull << 30;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.supported && !vp.reap_recycled && !vp.shed_caches && vp.allow_shadow_bind);

    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_WARN;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.reap_recycled && !vp.shed_caches && vp.allow_shadow_bind);

    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_CRITICAL;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.reap_recycled && vp.shed_caches && !vp.allow_shadow_bind);

    /* MES UMQ: refuse Page 0 / wrong map_handle fail-closed; accept exclusive Page >= 1. */
    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .call_method = fake_call,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
    };

    struct rdna4n_umq_create_in uin = {
        .abi = GARNET_NATIVE_ABI_VERSION,
        .queue_type = RDNA4N_UMQ_TYPE_GFX,
        .ring_size_bytes = 65536u,
        .flags = 0u,
        .ring_gpu_va = 0x100000ull,
        .rptr_gpu_va = 0x200000ull,
        .wptr_gpu_va = 0x200008ull,
        .eop_gpu_va = 0x300000ull,
        .reserved = 0ull,
    };

    gm_umq_session_t umq;
    gm_umq_session_init(&umq, &ops, RDNA4N_CAP_MES_UMQ);
    f.umq_reply_page_idx = 0u; /* Page 0 forbidden! */
    f.umq_reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    assert(!gm_umq_create(&umq, &uin, true));
    assert(f.umq_destroy_calls == 1u);

    f.umq_reply_page_idx = 2u;
    f.umq_reply_map_handle = RDNA4N_MEM_BAR2_DOORBELL_DENY; /* Denied handle! */
    assert(!gm_umq_create(&umq, &uin, true));
    assert(f.umq_destroy_calls == 2u);

    f.umq_reply_page_idx = 2u;
    f.umq_reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    assert(gm_umq_create(&umq, &uin, true));
    assert(umq.active && umq.queue_id == 3u && umq.doorbell_page_index == 2u);
    assert(umq.doorbell_page == f.umq_doorbell_buf && umq.doorbell_size == 4096u);
    gm_umq_destroy(&umq);
    assert(!umq.active && f.umq_destroy_calls == 3u && f.unmap_calls == 1u);
}

int main(void) {
    test_timeline_syncobj_and_async_notify();
    test_seqno_ro_page_and_bar2_deny();
    test_vram_pressure_and_mes_umq();
    printf("PASS test-core-timeline-sync\n");
    return 0;
}
