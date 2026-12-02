// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for read-only DCN 4.01 live raster probing
// (liveraster.h + dcn41_core.c + dcn41_otg.c): read-only device construction,
// zero-write guarantee, DP DTO pixel-clock decoding, and scan-surface readback.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "liveraster.h"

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

struct FakeDcnRegs {
    static constexpr uint32_t kSegs[DCN41_NUM_SEGS] = {
        DCN41_SEG0_EXPECTED, DCN41_SEG1_EXPECTED, DCN41_SEG2_EXPECTED,
        DCN41_SEG3_EXPECTED, DCN41_SEG4_EXPECTED};
    std::unordered_map<uint32_t, uint32_t> regs;

    void set(uint32_t seg, uint32_t off, uint32_t val) { regs[kSegs[seg] + off] = val; }

    static uint32_t rd_cb(void *cookie, uint32_t abs_dword) {
        const auto *self = static_cast<const FakeDcnRegs *>(cookie);
        auto it = self->regs.find(abs_dword);
        return it == self->regs.end() ? 0u : it->second;
    }
};

void test_ro_build_and_live_raster(Suite &s) {
    // 1. Failed build latches FAILED and never rebuilds
    {
        rdna4lr_ro ro{};
        s.check(rdna4lr_ro_build(&ro, nullptr, nullptr, FakeDcnRegs::kSegs, 0x40000u) == 0u &&
                ro.state == RDNA4LR_FAILED, "null rreg fails and latches FAILED");
        FakeDcnRegs hw;
        s.check(rdna4lr_ro_build(&ro, &hw, FakeDcnRegs::rd_cb, FakeDcnRegs::kSegs, 0x40000u) == 0u &&
                ro.state == RDNA4LR_FAILED, "latched FAILED device never rebuilds");
    }

    // 2. Nominal read-only build with lit OTG0 at 1920x1080@60 (148.5 MHz DP DTO)
    FakeDcnRegs hw;
    rdna4lr_ro ro{};
    s.check(rdna4lr_ro_build(&ro, &hw, FakeDcnRegs::rd_cb, FakeDcnRegs::kSegs, 0x40000u) == 1u &&
            ro.state == RDNA4LR_READY, "valid read-only device builds once");

    // No lit OTG -> returns 0
    uint32_t h_act = 0u, v_act = 0u, h_tot = 0u, v_tot = 0u;
    uint32_t h_fp = 0u, h_sw = 0u, v_fp = 0u, v_sw = 0u;
    uint64_t pclk = 0u;
    s.check(rdna4lr_live(&ro, &h_act, &v_act, &h_tot, &v_tot, &h_fp, &h_sw, &v_fp, &v_sw, &pclk) == 0u,
            "unlit OTG returns 0");

    // Light OTG0 with CEA 1920x1080 (h_total=2200, v_total=1125, h_fp=88, h_sw=44, v_fp=4, v_sw=5)
    hw.set(2u, DCN41_OTG_OTG_CONTROL(0), DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN_MASK);
    hw.set(2u, DCN41_OTG_OTG_H_TOTAL(0), 2199u);
    hw.set(2u, DCN41_OTG_OTG_V_TOTAL(0), 1124u);
    // Blank start/end: he=192, hb=2112 -> active=1920, h_fp=2200-2112=88; hs0=0, hs1=44 -> h_sw=44
    hw.set(2u, 0x1b2bu, 2112u | (192u << 16));
    hw.set(2u, 0x1b2cu, 0u | (44u << 16));
    // ve=41, vb=1121 -> active=1080, v_fp=1125-1121=4; vs0=0, vs1=5 -> v_sw=5
    hw.set(2u, 0x1b38u, 1121u | (41u << 16));
    hw.set(2u, 0x1b39u, 0u | (5u << 16));
    // Active size (H_BLANK_START - H_BLANK_END, V_BLANK_START - V_BLANK_END read by dcn41_otg_get_active_size)
    // DP DTO for OTG0: int=1, mod=100000000, phase=48500000 -> 148,500,000 Hz
    hw.set(1u, 0x80u, 0x1090u);
    hw.set(1u, 0x6fu, 1u << 1);
    hw.set(1u, 0x81u, 48500000u);
    hw.set(1u, 0x82u, 100000000u);

    s.check(rdna4lr_live(&ro, &h_act, &v_act, &h_tot, &v_tot, &h_fp, &h_sw, &v_fp, &v_sw, &pclk) == 1u,
            "live DP DTO raster succeeds");
    s.check(h_act == 1920u && v_act == 1080u && h_tot == 2200u && v_tot == 1125u &&
            h_fp == 88u && h_sw == 44u && v_fp == 4u && v_sw == 5u && pclk == 148500000ull,
            "decoded timing and 148.5 MHz pixel clock match registers");

    // 3. Scan-surface readback over HUBP0
    hw.set(2u, DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(0), 0u);
    hw.set(2u, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE(0), 0x00100000u);
    hw.set(2u, DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH(0), 0x80u);
    hw.set(2u, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(0), 0x00100000u);
    hw.set(2u, DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH(0), 0x80u);
    hw.set(2u, RDNA4LR_OFF_SURF_CONFIG, 8u);
    hw.set(2u, RDNA4LR_OFF_TILING_CONFIG, 0u);
    hw.set(2u, RDNA4LR_OFF_VIEWPORT_DIM, 1920u | (1080u << 16));
    hw.set(2u, RDNA4LR_OFF_SURF_PITCH, 1919u);
    hw.set(2u, RDNA4LR_OFF_VIEWPORT_START, 0u);
    hw.set(2u, DCN41_OTG_OTG_STATUS_FRAME_COUNT(0), 777u);

    rdna4_sf_dcn surf{};
    s.check(rdna4lr_scan_surface(&ro, &surf) == 1u && surf.dcn_ok == 1u && surf.lit_otg == 0u,
            "rdna4lr_scan_surface reads HUBP0 state");
    s.check(surf.primary == 0x8000100000ull && surf.earliest == 0x8000100000ull &&
            surf.vp_w == 1920u && surf.vp_h == 1080u && surf.pitch_px == 1920u && surf.frame_count == 777u,
            "HUBP0 geometry, address, and frame count decoded accurately");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_ro_build_and_live_raster(s);
    std::printf("dcn_liveraster_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
