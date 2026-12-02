// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for spin-then-sleep TLB invalidation polling and
// lock-free diagnostic counter accounting (gmc_tlb83_pure.h).

#include <cstdint>
#include <cstdio>

#include "amd/gmc_tlb83_pure.h"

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

struct MockTlbHw {
    uint64_t now = 10000ull;
    uint32_t reads = 0u;
    uint32_t ack_on_read = 1u;
    uint32_t ack_mask = 0x1u;
    bool backward_clock = false;

    static uint32_t read_cb(void *ctx) {
        auto *hw = static_cast<MockTlbHw *>(ctx);
        ++hw->reads;
        return (hw->reads >= hw->ack_on_read) ? hw->ack_mask : 0u;
    }

    static uint64_t now_cb(void *ctx) {
        auto *hw = static_cast<MockTlbHw *>(ctx);
        if (hw->backward_clock && hw->reads >= 1u) {
            return hw->now - 500u;
        }
        return hw->now;
    }

    static void delay_cb(void *ctx) { static_cast<MockTlbHw *>(ctx)->now += 1u; }
    static void sleep_cb(void *ctx) { static_cast<MockTlbHw *>(ctx)->now += RDNA4_TLB83_SLEEP_STEP_US; }

    rdna4_tlb83_io io() { return rdna4_tlb83_io{this, read_cb, now_cb, delay_cb, sleep_cb}; }
};

void test_modes_buckets_and_polling(Suite &s) {
    s.check(rdna4_tlb83_mode_of_m(0u) == RDNA4_TLB83_M_READ && rdna4_tlb83_mode_of_m(1u) == RDNA4_TLB83_ON &&
            rdna4_tlb83_mode_of_m(2u) == RDNA4_TLB83_OFF && rdna4_tlb83_mode_of_m(9u) == RDNA4_TLB83_M_BAD,
            "mode selector mapping");
    s.check(rdna4_tlb83_boot_mode(true, 1u) == RDNA4_TLB83_ON &&
            rdna4_tlb83_boot_mode(false, 1u) == RDNA4_TLB83_OFF &&
            rdna4_tlb83_boot_mode(true, 0u) == RDNA4_TLB83_OFF, "boot mode requires lock + nonzero arg");

    s.check(rdna4_tlb83_rbucket(1u) == 0u && rdna4_tlb83_rbucket(3u) == 1u &&
            rdna4_tlb83_rbucket(10u) == 2u && rdna4_tlb83_rbucket(100u) == 3u &&
            rdna4_tlb83_rbucket(1000u) == 4u && rdna4_tlb83_rbucket(1001u) == 5u, "read histogram buckets");
    s.check(rdna4_tlb83_c5(200000ull) == 99999u && rdna4_tlb83_c7(20000000ull) == 9999999u, "clamp helpers");

    // 1. Immediate ACK on first read (0 delays, 0 sleeps)
    {
        MockTlbHw hw;
        hw.ack_on_read = 1u;
        const auto io = hw.io();
        rdna4_tlb83_res r{};
        s.check(rdna4_tlb83_poll(&io, 0x1u, 0x1u, RDNA4_TLB83_TIMEOUT_US, &r) == 1u, "first-read ACK succeeds");
        s.check(r.ok == 1u && r.reads == 1u && r.delays == 0u && r.sleeps == 0u && r.fell == 0u,
                "first-read ACK uses zero spin/sleep");
    }

    // 2. Spin ACK after 15 reads
    {
        MockTlbHw hw;
        hw.ack_on_read = 15u;
        const auto io = hw.io();
        rdna4_tlb83_res r{};
        s.check(rdna4_tlb83_poll(&io, 0x1u, 0x1u, RDNA4_TLB83_TIMEOUT_US, &r) == 1u &&
                r.reads == 15u && r.delays == 14u && r.sleeps == 0u && r.fell == 0u,
                "fast ACK resolves inside spin window");
    }

    // 3. Fallback to 1 ms sleep after 2 ms spin cap
    {
        MockTlbHw hw;
        hw.ack_on_read = RDNA4_TLB83_SPIN_MAX_ITERS + 4u;
        const auto io = hw.io();
        rdna4_tlb83_res r{};
        s.check(rdna4_tlb83_poll(&io, 0x1u, 0x1u, 20000u, &r) == 1u &&
                r.fell == 1u && r.delays == RDNA4_TLB83_SPIN_MAX_ITERS && r.sleeps == 3u,
                "slow ACK falls back to 1 ms sleep after spin cap");
    }

    // 4. Hard timeout returns 0
    {
        MockTlbHw hw;
        hw.ack_on_read = 999999u;
        const auto io = hw.io();
        rdna4_tlb83_res r{};
        s.check(rdna4_tlb83_poll(&io, 0x1u, 0x1u, 5000u, &r) == 0u && r.ok == 0u && r.fell == 1u && r.sleeps == 3u,
                "unacknowledged flush times out cleanly");
    }

    // 5. Backward monotonic clock aborts spin immediately and falls back to sleep
    {
        MockTlbHw hw;
        hw.ack_on_read = 2u;
        hw.backward_clock = true;
        const auto io = hw.io();
        rdna4_tlb83_res r{};
        s.check(rdna4_tlb83_poll(&io, 0x1u, 0x1u, 10000u, &r) == 1u && r.fell == 1u && r.delays == 0u && r.sleeps == 1u,
                "backward clock exits spin immediately to sleep fallback");
    }

    // 6. Stats & ack-line suppression
    rdna4_tlb83_stats st{};
    rdna4_tlb83_res r{};
    r.ok = 1u; r.reads = 2u; r.spin_us = 10u; r.fell = 1u;
    rdna4_tlb83_note_on(&st, &r, 12u, 1u);
    rdna4_tlb83_note_off(&st, 0u, 5000u);
    s.check(st.calls[1] == 1u && st.acked[1] == 1u && st.fell == 1u && st.fellAcked == 1u &&
            st.contended == 1u && st.rd[1] == 1u && st.timeouts[0] == 1u, "stats accounting accurate");

    uint32_t logged = 0u;
    for (uint32_t i = 0u; i < 40u; ++i) logged += rdna4_tlb83_ack_line(&st);
    s.check(logged == RDNA4_TLB83_ACK_LINES && st.ackUnlogged == 8u, "ack-line cap logs first 32 and counts suppressed");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_modes_buckets_and_polling(s);
    std::printf("gfx_tlb83_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
