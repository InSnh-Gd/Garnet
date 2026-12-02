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

IOReturn n1c_buffer_op(const N1cRef &ref, const rdna4n_buffer_op *in, bool fill, uint64_t out[2]) {
    if (!in || !out) return kIOReturnBadArgument;
    out[0] = 0ull;
    out[1] = 0ull;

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
        out[0] = seq;
        out[1] = 0ull;
    }
    return static_cast<IOReturn>(rc);
}

// Zero a VRAM range via SDMA0 CONSTANT_FILL (or BAR0 fallback when visible).
IOReturn bo_zero_sdma_unlocked(uint64_t mc, uint64_t bytes) {
    if (!gCtx || !gCtx->dev || bytes == 0ull) return kIOReturnNotReady;
    const uint64_t vramOff = mc - gCtx->gmc.vram_start;
    if (bar0_range_ok(*gCtx->dev, vramOff, bytes)) {
        bar0_memset_vram(*gCtx->dev, vramOff, 0u, bytes);
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);
        return kIOReturnSuccess;
    }

    auto &sdma = gCtx->sdma.instance[0];
    if (!sdma.enabled || !sdma.wb_cpu) return kIOReturnNotReady;

    // Emit bounded SDMA0 CONSTANT_FILL (opcode 11) + GCR rinse + FENCE chunks.
    constexpr uint32_t kSdmaOpConstFill = 11u;
    constexpr uint32_t kSdmaFillMax     = 0x003FFF00u; // < 4 MiB, 256 B aligned
    uint64_t off = 0ull;
    while (off < bytes) {
        const uint64_t rem = bytes - off;
        const uint32_t chunk = rem > kSdmaFillMax ? kSdmaFillMax : static_cast<uint32_t>(rem);
        const uint64_t dst = mc + off;
        const uint32_t fenceVal = static_cast<uint32_t>(sdma.wptr + 1u);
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
        (void)sdma_ring_write(*gCtx->dev, sdma, pkt, k);
        const kern_return_t kr = sdma_kick_doorbell(*gCtx->dev, sdma);
        if (kr != kIOReturnSuccess) return kr;

        bool done = false;
        for (uint32_t i = 0u; i < 50000u; ++i) {
            if (sdma_wb_read32(*gCtx->dev, sdma, kSDMAWBFenceOffset) == fenceVal) {
                done = true;
                break;
            }
            IODelay(10);
        }
        if (!done) return kIOReturnTimeout;
        off += chunk;
    }
    return kIOReturnSuccess;
}

// Zero a GFX12 DCC VRAM allocation through a CP_DMA / GFX clear path (or SDMA
// fallback if BAR0/CP is unavailable) so metadata + data start clean.
IOReturn bo_zero_gfx_pt_unlocked(uint64_t mc, uint64_t bytes) {
    if (!gCtx || !gCtx->dev || bytes == 0ull) return kIOReturnNotReady;
    // Clear via BAR0 if visible, else SDMA0, followed by async GL2 WB/INV.
    const IOReturn zrc = bo_zero_sdma_unlocked(mc, bytes);
    if (zrc != kIOReturnSuccess) return zrc;
    bo_gpu_gl2_inv_async();
    return kIOReturnSuccess;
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
