// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for read-only display diagnostics (DDC/EDID, SCDC,
// DMUB inbox1 ring inspection, register census with read-hazard masking,
// and REGION4 VRAM window reads).

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "dcn41_allow.h"
#include "dcn41_dmub.h"
#include "dcn41_regs.h"
#include "dispread.h"
#include "dispread_flow.h"

static_assert(RDNA4DR_I2C_CONTROL == 0x1e98u, "DC_I2C_CONTROL offset mismatch");
static_assert(RDNA4DR_I2C_ARBITRATION == 0x1e99u, "DC_I2C_ARBITRATION offset mismatch");
static_assert(RDNA4DR_I2C_SW_STATUS == 0x1e9bu, "DC_I2C_SW_STATUS offset mismatch");
static_assert(RDNA4DR_I2C_DATA == 0x1eb2u, "DC_I2C_DATA offset mismatch");
static_assert(RDNA4DR_DIO_MEM_PWR_CTRL == 0x1edeu, "DIO_MEM_PWR_CTRL offset mismatch");
static_assert(RDNA4DR_DMUB_CMD_SIZE == DCN41_DMUB_CMD_SIZE, "DMUB cmd size mismatch");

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

struct FakeI2cBus {
    static constexpr uint32_t kSeg2 = RDNA4DR_SEG2;

    dcn41_allow_state allow{};
    uint32_t arb_reg = 0u;
    uint32_t mem_pwr_ctrl = 1u;
    uint32_t mem_pwr_status = 1u;
    uint32_t mtb_div = (2u << 8) | 27u;
    uint32_t sw_status_final = RDNA4DR_ST_DONE;
    uint32_t polls_before_done = 2u;
    uint32_t status_reads = 0u;

    bool grant_sw = true;
    bool steal_after_wake = false;
    bool hang_forever = false;
    bool inject_write_refusal = false;
    uint32_t refuse_at_write_idx = 0u;
    bool write_refused = false;
    bool saw_go = false;
    bool saw_soft_reset = false;
    uint32_t write_count = 0u;
    uint32_t read_count = 0u;
    uint64_t delay_total_us = 0u;

    std::vector<uint8_t> reply_bytes;
    uint32_t fifo_cursor = 0u;
    uint32_t fifo_push_count = 0u;
    std::unordered_map<uint32_t, uint32_t> regs_seg2;

    FakeI2cBus() {
        const uint32_t segs[5] = {DCN41_SEG0_EXPECTED, DCN41_SEG1_EXPECTED, DCN41_SEG2_EXPECTED,
                                  DCN41_SEG3_EXPECTED, DCN41_SEG4_EXPECTED};
        dcn41_allow_init(&allow, segs, 0x40000u);
    }

    uint32_t rd(uint32_t base_idx, uint32_t off) {
        ++read_count;
        if (base_idx == 1u && off == RDNA4DR_MICROSECOND_TIME_BASE_DIV) {
            return mtb_div;
        }
        if (base_idx == 2u) {
            if (off == RDNA4DR_I2C_ARBITRATION) {
                return arb_reg;
            }
            if (off == RDNA4DR_DIO_MEM_PWR_CTRL) {
                return mem_pwr_ctrl;
            }
            if (off == RDNA4DR_DIO_MEM_PWR_STATUS) {
                return mem_pwr_status;
            }
            if (off == RDNA4DR_I2C_SW_STATUS) {
                ++status_reads;
                if (hang_forever || status_reads < polls_before_done) {
                    return 0u;
                }
                return sw_status_final;
            }
            if (off == RDNA4DR_I2C_DATA) {
                uint8_t byte = 0u;
                if (fifo_cursor >= fifo_push_count) {
                    const uint32_t idx = fifo_cursor - fifo_push_count;
                    if (idx < reply_bytes.size()) {
                        byte = reply_bytes[idx];
                    }
                }
                ++fifo_cursor;
                return static_cast<uint32_t>(byte) << RDNA4DR_DATA_SHIFT;
            }
            auto it = regs_seg2.find(off);
            return it == regs_seg2.end() ? 0u : it->second;
        }
        return 0x11220000u | (off & 0xFFFFu);
    }

    void wr2(uint32_t off, uint32_t val) {
        ++write_count;
        if (inject_write_refusal && write_count == refuse_at_write_idx) {
            write_refused = true;
            return;
        }
        if (!dcn41_allow_write(&allow, kSeg2 + off, val, "i2c_test")) {
            write_refused = true;
            return;
        }
        regs_seg2[off] = val;
        if (off == RDNA4DR_DIO_MEM_PWR_CTRL) {
            mem_pwr_ctrl = val;
            if ((val & 1u) == 0u) {
                mem_pwr_status = 0u;
            }
        } else if (off == RDNA4DR_I2C_CONTROL) {
            if ((val & RDNA4DR_CTL_GO) != 0u) {
                saw_go = true;
            }
            if ((val & RDNA4DR_CTL_SOFT_RESET) != 0u) {
                saw_soft_reset = true;
            }
        } else if (off == RDNA4DR_I2C_ARBITRATION) {
            if ((val & RDNA4DR_ARB_SW_DONE_USING) != 0u) {
                arb_reg &= ~RDNA4DR_ARB_RW_STATUS_MASK;
            } else if ((val & RDNA4DR_ARB_SW_USE_REQ) != 0u && grant_sw) {
                arb_reg = (arb_reg & ~RDNA4DR_ARB_RW_STATUS_MASK) | (1u << RDNA4DR_ARB_RW_STATUS_SHIFT);
            }
        } else if (off == RDNA4DR_I2C_DATA) {
            if ((val & RDNA4DR_DATA_READ) != 0u) {
                fifo_cursor = (val >> RDNA4DR_DATA_INDEX_SHIFT) & 0xFFu;
            } else {
                if ((val & RDNA4DR_DATA_INDEX_WRITE) != 0u) {
                    fifo_push_count = 0u;
                }
                ++fifo_push_count;
            }
        } else if (steal_after_wake && (off == RDNA4DR_I2C_DDC1_SETUP + 4u || off == RDNA4DR_I2C_DDC1_SETUP + 6u)) {
            arb_reg = (2u << RDNA4DR_ARB_RW_STATUS_SHIFT);
        }
    }

    bool refused() const { return write_refused; }
    void delay_us(uint32_t us) { delay_total_us += us; }
};

void test_ddc_and_scdc_plans(Harness &h) {
    rdna4dr_plan p{};
    h.expect(rdna4dr_plan_ddc(1u, 0u, &p) == RDNA4DR_BAD_ARG, "ddc line 1 refused");
    h.expect(rdna4dr_plan_ddc(4u, 0u, &p) == RDNA4DR_BAD_ARG, "ddc line 4 refused");
    h.expect(rdna4dr_plan_ddc(2u, 4u, &p) == RDNA4DR_BAD_ARG, "ddc block 4 refused");

    // Block 0/1: 2 transactions (offset write + 128-byte read)
    h.expect(rdna4dr_plan_ddc(2u, 0u, &p) == 0u, "ddc line 2 block 0 ok");
    h.expect(p.ntxn == 2u && p.fifo_len == 3u && p.read_index == 3u, "block 0 plan shape");
    h.expect(p.fifo[0] == RDNA4DR_DDC_ADDR_EDID_W && p.fifo[1] == 0x00u && p.fifo[2] == RDNA4DR_DDC_ADDR_EDID_R,
             "block 0 fifo bytes");
    h.expect(rdna4dr_poll_bound(&p) == 2u * RDNA4DR_DDC_POLL_PER_TXN, "2-txn poll bound");

    // Block 2/3: 3 transactions (E-DDC segment write + offset write + 128-byte read)
    h.expect(rdna4dr_plan_ddc(3u, 3u, &p) == 0u, "ddc line 3 block 3 ok");
    h.expect(p.ntxn == 3u && p.fifo_len == 5u && p.read_index == 5u, "block 3 E-DDC plan shape");
    h.expect(p.fifo[0] == RDNA4DR_DDC_ADDR_SEG_W && p.fifo[1] == 1u &&
             p.fifo[2] == RDNA4DR_DDC_ADDR_EDID_W && p.fifo[3] == 0x80u &&
             p.fifo[4] == RDNA4DR_DDC_ADDR_EDID_R, "block 3 E-DDC fifo bytes");

    // EDID checksum + header check
    uint8_t edid[RDNA4DR_EDID_BLOCK] = {};
    edid[0] = 0x00u; edid[1] = 0xFFu; edid[2] = 0xFFu; edid[3] = 0xFFu;
    edid[4] = 0xFFu; edid[5] = 0xFFu; edid[6] = 0xFFu; edid[7] = 0x00u;
    uint32_t sum = 0u;
    for (unsigned i = 0u; i < 127u; ++i) sum += edid[i];
    edid[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
    h.expect(rdna4dr_edid_header_ok(edid) == 1 && rdna4dr_edid_sum(edid) == 0u, "valid EDID header & sum");

    // DDC page 0 / page 1 pack/unpack roundtrip
    uint64_t v0[13] = {}, v1[13] = {};
    rdna4dr_ddc_fill(v0, RDNA4DR_OK, 0u, 1u, 1u, 1u, 5u, 0u, 4u, RDNA4DR_ST_DONE, edid);
    rdna4dr_ddc_fill(v1, RDNA4DR_OK, 1u, 1u, 1u, 1u, 5u, 0u, 4u, RDNA4DR_ST_DONE, edid);
    uint8_t recovered[RDNA4DR_EDID_BLOCK] = {};
    const unsigned n0 = rdna4dr_ddc_extract(v0, 0u, recovered);
    const unsigned n1 = rdna4dr_ddc_extract(v1, 1u, recovered);
    h.expect(n0 == RDNA4DR_DDC_PAGE0_BYTES && n1 == RDNA4DR_EDID_BLOCK - RDNA4DR_DDC_PAGE0_BYTES,
             "ddc extract byte counts");
    h.expect(std::memcmp(edid, recovered, sizeof(edid)) == 0, "ddc pack/unpack roundtrip");

    // SCDC plans & decoders
    h.expect(rdna4dr_scdc_range_ok(0x00u, 16u) == 1, "scdc 0x00+16 allowed");
    h.expect(rdna4dr_scdc_range_ok(0x50u, 16u) == 1, "scdc 0x50+16 reaches 0x60 allowed");
    h.expect(rdna4dr_scdc_range_ok(0x51u, 16u) == 0, "scdc crossing 0x60 refused");
    h.expect(rdna4dr_scdc_range_ok(0x20u, 0u) == 0, "scdc len 0 refused");
    h.expect(rdna4dr_plan_scdc(2u, 0x40u, 2u, &p) == 0u && p.ntxn == 2u &&
             p.fifo[0] == RDNA4DR_SCDC_ADDR_W && p.fifo[1] == 0x40u && p.fifo[2] == RDNA4DR_SCDC_ADDR_R,
             "scdc plan bytes");
    h.expect(rdna4dr_scdc_locked(0x0Fu) == 1 && rdna4dr_scdc_locked(0x0Eu) == 0, "scdc lock bit decoder");
    int err_valid = 0;
    const uint32_t errs = rdna4dr_scdc_err_count(0x34u, 0x82u, &err_valid);
    h.expect(err_valid == 1 && errs == 0x234u, "scdc error count decoder");
}

void test_i2c_flows(Harness &h) {
    // 1. Arbitration busy at entry touches zero writes
    {
        FakeI2cBus bus;
        bus.arb_reg = (2u << RDNA4DR_ARB_RW_STATUS_SHIFT);
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_HW_OWNED && bus.write_count == 0u && !r.granted && !r.released,
                 "hw-owned engine refused with 0 writes");
    }
    {
        FakeI2cBus bus;
        bus.arb_reg = (1u << RDNA4DR_ARB_RW_STATUS_SHIFT);
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_SW_BUSY && bus.write_count == 0u, "sw-owned engine refused with 0 writes");
    }
    {
        FakeI2cBus bus;
        bus.arb_reg = 0xFFFFFFFFu;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_ENGINE_DEAD && bus.write_count == 0u, "all-1s arb refused");
    }

    // 2. Request not granted: withdraws via DONE_USING only, never soft-resets
    {
        FakeI2cBus bus;
        bus.grant_sw = false;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_NOT_GRANTED && !r.granted && !r.released && !bus.saw_soft_reset,
                 "ungranted request withdraws without soft-reset");
    }

    // 3. Stolen after wake aborts cleanly before request
    {
        FakeI2cBus bus;
        bus.steal_after_wake = true;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_HW_OWNED && !r.granted && !bus.saw_go, "engine stolen after wake aborts");
    }

    // 4. Write refusal aborts BEFORE GO and still releases granted engine
    {
        FakeI2cBus bus;
        bus.inject_write_refusal = true;
        bus.refuse_at_write_idx = 8u;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_WRITE_REFUSED && !bus.saw_go && r.released,
                 "allowlist refusal stops before GO and releases engine");
    }

    // 5. Nominal 128-byte EDID read & 4-byte SCDC read
    {
        FakeI2cBus bus;
        bus.reply_bytes.resize(RDNA4DR_EDID_BLOCK);
        for (unsigned i = 0u; i < RDNA4DR_EDID_BLOCK; ++i) bus.reply_bytes[i] = static_cast<uint8_t>(i ^ 0xA5u);
        auto r = rdna4dr::ddc_read(bus, 3u, 1u);
        h.expect(r.status == RDNA4DR_OK && r.granted && r.released && bus.saw_go && bus.saw_soft_reset,
                 "nominal ddc_read succeeds and releases");
        h.expect((r.arbAfter & RDNA4DR_ARB_RW_STATUS_MASK) == 0u, "arbiter returned to idle");
        h.expect(std::memcmp(r.data, bus.reply_bytes.data(), RDNA4DR_EDID_BLOCK) == 0, "128-byte EDID data matches");
        h.expect(bus.allow.refused == 0u && bus.allow.allowed > 0u, "all I2C writes passed dcn41_allow");
    }
    {
        FakeI2cBus bus;
        bus.reply_bytes = {0x01u, 0x0Fu, 0x33u, 0x44u};
        auto r = rdna4dr::scdc_read(bus, 2u, 0x40u, 4u);
        h.expect(r.status == RDNA4DR_OK && r.data[0] == 0x01u && r.data[1] == 0x0Fu &&
                 r.data[2] == 0x33u && r.data[3] == 0x44u, "nominal scdc_read returns 4 bytes");
    }

    // 6. NACK and timeout still release engine cleanly
    {
        FakeI2cBus bus;
        bus.sw_status_final = RDNA4DR_ST_NACK;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_NACK && r.released, "NACK releases engine");
    }
    {
        FakeI2cBus bus;
        bus.hang_forever = true;
        auto r = rdna4dr::ddc_read(bus, 2u, 0u);
        h.expect(r.status == RDNA4DR_TIMEOUT && r.released && r.polls == 2u * RDNA4DR_DDC_POLL_PER_TXN,
                 "timeout stops at poll bound and releases engine");
    }
}

void test_ring_census_and_region4(Harness &h) {
    // DMUB ring inspection & header decode
    const auto hdr = rdna4dr_dmub_decode(0x10000280u);
    h.expect(hdr.type == RDNA4DR_DMUB_TYPE_VBIOS && hdr.sub_type == RDNA4DR_DMUB_VBIOS_SET_PIXEL_CLOCK &&
             hdr.payload_bytes == 16u, "dmub header decode");

    uint32_t sane = 0u;
    h.expect(rdna4dr_ring_count(0x2000u, 0x180u, &sane) == 6u && sane == 1u, "ring count 6 commands");
    h.expect(rdna4dr_ring_count(0x2000u, 0x184u, &sane) == 0u && sane == 0u, "unaligned wptr insane");
    h.expect(rdna4dr::ring_page_verdict(1u, true, 0x2000u, 0x180u, 0x100000u, 0x10000000u) == RDNA4DR_OK,
             "ring page 1 ok");
    h.expect(rdna4dr::ring_page_verdict(7u, true, 0x2000u, 0x180u, 0x100000u, 0x10000000u) == RDNA4DR_PAGE_RANGE,
             "ring page > count refused");
    h.expect(rdna4dr::ring_page_verdict(1u, true, 0x2000u, 0x180u, 0x20000000u, 0x10000000u) == RDNA4DR_RING_UNREACHABLE,
             "ring outside BAR0 refused");

    struct FakeBar0 {
        std::vector<uint32_t> words;
        uint32_t rd32(uint64_t off) const { return words[static_cast<std::size_t>(off / 4u)]; }
    } bar0;
    bar0.words.resize(128u, 0u);
    bar0.words[16u] = 0x10000280u;
    bar0.words[17u] = 0x11223344u;
    uint32_t out_hdr = 0u, out_pay[8] = {};
    rdna4dr::ring_read_cmd(bar0, 0u, 1u, &out_hdr, out_pay);
    h.expect(out_hdr == 0x10000280u && out_pay[0] == 0x11223344u, "ring_read_cmd reads slot 1");

    // Census pages: read-only, hazard register masked to 0xFFFFFFFF without invoking E::rd
    struct CensusReader {
        bool hit_hazard = false;
        uint32_t reads = 0u;
        uint32_t rd(uint32_t base_idx, uint32_t off) {
            if (rdna4dr::is_read_hazard(base_idx, off)) {
                hit_hazard = true;
            }
            ++reads;
            return (base_idx << 24) | off;
        }
    } creader;

    uint32_t total_regs = 0u;
    for (uint32_t page = 0u; page < RDNA4DR_CENSUS_ALL_PAGES; ++page) {
        uint64_t out[13] = {};
        const uint32_t st = rdna4dr::census_page(creader, page, out);
        h.expect(st == RDNA4DR_OK, "census page succeeds");
        const uint32_t count = static_cast<uint32_t>((out[0] >> 16) & 0xFFu);
        total_regs += count;
    }
    h.expect(!creader.hit_hazard && total_regs > 1000u, "census covers all pages and skips hazard register");

    uint64_t bad_page[13] = {};
    h.expect(rdna4dr::census_page(creader, RDNA4DR_CENSUS_ALL_PAGES, bad_page) == RDNA4DR_BAD_ARG,
             "out-of-range census page refused");

    // REGION4 base & bounds & read flow
    const uint64_t fb_base = 0x8000000000ull;
    const uint64_t fb_size = 0x400000000ull;
    const uint64_t r4_mc = fb_base + 0x3F0000000ull;
    const uint32_t r4_lo = static_cast<uint32_t>(r4_mc & 0xFFFFFFFFull);
    const uint32_t r4_hi = static_cast<uint32_t>(r4_mc >> 32);

    uint64_t base = 0u;
    h.expect(rdna4dr_region4_base(r4_lo, r4_hi, 0u, fb_base, fb_size, &base) == RDNA4DR_REGION4_BAD,
             "disabled region4 refused");
    h.expect(rdna4dr_region4_base(r4_lo + 1u, r4_hi, 1u, fb_base, fb_size, &base) == RDNA4DR_REGION4_BAD,
             "misaligned region4 refused");
    h.expect(rdna4dr_region4_base(0x1000u, 0u, 1u, fb_base, fb_size, &base) == RDNA4DR_REGION4_BAD,
             "region4 below fb_base refused");
    h.expect(rdna4dr_region4_base(r4_lo, r4_hi, 1u, fb_base, fb_size, &base) == RDNA4DR_OK && base == 0x3F0000000ull,
             "valid region4 base computed");

    struct FakeVramReader {
        bool ok = true;
        uint64_t last_off = 0u;
        bool rd(uint64_t off, uint32_t *dst, uint32_t n) {
            last_off = off;
            if (!ok) return false;
            for (uint32_t i = 0u; i < n; ++i) dst[i] = 0xA000u + i;
            return true;
        }
    } vreader;

    uint32_t r4_buf[4] = {};
    uint64_t r4_base = 0u;
    h.expect(rdna4dr::region4_read(vreader, r4_lo, r4_hi, 1u, fb_base, fb_size, 0x4c00u, 4u, &r4_base, r4_buf) == RDNA4DR_OK &&
             vreader.last_off == 0x3F0004c00ull && r4_buf[3] == 0xA003u, "region4_read reads requested dwords");
    h.expect(rdna4dr::region4_read(vreader, r4_lo, r4_hi, 1u, fb_base, fb_size, 0xFFF8u, 4u, &r4_base, r4_buf) == RDNA4DR_BAD_ARG,
             "region4_read rejects 64KiB overflow");
    h.expect(rdna4dr::region4_read(vreader, r4_lo, r4_hi, 1u, fb_base, fb_size, 0x0002u, 4u, &r4_base, r4_buf) == RDNA4DR_BAD_ARG,
             "region4_read rejects unaligned offset");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Harness h;
    test_ddc_and_scdc_plans(h);
    test_i2c_flows(h);
    test_ring_census_and_region4(h);
    std::printf("native_dispread_test: %d passed, %d failed\n", h.passed, h.failed);
    return h.failed == 0 ? 0 : 1;
}
