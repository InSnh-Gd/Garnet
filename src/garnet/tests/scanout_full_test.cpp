// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for full-resolution scanout readback planning,
// SDMA gate verification, chunked capture execution, and header validation.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "liveraster.h"
#include "scanout_full.h"

namespace {

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_decide_and_header(Suite &s) {
    rdna4_sf_dcn d{};
    d.dcn_ok = 1u;
    d.lit_otg = 0u;
    d.pending = 0u;
    d.fmt = 8u;
    d.sw_mode = RDNA4_SF_SW_LINEAR;
    d.vp_w = 1920u;
    d.vp_h = 1080u;
    d.pitch_px = 1920u;
    d.primary = 0x8000000000ull;
    d.earliest = 0x8000000000ull;

    rdna4_sf_ctx c{};
    c.con_ok = 1u;
    c.con_w = 1920u;
    c.con_h = 1080u;
    c.con_row_bytes = 1920u * 4u;
    c.a_mc = 0x8000000000ull;
    c.a_off = 0u;
    c.a_len = 16u << 20;
    c.fm_have_b = 1u;
    c.fm_on = 1u;
    c.fm_engaged = 1u;
    c.b_mc = 0x8002000000ull;
    c.b_off = 0x02000000ull;
    c.b_len = 16u << 20;
    c.fm_front = c.b_mc;

    rdna4_sf_plan plan{};
    s.check(rdna4_sf_decide(&d, &c, &plan) == RDNA4_SF_OK, "nominal A capture planned");
    s.check(plan.which == 1u && plan.bytes == 1920u * 1080u * 4u &&
            (plan.flags & RDNA4_SF_F_FM_FRONT_DIFFERS) != 0u, "flags record expected fm_front delta");

    // Flip-mode B selection
    d.primary = c.b_mc;
    d.earliest = c.b_mc;
    s.check(rdna4_sf_decide(&d, &c, &plan) == RDNA4_SF_OK && plan.which == 2u, "B surface planned");

    // Refusal precedence checks
    auto check_refuse = [&](auto mut, uint32_t want, const char *label) {
        rdna4_sf_dcn dc = d;
        rdna4_sf_ctx cc = c;
        mut(dc, cc);
        rdna4_sf_plan p{};
        s.check(rdna4_sf_decide(&dc, &cc, &p) == want, label);
    };
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.dcn_ok = 0u; }, RDNA4_SF_R_NO_DCN, "no DCN refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.lit_otg = 1u; }, RDNA4_SF_R_OTG, "lit_otg!=expected_primary_otg refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &cc) { dc.lit_otg = 4u; cc.expected_primary_otg = 4u; }, RDNA4_SF_R_OTG, "out-of-range OTG4 refused");
    for (uint32_t otg = 1u; otg < 4u; ++otg) {
        rdna4_sf_dcn dc = d;
        rdna4_sf_ctx cc = c;
        dc.lit_otg = otg;
        cc.expected_primary_otg = otg;
        rdna4_sf_plan p{};
        s.check(rdna4_sf_decide(&dc, &cc, &p) == RDNA4_SF_OK && p.which == 2u,
                "non-0 UEFI GOP primary OTG matching expected_primary_otg accepted");
    }
    check_refuse([](rdna4_sf_dcn &, rdna4_sf_ctx &cc) { cc.fm_test_held = 1u; }, RDNA4_SF_R_TEST_PATTERN, "test pattern refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.pending = 1u; }, RDNA4_SF_R_FLIP_PENDING, "flip pending refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.primary += 0x1000u; }, RDNA4_SF_R_FLIP_PENDING, "primary!=earliest refused");
    check_refuse([](rdna4_sf_dcn &, rdna4_sf_ctx &cc) { cc.fm_restore_req = 1u; }, RDNA4_SF_R_RESTORE, "restore pending refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.primary = 0x8099999000ull; dc.earliest = dc.primary; },
                 RDNA4_SF_R_FOREIGN, "foreign surface refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.fmt = 5u; }, RDNA4_SF_R_GEOM, "unsupported pixel format refused");
    check_refuse([](rdna4_sf_dcn &dc, rdna4_sf_ctx &) { dc.sw_mode = 9u; }, RDNA4_SF_R_GEOM, "unsupported swizzle refused");

    // 64KB_2D payload size & 256-byte header verification
    s.check(rdna4_sf_payload_bytes(RDNA4_SF_SW_64KB_2D, 1920u, 1920u, 1080u) == 15ull * 9ull * 65536ull,
            "64KB_2D tile block size");
    rdna4_sf_hdr hdr{};
    rdna4_sf_hdr_fill(&hdr, &d, &c, &plan);
    s.check(rdna4_sf_hdr_check(&hdr, RDNA4_SF_HDR_BYTES + plan.bytes) == 0u, "filled header validates");
    s.check(rdna4_sf_hdr_check(&hdr, RDNA4_SF_HDR_BYTES + plan.bytes - 4u) == 3u, "total size mismatch caught");
}

void test_chunk_runner_and_readback_gate(Suite &s) {
    rdna4_sf_plan plan{};
    plan.which = 1u;
    plan.surf_mc = 0x8000000000ull;
    plan.bytes = (2u << 20) + 4096u;  // 3 chunks: 1 MiB + 1 MiB + 4 KiB
    const uint64_t rb_mc = 0x9000000000ull;

    // Gate enforces destination == rb_mc and src within planned surface
    s.check(rdna4_sf_kick_ok(plan.surf_mc, rb_mc, RDNA4_SF_CHUNK_BYTES, &plan, rb_mc, RDNA4_SF_CHUNK_BYTES) == 1u,
            "valid chunk passes gate");
    s.check(rdna4_sf_kick_ok(plan.surf_mc, rb_mc + 4u, 4096u, &plan, rb_mc, RDNA4_SF_CHUNK_BYTES) == 0u,
            "wrong destination fails gate");
    s.check(rdna4_sf_kick_ok(plan.surf_mc + plan.bytes, rb_mc, 4096u, &plan, rb_mc, RDNA4_SF_CHUNK_BYTES) == 0u,
            "out-of-surface source fails gate");

    struct MockRun {
        uint32_t next_fence = 1u;
        uint32_t fail_on_chunk = 0u;
        uint32_t fail_sub = RDNA4_SF_SUB_LANDED;
        uint32_t copied_chunks = 0u;
        uint32_t retired_calls = 0u;
        uint64_t copied_bytes = 0u;
    };

    auto make_ops = [](MockRun *m) {
        rdna4_sf_ops ops{};
        ops.ctx = m;
        ops.fence_next = [](void *c) { return static_cast<MockRun *>(c)->next_fence++; };
        ops.submit = [](void *c, uint64_t, uint64_t, uint32_t, uint32_t f) -> uint32_t {
            auto *r = static_cast<MockRun *>(c);
            return (r->fail_on_chunk != 0u && f == r->fail_on_chunk) ? r->fail_sub : static_cast<uint32_t>(RDNA4_SF_SUB_LANDED);
        };
        ops.retire = [](void *c, uint32_t) { ++static_cast<MockRun *>(c)->retired_calls; };
        ops.copy_out = [](void *c, uint64_t, uint32_t bytes) {
            auto *r = static_cast<MockRun *>(c);
            ++r->copied_chunks;
            r->copied_bytes += bytes;
        };
        return ops;
    };

    // Nominal 3-chunk capture
    MockRun ok_run;
    auto ok_ops = make_ops(&ok_run);
    uint32_t chunks = 0u;
    s.check(rdna4_sf_run(&ok_ops, &plan, rb_mc, &chunks) == RDNA4_SF_OK &&
            chunks == 3u && ok_run.copied_bytes == plan.bytes && ok_run.retired_calls == 0u,
            "3-chunk capture copies exact surface size");

    // Fence timeout on chunk 2 retires readback buffer immediately
    MockRun to_run;
    to_run.fail_on_chunk = 2u;
    to_run.fail_sub = RDNA4_SF_SUB_TIMEOUT;
    auto to_ops = make_ops(&to_run);
    chunks = 0u;
    s.check(rdna4_sf_run(&to_ops, &plan, rb_mc, &chunks) == RDNA4_SF_R_FENCE &&
            chunks == 1u && to_run.retired_calls == 1u,
            "timeout on chunk 2 retires readback buffer and stops");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_decide_and_header(s);
    test_chunk_runner_and_readback_gate(s);
    std::printf("scanout_full_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
