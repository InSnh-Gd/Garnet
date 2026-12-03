// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "amd/garnet_instance_table.h"

#include <cstdint>
#include <cstdio>

namespace {

int gChecks = 0;
int gFail   = 0;

void expect(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", msg);
    }
}

struct FakeGpu {
    uint64_t pciRegId;
    uint16_t pciDevId;
    uint8_t  pciRevId;
    int      driverObj;
    int      fbObj;
    int      dcnObj;
    int      bringupObj;
    int      asicObj;
    int      accelObj;
};

void test_dual_and_quad_rdna4_attach() {
    garnet_inst::GarnetInstanceRegistry reg {};
    FakeGpu gpus[5] = {
        { 0x100000101ull, 0x7550u, 0xC0u, 1, 11, 21, 31, 41, 51 }, // Navi 48 (RX 9070 XT)
        { 0x100000202ull, 0x7590u, 0xC0u, 2, 12, 22, 32, 42, 52 }, // Navi 44 (RX 9060 XT)
        { 0x100000303ull, 0x7551u, 0xC0u, 3, 13, 23, 33, 43, 53 }, // Navi 48 (AI PRO R9700)
        { 0x100000404ull, 0x7590u, 0xC7u, 4, 14, 24, 34, 44, 54 }, // Navi 44 (RX 9060)
        { 0x100000505ull, 0x7550u, 0xC3u, 5, 15, 25, 35, 45, 55 }, // 5th GPU (must be rejected)
    };

    // Attach GPU 0 driver-first, then FB.
    uint32_t idx0 = garnet_inst::kInvalidGpuIndex;
    expect(reg.claimDriver(gpus[0].pciRegId, 0x1002u, gpus[0].pciDevId, gpus[0].pciRevId,
                           &gpus[0].driverObj, &gpus[0].bringupObj, &gpus[0].asicObj, &idx0),
           "GPU 0 driver claims slot 0");
    expect(idx0 == 0u, "GPU 0 assigned index 0");

    uint32_t fbIdx0 = garnet_inst::kInvalidGpuIndex;
    expect(reg.claimPrimaryFb(gpus[0].pciRegId, &gpus[0].fbObj, &fbIdx0) && fbIdx0 == 0u,
           "GPU 0 FB joins existing slot 0 by PCI registry ID");
    expect(reg.attachDcnState(0u, &gpus[0].dcnObj), "GPU 0 DCN attached");
    expect(reg.attachAccelService(0u, &gpus[0].accelObj), "GPU 0 accel attached");

    // Attach GPU 1 FB-first, then driver (real IOKit race order).
    uint32_t fbIdx1 = garnet_inst::kInvalidGpuIndex;
    expect(reg.claimPrimaryFb(gpus[1].pciRegId, &gpus[1].fbObj, &fbIdx1) && fbIdx1 == 1u,
           "GPU 1 FB claims slot 1 before driver");
    uint32_t idx1 = garnet_inst::kInvalidGpuIndex;
    expect(reg.claimDriver(gpus[1].pciRegId, 0x1002u, gpus[1].pciDevId, gpus[1].pciRevId,
                           &gpus[1].driverObj, &gpus[1].bringupObj, &gpus[1].asicObj, &idx1) && idx1 == 1u,
           "GPU 1 driver joins FB's slot 1 by PCI registry ID");
    expect(reg.attachDcnState(1u, &gpus[1].dcnObj), "GPU 1 DCN attached");

    // Verify zero cross-GPU clobbering between Navi 48 (slot 0) and Navi 44 (slot 1).
    expect(reg.activeDriverCount() == 2u && reg.occupiedSlotCount() == 2u, "2 concurrent GPUs tracked");
    expect(reg.driverForPciRegId(gpus[0].pciRegId) == &gpus[0].driverObj, "GPU 0 driver lookup exact");
    expect(reg.driverForPciRegId(gpus[1].pciRegId) == &gpus[1].driverObj, "GPU 1 driver lookup exact");
    expect(reg.primaryFbForPciRegId(gpus[0].pciRegId) == &gpus[0].fbObj, "GPU 0 FB lookup exact");
    expect(reg.primaryFbForPciRegId(gpus[1].pciRegId) == &gpus[1].fbObj, "GPU 1 FB lookup exact");
    expect(reg.get(0u)->asicInfo == &gpus[0].asicObj && reg.get(1u)->asicInfo == &gpus[1].asicObj,
           "per-GPU ASIC metadata isolated");
    expect(reg.get(0u)->dcnState == &gpus[0].dcnObj && reg.get(1u)->dcnState == &gpus[1].dcnObj,
           "per-GPU DCN state isolated");
    expect(reg.findByAccelService(&gpus[0].accelObj) == 0u, "accel service routes to owning GPU 0");

    // Attach GPUs 2 and 3 to reach kMaxGarnetGpus = 4.
    uint32_t idx2 = garnet_inst::kInvalidGpuIndex, idx3 = garnet_inst::kInvalidGpuIndex;
    expect(reg.claimDriver(gpus[2].pciRegId, 0x1002u, gpus[2].pciDevId, gpus[2].pciRevId,
                           &gpus[2].driverObj, &gpus[2].bringupObj, &gpus[2].asicObj, &idx2) && idx2 == 2u,
           "GPU 2 claims slot 2");
    expect(reg.claimDriver(gpus[3].pciRegId, 0x1002u, gpus[3].pciDevId, gpus[3].pciRevId,
                           &gpus[3].driverObj, &gpus[3].bringupObj, &gpus[3].asicObj, &idx3) && idx3 == 3u,
           "GPU 3 claims slot 3");
    expect(reg.activeDriverCount() == garnet_inst::kMaxGarnetGpus, "4 concurrent RDNA4 GPUs active");

    // 5th GPU must fail closed.
    uint32_t idx4 = 123u;
    expect(!reg.claimDriver(gpus[4].pciRegId, 0x1002u, gpus[4].pciDevId, gpus[4].pciRevId,
                            &gpus[4].driverObj, &gpus[4].bringupObj, &gpus[4].asicObj, &idx4),
           "5th GPU driver rejected when 4-GPU table is full");
    expect(idx4 == garnet_inst::kInvalidGpuIndex, "failed claim sets kInvalidGpuIndex");
    expect(!reg.claimPrimaryFb(gpus[4].pciRegId, &gpus[4].fbObj, &idx4),
           "5th GPU FB rejected when 4-GPU table is full");
}

void test_independent_teardown_and_slot_reuse() {
    garnet_inst::GarnetInstanceRegistry reg {};
    FakeGpu g0 { 0x2001ull, 0x7550u, 0xC0u, 1, 11, 21, 31, 41, 51 };
    FakeGpu g1 { 0x2002ull, 0x7590u, 0xC0u, 2, 12, 22, 32, 42, 52 };
    FakeGpu g2 { 0x2003ull, 0x7550u, 0xC3u, 3, 13, 23, 33, 43, 53 };

    uint32_t i0 = 99u, i1 = 99u;
    expect(reg.claimDriver(g0.pciRegId, 0x1002u, g0.pciDevId, g0.pciRevId,
                           &g0.driverObj, &g0.bringupObj, &g0.asicObj, &i0) && i0 == 0u,
           "g0 claimed slot 0");
    expect(reg.claimPrimaryFb(g0.pciRegId, &g0.fbObj, &i0) && i0 == 0u, "g0 FB joined slot 0");
    const uint64_t gen0 = reg.get(0u)->generation;

    expect(reg.claimDriver(g1.pciRegId, 0x1002u, g1.pciDevId, g1.pciRevId,
                           &g1.driverObj, &g1.bringupObj, &g1.asicObj, &i1) && i1 == 1u,
           "g1 claimed slot 1");
    expect(reg.claimPrimaryFb(g1.pciRegId, &g1.fbObj, &i1) && i1 == 1u, "g1 FB joined slot 1");

    // Release g0 driver while g0 FB is still stopping: primary driver promotes to slot 1,
    // g1 remains completely untouched, and slot 0 stays occupied until g0 FB also releases.
    expect(reg.releaseDriver(&g0.driverObj), "g0 driver released");
    expect(reg.primaryDriverIndex() == 1u && reg.primaryDriver() == &g1.driverObj,
           "primary driver cleanly promotes to GPU 1 after GPU 0 stop");
    expect(reg.driverAt(0u) == nullptr && reg.primaryFbAt(0u) == &g0.fbObj,
           "slot 0 clears driver but preserves FB until FB stops");
    expect(reg.driverAt(1u) == &g1.driverObj && reg.primaryFbAt(1u) == &g1.fbObj,
           "GPU 1 unaffected by GPU 0 teardown");

    // Releasing g0 FB frees slot 0 completely.
    expect(reg.releasePrimaryFb(&g0.fbObj), "g0 FB released");
    expect(reg.get(0u) == nullptr && reg.occupiedSlotCount() == 1u, "slot 0 fully freed");
    expect(reg.primaryFbIndex() == 1u && reg.primaryFb() == &g1.fbObj, "primary FB promotes to GPU 1");

    // New GPU g2 cleanly reuses freed slot 0 with a strictly newer generation counter.
    uint32_t i2 = 99u;
    expect(reg.claimDriver(g2.pciRegId, 0x1002u, g2.pciDevId, g2.pciRevId,
                           &g2.driverObj, &g2.bringupObj, &g2.asicObj, &i2) && i2 == 0u,
           "g2 reuses freed slot 0");
    expect(reg.get(0u)->generation > gen0, "reused slot increments generation");
    expect(reg.get(0u)->pciRegistryId == g2.pciRegId && reg.get(0u)->primaryFb == nullptr,
           "reused slot has zero stale state from prior GPU");
}

void test_out_of_range_and_duplicate_rejection() {
    garnet_inst::GarnetInstanceRegistry reg {};
    int drvA = 1, drvB = 2, fbA = 3, fbB = 4, ctx = 5;
    uint32_t idx = 0u;

    expect(!reg.claimDriver(0ull, 0x1002u, 0x7550u, 0xC0u, &drvA, &ctx, nullptr, &idx),
           "zero pciRegId rejected");
    expect(!reg.claimDriver(0x100ull, 0x1002u, 0x7550u, 0xC0u, nullptr, &ctx, nullptr, &idx),
           "null driver rejected");
    expect(!reg.claimPrimaryFb(0ull, &fbA, &idx), "zero pciRegId FB rejected");
    expect(!reg.claimPrimaryFb(0x100ull, nullptr, &idx), "null FB rejected");

    expect(reg.claimDriver(0x100ull, 0x1002u, 0x7550u, 0xC0u, &drvA, &ctx, nullptr, &idx), "valid claim succeeds");
    expect(!reg.claimDriver(0x100ull, 0x1002u, 0x7550u, 0xC0u, &drvB, &ctx, nullptr, &idx),
           "duplicate pciRegId driver rejected");
    expect(!reg.claimDriver(0x200ull, 0x1002u, 0x7550u, 0xC0u, &drvA, &ctx, nullptr, &idx),
           "duplicate driver pointer rejected");

    expect(reg.claimPrimaryFb(0x100ull, &fbA, &idx), "valid FB claim succeeds");
    expect(!reg.claimPrimaryFb(0x100ull, &fbB, &idx), "duplicate pciRegId FB rejected");
    expect(!reg.claimPrimaryFb(0x200ull, &fbA, &idx), "duplicate FB pointer rejected");

    expect(reg.get(garnet_inst::kMaxGarnetGpus) == nullptr, "out-of-range get(4) returns nullptr");
    expect(reg.get(garnet_inst::kInvalidGpuIndex) == nullptr, "get(kInvalidGpuIndex) returns nullptr");
    expect(reg.driverAt(garnet_inst::kMaxGarnetGpus) == nullptr, "driverAt(4) returns nullptr");
    expect(reg.primaryFbAt(99u) == nullptr, "primaryFbAt(99) returns nullptr");
    expect(!reg.attachDcnState(garnet_inst::kMaxGarnetGpus, &ctx), "attachDcnState out-of-range rejected");
    expect(!reg.attachDcnState(2u, &ctx), "attachDcnState on free slot rejected");
    expect(!reg.releaseDriver(&drvB), "releasing unregistered driver returns false");
    expect(!reg.releasePrimaryFb(&fbB), "releasing unregistered FB returns false");
}

} // namespace

int main() {
    test_dual_and_quad_rdna4_attach();
    test_independent_teardown_and_slot_reuse();
    test_out_of_range_and_duplicate_rejection();

    if (gFail != 0) {
        std::printf("garnet_instance_table_test: %d/%d FAILED\n", gFail, gChecks);
        return 1;
    }
    std::printf("garnet_instance_table_test: ALL PASS (%d checks)\n", gChecks);
    return 0;
}
