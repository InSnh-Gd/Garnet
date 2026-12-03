// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_hang_recovery.cpp: G1/G2 hang detection, guilty-session blame via
// ring owner log, bounded MES queue reset & park-root recovery, session
// poisoning, and sticky HUNG quarantine latch.

#include "garnet_submit_internal.hpp"

namespace amdgpu {

namespace {

volatile uint32_t gHungLatch { 0u };

} // namespace

bool n1c_hung() {
    return __atomic_load_n(&gHungLatch, __ATOMIC_ACQUIRE) != 0u;
}

bool n1c_g1_latched_on() {
    uint32_t v = __atomic_load_n(&gG1Latch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 0u;
        const bool present = PE_parse_boot_argn("garnet-g1", &arg, sizeof(arg));
        v = rdna4native::g1::latch_value(present, arg);
        __atomic_store_n(&gG1Latch, v, __ATOMIC_RELEASE);
    }
    return rdna4native::g1::latch_is_on(v);
}

void hang_log(const char *tag, uint64_t emitted, uint64_t retired) {
    uint32_t fLo = 0u, fHi = 0u;
    uint64_t fAddr = 0ull;
    fault_snap(&fLo, &fHi, &fAddr);
    AMDGPU_LOG("hang", "%s: emitted=%llu retired=%llu faultLo=0x%08x faultHi=0x%08x faultAddr=0x%llx",
               tag ? tag : "hang",
               (unsigned long long)emitted, (unsigned long long)retired,
               fLo, fHi, (unsigned long long)fAddr);
}

void hang_announce(const char *why) {
    const uint32_t prev = __atomic_exchange_n(&gHungLatch, 1u, __ATOMIC_ACQ_REL);
    if (prev == 0u) {
        {
            ScopedLock hl(gHangLock);
            (void)hang_latch_wait(gHang);
            (void)hang_latch_wait(gKcqHang);
        }
        hang_log(why ? why : "HUNG-LATCHED",
                 __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE), gfx_seq_read());
        if (gCtx && gCtx->dev) {
            gSdmaUserRings.quarantineOnHang(*gCtx->dev);
        }
        gIosurfaceShadow.quarantineOnHang();
        gTimelineMgr.quarantineOnHang();
        gMesUmq.quarantineOnHang();
        garnet_accel_link::hung_latched();
        rdna4disp_on_hung_latched();
        n1c_irq_notify();
    }
}

IOReturn hang_poll() {
    if (n1c_hung()) return kIOReturnAborted;
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t gfxR = gfx_seq_read();
    bool gfxTimedOut = false;
    {
        ScopedLock hl(gHangLock);
        gfxTimedOut = hang_detect(gHang, gfxR, gfxE, nowNs);
    }
    if (gfxTimedOut) {
        return hang_from_wait(0u, kMaxSessions, 0u, "gfx-poll-expired");
    }

    const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const uint64_t kcqR = kcq_seq_read();
    bool kcqTimedOut = false;
    {
        ScopedLock hl(gHangLock);
        kcqTimedOut = hang_detect(gKcqHang, kcqR, kcqE, nowNs);
    }
    if (kcqTimedOut) {
        return hang_from_wait(1u, kMaxSessions, 0u, "kcq-poll-expired");
    }
    return kIOReturnSuccess;
}

IOReturn g2_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited) {
        hang_announce(why ? why : "g2-no-ctx");
        return kIOReturnAborted;
    }

    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) {
        ++gG2Stat.attempts;
        AMDGPU_LOG("hang", "g2_recover: GFXOFF guard failed (%#x)", gfxGuard.status());
        hang_announce("g2-gfxoff-failed");
        return kIOReturnAborted;
    }

    ScopedLock rl(gRingLock);
    ++gG2Stat.attempts;
    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t retired = gfx_seq_read();
    uint32_t guiltySlot = suspectSlot;
    uint32_t guiltyId   = suspectId;
    if (guiltySlot >= kMaxSessions) {
        const rdna4native::g2::Guilty g = rdna4native::g2::guilty_of(gOwners, retired, emitted);
        if (g.known && g.slot != rdna4native::g2::kOwnerKernel && g.slot < kMaxSessions) {
            guiltySlot = g.slot;
            guiltyId   = g.sessId;
        }
    }

    if (guiltySlot < kMaxSessions && guiltyId != 0u) {
        Session *gs = __atomic_load_n(&gSlot[guiltySlot], __ATOMIC_ACQUIRE);
        if (gs && __atomic_load_n(&gs->id, __ATOMIC_ACQUIRE) == guiltyId) {
            __atomic_store_n(&gs->poisoned, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gs->guilty, true, __ATOMIC_RELEASE);
            if (gParkRootPa != 0ull) {
                ScopedLock vl(gVmidLock);
                const uint32_t bv = __atomic_load_n(&gs->boundVmid, __ATOMIC_ACQUIRE);
                const bool stillOwns = (bv != 0u) &&
                    (gs->ws ? (bv == kNativeVmid)
                            : (gVmidPool.ownerOf(bv) == reinterpret_cast<uintptr_t>(gs)));
                if (stillOwns) {
                    (void)program_root(bv, gParkRootPa);
                    (void)flush_vmid(bv);
                }
            }
        }
    }

    auto &dev = *gCtx->dev;
    auto &cp  = gCtx->cp;
    auto &mes = gCtx->mes;

    // Reset and re-map KGQ via MES.
    const kern_return_t resetKr = mes_reset_legacy_gfx_queue(
        dev, mes, 0u, 0u, 0u, cp.mqd_bus, cp.doorbell_index, cp.wptr_gpu_addr);
    const uint32_t rmFlags = mes_remove_after_reset_flags(resetKr == kIOReturnSuccess, mes.sched_version);
    const kern_return_t rmKr = mes_remove_hw_queue_flags(
        dev, mes, kMESQueueType_GFX, 0u, 0u, cp.doorbell_index, rmFlags);
    if (rmKr != kIOReturnSuccess) {
        ++gG2Stat.failReset;
        hang_announce("g2-remove-failed");
        return kIOReturnAborted;
    }

    if (cp.ring_cpu) bzero(cp.ring_cpu, cp.ring_size_dwords * sizeof(uint32_t));
    cp.wptr = 0ull;
    if (cp.rptr_cpu) *cp.rptr_cpu = 0u;
    if (cp.wb_cpu) {
        *reinterpret_cast<volatile uint64_t *>(
            static_cast<uint8_t *>(cp.wb_cpu) + kCPWBOffsetWptr) = 0ull;
    }
    if (volatile uint64_t *slot = gfx_seq_slot()) {
        *slot = emitted;
        sysmem_wmb();
    }
    __atomic_store_n(&gGfxRetired, emitted, __ATOMIC_RELEASE);

    const kern_return_t mqdKr = cp_gfx_mqd_init(dev, cp);
    const kern_return_t mapKr = (mqdKr == kIOReturnSuccess) ? cp_map_gfx_kgq_mes(dev, cp, mes) : mqdKr;
    if (mapKr != kIOReturnSuccess) {
        ++gG2Stat.failMap;
        hang_announce("g2-remap-failed");
        return kIOReturnAborted;
    }

    const kern_return_t probeKr = cp_ring_test(dev, cp, 500000ull);
    if (probeKr != kIOReturnSuccess) {
        ++gG2Stat.failProbe;
        hang_announce("g2-probe-failed");
        return kIOReturnAborted;
    }

    ++gG2Stat.ok;
    gmc_clear_vm_faults(dev, gCtx->gmc);
    garnet_telem::ring_acct_reset(gGfxAcct, emitted, n1c_now_ns());
    n1c_irq_notify();
    AMDGPU_LOG("hang", "g2_recover OK why=%s guiltySlot=%u id=%u", why ? why : "?", guiltySlot, guiltyId);
    return kIOReturnSuccess;
}

IOReturn hang_from_wait(uint32_t ringKind, uint32_t suspectSlot, uint32_t suspectId, const char *why) {
    if (n1c_hung()) return kIOReturnAborted;
    if (ringKind == 1u) {
        const IOReturn rc = kcq_recover(why, suspectSlot, suspectId);
        return (rc == kIOReturnSuccess) ? kIOReturnTimeout : rc;
    }
    if (!gCtx || !gCtx->mes.sched_ucode_loaded) {
        hang_announce(why ? why : "gfx-hang-no-mes");
        return kIOReturnAborted;
    }
    const IOReturn rc = g2_recover(why, suspectSlot, suspectId);
    return (rc == kIOReturnSuccess) ? kIOReturnTimeout : rc;
}

IOReturn gpu_gate(Session *s) {
    if (n1c_hung()) return kIOReturnAborted;
    if (s && __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
    return kIOReturnSuccess;
}

// ---- G1 / G2 diagnostic verbs ----------------------------------------------
IOReturn n1c_g1_verb(uint32_t action, uint64_t arg, BringupContext &ctx, uint64_t *o) {
    (void)ctx;
    if (!o) return kIOReturnBadArgument;
    if (!n1c_g1_latched_on()) return kIOReturnUnsupported;
    o[0] = n1c_hung() ? 1ull : 0ull;
    o[1] = gG2Stat.attempts;
    o[2] = gG2Stat.ok;
    o[3] = gKcqResetStat.attempts;
    o[4] = gKcqResetStat.ok;
    if (action == 104u && arg == 1ull) {
        return g2_recover("g1-diag-trigger", kMaxSessions, 0u);
    }
    if (action == 104u && arg == 2ull) {
        return kcq_recover("g1-diag-kcq", kMaxSessions, 0u);
    }
    return kIOReturnSuccess;
}

IOReturn n1c_g2_stat(uint64_t page, uint64_t *o) {
    if (!o) return kIOReturnBadArgument;
    if (page == 0ull) {
        o[0] = n1c_hung() ? 1ull : 0ull;
        o[1] = gG2Stat.attempts;
        o[2] = gG2Stat.ok;
        o[3] = gG2Stat.failReset;
        o[4] = gG2Stat.failMap;
        o[5] = gG2Stat.failProbe;
        o[6] = gKcqResetStat.attempts;
        o[7] = gKcqResetStat.ok;
    } else {
        o[0] = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        o[1] = gfx_seq_read();
        o[2] = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        o[3] = kcq_seq_read();
        o[4] = __atomic_load_n(&gActiveSessions, __ATOMIC_ACQUIRE);
        o[5] = __atomic_load_n(&gGlobalPrtMaps, __ATOMIC_RELAXED);
        o[6] = __atomic_load_n(&gGpuTotalBusyNs, __ATOMIC_RELAXED);
        o[7] = 0ull;
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
