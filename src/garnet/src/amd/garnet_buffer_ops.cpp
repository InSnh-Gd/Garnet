// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_buffer_ops.cpp: Bounded RDNA4N_SEL_BUFFER_COPY/FILL via protected
// kernel IB page (kBufferIbVa), SDMA0/GFX-PT high-VRAM zeroing, and async
// GL2 invalidation for DCC->non-DCC VRAM reuse.

#include "garnet_submit_internal.hpp"

namespace amdgpu {

namespace {

// Allocate and map the session's protected 4 KiB buffer-op IB page at kBufferIbVa (0x1000).
IOReturn ensure_buffer_ib_locked(Session *s) {
    if (!s || !gCtx || !gCtx->dev || s->rootPa == 0ull) return kIOReturnNotReady;
    if (s->bufIbVram.size != 0ull) return kIOReturnSuccess;

    VRAMAllocation a {};
    {
        ScopedLock vp(gVramPoolLock);
        if (!gCtx->gmc.vram_alloc.alloc(kPage, kPage, &a)) return kIOReturnNoMemory;
        const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
        if (!bar0_range_ok(*gCtx->dev, off, kPage)) {
            gCtx->gmc.vram_alloc.free(a);
            return kIOReturnNoSpace;
        }
        bar0_memset_vram(*gCtx->dev, off, 0u, kPage);
        storeFence();
        telemetry_v2_sync_vram(gCtx);
    }

    uint32_t ptRc = kOk;
    {
        ScopedLock vp(gVramPoolLock);
        PtMem mem{ s };
        const PtSnap snap = mem.snapshot();
        const uint64_t lf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE, false, false, false);
        ptRc = pt_map(s->rootPa, kBufferIbVa, 1ull, pa_of_mc(a.gpu_va), lf, mem, false);
        if (ptRc != kOk) {
            pt_unmap(s->rootPa, kBufferIbVa, 1ull, mem);
            mem.rollback(snap, s->rootPa, kBufferIbVa, 1ull);
            gCtx->gmc.vram_alloc.free(a);
            telemetry_v2_sync_vram(gCtx);
            return static_cast<IOReturn>(ptRc);
        }
        storeFence();
    }

    s->bufIbVram = a;
    (void)session_flush_if_bound(s);
    return kIOReturnSuccess;
}

} // namespace

IOReturn n1c_buffer_op(const N1cRef &ref, const rdna4n_buffer_op *in, bool fill, uint64_t *seqOut) {
    if (!in || !seqOut) return kIOReturnBadArgument;
    *seqOut = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    struct BufferEnv {
        Session *s;

        uint32_t gate() const {
            return static_cast<uint32_t>(gpu_gate(s));
        }

        BufferBo bo(uint32_t h) const {
            if (h == 0u || h >= RDNA4N_MAX_BOS || !s->boUsed[h]) {
                return BufferBo{ 0ull, false, false };
            }
            const Bo &b = s->bo[h];
            return BufferBo{ b.size, true, b.kind == kBoHost };
        }

        const VaEnt *maps() const { return s->maps; }
        uint32_t map_count() const { return s->vaHighWater; }

        uint32_t idle() {
            const BufferFlight fl { s->bufIbFlightSeq, s->bufIbFlightId };
            if (buffer_reset_loses(fl, s->id, gfx_seq_read())) {
                uint64_t retired = 0ull;
                const IOReturn wrc = wait_gfx_seq(fl.seq, kWaitCapNs, &retired);
                if (wrc != kIOReturnSuccess) return static_cast<uint32_t>(wrc);
            }
            return kOk;
        }

        uint32_t prepare() {
            return static_cast<uint32_t>(ensure_buffer_ib_locked(s));
        }

        uint32_t submit(const uint32_t *packet, uint32_t dwords, uint64_t *seqOut) {
            if (!gCtx || !gCtx->dev || s->bufIbVram.size == 0ull) return kNotReady;
            const uint64_t off = s->bufIbVram.gpu_va - gCtx->gmc.vram_start;
            const uint64_t bytes = static_cast<uint64_t>(dwords) * sizeof(uint32_t);
            if (bytes > kPage || !bar0_range_ok(*gCtx->dev, off, bytes)) return kBadArg;
            bar0_memcpy_to_vram(*gCtx->dev, off, packet, bytes);
            storeFence();
            (void)gmc_hdp_flush(*gCtx->dev);

            uint32_t vmid = 0u;
            const IOReturn brc = vmid_bind_for_submit(s, &vmid);
            if (brc != kIOReturnSuccess) return static_cast<uint32_t>(brc);

            const uint64_t ibVa = kBufferIbVa;
            const uint32_t ibBytes = static_cast<uint32_t>(bytes);
            uint64_t seq = 0ull;
            const IOReturn src = ring_submit(s, vmid, &ibVa, &ibBytes, 1u, false, 0ull, &seq);
            vmid_end_submit(s, vmid);
            if (src != kIOReturnSuccess) return static_cast<uint32_t>(src);

            s->bufIbFlightSeq = seq;
            s->bufIbFlightId  = s->id;
            *seqOut = seq;
            return kOk;
        }
    } env { s };

    uint64_t seq = 0ull;
    const uint32_t rc = buffer_run(env, *in, fill, &seq);
    IOLockUnlock(s->lock);
    if (rc == kOk) {
        *seqOut = seq;
    }
    return static_cast<IOReturn>(rc);
}

// Zero a VRAM range via SDMA0 CONSTANT_FILL (or BAR0 fallback when visible).
// Serialized under gSdmaLock so concurrent BO clears, S3 copies, and bartest
// never race on sdma.instance[0].wptr or kSDMAWBFenceOffset.
void n1c_sdma_lock() {
    n1c_ensure_locks();
    if (gSdmaLock) IOLockLock(gSdmaLock);
}

void n1c_sdma_unlock() {
    if (gSdmaLock) IOLockUnlock(gSdmaLock);
}

IOReturn n1c_sdma_copy_locked(BringupContext &ctx, uint64_t srcMc, uint64_t dstMc,
                              uint32_t bytes, uint64_t timeoutUs) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled || bytes == 0u) return kIOReturnNotReady;
    n1c_ensure_locks();
    ScopedLock sl(gSdmaLock);
    return sdma_copy_linear_test(*ctx.dev, ctx.sdma.instance[0], srcMc, dstMc, bytes, timeoutUs);
}

IOReturn bo_zero_sdma_unlocked(uint64_t mc, uint64_t bytes) {
    if (!gCtx || !gCtx->dev || bytes == 0ull) return kIOReturnNotReady;
    const uint64_t vramOff = mc - gCtx->gmc.vram_start;
    if (bar0_range_ok(*gCtx->dev, vramOff, bytes)) {
        bar0_memset_vram(*gCtx->dev, vramOff, 0u, bytes);
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);
        return kIOReturnSuccess;
    }

    n1c_ensure_locks();
    ScopedLock sl(gSdmaLock);

    auto &sdma = gCtx->sdma.instance[0];
    if (!sdma.enabled || !sdma.wb_cpu) return kIOReturnNotReady;

    // Emit bounded SDMA0 CONSTANT_FILL (opcode 11) + GCR rinse + FENCE chunks.
    constexpr uint32_t kSdmaOpConstFill = 11u;
    constexpr uint32_t kSdmaFillMax     = 0x003FFF00u; // < 4 MiB, 256 B aligned
    constexpr uint64_t kSdmaChunkTimeoutUs = 500000ull; // 500 ms per chunk
    uint64_t off = 0ull;
    while (off < bytes) {
        const uint64_t rem = bytes - off;
        const uint32_t chunk = rem > kSdmaFillMax ? kSdmaFillMax : static_cast<uint32_t>(rem);
        const uint64_t dst = mc + off;
        uint32_t fenceVal = static_cast<uint32_t>(sdma.wptr + 1u);
        if (fenceVal == 0u) fenceVal = 1u; // Never match pre-zeroed 0u writeback slot
        uint32_t pkt[16] {};
        uint32_t k = 0u;
        pkt[k++] = SDMA_PKT_HEADER_OP(kSdmaOpConstFill) | (2u << 30); // dword fill
        pkt[k++] = static_cast<uint32_t>(dst & 0xFFFFFFFFull);
        pkt[k++] = static_cast<uint32_t>(dst >> 32);
        pkt[k++] = 0u; // fill value = 0
        pkt[k++] = chunk - 1u;
        uint32_t gcr[5] {};
        (void)rdna4_sdma_gcr_req(gcr);
        for (uint32_t g = 0u; g < 5u; ++g) pkt[k++] = gcr[g];
        const uint64_t fenceMc = sdma.wb_bus + kSDMAWBFenceOffset;
        pkt[k++] = sdma_fence_header();
        pkt[k++] = static_cast<uint32_t>(fenceMc & 0xFFFFFFFFull);
        pkt[k++] = static_cast<uint32_t>(fenceMc >> 32);
        pkt[k++] = fenceVal;

        sdma_wb_write32(*gCtx->dev, sdma, kSDMAWBFenceOffset, 0u);
        const kern_return_t wkr = sdma_ring_write(*gCtx->dev, sdma, pkt, k);
        if (wkr != kIOReturnSuccess) return wkr;
        const kern_return_t kr = sdma_kick_doorbell(*gCtx->dev, sdma);
        if (kr != kIOReturnSuccess) return kr;

        bool done = false;
        uint64_t elapsedUs = 0ull;
        while (elapsedUs < kSdmaChunkTimeoutUs) {
            if (sdma_wb_read32(*gCtx->dev, sdma, kSDMAWBFenceOffset) == fenceVal) {
                done = true;
                break;
            }
            const uint32_t stepUs = adaptive_wait_step_us(elapsedUs);
            if (stepUs >= 1000u) IOSleep(stepUs / 1000u);
            else                 IODelay(stepUs);
            elapsedUs += stepUs;
        }
        if (!done) return kIOReturnTimeout;
        off += chunk;
    }
    return kIOReturnSuccess;
}

namespace {

constexpr uint64_t  kClearDstVa    = 0x00200000ull; // 2 MiB aligned clear window
constexpr uintptr_t kClearOwnerTag = 0x434C525054ULL;

Session        gClearSess   {};
VRAMAllocation gClearIbVram {};
uint32_t      *gClearIbCpu  { nullptr };
bool           gClearInited { false };

IOReturn ensure_clear_pt_locked() {
    if (gClearInited && gClearSess.rootPa != 0ull && gClearIbVram.size == kClearIbBytes && gClearIbCpu != nullptr) {
        return kIOReturnSuccess;
    }
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;

    if (!gClearIbCpu) {
        gClearIbCpu = static_cast<uint32_t *>(IOMalloc(kClearIbBytes));
        if (!gClearIbCpu) return kIOReturnNoMemory;
    }

    if (gClearIbVram.size == 0ull) {
        VRAMAllocation a {};
        ScopedLock vp(gVramPoolLock);
        if (!gCtx->gmc.vram_alloc.alloc(kClearIbBytes, kPage, &a)) return kIOReturnNoMemory;
        const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
        if (!bar0_range_ok(*gCtx->dev, off, kClearIbBytes)) {
            gCtx->gmc.vram_alloc.free(a);
            return kIOReturnNoSpace;
        }
        bar0_memset_vram(*gCtx->dev, off, 0u, kClearIbBytes);
        storeFence();
        gClearIbVram = a;
        telemetry_v2_sync_vram(gCtx);
    }

    if (gClearSess.rootPa == 0ull) {
        gClearSess.pagesInBlk = 4u;
        gClearSess.tlbSeq = 1ull;
        ScopedLock vp(gVramPoolLock);
        PtMem mem{ &gClearSess };
        const uint64_t root = mem.alloc_page();
        if (root == 0ull) return kIOReturnNoMemory;
        const uint64_t ibLf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE,
                                         false, false, false);
        const uint32_t ibPages = kClearIbBytes >> kPageShift;
        const uint32_t prc = pt_map(root, kBufferIbVa, ibPages, pa_of_mc(gClearIbVram.gpu_va), ibLf, mem, false);
        if (prc != kOk) {
            pt_unmap(root, kBufferIbVa, ibPages, mem);
            return static_cast<IOReturn>(prc);
        }
        storeFence();
        gClearSess.rootPa = root;
    }

    gClearInited = true;
    return kIOReturnSuccess;
}

IOReturn grab_clear_vmid(uint32_t *outVmid) {
    if (!outVmid) return kIOReturnBadArgument;
    *outVmid = 0u;
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        rdna4vmid::Grant grant {};
        rdna4vmid::Result gr = rdna4vmid::Result::Busy;
        {
            ScopedLock vl(gVmidLock);
            gr = gVmidPool.grab(kClearOwnerTag, gClearSess.rootPa, ++gClearSess.tlbSeq, grant);
            if (gr == rdna4vmid::Result::Ok) {
                const IOReturn prc = ctx_prepare_vmid(grant.vmid, gClearSess.rootPa);
                if (prc != kIOReturnSuccess) return prc;
                const IOReturn frc = flush_vmid(grant.vmid);
                if (frc != kIOReturnSuccess) {
                    (void)gVmidPool.quarantine(kClearOwnerTag, grant.vmid);
                    return frc;
                }
                (void)gVmidPool.flushComplete(kClearOwnerTag, grant.vmid, grant.flushSeq);
                // Pin VMID under gVmidLock for the entire multi-chunk clear loop so no
                // concurrent session can steal it between 64 MiB chunks.
                gVmidPool.beginSubmit(grant.vmid);
                *outVmid = grant.vmid;
                return kIOReturnSuccess;
            }
        }
        if (gr != rdna4vmid::Result::Busy) return kIOReturnNoResources;
        // All pooled VMIDs busy: wait for current GFX submissions to retire and retry.
        const uint64_t target = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        if (target > gfx_seq_read()) {
            uint64_t ret = 0ull;
            const IOReturn wrc = wait_gfx_seq(target, kWaitCapNs, &ret);
            if (wrc != kIOReturnSuccess) return wrc;
        } else {
            IOSleep(1);
        }
    }
    return kIOReturnBusy;
}

} // namespace

// Zero a GFX12 DCC VRAM allocation through a dedicated kernel clear-PT with
// PTE.DCC=1 and CP_DMA zero-fill IB (buffer_build_zero_ib) so GFX12 DCC
// compression metadata and GL2/backing storage are initialized coherently.
// Never falls back to raw CPU BAR0 memset (which bypasses GFX12 DCC metadata).
IOReturn bo_zero_gfx_pt_unlocked(uint64_t mc, uint64_t bytes) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited || bytes == 0ull) return kIOReturnNotReady;
    if (n1c_hung()) return kIOReturnAborted;
    if ((mc & (kPage - 1ull)) != 0ull || (bytes & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }

    n1c_ensure_locks();
    ScopedLock cl(gClearPtLock);

    const IOReturn initRc = ensure_clear_pt_locked();
    if (initRc != kIOReturnSuccess) return initRc;

    const uint64_t dccLf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                      /*sys=*/false, /*uc=*/false, /*dcc=*/true);
    const bool hugeOk = n1c_hugepage_on();
    const uint64_t ibVramOff = gClearIbVram.gpu_va - gCtx->gmc.vram_start;

    uint32_t vmid = 0u;
    IOReturn finalRc = kIOReturnSuccess;

    uint64_t off = 0ull;
    while (off < bytes) {
        const uint64_t rem = bytes - off;
        const uint64_t chunk = rem > kClearWindowBytes ? kClearWindowBytes : rem;
        const uint64_t chunkPages = chunk >> kPageShift;

        // 1. Map this <=64 MiB chunk into the clear PT with PTE.DCC=1.
        uint32_t mapRc = kOk;
        {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            const PtSnap snap = mem.snapshot();
            mapRc = pt_map(gClearSess.rootPa, kClearDstVa, chunkPages,
                           pa_of_mc(mc + off), dccLf, mem, hugeOk);
            if (mapRc != kOk) {
                pt_unmap(gClearSess.rootPa, kClearDstVa, chunkPages, mem);
                mem.rollback(snap, gClearSess.rootPa, kClearDstVa, chunkPages);
            } else {
                storeFence();
            }
        }
        if (mapRc != kOk) {
            finalRc = static_cast<IOReturn>(mapRc);
            break;
        }

        // 2. Build and upload the CP_DMA zero-fill IB into gClearIbVram.
        const uint32_t nDw = buffer_build_zero_ib(gClearIbCpu, kClearIbMaxDwords, kClearDstVa, chunk);
        if (nDw == 0u || static_cast<uint64_t>(nDw) * 4ull > kClearIbBytes ||
            !bar0_range_ok(*gCtx->dev, ibVramOff, static_cast<uint64_t>(nDw) * 4ull)) {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            pt_unmap(gClearSess.rootPa, kClearDstVa, chunkPages, mem);
            storeFence();
            finalRc = kIOReturnBadArgument;
            break;
        }
        bar0_memcpy_to_vram(*gCtx->dev, ibVramOff, gClearIbCpu, static_cast<uint64_t>(nDw) * 4ull);
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);

        // 3. Acquire/flush a pooled VMID for gClearSess and submit CP_DMA zero-fill IB.
        if (vmid == 0u) {
            finalRc = grab_clear_vmid(&vmid);
        } else {
            finalRc = flush_vmid(vmid);
        }
        if (finalRc != kIOReturnSuccess) {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            pt_unmap(gClearSess.rootPa, kClearDstVa, chunkPages, mem);
            storeFence();
            break;
        }

        uint64_t seq = 0ull;
        finalRc = ring_submit_kernel(vmid, kBufferIbVa, nDw * 4u, &seq);
        if (finalRc == kIOReturnSuccess) {
            uint64_t retired = 0ull;
            finalRc = wait_gfx_seq(seq, kWaitCapNs, &retired);
        }

        // 4. Always unmap the clear window and flush TLB before advancing or returning.
        {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            pt_unmap(gClearSess.rootPa, kClearDstVa, chunkPages, mem);
            storeFence();
        }
        const IOReturn flRc = flush_vmid(vmid);
        if (flRc != kIOReturnSuccess) {
            ScopedLock vl(gVmidLock);
            gVmidPool.endSubmit(vmid);
            (void)gVmidPool.quarantine(kClearOwnerTag, vmid);
            vmid = 0u;
            if (finalRc == kIOReturnSuccess) finalRc = flRc;
            break;
        }
        if (finalRc != kIOReturnSuccess) break;
        off += chunk;
    }

    if (vmid != 0u) {
        ScopedLock vl(gVmidLock);
        if (gParkRootPa != 0ull) {
            (void)program_root(vmid, gParkRootPa);
            (void)flush_vmid(vmid);
        }
        gVmidPool.endSubmit(vmid);
        uint32_t released = 0u;
        (void)gVmidPool.forget(kClearOwnerTag, false, released);
    }
    return finalRc;
}

// Emit an async 8-dword ACQUIRE_MEM GL2 WB/INV onto KGQ ring for ReBAR DCC->non-DCC reuse.
void bo_gpu_gl2_inv_async() {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited || n1c_hung()) return;
    uint32_t inv[8] {};
    const uint32_t n = buffer_build_gl2_inv(inv, 8u);
    if (n == 0u) return;
    ScopedLock rl(gRingLock);
    (void)ring_put_locked(inv, n);
}

} // namespace amdgpu
