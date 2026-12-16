// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverDiag.cpp: Surviving root-only AccelExperiment diagnostic actions
// (PCIe/ReBAR/VRAM/session/app-allowlist/app-denylist/kill-switch/VCN-control/
// SDMA-DCC/G1-hangtest/G2-stat/DCN read-only). All retired fbname/pipeagdc/
// disp2/fbpublish/flipmode/modetrial verbs are permanently removed.

#include "GarnetDriver.hpp"

#include "GarnetAccelLink.hpp"
#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_sdma.h"
#include "amd/garnet_app_policy_pure.h"
#include "amd/garnet_dma_mapper.h"
#include "amd/garnet_hang_recovery_pure.h"
#include "amd/garnet_ioaccel_res.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/gmc_tlb83_pure.h"
#include "amd/native_disp.h"
#include "amd/native_disp_pure.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1c.h"
#include "amd/rebar_bartest_pure.h"
#include "amd/sdma_dcc.h"
#include "dcn/dcn.hpp"

namespace amdgpu {
bool n1c_kill_switch();
void n1c_set_kill_switch(bool on);
} // namespace amdgpu

IOReturn GarnetDriver::accelExperiment(uint32_t action, uint64_t arg, uint64_t *out, uint32_t outCap) {
    if (!out || outCap == 0u) return kIOReturnBadArgument;
    for (uint32_t i = 0u; i < outCap; ++i) out[i] = 0ull;
    if (action == 0u) {
        publishInterruptCounters();
        publishGfxOffProperties();
        return kIOReturnSuccess;
    }

    // Native AppleVTD / DMA telemetry & A/B readback benchmark (actions 117 & 118).
    // Dispatched strictly OUTSIDE ScopedGfxOffGuard (Rank 0) so dmabench's
    // IODMACommand::prepare()/complete() never runs under Rank 0.
    if (action == garnet_dma::kActDmaStat) {
        if (outCap < 8u) return kIOReturnBadArgument;
        if (arg == 0xFFFFFFFFull) {
            amdgpu::dma_telemetry_reset();
            garnet_dma::DmaTelemetrySnapshot st {};
            amdgpu::dma_telemetry_snapshot(&st);
            return garnet_dma::pack_dmastat_page(st, 0ull, out) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        garnet_dma::DmaTelemetrySnapshot st {};
        amdgpu::dma_telemetry_snapshot(&st);
        return garnet_dma::pack_dmastat_page(st, arg, out) ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    if (action == garnet_dma::kActDmaBench) {
        if (outCap < 8u) return kIOReturnBadArgument;
        const uint32_t iters = static_cast<uint32_t>(arg & 0xFFFFFFFFull);
        const uint32_t sizeB = static_cast<uint32_t>(arg >> 32);
        return amdgpu::ioaccel_res::run_dma_bench(bringup, iters, sizeB, out);
    }

    amdgpu::ScopedGfxOffGuard gfxGuard(devCtx);
    if (!gfxGuard.ok()) return gfxGuard.status();

    // VCN control verb (action 116)
    if (rdna4native::policy::vcn_control_is_action(action)) {
        return amdgpu::vcn5::control_verb(bringup, arg, out, outCap);
    }

    // Kill-switch verb (action 115: 0 = off, 1 = on, 2 = status query)
    if (rdna4native::policy::killswitch_is_action(action)) {
        if (outCap < 3u || !rdna4native::policy::killswitch_arg_ok(arg)) {
            return kIOReturnBadArgument;
        }
        if (arg == rdna4native::policy::kKillSwitchOff) {
            amdgpu::n1c_set_kill_switch(false);
        } else if (arg == rdna4native::policy::kKillSwitchOn) {
            amdgpu::n1c_set_kill_switch(true);
        }
        out[0] = amdgpu::n1c_kill_switch() ? 1ull : 0ull;
        out[1] = amdgpu::n1c_hung() ? 1ull : 0ull;
        out[2] = amdgpu::n1c_apps_enabled() ? 1ull : 0ull;
        return kIOReturnSuccess;
    }

    // Read-only display status verbs (dcnstate / ddcread / dmubring / dispcensus / region4 / scdc)
    if (action == 74u) {
        return static_cast<IOReturn>(rdna4dcn::state(arg, out, outCap));
    }
    if (action == 91u) {
        return static_cast<IOReturn>(rdna4dcn::ddcRead(arg, out, outCap));
    }
    if (action == 92u) {
        return static_cast<IOReturn>(rdna4dcn::dmubRing(arg, out, outCap));
    }
    if (action == 93u) {
        return static_cast<IOReturn>(rdna4dcn::dispCensus(arg, out, outCap));
    }
    if (action == 94u) {
        return static_cast<IOReturn>(rdna4dcn::region4Read(arg, out, outCap));
    }
    if (action == 99u) {
        return static_cast<IOReturn>(rdna4dcn::scdcRead(arg, out, outCap));
    }

    // Hang recovery & stats (actions 104, 106; kept disjoint from 100 = n1c_app_verb)
    static_assert(rdna4native::g1::kActHangDiag == 104u, "hang diag action must remain 104");
    static_assert(rdna4native::g1::kActHangTest != 100u, "hang test action must not collide with app verb 100");
    if (action == rdna4native::g1::kActHangDiag) {
        if (outCap < 5u) return kIOReturnBadArgument;
        return amdgpu::n1c_g1_verb(action, arg, bringup, out);
    }
    if (action == 106u) {
        if (outCap < 8u) return kIOReturnBadArgument;
        return amdgpu::n1c_g2_stat(arg, out);
    }

    // vramstat (action 108, read-only)
    if (action == rdna4disp::kActVramStat) {
        if (outCap < 4u || !rdna4disp::verb_args_ok(action, arg)) return kIOReturnBadArgument;
        if (!bringup.gmc.vram_alloc.is_inited()) return kIOReturnNotReady;
        uint64_t visFree = 0ull, hiFree = 0ull;
        amdgpu::n1c_vram_free_bytes_excl(bringup, &visFree, &hiFree);
        out[0] = 0ull;
        out[1] = bringup.gmc.vram_alloc.size();
        out[2] = visFree;
        out[3] = bringup.gmc.vram_alloc_hi.size();
        if (outCap > 4u) out[4] = hiFree;
        if (outCap > 5u) out[5] = bar0Limit;
        if (outCap > 6u) out[6] = bar0Size;
        if (outCap > 7u) out[7] = bar0Phys;
        if (outCap > 11u) {
            out[11] = (static_cast<uint64_t>(rebarMask) << 32) |
                      ((static_cast<uint64_t>(rebarCurMB) & 0xFFFFFFull) << 8) |
                      (rebarFound ? 1ull : 0ull);
        }
        return kIOReturnSuccess;
    }

    // bartest (action 109, direct BAR0 <-> SDMA bidirectional high-BAR check, never MM_INDEX)
    if (action == 109u) {
        if (amdgpu::n1c_hung()) {
            out[0] = rdna4rebar::kBtSdmaNotReady;
            return kIOReturnSuccess;
        }
        if (!vramMapBase || !bringup.gmc.vram_alloc.is_inited() || !bringup.sdma.instance[0].enabled) {
            out[0] = rdna4rebar::kBtSdmaNotReady;
            return kIOReturnSuccess;
        }
        const bool fullMode = rdna4rebar::is_full_bar_aperture(bar0Size, bar0Limit);
        const uint64_t visBase = vramBase + rdna4rebar::kVisAllocOffset;
        const uint64_t consOff = (bootFbPhys >= bar0Phys && bootFbSize > 0ull)
                                     ? (bootFbPhys - bar0Phys)
                                     : rdna4rebar::kNoConsole;
        uint64_t targets[rdna4rebar::kMaxBarTestTargets] {};
        uint32_t nTargets = 0u;
        const uint32_t planSt = rdna4rebar::bartest_plan_targets(
            fullMode, arg, visBase, bar0Limit, bar0Size, bringup.gmc.real_vram_size,
            consOff, bootFbSize, targets, &nTargets);
        if (planSt != rdna4rebar::kBtOk) {
            out[0] = planSt;
            return kIOReturnSuccess;
        }
        amdgpu::VRAMAllocation canary {}, scratch {};
        if (!amdgpu::n1c_vram_alloc_excl(bringup, rdna4rebar::kBarTestCanaryBytes, 65536ull, &canary)) {
            out[0] = rdna4rebar::kBtAllocFail;
            return kIOReturnSuccess;
        }
        if (!amdgpu::n1c_vram_alloc_excl(bringup, rdna4rebar::kBarTestCanaryBytes, 65536ull, &scratch)) {
            amdgpu::n1c_vram_free_excl(bringup, canary);
            out[0] = rdna4rebar::kBtAllocFail;
            return kIOReturnSuccess;
        }
        struct DirectBarOps {
            GarnetDriver *drv;
            void bar0_write32(uint64_t off, uint32_t val) {
                if (off + 4ull <= drv->bar0Limit) {
                    *reinterpret_cast<volatile uint32_t *>(drv->vramMapBase + off) = val;
                }
            }
            uint32_t bar0_read32(uint64_t off) {
                if (off + 4ull > drv->bar0Limit) return 0xFFFFFFFFu;
                return *reinterpret_cast<volatile uint32_t *>(drv->vramMapBase + off);
            }
            void wc_and_hdp_flush() {
                __asm__ volatile("sfence" ::: "memory");
                (void)amdgpu::gmc_hdp_flush(*drv->deviceContext());
            }
            void hdp_flush() {
                (void)amdgpu::gmc_hdp_flush(*drv->deviceContext());
            }
            bool gpu_copy(uint64_t srcMc, uint64_t dstMc, uint32_t bytes) {
                amdgpu::BringupContext *bc = drv->bringupContext();
                if (!bc || !bc->dev || !bc->sdma.instance[0].enabled || bytes == 0u) return false;
                const IOReturn rc = amdgpu::n1c_sdma_copy_locked(
                    *bc, srcMc, dstMc, bytes, 1000000ull);
                return rc == kIOReturnSuccess;
            }
        } ops { this };

        uint32_t passed = 0u;
        uint32_t finalSt = rdna4rebar::kBtOk;
        for (uint32_t i = 0u; i < nTargets; ++i) {
            amdgpu::VRAMAllocation blk {};
            if (!amdgpu::n1c_vram_alloc_at_excl(bringup, bringup.gmc.vram_start + targets[i],
                                                rdna4rebar::kBarTestBlockBytes, &blk)) {
                finalSt = rdna4rebar::kBtAllocFail;
                break;
            }
            rdna4rebar::BarTestPointIn pin {};
            pin.vramStart     = bringup.gmc.vram_start;
            pin.visBase       = visBase;
            pin.vramLimit     = bar0Limit;
            pin.bar0Size      = bar0Size;
            pin.vramBytes     = bringup.gmc.real_vram_size;
            pin.consoleOff    = consOff;
            pin.consoleLen    = bootFbSize;
            pin.targetOff     = targets[i];
            pin.lowCanaryOff  = canary.gpu_va - bringup.gmc.vram_start;
            pin.gpuScratchOff = scratch.gpu_va - bringup.gmc.vram_start;
            const rdna4rebar::BarTestPointOut res = rdna4rebar::bartest_run_point(ops, pin);
            amdgpu::n1c_vram_free_excl(bringup, blk);
            if (res.status != rdna4rebar::kBtOk) {
                finalSt = res.status;
                break;
            }
            ++passed;
        }
        amdgpu::n1c_vram_free_excl(bringup, scratch);
        amdgpu::n1c_vram_free_excl(bringup, canary);
        out[0] = finalSt;
        if (outCap > 1u) out[1] = passed;
        if (outCap > 2u) out[2] = nTargets;
        return kIOReturnSuccess;
    }

    // G4 app allowlist / denylist verbs (actions 100, 110, 111)
    if (action == 100u) {
        if (outCap < rdna4native::g4::kOutN) return kIOReturnBadArgument;
        return amdgpu::n1c_app_verb(arg, out);
    }
    if (action == 110u) {
        if (outCap < rdna4native::g4::kOutN) return kIOReturnBadArgument;
        return amdgpu::n1c_app_deny_verb(arg, out);
    }
    if (action == 111u) {
        if (outCap < 3u) return kIOReturnBadArgument;
        amdgpu::n1c_app_sel_stats(arg != 0ull, out, outCap);
        return kIOReturnSuccess;
    }

    // SDMA0_DCC_CNTL (+ SDMA1_DCC_CNTL on Navi 48) read/clear (action 62)
    if (action == 62u) {
        if (outCap < 2u) return kIOReturnBadArgument;
        if (!devCtx.ip.isResolved(amdgpu::IPBlock::GC, 0)) return kIOReturnNotReady;
        const uint32_t gcBase0 = devCtx.ip.getBase(amdgpu::IPBlock::GC, 0);
        const uint32_t reg = gcBase0 + RDNA4_SDMA0_DCC_CNTL_OFF;
        const uint32_t before = mmioRead32(reg);
        out[0] = before;
        if (arg == 1ull && before != 0xFFFFFFFFu) {
            const uint32_t after = rdna4_sdma_dcc_cleared(before);
            mmioWrite32(reg, after);
            out[1] = mmioRead32(reg);
        } else {
            out[1] = before;
        }
        if (devCtx.ip.isResolved(amdgpu::IPBlock::SDMA1)) {
            const uint32_t reg1 = gcBase0 + RDNA4_SDMA1_DCC_CNTL_OFF;
            const uint32_t before1 = mmioRead32(reg1);
            uint32_t after1 = before1;
            if (arg == 1ull && before1 != 0xFFFFFFFFu) {
                mmioWrite32(reg1, rdna4_sdma_dcc_cleared(before1));
                after1 = mmioRead32(reg1);
            }
            if (outCap > 2u) out[2] = before1;
            if (outCap > 3u) out[3] = after1;
        }
        return kIOReturnSuccess;
    }

    // VRAM pool statistics (action 50)
    if (action == 50u) {
        if (outCap < 4u) return kIOReturnBadArgument;
        uint64_t visFree = 0ull, hiFree = 0ull;
        amdgpu::n1c_vram_free_bytes_excl(bringup, &visFree, &hiFree);
        out[0] = bringup.gmc.real_vram_size;
        out[1] = bringup.gmc.visible_vram_size;
        out[2] = visFree;
        out[3] = hiFree;
        return kIOReturnSuccess;
    }

    // ReBAR / BAR0 summary (action 51)
    if (action == 51u) {
        if (outCap < 4u) return kIOReturnBadArgument;
        out[0] = bar0Phys;
        out[1] = bar0Size;
        out[2] = bar0Limit;
        out[3] = static_cast<uint64_t>(vramMB) << 20;
        return kIOReturnSuccess;
    }

    // Native display status read-only (actions 82 / 84)
    if (action == 82u || action == 84u) {
        if (outCap < 2u) return kIOReturnBadArgument;
        out[0] = rdna4disp_latched_on() ? 1ull : 0ull;
        out[1] = rdna4disp_is_armed() ? 1ull : 0ull;
        if (outCap >= 12u) {
            Rdna4DispFlipCounters fc {};
            rdna4disp_flip_counters(&fc);
            out[2]  = fc.vramFlips;
            out[3]  = fc.vramSameBo;
            out[4]  = fc.vramHeldBusy;
            out[5]  = fc.txnWaits;
            out[6]  = fc.txnTimeouts;
            out[7]  = fc.boRetired;
            out[8]  = fc.boQuarantined;
            out[9]  = fc.scanoutWriteWaits;
            out[10] = fc.scanoutWriteTimeouts;
            out[11] = fc.scanoutWriteHazard;
        }
        return kIOReturnSuccess;
    }

    // Retired verbs (fbname=78, pipeagdc=88, disp2=98, fbpublish=105, flipmode=76, modetrial=77, etc.)
    return kIOReturnUnsupported;
}
