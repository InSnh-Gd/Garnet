// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for DMUB command validation, fixed VBIOS templates,
// mode-block / context state machines, and inbox1 flow sequencing.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dcn41.h"
#include "dcn41_allow.h"
#include "dcn41_regs.h"
#include "dmubcmd.h"
#include "dmubcmd_flow.h"

static_assert(RDNA4DM_VAR_RPTR == RDNA4DM_VAR_LASTSIZE + 4u, "ring var rptr must follow lastsize");
static_assert(RDNA4DM_VAR_WPTR == RDNA4DM_VAR_LASTSIZE + 8u, "ring var wptr must follow rptr");
static_assert(RDNA4DM_RING_SIZE < RDNA4DM_VAR_STATUS, "ring must not overlap VBIOS status vars");
static_assert(RDNA4DM_REG_INBOX1_WPTR == DCN41_DMCUB_INBOX1_WPTR, "inbox1 wptr reg mismatch");
static_assert(RDNA4DM_REG_INBOX1_RPTR == DCN41_DMCUB_INBOX1_RPTR, "inbox1 rptr reg mismatch");
static_assert(RDNA4DM_REG_OTG0_FRAMECOUNT == DCN41_OTG_OTG_STATUS_FRAME_COUNT(0), "otg0 frame reg mismatch");

namespace {

struct Harness {
    int passed = 0;
    int failed = 0;

    void expect(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

struct MockDmubEnv {
    static constexpr uint64_t kFbBaseMc = 0x8000000000ull;
    static constexpr uint64_t kVramSize = 0x400000000ull;
    static constexpr uint64_t kRegion4Off = 0x3F0000000ull;
    static constexpr uint32_t kSeg2Base = 0x34c0u;

    rdna4dm::Probe probe_data{};
    dcn41_allow_state allow{};
    std::vector<uint32_t> vram;
    uint32_t live_wptr = 0x100u;
    uint32_t live_rptr = 0x100u;
    uint32_t frame_ctr = 42u;
    uint64_t clock_us = 1000u;

    bool probe_ok = true;
    bool rd_ok = true;
    bool wr_ok = true;
    bool corrupt_slot_readback = false;
    bool corrupt_vars_readback = false;
    bool disallow_wptr = false;
    bool race_wptr_before_go = false;
    bool race_rptr_before_go = false;
    uint32_t polls_until_ack = 3u;
    uint32_t poll_reads = 0u;
    bool fw_hang = false;

    uint32_t wr_calls = 0u;
    uint32_t wptr_writes = 0u;
    uint64_t last_wr_off = 0u;

    MockDmubEnv() : vram(RDNA4DM_RING_MAX / 4u, 0u) {
        const uint32_t segs[5] = {DCN41_SEG0_EXPECTED, DCN41_SEG1_EXPECTED, DCN41_SEG2_EXPECTED,
                                  DCN41_SEG3_EXPECTED, DCN41_SEG4_EXPECTED};
        dcn41_allow_init(&allow, segs, 0x40000u);

        const uint64_t r4_mc = kFbBaseMc + kRegion4Off;
        probe_data.pre.enabled = 1u;
        probe_data.pre.soft_reset = 0u;
        probe_data.pre.ring_region4 = 1u;
        probe_data.pre.ring_at_base = 1u;
        probe_data.pre.size = RDNA4DM_RING_SIZE;
        probe_data.pre.wptr = live_wptr;
        probe_data.pre.rptr = live_rptr;
        probe_data.r4Enabled = 1u;
        probe_data.r4Lo = static_cast<uint32_t>(r4_mc & 0xFFFFFFFFull);
        probe_data.r4Hi = static_cast<uint32_t>(r4_mc >> 32);
        probe_data.fbBaseMc = kFbBaseMc;
        probe_data.vramSize = kVramSize;
    }

    uint32_t *window_ptr(uint64_t vram_off, uint32_t count) {
        if (vram_off < kRegion4Off) {
            return nullptr;
        }
        const uint64_t rel = vram_off - kRegion4Off;
        if ((rel & 3u) != 0u || rel / 4u + count > vram.size()) {
            return nullptr;
        }
        return &vram[static_cast<std::size_t>(rel / 4u)];
    }

    bool probe(rdna4dm::Probe *out) {
        if (!probe_ok) {
            return false;
        }
        probe_data.pre.wptr = live_wptr;
        probe_data.pre.rptr = live_rptr;
        *out = probe_data;
        return true;
    }

    bool rd(uint64_t vram_off, uint32_t *dst, uint32_t count) {
        if (!rd_ok) {
            return false;
        }
        uint32_t *src = window_ptr(vram_off, count);
        if (src == nullptr) {
            return false;
        }
        std::memcpy(dst, src, count * sizeof(uint32_t));
        if (corrupt_slot_readback && count == RDNA4DM_SLOT_DWORDS) {
            dst[0] ^= 0x1u;
        }
        if (corrupt_vars_readback && vram_off == kRegion4Off + RDNA4DM_VAR_LASTSIZE) {
            dst[2] ^= 0x40u;
        }
        return true;
    }

    bool wr(uint64_t vram_off, const uint32_t *src, uint32_t count) {
        ++wr_calls;
        last_wr_off = vram_off;
        if (!wr_ok) {
            return false;
        }
        uint32_t *dst = window_ptr(vram_off, count);
        if (dst == nullptr) {
            return false;
        }
        std::memcpy(dst, src, count * sizeof(uint32_t));
        return true;
    }

    uint32_t wptr() {
        if (race_wptr_before_go) {
            return live_wptr + RDNA4DM_SLOT_BYTES;
        }
        return live_wptr;
    }

    uint32_t rptr() {
        if (race_rptr_before_go && wptr_writes == 0u) {
            return live_rptr - RDNA4DM_SLOT_BYTES;
        }
        if (wptr_writes > 0u && !fw_hang) {
            ++poll_reads;
            if (poll_reads >= polls_until_ack) {
                live_rptr = live_wptr;
            }
        }
        return live_rptr;
    }

    bool wrWptr(uint32_t val) {
        if (disallow_wptr) {
            return false;
        }
        const uint32_t abs_reg = kSeg2Base + RDNA4DM_REG_INBOX1_WPTR;
        if (!dcn41_allow_write(&allow, abs_reg, val, "dmub_wptr")) {
            return false;
        }
        ++wptr_writes;
        live_wptr = val;
        return true;
    }

    uint32_t frames() {
        frame_ctr += (wptr_writes > 0u) ? 2u : 0u;
        return frame_ctr;
    }

    void delay_us(uint32_t us) { clock_us += us; }
    uint64_t now_us() const { return clock_us; }
};

void test_latch_and_allowlist(Harness &h) {
    h.expect(rdna4dm_latch_value(0, 1u) == RDNA4DM_LATCH_OFF, "absent boot-arg latches OFF");
    h.expect(rdna4dm_latch_value(1, 0u) == RDNA4DM_LATCH_OFF, "zero boot-arg latches OFF");
    h.expect(rdna4dm_latch_value(1, 2u) == RDNA4DM_LATCH_OFF, "non-1 boot-arg latches OFF");
    h.expect(rdna4dm_latch_value(1, 1u) == RDNA4DM_LATCH_ON, "boot-arg=1 latches ON");
    h.expect(!rdna4dm_latch_is_on(RDNA4DM_LATCH_UNSET), "unset latch is not ON");
    h.expect(rdna4dm_latch_is_on(RDNA4DM_LATCH_ON), "ON latch is ON");

    // Raw allowlist checks
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP2, 0u) == 0u, "detect DFP2 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP3, 0u) == 0u, "detect DFP3 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP4, 0u) == 0u, "detect DFP4 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DETECT, 0x6000u, 0u) == RDNA4DR_PAYLOAD_REFUSED, "detect bad ctx refused");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP3, 1u) == RDNA4DR_PAYLOAD_REFUSED, "detect nonzero d2 refused");

    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_ENABLE, RDNA4DM_CTX_DFP2, 0u) == 0u, "enable DFP2 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP3, 0u) == 0u, "disable DFP3 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP4, 0u) == 0u, "disable DFP4 allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP2, 0u) == RDNA4DR_PAYLOAD_REFUSED,
             "disable must refuse live DP context 0x6800");

    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_BEGIN, 0u, RDNA4DM_D2_BEGIN) == 0u, "begin allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_BEGIN, 0u, 0u) == 0u, "end allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_BEGIN, 1u, RDNA4DM_D2_BEGIN) == RDNA4DR_PAYLOAD_REFUSED, "begin nonzero d1 refused");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_BEGIN, 0u, 0x202u) == RDNA4DR_PAYLOAD_REFUSED, "begin bad d2 refused");

    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_SETMODE, RDNA4DM_MODE_BLOCK, RDNA4DM_CTX_DFP3) == 0u, "setmode allowed");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_SETMODE, 0x4c20u, RDNA4DM_CTX_DFP3) == RDNA4DR_PAYLOAD_REFUSED, "setmode bad block refused");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_SETMODE, RDNA4DM_MODE_BLOCK, 0x1000u) == RDNA4DR_PAYLOAD_REFUSED, "setmode bad ctx refused");

    // Mainline VBIOS headers must never pass raw rdna4dm_slot_check
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_PCLK, 0u, 0u) == RDNA4DR_HDR_REFUSED, "raw PCLK header refused");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_XMIT, 0u, 0u) == RDNA4DR_HDR_REFUSED, "raw XMIT header refused");
    h.expect(rdna4dm_slot_check(RDNA4DM_HDR_DIGENC, 0u, 0u) == RDNA4DR_HDR_REFUSED, "raw DIGENC header refused");
    h.expect(rdna4dm_slot_check(0xDEADBEEFu, 0u, 0u) == RDNA4DR_HDR_REFUSED, "unknown header refused");

    // Spec + slot builder + scalar encoding roundtrip
    uint32_t hdr = 0u, d1 = 0u, d2 = 0u;
    h.expect(rdna4dm_spec(RDNA4DM_K_SETMODE, RDNA4DM_CTX_DFP4, &hdr, &d1, &d2) == 0u, "spec setmode ok");
    h.expect(hdr == RDNA4DM_HDR_SETMODE && d1 == RDNA4DM_MODE_BLOCK && d2 == RDNA4DM_CTX_DFP4, "spec setmode fields");
    h.expect(rdna4dm_spec(99u, RDNA4DM_CTX_DFP4, &hdr, &d1, &d2) == RDNA4DR_BAD_ARG, "spec unknown fails");

    uint32_t slot[RDNA4DM_SLOT_DWORDS];
    rdna4dm_build_slot(slot, RDNA4DM_HDR_ENABLE, RDNA4DM_CTX_DFP3, 0u);
    bool tail_zero = true;
    for (unsigned i = 3u; i < RDNA4DM_SLOT_DWORDS; ++i) {
        if (slot[i] != 0u) tail_zero = false;
    }
    h.expect(slot[0] == RDNA4DM_HDR_ENABLE && slot[1] == RDNA4DM_CTX_DFP3 && slot[2] == 0u && tail_zero,
             "build_slot zero-fills d3..d15");

    h.expect(rdna4dm_send_encodable(0xFFFFu, 0xFFFFu) == 1, "16-bit args encodable");
    h.expect(rdna4dm_send_encodable(0x10000u, 0u) == 0, "17-bit d1 rejected");
    const uint64_t packed = rdna4dm_send_arg(RDNA4DM_HDR_SETMODE, RDNA4DM_MODE_BLOCK, RDNA4DM_CTX_DFP3);
    rdna4dm_send_unarg(packed, &hdr, &d1, &d2);
    h.expect(hdr == RDNA4DM_HDR_SETMODE && d1 == RDNA4DM_MODE_BLOCK && d2 == RDNA4DM_CTX_DFP3,
             "send_arg roundtrip");
}

void test_templates_and_held_guards(Harness &h) {
    h.expect(rdna4dm_tpl_get(0u) == nullptr, "template 0 invalid");
    h.expect(rdna4dm_tpl_get(RDNA4DM_TPL_COUNT + 1u) == nullptr, "template count+1 invalid");

    for (uint32_t id = 1u; id <= RDNA4DM_TPL_COUNT; ++id) {
        const rdna4dm_tpl *tpl = rdna4dm_tpl_get(id);
        h.expect(tpl != nullptr && tpl->name != nullptr, "template entry present");
        if (tpl == nullptr) continue;

        uint32_t slot[RDNA4DM_SLOT_DWORDS];
        rdna4dm_tpl_slot(slot, tpl);
        h.expect(rdna4dm_tpl_slot_check(slot) == 0u, "exact template slot passes check");
        h.expect(rdna4dm_hdr_is_vbios_new(slot[0]) == 1, "template uses mainline VBIOS header");
        h.expect(rdna4dm_poll_max_for(slot[0]) == RDNA4DM_POLL_MAX_VBIOS, "template gets 2s poll bound");

        // Any 1-bit mutation must fail exact slot verification
        slot[4] ^= 0x100u;
        h.expect(rdna4dm_tpl_slot_check(slot) == RDNA4DR_PAYLOAD_REFUSED, "mutated template slot refused");

        // Arg pack/unpack roundtrip
        const uint64_t arg = rdna4dm_tpl_arg(id);
        uint32_t decoded = 0u;
        h.expect(rdna4dm_is_tpl_arg(arg) && !rdna4dm_is_replay_arg(arg), "template tag distinct from replay");
        h.expect(rdna4dm_tpl_unarg(arg, &decoded) == 0u && decoded == id, "template arg roundtrip");
    }

    uint32_t bad_id = 99u;
    h.expect(rdna4dm_tpl_unarg(rdna4dm_tpl_arg(1u) | (1ull << 40), &bad_id) == RDNA4DR_PAYLOAD_REFUSED,
             "template arg rejects nonzero upper bits");
    h.expect(rdna4dm_poll_max_for(RDNA4DM_HDR_DETECT) == RDNA4DM_POLL_MAX, "raw header gets 100ms poll bound");

    // Verify 1440p vs 1080p template clock fields
    const rdna4dm_tpl *pclk_1440 = rdna4dm_tpl_get(RDNA4DM_TPL_PCLK_OTG2_1440_ON);
    const rdna4dm_tpl *phyd_1440 = rdna4dm_tpl_get(RDNA4DM_TPL_PHYD_ENABLE_DVI_1440);
    const rdna4dm_tpl *digd_1440 = rdna4dm_tpl_get(RDNA4DM_TPL_DIGD_SETUP_DVI_1440);
    h.expect(pclk_1440 && pclk_1440->dw[1] == 2415000u, "1440p pclk is 241.5 MHz in 100Hz units");
    h.expect(phyd_1440 && phyd_1440->dw[2] == 24150u, "1440p phyd symclk is 241.5 MHz in 10kHz units");
    h.expect(digd_1440 && digd_1440->dw[2] == 24150u, "1440p digd pclk is 241.5 MHz in 10kHz units");

    // Held-state guards for Monitor B (ids 8..15, ctx 0x7800) and Monitor A (ids 3..7, ctx 0x7000)
    for (uint32_t id = 1u; id <= RDNA4DM_TPL_COUNT; ++id) {
        const bool expect_monb = (id >= 8u && id <= 15u);
        const bool expect_mona = (id >= 3u && id <= 7u);
        h.expect(static_cast<bool>(rdna4dm_tpl_held_refuses(id)) == expect_monb, "monB held template partition");
        h.expect(static_cast<bool>(rdna4dm_tpl_mona_held_refuses(id)) == expect_mona, "monA held template partition");
    }
    h.expect(rdna4dm_slot_held_refuses(RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP4, 0u) == 1, "monB held refuses disable 0x7800");
    h.expect(rdna4dm_slot_held_refuses(RDNA4DM_HDR_SETMODE, RDNA4DM_MODE_BLOCK, RDNA4DM_CTX_DFP4) == 1, "monB held refuses setmode 0x7800");
    h.expect(rdna4dm_slot_held_refuses(RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP3, 0u) == 0, "monB held allows 0x7000");
    h.expect(rdna4dm_slot_held_refuses(RDNA4DM_HDR_BEGIN, 0u, RDNA4DM_D2_BEGIN) == 0, "monB held allows begin");
    h.expect(rdna4dm_slot_mona_held_refuses(RDNA4DM_HDR_ENABLE, RDNA4DM_CTX_DFP3, 0u) == 1, "monA held refuses enable 0x7000");
    h.expect(rdna4dm_slot_mona_held_refuses(RDNA4DM_HDR_SETMODE, RDNA4DM_MODE_BLOCK, RDNA4DM_CTX_DFP3) == 1, "monA held refuses setmode 0x7000");
    h.expect(rdna4dm_slot_mona_held_refuses(RDNA4DM_HDR_ENABLE, RDNA4DM_CTX_DFP4, 0u) == 0, "monA held allows 0x7800");
}

void test_precheck_replay_and_packing(Harness &h) {
    rdna4dm_pre p{1u, 0u, 1u, 1u, RDNA4DM_RING_SIZE, 0x100u, 0x100u};
    h.expect(rdna4dm_precheck(&p) == 0u, "nominal precheck passes");

    auto check_mut = [&](auto fn, uint32_t expected, const char *label) {
        rdna4dm_pre c = p;
        fn(c);
        h.expect(rdna4dm_precheck(&c) == expected, label);
    };
    check_mut([](rdna4dm_pre &c) { c.enabled = 0u; }, RDNA4DR_DMUB_NOT_READY, "disabled DMUB refused");
    check_mut([](rdna4dm_pre &c) { c.soft_reset = 1u; }, RDNA4DR_DMUB_NOT_READY, "soft_reset DMUB refused");
    check_mut([](rdna4dm_pre &c) { c.ring_region4 = 0u; }, RDNA4DR_RING_NOT_REGION4, "non-region4 refused");
    check_mut([](rdna4dm_pre &c) { c.ring_at_base = 0u; }, RDNA4DR_RING_NOT_REGION4, "non-base ring refused");
    check_mut([](rdna4dm_pre &c) { c.size = 0u; }, RDNA4DR_NO_RING, "zero ring size refused");
    check_mut([](rdna4dm_pre &c) { c.wptr = 0x104u; }, RDNA4DR_NO_RING, "unaligned wptr refused");
    check_mut([](rdna4dm_pre &c) { c.size = 0x4000u; }, RDNA4DR_RING_SIZE_REFUSED, "non-0x2000 ring size refused");
    check_mut([](rdna4dm_pre &c) { c.rptr = 0xc0u; }, RDNA4DR_RING_BUSY, "wptr!=rptr refused");
    check_mut([](rdna4dm_pre &c) { c.wptr = RDNA4DM_RING_SIZE - 0x40u; c.rptr = c.wptr; }, RDNA4DR_RING_WRAP, "wrap slot refused");

    // Replay arg decoding
    uint32_t off = 0u;
    h.expect(rdna4dm_replay_unarg(rdna4dm_replay_arg(0x80u), &off) == 0u && off == 0x80u, "valid replay arg");
    h.expect(rdna4dm_replay_unarg(rdna4dm_replay_arg(0x44u), &off) == RDNA4DR_REPLAY_REFUSED && off == RDNA4DM_NO_REPLAY,
             "misaligned replay arg refused");
    h.expect(rdna4dm_replay_unarg(rdna4dm_replay_arg(RDNA4DM_RING_SIZE), &off) == RDNA4DR_REPLAY_REFUSED,
             "out-of-ring replay arg refused");
    h.expect(rdna4dm_replay_unarg(rdna4dm_replay_arg(0x40u) | (1ull << 48), &off) == RDNA4DR_REPLAY_REFUSED,
             "replay arg nonzero high bits refused");

    // Result packing roundtrip
    rdna4dm_send_out src{};
    src.status = RDNA4DR_OK;
    src.sent = 1u;
    src.vars = 1u;
    src.polls = 7u;
    src.old_wptr = 0x100u;
    src.new_wptr = 0x140u;
    src.rptr_start = 0x100u;
    src.rptr_end = 0x140u;
    src.elapsed_us = 30u;
    src.frames0 = 10u;
    src.frames1 = 12u;
    src.base = 0x3F0000000ull;
    src.hdr = RDNA4DM_HDR_ENABLE;
    src.d1 = RDNA4DM_CTX_DFP3;
    src.d2 = 0u;

    uint64_t scalars[13] = {};
    rdna4dm_send_pack(scalars, &src);
    rdna4dm_send_out dst{};
    rdna4dm_send_unpack(scalars, &dst);
    h.expect(std::memcmp(&src, &dst, sizeof(src)) == 0, "send_pack/unpack lossless");

    uint64_t dw_scalars[6] = {};
    uint32_t out_block[RDNA4DM_MODE_DWORDS] = {};
    rdna4dm_dwords_pack(dw_scalars, 2u, rdna4dm_block_1a6, RDNA4DM_MODE_DWORDS);
    rdna4dm_dwords_unpack(dw_scalars, 2u, out_block, RDNA4DM_MODE_DWORDS);
    h.expect(std::memcmp(out_block, rdna4dm_block_1a6, sizeof(out_block)) == 0, "dwords_pack/unpack lossless");
}

void test_send_flow(Harness &h) {
    // 1. Disallowed command touches zero hardware
    {
        MockDmubEnv env;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_DISABLE, RDNA4DM_CTX_DFP2, 0u);
        h.expect(out.status == RDNA4DR_PAYLOAD_REFUSED && env.wr_calls == 0u && env.wptr_writes == 0u,
                 "send refuses disable DFP2 without touching hardware");
    }

    // 2. Nominal send writes slot, bumps WPTR via allowlist, updates VBIOS vars, leaves +0x3100 alone
    {
        MockDmubEnv env;
        env.vram[RDNA4DM_VAR_STATUS / 4u] = 0x5A5A5A5Au;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP3, 0u);
        h.expect(out.status == RDNA4DR_OK && out.sent == 1u && out.vars == 1u, "nominal send succeeds");
        h.expect(out.old_wptr == 0x100u && out.new_wptr == 0x140u && out.rptr_end == 0x140u, "wptr/rptr advance by 0x40");
        h.expect(out.polls == env.polls_until_ack && out.frames1 > out.frames0, "polls and frame delta tracked");
        h.expect(env.vram[RDNA4DM_VAR_STATUS / 4u] == 0x5A5A5A5Au, "VBIOS +0x3100 untouched");
        h.expect(env.vram[RDNA4DM_VAR_LASTSIZE / 4u] == RDNA4DM_VAR_CMDSIZE_VALUE &&
                 env.vram[RDNA4DM_VAR_RPTR / 4u] == 0x100u &&
                 env.vram[RDNA4DM_VAR_WPTR / 4u] == 0x140u, "VBIOS ring vars updated");
        h.expect(env.allow.allowed == 1u && env.allow.refused == 0u, "WPTR write passed dcn41_allow");
    }

    // 3. Slot readback mismatch aborts before WPTR moves
    {
        MockDmubEnv env;
        env.corrupt_slot_readback = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_BEGIN, 0u, RDNA4DM_D2_BEGIN);
        h.expect(out.status == RDNA4DR_READBACK_MISMATCH && out.sent == 0u && env.wptr_writes == 0u,
                 "readback mismatch prevents WPTR write");
    }

    // 4. Ring race before WPTR write aborts safely
    {
        MockDmubEnv env;
        env.race_wptr_before_go = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_BEGIN, 0u, 0u);
        h.expect(out.status == RDNA4DR_RING_BUSY && env.wptr_writes == 0u, "wptr race aborts before go");
    }
    {
        MockDmubEnv env;
        env.race_rptr_before_go = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_BEGIN, 0u, 0u);
        h.expect(out.status == RDNA4DR_RING_BUSY && env.wptr_writes == 0u, "rptr race aborts before go");
    }

    // 5. WPTR refusal leaves sent == 0
    {
        MockDmubEnv env;
        env.disallow_wptr = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_ENABLE, RDNA4DM_CTX_DFP4, 0u);
        h.expect(out.status == RDNA4DR_WPTR_REFUSED && out.sent == 0u, "refused WPTR reported cleanly");
    }

    // 6. Poll timeout stops at exact bound without writing VBIOS vars
    {
        MockDmubEnv env;
        env.fw_hang = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP4, 0u);
        h.expect(out.status == RDNA4DR_POLL_TIMEOUT && out.sent == 1u && out.vars == 0u, "hang times out cleanly");
        h.expect(out.polls == RDNA4DM_POLL_MAX && out.elapsed_us == RDNA4DM_POLL_BOUND_US, "poll stops at 100ms bound");
        h.expect(env.vram[RDNA4DM_VAR_LASTSIZE / 4u] == 0u, "vars untouched on timeout");
    }

    // 7. VBIOS var readback mismatch returns VARS_FAILED
    {
        MockDmubEnv env;
        env.corrupt_vars_readback = true;
        auto out = rdna4dm::send(env, RDNA4DM_HDR_DETECT, RDNA4DM_CTX_DFP4, 0u);
        h.expect(out.status == RDNA4DR_VARS_FAILED && out.sent == 1u && out.vars == 0u, "vars mismatch flagged");
    }

    // 8. Replay copies all 64 bytes verbatim and refuses slots >= WPTR or disallowed headers
    {
        MockDmubEnv env;
        const uint32_t src_off = 0x40u;
        env.vram[src_off / 4u + 0u] = RDNA4DM_HDR_DETECT;
        env.vram[src_off / 4u + 1u] = RDNA4DM_CTX_DFP3;
        env.vram[src_off / 4u + 2u] = 0u;
        env.vram[src_off / 4u + 5u] = 0xCAFEBABEu;
        auto ok = rdna4dm::send(env, 0u, 0u, 0u, src_off);
        h.expect(ok.status == RDNA4DR_OK && env.vram[0x100u / 4u + 5u] == 0xCAFEBABEu,
                 "replay copies full 64-byte slot verbatim");

        auto oob = rdna4dm::send(env, 0u, 0u, 0u, env.live_wptr);
        h.expect(oob.status == RDNA4DR_REPLAY_REFUSED, "replay refuses slot at/above WPTR");

        env.vram[src_off / 4u + 0u] = RDNA4DM_HDR_DISABLE;
        env.vram[src_off / 4u + 1u] = RDNA4DM_CTX_DFP2;
        auto bad = rdna4dm::send(env, 0u, 0u, 0u, src_off);
        h.expect(bad.status == RDNA4DR_PAYLOAD_REFUSED, "replay enforces same allowlist on copied slot");
    }

    // 9. Template send writes exact 16-dword fixed slot
    {
        MockDmubEnv env;
        auto out = rdna4dm::send(env, 0u, 0u, 0u, RDNA4DM_NO_REPLAY, RDNA4DM_TPL_DIGD_SETUP_DVI_1440);
        h.expect(out.status == RDNA4DR_OK && out.hdr == RDNA4DM_HDR_DIGENC && out.d2 == 24150u,
                 "template 15 sends cleanly");
        h.expect(env.vram[0x100u / 4u + 0u] == RDNA4DM_HDR_DIGENC && env.vram[0x100u / 4u + 2u] == 24150u,
                 "template slot written to VRAM");
        auto both = rdna4dm::send(env, 0u, 0u, 0u, 0x40u, RDNA4DM_TPL_PCLK_OTG2_ON);
        h.expect(both.status == RDNA4DR_PAYLOAD_REFUSED, "cannot combine replay and template");
    }
}

void test_mode_and_ctx_flows(Harness &h) {
    MockDmubEnv env;
    for (unsigned i = 0u; i < RDNA4DM_MODE_DWORDS; ++i) {
        env.vram[RDNA4DM_MODE_BLOCK / 4u + i] = 0x1000u + i;
    }

    rdna4dm_mode_state st{};
    // Write/restore refused before save
    h.expect(rdna4dm::mode(env, RDNA4DM_VBE_1080P, st).status == RDNA4DR_NO_SAVE, "vbe write requires prior save");
    h.expect(rdna4dm::mode(env, RDNA4DM_MODE_RESTORE, st).status == RDNA4DR_NO_SAVE, "restore requires prior save");
    h.expect(rdna4dm::mode(env, 0x999u, st).status == RDNA4DR_MODE_REFUSED, "unknown mode op refused");

    // Save succeeds even if ring is busy (save is read-only)
    env.live_rptr = env.live_wptr - RDNA4DM_SLOT_BYTES;
    auto saved = rdna4dm::mode(env, RDNA4DM_MODE_SAVE, st);
    h.expect(saved.status == RDNA4DR_OK && st.saved == 1u && st.dirty == 0u && st.buf[0] == 0x1000u,
             "save snapshots mode block without writing");

    // Write op refused while ring not idle
    auto busy = rdna4dm::mode(env, RDNA4DM_VBE_1080P, st);
    h.expect(busy.status == RDNA4DR_RING_NOT_IDLE && st.dirty == 0u, "mode write refuses busy ring");

    // Idle ring: write 0x1a6 marks dirty, blocks re-save, restore clears dirty
    env.live_rptr = env.live_wptr;
    auto wr1080 = rdna4dm::mode(env, RDNA4DM_VBE_1080P, st);
    h.expect(wr1080.status == RDNA4DR_OK && st.dirty == 1u &&
             std::memcmp(wr1080.block, rdna4dm_block_1a6, sizeof(rdna4dm_block_1a6)) == 0,
             "mode 0x1a6 writes expected timing block");
    h.expect(rdna4dm::mode(env, RDNA4DM_MODE_SAVE, st).status == RDNA4DR_SAVE_DIRTY,
             "save refused while mode block dirty");

    auto restored = rdna4dm::mode(env, RDNA4DM_MODE_RESTORE, st);
    h.expect(restored.status == RDNA4DR_OK && st.dirty == 0u && restored.block[0] == 0x1000u,
             "restore reinstates original block and clears dirty");

    // dmubctx gate and flow
    h.expect(rdna4dm_ctx_gate(rdna4dm_ctx_arg(RDNA4DM_CTX_DFP2, 1u)) == RDNA4DR_CTX_REFUSED,
             "dmubctx refuses live DP context 0x6800");
    h.expect(rdna4dm_ctx_gate(rdna4dm_ctx_arg(RDNA4DM_CTX_DFP3, 1u) | 0x00010000ull) == RDNA4DR_CTX_REFUSED,
             "dmubctx refuses nonzero bits 16..31");

    const uint64_t marker_off = (RDNA4DM_CTX_DFP3 + RDNA4DM_CTX_STATUS) / 4u;
    env.vram[marker_off] = 0x01020006u;
    auto ctx_ok = rdna4dm::ctx(env, rdna4dm_ctx_arg(RDNA4DM_CTX_DFP3, 0u));
    h.expect(ctx_ok.status == RDNA4DR_OK && ctx_ok.before == 0x01020006u && ctx_ok.after == 0u,
             "dmubctx updates status dword and reads back");

    env.live_rptr = env.live_wptr - RDNA4DM_SLOT_BYTES;
    auto ctx_busy = rdna4dm::ctx(env, rdna4dm_ctx_arg(RDNA4DM_CTX_DFP4, 0x1234u));
    h.expect(ctx_busy.status == RDNA4DR_RING_NOT_IDLE, "dmubctx refuses non-idle ring");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Harness h;
    test_latch_and_allowlist(h);
    test_templates_and_held_guards(h);
    test_precheck_replay_and_packing(h);
    test_send_flow(h);
    test_mode_and_ctx_flows(h);
    std::printf("native_dmubcmd_test: %d passed, %d failed\n", h.passed, h.failed);
    return h.failed == 0 ? 0 : 1;
}
