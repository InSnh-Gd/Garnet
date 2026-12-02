// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for scanout copy geometry checks, row/tiled copy
// planning, GFX12 ADDR3_64KB_2D tile addressing, and flip-destination guards.

#include <cstdint>
#include <cstdio>
#include <vector>

#include "scanout_copy.h"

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

RDNA4ScanoutGeom make_nominal_geom() {
    RDNA4ScanoutGeom g{};
    g.fbPhys = 0xC0000000ull;
    g.fbLen = 1920u * 1080u * 4u;
    g.width = 1920u;
    g.height = 1080u;
    g.rowBytes = 1920u * 4u;
    g.depth = 32u;
    g.bar0Phys = 0xC0000000ull;
    g.bar0Size = 256ull << 20;
    g.vramBase = 0x01800000ull;
    g.vramSize = 8ull << 30;
    return g;
}

void test_geom_and_row_plan(Suite &s) {
    const RDNA4ScanoutGeom g = make_nominal_geom();
    uint64_t fb_off = 99u;
    s.check(rdna4_scanout_geom_check(&g, &fb_off) == kScanGeomOk && fb_off == 0ull, "nominal console geom ok");

    auto bad_geom = [&](auto mut, uint32_t want, const char *label) {
        RDNA4ScanoutGeom c = g;
        mut(c);
        s.check(rdna4_scanout_geom_check(&c, nullptr) == want, label);
    };
    bad_geom([](RDNA4ScanoutGeom &c) { c.depth = 16u; }, kScanGeomDepth, "non-32bpp refused");
    bad_geom([](RDNA4ScanoutGeom &c) { c.fbPhys += 2u; }, kScanGeomAlign, "unaligned fbPhys refused");
    bad_geom([](RDNA4ScanoutGeom &c) { c.fbPhys = c.bar0Phys - 0x1000u; }, kScanGeomOutsideBar0, "below BAR0 refused");
    bad_geom([](RDNA4ScanoutGeom &c) { c.vramBase = 0x100000u; }, kScanGeomNotConsole, "past vramBase refused");
    bad_geom([](RDNA4ScanoutGeom &c) { c.rowBytes = 100u * 4u; }, kScanGeomShape, "rowBytes < width*4 refused");

    // Linear row copy planning & clipping & overlap refusal
    RDNA4ScanoutPlan plan{};
    const uint64_t src_off = 0x02000000ull;
    const uint64_t src_len = 256u * 256u * 4u;
    s.check(rdna4_scanout_plan_rows(&g, src_off, src_len, 256u, 256u, 256u * 4u,
                                    0u, 0u, 1800u, 1000u, 256u, 256u, 256u, &plan) == kScanPlanOk,
            "clipped row copy plan succeeds");
    s.check(plan.w == 120u && plan.h == 80u && plan.rowBytes == 480u, "plan clips to scanout edges");
    s.check(rdna4_scanout_row_dst_ok(plan.fbOff, g.fbLen, rdna4_scanout_row_dst(&plan, g.rowBytes, 79u), plan.rowBytes) == 1,
            "last planned row stays inside scanout");

    s.check(rdna4_scanout_plan_rows(&g, 0x00100000ull, src_len, 256u, 256u, 256u * 4u,
                                    0u, 0u, 0u, 0u, 64u, 64u, 64u, &plan) == kScanPlanOverlap,
            "source overlapping scanout refused");
    s.check(rdna4_scanout_plan_rows(&g, src_off, src_len, 256u, 256u, 256u * 4u,
                                    0u, 0u, 0u, 0u, 64u, 64u, 32u, &plan) == kScanPlanTooManyRows,
            "exceeding maxRows refused");
}

void test_addr3_64kb_2d_and_tiled_plan(Suite &s) {
    // Bijection over one full 128x128 tile (64 KiB at 4 bpe)
    std::vector<uint8_t> seen(128u * 128u, 0u);
    bool unique = true;
    for (uint32_t y = 0u; y < 128u; ++y) {
        for (uint32_t x = 0u; x < 128u; ++x) {
            const uint64_t off = rdna4_addr3_64kb_2d_off_4bpe(x, y, 128u);
            if ((off & 3u) != 0u || off >= 65536u || seen[off / 4u] != 0u) {
                unique = false;
            } else {
                seen[off / 4u] = 1u;
            }
        }
    }
    s.check(unique, "ADDR3_64KB_2D 4bpe is an exact bijection on 128x128 tile");
    s.check(rdna4_addr3_64kb_2d_bytes_4bpe(1920u, 1080u) == 15ull * 9ull * 65536ull,
            "1920x1080 tiled surface is 15x9 64KiB blocks");

    // Tiled sub-window plan checks
    const RDNA4ScanoutGeom g = make_nominal_geom();
    const uint64_t tiled_off = 0x04000000ull;  // 64 KiB aligned
    const uint64_t tiled_len = rdna4_addr3_64kb_2d_bytes_4bpe(1920u, 1080u);
    RDNA4ScanoutTiledPlan tp{};
    s.check(rdna4_scanout_plan_tiled(&g, tiled_off, tiled_len, 1920u, 1080u, 3u,
                                     0u, 0u, 0u, 0u, 1920u, 1080u, &tp) == kScanTiledOk,
            "nominal ADDR3_64KB_2D tiled copy planned");
    s.check(rdna4_scanout_tiled_dst_ok(&tp, g.fbLen) == 1, "tiled dst stays inside scanout");
    s.check(rdna4_scanout_plan_tiled(&g, tiled_off + 4096u, tiled_len, 1920u, 1080u, 3u,
                                     0u, 0u, 0u, 0u, 1920u, 1080u, &tp) == kScanTiledAlign,
            "non-64KiB aligned tiled source refused");
    s.check(rdna4_scanout_plan_tiled(&g, tiled_off, tiled_len, 1920u, 1080u, 2u,
                                     0u, 0u, 0u, 0u, 1920u, 1080u, &tp) == kScanTiledSwizzle,
            "unsupported swizzle mode refused");

    // Probe pixel encode/decode roundtrip
    uint32_t dx = 0u, dy = 0u;
    const uint32_t pix = rdna4_tile_probe_pixel(321u, 654u);
    s.check(rdna4_tile_decode(pix, &dx, &dy) == 1 && dx == 321u && dy == 654u, "tile probe pixel roundtrip");
    s.check(rdna4_tile_decode(RDNA4_TILE_PROBE_POISON, &dx, &dy) == 0, "poison pixel fails decode");
}

}  // namespace

int main() {
    Suite s;
    test_geom_and_row_plan(s);
    test_addr3_64kb_2d_and_tiled_plan(s);
    std::printf("scanout_copy_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
