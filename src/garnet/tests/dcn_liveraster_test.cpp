// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_liveraster_test.cpp: verify read-only live-raster decoding (liveraster.h)
// without arming DCN write paths, plus kext attach/liveRaster source pins.
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include "liveraster.h"

static int gFail = 0, gRun = 0;
static void expect_u(const char *what, uint64_t got, uint64_t want) {
    gRun++;
    if (got != want) {
        gFail++;
        std::printf("FAIL  %-78s got %#llx want %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
    } else {
        std::printf("ok    %-78s %#llx\n", what, (unsigned long long)got);
    }
}

struct Regs { uint32_t mem[0x10000]; uint32_t reads; };
static uint32_t r_read(void *c, uint32_t a) {
    Regs *m = static_cast<Regs *>(c);
    m->reads++;
    return a < 0x10000u ? m->mem[a] : 0xdeadbeefu;
}
static const uint32_t SEG[DCN41_NUM_SEGS] = { 0x12, 0xc0, 0x34c0, 0x9000, 0x2403c00 };
static const uint32_t MMIO_DWORDS = 0x100000u;

static void light(Regs *m, uint32_t i) {
    m->mem[0x34c0 + DCN41_OTG_OTG_CONTROL(i)] = 1u;
    m->mem[0x34c0 + DCN41_OTG_OTG_H_BLANK_START_END(i)] = (112u << 16) | 2672u;
    m->mem[0x34c0 + DCN41_OTG_OTG_V_BLANK_START_END(i)] = (38u << 16) | 1478u;
    m->mem[0x34c0 + DCN41_OTG_OTG_H_TOTAL(i)] = 2719u;
    m->mem[0x34c0 + DCN41_OTG_OTG_V_TOTAL(i)] = 1480u;
}

static std::string slurp(const char *path) {
    std::string s;
    FILE *f = path ? std::fopen(path, "rb") : nullptr;
    if (!f) return s;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}

static uint32_t count(const std::string &hay, const char *needle) {
    uint32_t c = 0;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) c++;
    return c;
}

static std::string body_of(const std::string &src, const char *head) {
    const size_t a = src.find(head);
    if (a == std::string::npos) return std::string();
    const size_t b = src.find("\n}\n", a);
    return b == std::string::npos ? std::string() : src.substr(a, b - a);
}

int main(int argc, char **argv) {
    // ---- A: native 1440p, read-only live raster without arming DCN ----
    {
        Regs *m = static_cast<Regs *>(std::calloc(1, sizeof(Regs)));
        light(m, 0u);
        Regs before = *m;
        static rdna4lr_ro ro;
        std::memset(&ro, 0, sizeof ro);
        expect_u("A0 build performs NO register read", (rdna4lr_ro_build(&ro, m, &r_read, SEG, MMIO_DWORDS), m->reads), 0u);
        expect_u("A0 the read-only device is READY", ro.state, RDNA4LR_READY);
        expect_u("A0 its write callback is the no-op", ro.d.wreg == &rdna4lr_wreg_refuse, 1u);
        uint32_t hAct = 0, vAct = 0, hTot = 0, vTot = 0, hFront = 0, hSync = 0, vFront = 0, vSync = 0;
        uint64_t pclk = 0;
        const uint32_t ok = rdna4lr_live(&ro, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk);
        expect_u("A1 FIRST call: live raster ok", ok, 1u);
        expect_u("A1 width 2560", hAct, 2560u);
        expect_u("A1 height 1440", vAct, 1440u);
        expect_u("A1 h total 2720", hTot, 2720u);
        expect_u("A1 v total 1481", vTot, 1481u);
        expect_u("A1 pixel clock 241.5 MHz", pclk, 241500000ull);
        expect_u("A1 h front / sync 48 / 32", ((uint64_t)hFront << 16) | hSync, (48ull << 16) | 32u);
        expect_u("A1 v front / sync 3 / 5", ((uint64_t)vFront << 16) | vSync, (3ull << 16) | 5u);
        expect_u("A1 registers were READ", m->reads != 0u, 1u);
        expect_u("A1 the register file is unchanged", std::memcmp(m->mem, before.mem, sizeof m->mem) == 0, 1u);

        // Lit OTG 2 found when OTG 0..1 are dark
        Regs *m2 = static_cast<Regs *>(std::calloc(1, sizeof(Regs)));
        light(m2, 2u);
        static rdna4lr_ro ro2;
        std::memset(&ro2, 0, sizeof ro2);
        (void)rdna4lr_ro_build(&ro2, m2, &r_read, SEG, MMIO_DWORDS);
        uint64_t pclk2 = 0;
        const uint32_t ok2 = rdna4lr_live(&ro2, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk2);
        expect_u("A4 lit OTG 2 found (OTG 0-1 dark)", ok2 && pclk2 == 241500000ull, 1u);
        std::free(m2);
        std::free(m);
    }

    // ---- C: fail directions return 0 ----
    {
        Regs *m = static_cast<Regs *>(std::calloc(1, sizeof(Regs)));
        light(m, 0u);
        uint32_t hAct = 0, vAct = 0, hTot = 0, vTot = 0, hFront = 0, hSync = 0, vFront = 0, vSync = 0;
        uint64_t pclk = 0;
        static rdna4lr_ro none;
        std::memset(&none, 0, sizeof none);
        expect_u("C1 unbuilt device -> 0, no read",
                 rdna4lr_live(&none, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk) == 0u && m->reads == 0u, 1u);
        static rdna4lr_ro bad;
        std::memset(&bad, 0, sizeof bad);
        uint32_t wrong[DCN41_NUM_SEGS];
        std::memcpy(wrong, SEG, sizeof wrong);
        wrong[2] ^= 0x40u;
        expect_u("C2 bases not measured -> FAILED", (rdna4lr_ro_build(&bad, m, &r_read, wrong, MMIO_DWORDS), bad.state), RDNA4LR_FAILED);
        expect_u("C2 failed device -> 0",
                 rdna4lr_live(&bad, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk), 0u);
        expect_u("C2 failed device never rebuilt", rdna4lr_ro_build(&bad, m, &r_read, SEG, MMIO_DWORDS), 0u);

        Regs *dark = static_cast<Regs *>(std::calloc(1, sizeof(Regs)));
        static rdna4lr_ro rd;
        std::memset(&rd, 0, sizeof rd);
        (void)rdna4lr_ro_build(&rd, dark, &r_read, SEG, MMIO_DWORDS);
        expect_u("C3 no lit OTG -> 0",
                 rdna4lr_live(&rd, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk), 0u);
        light(dark, 0u);
        dark->mem[0x34c0 + DCN41_OTG_OTG_V_TOTAL(0)] = 1500u;
        expect_u("C4 totals with no EDID row -> 0",
                 rdna4lr_live(&rd, &hAct, &vAct, &hTot, &vTot, &hFront, &hSync, &vFront, &vSync, &pclk), 0u);
        std::free(dark);
        std::free(m);
    }

    // ---- D: kext glue pins (dcn.cpp + GarnetDriverCore.cpp) ----
    {
        const std::string dcn = slurp(argc > 1 ? argv[1] : nullptr);
        const std::string top = slurp(argc > 2 ? argv[2] : nullptr);
        expect_u("D0 kext sources were read", !dcn.empty() && !top.empty(), 1u);
        const std::string lr = body_of(dcn, "uint32_t liveRaster(uint32_t *hAct");
        expect_u("D1 liveRaster calls rdna4lr_live over gLr", count(lr, "return rdna4lr_live(&gLr, "), 1u);
        expect_u("D1 liveRaster names no gDcn.armed", count(lr, "gDcn.armed"), 0u);
        expect_u("D1 liveRaster calls no lit_otg()", count(lr, "lit_otg("), 0u);
        expect_u("D1 liveRaster reads nothing through gDcn", count(lr, "gDcn."), 0u);
        const std::string at = body_of(dcn, "void attach(GarnetDriver *owner) {");
        expect_u("D2 attach builds the read-only device once", count(at, "rdna4lr_ro_build(&gLr, dev, lr_rreg, seg,"), 1u);
        expect_u("D2 attach arms nothing (no bind, no gDcn.armed)", count(at, "gDcn.") + count(at, "bind("), 0u);
        const std::string st = body_of(top, "bool GarnetDriver::start(IOService *provider) {");
        const size_t psp = st.find("stagePSP();"), att = st.find("rdna4dcn::attach(this);"), reg = st.find("registerService();");
        expect_u("D3 start() calls rdna4dcn::attach exactly once", count(st, "rdna4dcn::attach(this);"), 1u);
        expect_u("D3 ... after stagePSP", psp != std::string::npos && att != std::string::npos && psp < att, 1u);
        expect_u("D3 ... before registerService()", att != std::string::npos && reg != std::string::npos && att < reg, 1u);
    }

    std::printf("dcn_liveraster: %d run, %d FAILED\n", gRun, gFail);
    return gFail ? 1 : 0;
}
