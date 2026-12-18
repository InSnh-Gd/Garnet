// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for UEFI memory-map RAM-top derivation and physical
// page admission / MMIO-hole exclusion (ramtop_pure.h).

#include <cstdint>
#include <cstdio>
#include <vector>

#include "amd/ramtop_pure.h"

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

struct EfiMapBuilder {
    static constexpr uint32_t kDescSize = 48u;
    std::vector<uint8_t> buf;

    void add(uint32_t type, uint64_t phys_start, uint64_t pages) {
        const std::size_t off = buf.size();
        buf.resize(off + kDescSize, 0u);
        auto put32 = [&](std::size_t o, uint32_t v) {
            buf[off + o + 0] = static_cast<uint8_t>(v & 0xFFu);
            buf[off + o + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            buf[off + o + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            buf[off + o + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        };
        auto put64 = [&](std::size_t o, uint64_t v) {
            put32(o, static_cast<uint32_t>(v & 0xFFFFFFFFull));
            put32(o + 4, static_cast<uint32_t>(v >> 32));
        };
        put32(RDNA4_RT_OFF_TYPE, type);
        put64(RDNA4_RT_OFF_START, phys_start);
        put64(RDNA4_RT_OFF_PAGES, pages);
    }
};

void test_map_addr_and_page_refuse(Suite &s) {
    s.check(rdna4_rt_map_addr_ok(0x100000ull, 4096u) == 1, "low DRAM map addr allowed");
    s.check(rdna4_rt_map_addr_ok(0xCE000000ull, 4096u) == 1, "Ryzen/AM4 TOLUD DRAM map addr (0xCE000000) allowed");
    s.check(rdna4_rt_map_addr_ok(0ull, 4096u) == 0, "null map addr refused");
    s.check(rdna4_rt_map_addr_ok(0x100004ull, 4096u) == 0, "unaligned map addr refused");
    s.check(rdna4_rt_map_addr_ok(RDNA4_RT_FIXED_MMIO_LO, 4096u) == 0, "fixed platform MMIO map addr refused");
    s.check(rdna4_rt_map_addr_ok(RDNA4_RT_FIXED_MMIO_LO - RDNA4_RT_PAGE, 8192u) == 0,
            "map addr crossing into fixed platform MMIO refused");

    const uint64_t top = 0x840000000ull;
    s.check(rdna4_rt_refuse(0x10000000ull, top) == RDNA4_RT_ACCEPT, "low RAM page accepted");
    s.check(rdna4_rt_refuse(0xA0000000ull, top) == RDNA4_RT_ACCEPT, "fallback accepts 0xA0000000 DRAM below TOLUD");
    s.check(rdna4_rt_refuse(RDNA4_RT_FIXED_MMIO_LO, top) == RDNA4_RT_REFUSE_HOLE, "fixed x86 MMIO [0xFEC00000..4G) refused");
    s.check(rdna4_rt_refuse(top - RDNA4_RT_PAGE, top) == RDNA4_RT_ACCEPT, "top-1 page accepted");
    s.check(rdna4_rt_refuse(top, top) == RDNA4_RT_REFUSE_TOP, "page at ramTop refused");
}

void test_efi_ramtop_evaluation(Suite &s) {
    // 1. Nominal 32 GiB system with 2.5 GiB low RAM + 29.5 GiB remapped above 4 GiB
    EfiMapBuilder mb;
    mb.add(RDNA4_RT_EFI_CONVENTIONAL, 0x00000000ull, (2560ull << 20) / RDNA4_RT_PAGE);  // 2.5 GiB below hole
    mb.add(RDNA4_RT_EFI_MMIO, 0xE0000000ull, (256ull << 20) / RDNA4_RT_PAGE);           // PCIe ECAM inside hole
    mb.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (30208ull << 20) / RDNA4_RT_PAGE); // 29.5 GiB above 4 GiB

    rdna4_rt_map map{mb.buf.data(), mb.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    rdna4_rt_res res{};
    s.check(rdna4_rt_eval(&map, &res) == RDNA4_RT_OK, "nominal 32 GiB EFI map succeeds");
    const uint64_t expected_top = 0x100000000ull + (30208ull << 20);
    s.check(res.derived == expected_top && res.value == expected_top && res.ram_descs == 2u && res.dev_descs == 1u,
            "derived RAM top accounts for PCI hole remap");

    // 2. Missing map falls back safely to phys_mem / legacy floor
    rdna4_rt_map null_map{nullptr, 0u, EfiMapBuilder::kDescSize, 16ull << 30, 0ull};
    s.check(rdna4_rt_eval(&null_map, &res) == RDNA4_RT_NO_MAP && res.value == (16ull << 30),
            "null map falls back to phys_mem");

    // 3. Bad descriptor alignment fails closed
    EfiMapBuilder bad_align;
    bad_align.add(RDNA4_RT_EFI_CONVENTIONAL, 0x1234ull, 100u);
    rdna4_rt_map bad_map{bad_align.buf.data(), bad_align.buf.size(), EfiMapBuilder::kDescSize, 16ull << 30, 0ull};
    s.check(rdna4_rt_eval(&bad_map, &res) == RDNA4_RT_BAD_DESC && res.value == (16ull << 30),
            "misaligned descriptor falls back cleanly");

    // 4. Total RAM mismatch against installed phys_mem fails closed
    EfiMapBuilder small_mb;
    small_mb.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (1024ull << 20) / RDNA4_RT_PAGE);
    rdna4_rt_map mismatch_map{small_mb.buf.data(), small_mb.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    s.check(rdna4_rt_eval(&mismatch_map, &res) == RDNA4_RT_TOTAL_MISMATCH, "RAM total mismatch refused");

    // 5. MMIO aperture above 4 GiB colliding below derived RAM top fails closed
    EfiMapBuilder collide_mb = mb;
    collide_mb.add(RDNA4_RT_EFI_MMIO, 0x400000000ull, (256ull << 20) / RDNA4_RT_PAGE);
    rdna4_rt_map collide_map{collide_mb.buf.data(), collide_mb.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    s.check(rdna4_rt_eval(&collide_map, &res) == RDNA4_RT_APERTURE, "high MMIO overlapping RAM band refused");
}

void test_high_ram_and_per_desc_bounds(Suite &s) {
    // 1. 128 GiB system with a non-overlapping 64 GiB high-MMIO hole (Ryzen TOM2 / Mac Pro 7,1 style)
    //    Low RAM: [0, 2 GiB), Bank 1: [4 GiB, 66 GiB), High MMIO: [66 GiB, 128 GiB), Bank 2: [128 GiB, 192 GiB)
    EfiMapBuilder mb128;
    mb128.add(RDNA4_RT_EFI_CONVENTIONAL, 0x00000000ull, (2ull << 30) / RDNA4_RT_PAGE);
    mb128.add(RDNA4_RT_EFI_MMIO, 0xE0000000ull, (256ull << 20) / RDNA4_RT_PAGE);
    mb128.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (62ull << 30) / RDNA4_RT_PAGE);
    mb128.add(RDNA4_RT_EFI_MMIO, 66ull << 30, (16ull << 30) / RDNA4_RT_PAGE);
    mb128.add(RDNA4_RT_EFI_CONVENTIONAL, 128ull << 30, (64ull << 30) / RDNA4_RT_PAGE);

    rdna4_rt_map map128{mb128.buf.data(), mb128.buf.size(), EfiMapBuilder::kDescSize, 128ull << 30, 0ull};
    rdna4_rt_res res128{};
    s.check(rdna4_rt_eval(&map128, &res128) == RDNA4_RT_OK, "128 GiB split-bank EFI map succeeds past 4 GiB remap");
    s.check(res128.derived == (192ull << 30) && res128.value == (192ull << 30),
            "128 GiB split-bank derived top reaches 192 GiB");
    s.check(res128.ram_range_count == 3u, "128 GiB split-bank records 3 coalesced DRAM ranges");
    s.check(rdna4_rt_range_in_ram(&res128, 128ull << 30, RDNA4_RT_PAGE) == 1,
            "page inside upper 128 GiB DRAM bank accepted");
    s.check(rdna4_rt_range_in_ram(&res128, 70ull << 30, RDNA4_RT_PAGE) == 0,
            "page inside high MMIO hole between DRAM banks rejected");
    s.check(rdna4_rt_range_in_ram(&res128, 192ull << 30, RDNA4_RT_PAGE) == 0,
            "page at/above derived RAM top rejected");

    // 2. 256 GiB contiguous-above-4G host succeeds cleanly
    EfiMapBuilder mb256;
    mb256.add(RDNA4_RT_EFI_CONVENTIONAL, 0x00000000ull, (2ull << 30) / RDNA4_RT_PAGE);
    mb256.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (254ull << 30) / RDNA4_RT_PAGE);
    rdna4_rt_map map256{mb256.buf.data(), mb256.buf.size(), EfiMapBuilder::kDescSize, 256ull << 30, 0ull};
    rdna4_rt_res res256{};
    s.check(rdna4_rt_eval(&map256, &res256) == RDNA4_RT_OK && res256.value == (258ull << 30),
            "256 GiB EFI map derives 258 GiB RAM top");

    // 3. RAM above 44-bit GFX12 DMA ceiling (1ULL << 44) clamps value to ceiling
    EfiMapBuilder mb44;
    mb44.add(RDNA4_RT_EFI_CONVENTIONAL, RDNA4_RT_DMA_CEILING - (16ull << 30), (32ull << 30) / RDNA4_RT_PAGE);
    rdna4_rt_map map44{mb44.buf.data(), mb44.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    rdna4_rt_res res44{};
    s.check(rdna4_rt_eval(&map44, &res44) == RDNA4_RT_OK && res44.value == RDNA4_RT_DMA_CEILING,
            "RAM descriptors above 1<<44 clamp to 44-bit GFX12 DMA ceiling");
    s.check(rdna4_rt_range_in_ram(&res44, RDNA4_RT_DMA_CEILING, RDNA4_RT_PAGE) == 0,
            "page at 44-bit DMA ceiling refused");
}

void test_ryzen_am4_high_tolud(Suite &s) {
    // 1. Ryzen/AM4 32 GiB EFI map with TOLUD = 0xD0000000 (3.25 GiB below 4 GiB)
    //    Low DRAM: [0x0 .. 0xD0000000), PCIe MMIO: [0xE0000000 .. 0x100000000),
    //    High DRAM: [0x100000000 .. 0x830000000) (28.75 GiB)
    EfiMapBuilder mbD0;
    mbD0.add(RDNA4_RT_EFI_CONVENTIONAL, 0x00000000ull, 0xD0000000ull / RDNA4_RT_PAGE);
    mbD0.add(RDNA4_RT_EFI_MMIO, 0xE0000000ull, 0x20000000ull / RDNA4_RT_PAGE);
    mbD0.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (0x800000000ull - 0xD0000000ull) / RDNA4_RT_PAGE);

    rdna4_rt_map mapD0{mbD0.buf.data(), mbD0.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    rdna4_rt_res resD0{};
    s.check(rdna4_rt_eval(&mapD0, &resD0) == RDNA4_RT_OK, "Ryzen/AM4 32 GiB TOLUD=0xD0000000 EFI map succeeds");
    s.check(rdna4_rt_range_in_ram(&resD0, 0xA0000000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xD0000000 accepts 0xA0000000 EFI DRAM");
    s.check(rdna4_rt_range_in_ram(&resD0, 0xCFFF0000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xD0000000 accepts 0xCFFF0000 EFI DRAM");
    s.check(rdna4_rt_range_in_ram(&resD0, 0xD0000000ull, RDNA4_RT_PAGE) == 0,
            "TOLUD=0xD0000000 refuses 0xD0000000 outside EFI RAM");
    s.check(rdna4_rt_range_in_ram(&resD0, 0xE0000000ull, RDNA4_RT_PAGE) == 0,
            "TOLUD=0xD0000000 refuses 0xE0000000 MMIO");
    s.check(rdna4_rt_range_in_ram(&resD0, RDNA4_RT_FIXED_MMIO_LO, RDNA4_RT_PAGE) == 0,
            "TOLUD=0xD0000000 refuses 0xFEC00000 fixed MMIO");
    s.check(rdna4_rt_range_in_ram(&resD0, 0x100000000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xD0000000 accepts 4 GiB high DRAM");
    s.check(rdna4_rt_map_addr_ok(0xCE000000ull, 4096u) == 1,
            "bootArgs->MemoryMap at 0xCE000000 accepted");

    // 2. Ryzen/AM4 32 GiB EFI map with TOLUD = 0xE0000000 (3.5 GiB below 4 GiB)
    EfiMapBuilder mbE0;
    mbE0.add(RDNA4_RT_EFI_CONVENTIONAL, 0x00000000ull, 0xE0000000ull / RDNA4_RT_PAGE);
    mbE0.add(RDNA4_RT_EFI_MMIO, 0xE0000000ull, 0x20000000ull / RDNA4_RT_PAGE);
    mbE0.add(RDNA4_RT_EFI_CONVENTIONAL, 0x100000000ull, (0x800000000ull - 0xE0000000ull) / RDNA4_RT_PAGE);

    rdna4_rt_map mapE0{mbE0.buf.data(), mbE0.buf.size(), EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    rdna4_rt_res resE0{};
    s.check(rdna4_rt_eval(&mapE0, &resE0) == RDNA4_RT_OK, "Ryzen/AM4 32 GiB TOLUD=0xE0000000 EFI map succeeds");
    s.check(rdna4_rt_range_in_ram(&resE0, 0xA0000000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xE0000000 accepts 0xA0000000 EFI DRAM");
    s.check(rdna4_rt_range_in_ram(&resE0, 0xCFFF0000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xE0000000 accepts 0xCFFF0000 EFI DRAM");
    s.check(rdna4_rt_range_in_ram(&resE0, 0xDFFF0000ull, RDNA4_RT_PAGE) == 1,
            "TOLUD=0xE0000000 accepts 0xDFFF0000 EFI DRAM");
    s.check(rdna4_rt_range_in_ram(&resE0, 0xE0000000ull, RDNA4_RT_PAGE) == 0,
            "TOLUD=0xE0000000 refuses 0xE0000000 MMIO");
    s.check(rdna4_rt_range_in_ram(&resE0, RDNA4_RT_FIXED_MMIO_LO, RDNA4_RT_PAGE) == 0,
            "TOLUD=0xE0000000 refuses 0xFEC00000 fixed MMIO");

    // 3. <4 GiB EfiMemoryMappedIO overlapping an EFI RAM descriptor fails closed with RDNA4_RT_APERTURE
    EfiMapBuilder mbLowOverlap = mbD0;
    mbLowOverlap.add(RDNA4_RT_EFI_MMIO, 0xC0000000ull, (16ull << 20) / RDNA4_RT_PAGE);
    rdna4_rt_map mapLowOverlap{mbLowOverlap.buf.data(), mbLowOverlap.buf.size(),
                               EfiMapBuilder::kDescSize, 32ull << 30, 0ull};
    rdna4_rt_res resLowOverlap{};
    s.check(rdna4_rt_eval(&mapLowOverlap, &resLowOverlap) == RDNA4_RT_APERTURE,
            "<4 GiB EfiMemoryMappedIO overlapping low EFI RAM refused with RDNA4_RT_APERTURE");
}

}  // namespace

int main() {
    Suite s;
    test_map_addr_and_page_refuse(s);
    test_efi_ramtop_evaluation(s);
    test_high_ram_and_per_desc_bounds(s);
    test_ryzen_am4_high_tolud(s);
    std::printf("gfx_ramtop_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
