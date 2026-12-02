// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_init.cpp) and adapted for Garnet IOKit kernel bringup,
// non-destructive S3/RunPM suspend-resume, and fail-closed teardown.

#include <string.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "amdgpu_ucode_extract.h"
#include "nbif_v6_3_1.h"

#define INIT_LOG(fmt, ...) AMDGPU_LOG("init", fmt, ##__VA_ARGS__)

void rdna4_sdmadcc_default(void);

namespace amdgpu {

bool n1c_rings_busy();

static bool idle_dpm_hw_busy(void *) {
    return n1c_rings_busy();
}

const char *stage_name(BringupStage s) {
    switch (s) {
    case BringupStage::None:            return "None";
    case BringupStage::IPDiscovery:     return "IPDiscovery";
    case BringupStage::IHInit:          return "IHInit";
    case BringupStage::GMCInit:         return "GMCInit";
    case BringupStage::PSPInit:         return "PSPInit";
    case BringupStage::PSPLoadSOS:      return "PSPLoadSOS";
    case BringupStage::PSPRingCreate:   return "PSPRingCreate";
    case BringupStage::TMRSetup:        return "TMRSetup";
    case BringupStage::PSPFwLoad:       return "PSPFwLoad";
    case BringupStage::SMUInit:         return "SMUInit";
    case BringupStage::IMUInit:         return "IMUInit";
    case BringupStage::RLCInit:         return "RLCInit";
    case BringupStage::CPInit:          return "CPInit";
    case BringupStage::MESInit:         return "MESInit";
    case BringupStage::GFXInit:         return "GFXInit";
    case BringupStage::SDMAInit:        return "SDMAInit";
    case BringupStage::PM4Test:         return "PM4Test";
    case BringupStage::ComputeDispatch: return "ComputeDispatch";
    }
    return "?";
}

static kern_return_t ensure_gfxhub_gart(BringupContext &ctx) {
    if (ctx.gfxhubReady) return kIOReturnSuccess;
    DeviceContext &dev = *ctx.dev;
    kern_return_t r = gmc_gfxhub_gart_enable(dev, ctx.gmc);
    if (r != kIOReturnSuccess) return r;
    gmc_hdp_flush(dev);
    r = gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    if (r != kIOReturnSuccess) return r;
    r = gart_init(dev, ctx.gmc, ctx.gart);
    if (r != kIOReturnSuccess) {
        INIT_LOG("gfxhub: gart_init failed (%#x)", r);
        return r;
    }
    ctx.gfxhubReady = true;
    INIT_LOG("gfxhub: GART live (pt=%#llx)", (unsigned long long)ctx.gmc.gart_pt_bus);
    return kIOReturnSuccess;
}

static void populate_uc_start_addrs(BringupContext &ctx) {
    // Parse RS64 start PCs from the staged firmware table payloads if available.
    if (const FwPayloadEntry *e = fw_loader_find(ctx.fw, PSPGfxFwType::RS64_MES)) {
        if (e->src && e->size >= 16u) {
            uint64_t addr = 0;
            if (ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MES] != 0u) {
                addr = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MES];
                (void)mes_set_uc_start_addr(ctx.mes, MESPipe::Sched, addr);
            }
        }
    }
    if (const FwPayloadEntry *e = fw_loader_find(ctx.fw, PSPGfxFwType::RS64_KIQ)) {
        if (e->src && e->size >= 16u) {
            if (ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_KIQ] != 0u) {
                (void)mes_set_uc_start_addr(ctx.mes, MESPipe::KIQ,
                                            ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_KIQ]);
            }
        }
    }
}

static kern_return_t init_nbif_doorbells(BringupContext &ctx) {
    DeviceContext &dev = *ctx.dev;
    const kern_return_t dr = doorbell_init(dev, dev.doorbell);
    if (dr != kIOReturnSuccess) return dr;

    const kern_return_t nr = nbif_v6_3_1_doorbell_path_init(dev, dev.bar2Phys);
    if (nr != kIOReturnSuccess) {
        INIT_LOG("init_nbif_doorbells: doorbell_path_init returned %#x", nr);
    }
    const uint32_t sdmaOff  = sdma_nbif_doorbell_range_offset(dev.doorbell.index);
    const uint32_t sdmaSize = sdma_nbif_doorbell_range_size(dev.doorbell.index);
    (void)nbif_v6_3_1_sdma_doorbell_range(dev, 0, true,
                                          static_cast<int>(sdmaOff),
                                          static_cast<int>(sdmaSize));
    ctx.doorbellPathReady = (nr == kIOReturnSuccess);
    return kIOReturnSuccess;
}

kern_return_t bringup_ip_discovery(BringupContext &ctx) {
    if (!ctx.dev) return kIOReturnBadArgument;
    if (!(ctx.dev->ip.isResolved(IPBlock::MP0) && ctx.dev->ip.isResolved(IPBlock::GC))) {
        return kIOReturnNotReady;
    }
    (void)init_nbif_doorbells(ctx);
    return kIOReturnSuccess;
}

static kern_return_t run_stage(BringupContext &ctx, BringupStage s) {
    if (!ctx.dev) return kIOReturnBadArgument;
    DeviceContext &dev = *ctx.dev;
    INIT_LOG("running stage %u (%s)", static_cast<unsigned>(s), stage_name(s));

    switch (s) {
    case BringupStage::None:
        return kIOReturnSuccess;

    case BringupStage::IPDiscovery:
        return bringup_ip_discovery(ctx);

    case BringupStage::IHInit: {
        (void)init_nbif_doorbells(ctx);
        ctx.ih.enable_cpu_intr = ctx.wantInterrupts;
        return ih_init_full(dev, ctx.ih);
    }

    case BringupStage::GMCInit:
        return gmc_init(dev, ctx.gmc);

    case BringupStage::PSPInit: {
        const kern_return_t r = psp_init(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        (void)psp_read_runtime_db(dev, ctx.psp, ctx.gmc.real_vram_size);
        return kIOReturnSuccess;
    }

    case BringupStage::PSPLoadSOS:
        return psp_load_sos(dev, ctx.psp);

    case BringupStage::PSPRingCreate: {
        const kern_return_t r = psp_ring_create(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        return psp_query_fw_reservation(dev, ctx.psp);
    }

    case BringupStage::TMRSetup:
        return psp_setup_tmr(dev, ctx.psp);

    case BringupStage::PSPFwLoad: {
        kern_return_t r = fw_loader_prepare(dev, ctx.psp, ctx.fw);
        if (r != kIOReturnSuccess) return r;
        const FirmwareLoader loader = fw_loader_make(ctx.fw);
        r = psp_load_non_psp_fw(dev, ctx.psp, loader);
        if (r != kIOReturnSuccess) return r;
        ctx.imu.microcode_loaded  = ctx.fw.imuPresent;
        ctx.rlc.microcode_loaded  = ctx.fw.rlcPresent;
        ctx.sdma.microcode_loaded = ctx.fw.sdmaPresent;
        populate_uc_start_addrs(ctx);
        return kIOReturnSuccess;
    }

    case BringupStage::SMUInit: {
        uint32_t echo = 0;
        kern_return_t r = smu_test_message(dev, &echo);
        if (r != kIOReturnSuccess) return r;

        uint32_t ver = 0;
        if (smu_get_version(dev, &ver) == kIOReturnSuccess) {
            ctx.smuVersion = ver;
        }
        ctx.smuOnline = true;
        dev.smuOnline = true;

        if (ctx.smuFullSetup) {
            r = smu_hw_init(dev, ctx.smu, smu_driver_table_mc(dev));
            if (r != kIOReturnSuccess) return r;
        }

        // Configure GFXOFF guard from boot-arg (default OFF unless garnet-gfxoff=1).
        uint32_t goArg = 0;
        const bool goPresent = PE_parse_boot_argn("garnet-gfxoff", &goArg, sizeof(goArg));
        bool armed = false;
        (void)gfx_off_boot_init(dev, ctx.smu, goPresent, goArg, &armed);
        ctx.gfxOffStatus = armed ? "armed" : (goPresent && goArg == 0u ? "disabled" : "off");
        if (ctx.smuFullSetup) {
            smu_idle_dpm_start(dev, ctx.smu, ctx.idleDpmEnabled, ctx.idleClamp,
                               &idle_dpm_hw_busy, nullptr, &idle_dpm_hw_busy, nullptr);
        }
        return kIOReturnSuccess;
    }

    case BringupStage::IMUInit:
        return imu_init_full(dev, ctx.imu);

    case BringupStage::RLCInit: {
        kern_return_t r = rlc_wait_for_autoload_complete(dev, ctx.rlc);
        if (r != kIOReturnSuccess) return r;
        return rlc_init_full(dev, ctx.gmc, ctx.rlc);
    }

    case BringupStage::CPInit: {
        ctx.cp.tmr_pfp_ic  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_PFP];
        ctx.cp.tmr_pfp_dc  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_PFP_P0];
        ctx.cp.tmr_me_ic   = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_ME];
        ctx.cp.tmr_me_dc   = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_ME_P0];
        ctx.cp.tmr_mec_ic  = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC];
        ctx.cp.tmr_mec_dc0 = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC_P0];
        ctx.cp.tmr_mec_dc1 = ctx.psp.tmr_fw_addr_by_type[PSPGfxFwType::RS64_MEC_P1];
        (void)doorbell_init(dev, dev.doorbell);
        kern_return_t r = cp_init_full(dev, ctx.gmc, ctx.cp, ctx.cpLegacyRb);
        if (r != kIOReturnSuccess) return r;
        r = ensure_gfxhub_gart(ctx);
        if (r != kIOReturnSuccess) return r;
        if (ctx.wantInterrupts) cp_set_eop_interrupt(dev, true);
        gmc_log_vm_faults(dev, ctx.gmc);
        return kIOReturnSuccess;
    }

    case BringupStage::MESInit: {
        const kern_return_t r = mes_init_full(dev, ctx.psp, ctx.gmc, ctx.mes);
        if (r != kIOReturnSuccess) {
            ctx.mesFailed = true;
            if (ctx.mesNonFatal) {
                INIT_LOG("MESInit failed (%#x) — continuing (garnet-mes-nonfatal=1)", r);
                return kIOReturnSuccess;
            }
            return r;
        }
        return kIOReturnSuccess;
    }

    case BringupStage::GFXInit: {
        const kern_return_t r = gfx_constants_init(dev, ctx.gfx);
        if (r != kIOReturnSuccess) return r;
        (void)rlc_set_clock_gating(dev, true, dev.ip.isResolved(IPBlock::SDMA1));
        return kIOReturnSuccess;
    }

    case BringupStage::SDMAInit: {
        const kern_return_t r = sdma_init_full(dev, ctx.psp, ctx.gmc, ctx.sdma);
        if (r != kIOReturnSuccess) return r;
        rdna4_sdmadcc_default();
        const kern_return_t cr = sdma_vram_copy_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.sdmaCopy);
        ctx.sdmaCopyPassed = (cr == kIOReturnSuccess);
        if (cr != kIOReturnSuccess) return cr;
        const kern_return_t sw = sdma_vram_copy_sweep(dev, ctx.gmc, ctx.sdma.instance[0]);
        if (sw != kIOReturnSuccess) return sw;
        if (ctx.sdmaQ1TestWant) (void)sdma_q1_self_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.sdmaQ1Test);
        if (ctx.sdmaQnTestWant) (void)sdma_qn_self_test(dev, ctx.gmc, ctx.sdma);
        if (ctx.srbmTestWant)   (void)sdma_srbm_self_test(dev, ctx.gmc, ctx.sdma.instance[0], &ctx.srbmTest);
        return kIOReturnSuccess;
    }

    case BringupStage::PM4Test: {
        if (!ctx.cpLegacyRb && !ctx.mesFailed) {
            kern_return_t r = cp_gfx_mqd_init(dev, ctx.cp);
            if (r != kIOReturnSuccess) return r;
            r = cp_map_gfx_kgq_mes(dev, ctx.cp, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kgqMapped = true;
        }

        ctx.cpRingTestPassed = (cp_ring_test(dev, ctx.cp, 1000000u) == kIOReturnSuccess);
        uint32_t eopFence = 0;
        ctx.cpEopPassed = (cp_submit_eop_test(dev, ctx.cp, 1000000u, &eopFence) == kIOReturnSuccess);
        ctx.cpWriteDataPassed = (cp_submit_write_data_test(dev, ctx.gmc, ctx.cp, 1000000u) == kIOReturnSuccess);

        if (ctx.wantKcq && !ctx.mesFailed) {
            kern_return_t kr = cp_compute_queue_alloc(dev, ctx.gmc, ctx.kcq, 0u, 0u);
            if (kr == kIOReturnSuccess) kr = cp_compute_mqd_init(dev, ctx.kcq);
            if (kr == kIOReturnSuccess) kr = cp_compute_mqd_publish(dev, ctx.kcq);
            if (kr == kIOReturnSuccess) kr = cp_compute_queue_map_mes(dev, ctx.kcq, ctx.mes);
            if (kr == kIOReturnSuccess) {
                ctx.kcqMapped = true;
                ctx.kcqTestPassed = (cp_compute_queue_test(dev, ctx.kcq, 1000000u) == kIOReturnSuccess);
            }
        }

        if (!ctx.cpEopPassed || !ctx.cpWriteDataPassed) return kIOReturnTimeout;
        if (ctx.smuOnline && ctx.smuFullSetup) {
            smu_idle_dpm_start(dev, ctx.smu, ctx.idleDpmEnabled, ctx.idleClamp,
                               &idle_dpm_hw_busy, nullptr, &idle_dpm_hw_busy, nullptr);
        }
        return kIOReturnSuccess;
    }

    case BringupStage::ComputeDispatch: {
        const kern_return_t r = compute_dispatch_test(dev, ctx.gmc, ctx.cp, &ctx.computeResult, ctx.hsaAbi);
        ctx.computePassed = (r == kIOReturnSuccess);
        if (ctx.computePassed && ctx.smuOnline && ctx.smuFullSetup) {
            smu_idle_dpm_start(dev, ctx.smu, ctx.idleDpmEnabled, ctx.idleClamp,
                               &idle_dpm_hw_busy, nullptr, &idle_dpm_hw_busy, nullptr);
        }
        return r;
    }
    }
    return kIOReturnUnsupported;
}

kern_return_t bringup_to(BringupContext &ctx, BringupStage target) {
    if (static_cast<uint32_t>(target) > static_cast<uint32_t>(BringupStage::Max)) {
        target = BringupStage::Max;
    }
    for (uint32_t s = static_cast<uint32_t>(ctx.reached) + 1u;
         s <= static_cast<uint32_t>(target);
         ++s) {
        const BringupStage st = static_cast<BringupStage>(s);
        const kern_return_t ret = run_stage(ctx, st);
        ctx.lastResult = ret;
        if (ret != kIOReturnSuccess) {
            ctx.failedAt = st;
            INIT_LOG("stage %s failed: %#x", stage_name(st), ret);
            return ret;
        }
        ctx.reached = st;
    }
    INIT_LOG("reached stage %s", stage_name(ctx.reached));
    return kIOReturnSuccess;
}

kern_return_t bringup_hw_suspend(BringupContext &ctx, bool sendPrepareUnload) {
    if (!ctx.dev) return kIOReturnNotReady;
    DeviceContext &dev = *ctx.dev;

    // 1. Stop idle DPM and disallow GFXOFF before touching GC/SDMA registers.
    smu_idle_dpm_stop(/*unclampGfxclk=*/false);
    if (dev.smuOnline) {
        (void)gfx_off_teardown(dev, ctx.smu);
    }

    // 2. Quiesce SDMA instances fail-closed (preserve VRAM/GART backing).
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        if (!ctx.sdma.instance[i].inited) continue;
        const kern_return_t qr = sdma_quiesce_for_teardown(dev, ctx.sdma.instance[i]);
        if (qr != kIOReturnSuccess) {
            INIT_LOG("hw_suspend: SDMA%u quiesce failed (%#x)", i, qr);
            return qr;
        }
    }

    // 3. Unmap kernel compute & graphics queues cleanly if MES is active.
    if (ctx.kcqMapped && ctx.mes.pipe[0].enabled) {
        (void)mes_remove_hw_queue(dev, ctx.mes, kMESQueueType_COMPUTE,
                                  ctx.kcq.pipe, ctx.kcq.queue, ctx.kcq.doorbell_index);
        ctx.kcqMapped = false;
        ctx.kcq.mapped = false;
    }
    if (ctx.kgqMapped && ctx.mes.pipe[0].enabled) {
        (void)mes_remove_hw_queue(dev, ctx.mes, kMESQueueType_GFX, 0u, 0u, ctx.cp.doorbell_index);
        ctx.kgqMapped = false;
        ctx.cp.kgq_mapped = false;
    }

    // 4. Halt CP / MEC / MES and disable IH ring.
    if (ctx.cp.inited) {
        cp_set_eop_interrupt(dev, false);
        (void)cp_enable(dev, false);
        (void)cp_compute_enable(dev, false);
    }
    if (ctx.mes.pipe[0].enabled || ctx.mes.pipe[1].enabled) {
        (void)mes_enable(dev, ctx.mes, false);
    }
    if (ctx.ih.inited) {
        ih_fini(dev, ctx.ih);
    }

    // 5. Notify MP1 before S3 entry when requested (skipped on Runtime PM BACO path).
    if (sendPrepareUnload && dev.smuOnline) {
        const kern_return_t sr = smu_prepare_mp1_for_unload(dev);
        if (sr != kIOReturnSuccess) {
            INIT_LOG("hw_suspend: smu_prepare_mp1_for_unload failed (%#x)", sr);
            return sr;
        }
        dev.smuOnline = false;
    }

    ctx.gfxhubReady = false;
    return kIOReturnSuccess;
}

kern_return_t bringup_hw_resume(BringupContext &ctx, BringupStage target, bool skipPspStages) {
    if (!ctx.dev) return kIOReturnNotReady;
    DeviceContext &dev = *ctx.dev;

    gfx_off_s3_reset(dev, ctx.smu);
    (void)init_nbif_doorbells(ctx);

    // Re-program IH and MMHUB GART over existing allocations.
    if (ctx.ih.inited) {
        kern_return_t r = ih_enable_ring(dev, ctx.ih);
        if (r != kIOReturnSuccess) return r;
        (void)ih_program_msi_storm(dev, ctx.ih);
    }
    if (ctx.gmc.gart_pt_bus != 0u) {
        const kern_return_t r = gmc_mmhub_gart_enable(dev, ctx.gmc);
        if (r != kIOReturnSuccess) return r;
        (void)gmc_hdp_flush(dev);
        (void)gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, 0u, 0u);
    }

    // Re-run PSP firmware loading if SOS did not survive sleep/BACO.
    if (!skipPspStages && static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::PSPFwLoad)) {
        kern_return_t r = psp_ring_create(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        (void)psp_query_fw_reservation(dev, ctx.psp);
        r = psp_setup_tmr(dev, ctx.psp);
        if (r != kIOReturnSuccess) return r;
        const FirmwareLoader loader = fw_loader_make(ctx.fw);
        r = psp_load_non_psp_fw(dev, ctx.psp, loader);
        if (r != kIOReturnSuccess) return r;
        populate_uc_start_addrs(ctx);
    }

    // Re-run SMU, RLC, CP+GFXHUB, MES, GFX, SDMA, and queue remapping over preserved arenas.
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::SMUInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::SMUInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::RLCInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::RLCInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::CPInit)) {
        ctx.gfxhubReady = false;
        const kern_return_t r = run_stage(ctx, BringupStage::CPInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::MESInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::MESInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::GFXInit)) {
        const kern_return_t r = run_stage(ctx, BringupStage::GFXInit);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::SDMAInit)) {
        const kern_return_t r = sdma_init_full(dev, ctx.psp, ctx.gmc, ctx.sdma);
        if (r != kIOReturnSuccess) return r;
    }
    if (static_cast<uint32_t>(target) >= static_cast<uint32_t>(BringupStage::PM4Test)) {
        if (!ctx.cpLegacyRb && !ctx.mesFailed) {
            kern_return_t r = cp_gfx_mqd_init(dev, ctx.cp);
            if (r == kIOReturnSuccess) r = cp_map_gfx_kgq_mes(dev, ctx.cp, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kgqMapped = true;
        }
        if (ctx.kcq.inited && !ctx.mesFailed) {
            kern_return_t r = cp_compute_mqd_init(dev, ctx.kcq);
            if (r == kIOReturnSuccess) r = cp_compute_mqd_publish(dev, ctx.kcq);
            if (r == kIOReturnSuccess) r = cp_compute_queue_map_mes(dev, ctx.kcq, ctx.mes);
            if (r != kIOReturnSuccess) return r;
            ctx.kcqMapped = true;
        }
    }

    if (ctx.smuOnline && ctx.smuFullSetup) {
        smu_idle_dpm_start(dev, ctx.smu, ctx.idleDpmEnabled, ctx.idleClamp,
                           &idle_dpm_hw_busy, nullptr, &idle_dpm_hw_busy, nullptr);
    }

    ctx.reached = target;
    return kIOReturnSuccess;
}

kern_return_t bringup_teardown(BringupContext &ctx) {
    if (!ctx.dev) return kIOReturnSuccess;
    DeviceContext &dev = *ctx.dev;

    // 1. Quiesce live hardware first; fail closed if any engine refuses to stop.
    const kern_return_t suspendRc = bringup_hw_suspend(ctx, /*sendPrepareUnload=*/false);
    if (suspendRc != kIOReturnSuccess) {
        INIT_LOG("teardown: hw_suspend failed (%#x) — retaining DMA allocations", suspendRc);
        return suspendRc;
    }

    // 2. Release CPU & VRAM allocations in reverse dependency order.
    for (uint32_t i = 0; i < kSDMAInstanceCount; ++i) {
        sdma_release_storage(ctx.gmc, ctx.sdma.instance[i]);
    }
    cp_compute_queue_release(ctx.gmc, ctx.kcq);
    cp_release_storage(ctx.cp);
    mes_release_storage(ctx.gmc, ctx.mes);
    ih_release(ctx.ih);
    psp_release(ctx.psp);
    ctx.gart = GARTContext{};
    gmc_release_resources(ctx.gmc);

    ctx.reached = BringupStage::None;
    return kIOReturnSuccess;
}

} // namespace amdgpu
