// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_vram_alloc.cpp: BO creation/free (kBoVis, kBoHi, kBoGtt, kBoHost),
// host-memory import with PCI BAR + EFI DRAM-top exclusion, BAR0/GTT client
// memory descriptors, deferred VRAM free queue, S3 VRAM eviction/restore,
// exclusive kernel VRAM allocator helpers, and DCN scanout selector bridges.

#include "garnet_submit_internal.hpp"

namespace amdgpu {

namespace {

// Allocate non-contiguous GTT system pages via IOBufferMemoryDescriptor and
// validate every physical page against PCI hole and EFI RAM-top guard.
IOReturn gtt_alloc_pages(uint64_t size, IOBufferMemoryDescriptor **outMd,
                         uint64_t **outPages, uint32_t *outPageCount) {
    if (!outMd || !outPages || !outPageCount || size == 0ull || (size & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint64_t pages = size >> kPageShift;
    if (pages == 0ull || pages > 0xFFFFFFFFull) return kIOReturnBadArgument;

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryPhysicallyContiguous * 0,
        static_cast<vm_size_t>(size), PAGE_SIZE);
    if (!md) return kIOReturnNoMemory;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return kIOReturnNoMemory;
    }

    void *va = md->getBytesNoCopy();
    if (va) bzero(va, static_cast<size_t>(size));

    uint64_t *paArr = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(pages) * sizeof(uint64_t)));
    if (!paArr) {
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnNoMemory;
    }

    struct MdSeg {
        IOMemoryDescriptor *md;
        uint64_t phys(uint64_t off, uint64_t *lenOut) const {
            IOByteCount segLen = 0;
            const addr64_t p = md->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
            if (lenOut) *lenOut = static_cast<uint64_t>(segLen);
            return static_cast<uint64_t>(p);
        }
    } seg { md };

    const uint32_t crc = collect_pages(seg, size, paArr, static_cast<uint32_t>(pages));
    if (crc != kOk) {
        IOFree(paArr, static_cast<size_t>(pages) * sizeof(uint64_t));
        md->complete(kIODirectionInOut);
        md->release();
        return static_cast<IOReturn>(crc);
    }

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    for (uint64_t i = 0ull; i < pages; ++i) {
        if ((dramTop != 0ull && rdna4_rt_refuse(paArr[i], dramTop) != RDNA4_RT_ACCEPT) ||
            !sysmem_ramtop_range_allowed(paArr[i], kPage)) {
            IOFree(paArr, static_cast<size_t>(pages) * sizeof(uint64_t));
            md->complete(kIODirectionInOut);
            md->release();
            return kIOReturnNotPermitted;
        }
    }

    *outMd = md;
    *outPages = paArr;
    *outPageCount = static_cast<uint32_t>(pages);
    return kIOReturnSuccess;
}

uint32_t gMappedLeakBos   = 0u;
uint64_t gMappedLeakBytes = 0ull;
uint32_t gFlushLeakBos    = 0u;
uint64_t gFlushLeakBytes  = 0ull;

} // namespace

void vram_reclaim_or_defer(const VRAMAllocation &a, bool hi, uint64_t gfxSeq, uint64_t kcqSeq,
                           bool needWaitForInv) {
    if (a.size == 0ull || !gCtx) return;
    for (uint32_t attempt = 0u; attempt <= rdna4native::g2::kDeferredReclaimMaxRetries; ++attempt) {
        uint64_t waitGfx = 0ull;
        uint64_t waitKcq = 0ull;
        {
            ScopedLock vp(gVramPoolLock);
            deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
            if (!needWaitForInv && gfx_seq_read() >= gfxSeq && kcq_seq_read() >= kcqSeq) {
                if (hi) gCtx->gmc.vram_alloc_hi.free(a);
                else    gCtx->gmc.vram_alloc.free(a);
                telemetry_v2_sync_vram(gCtx);
                return;
            }
            if (gDeferredFreeCount < kMaxDeferredFrees) {
                gDeferredFrees[gDeferredFreeCount++] = DeferredVramFree{ a, hi, gfxSeq, kcqSeq };
                return;
            }
            if (attempt == rdna4native::g2::kDeferredReclaimMaxRetries) {
                if (gfx_seq_read() >= gfxSeq && kcq_seq_read() >= kcqSeq) {
                    if (hi) gCtx->gmc.vram_alloc_hi.free(a);
                    else    gCtx->gmc.vram_alloc.free(a);
                    telemetry_v2_sync_vram(gCtx);
                    return;
                }
                break;
            }
            waitGfx = gDeferredFrees[0].retireGfxSeq;
            waitKcq = gDeferredFrees[0].retireKcqSeq;
        }

        // Queue full: wait outside gVramPoolLock for oldest entry to retire so concurrent
        // multi-session frees do not silently drop a VRAM range.
        if (waitGfx > gfx_seq_read()) (void)wait_gfx_seq(waitGfx, kWaitCapNs, nullptr);
        if (waitKcq > kcq_seq_read()) (void)kcq_wait(waitKcq, kWaitCapNs, nullptr);
        if (n1c_hung()) break;
    }

    const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
    const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, a.size, __ATOMIC_ACQ_REL);
    RDNA4LOG("n1c: deferred VRAM reclaim queue saturated (hi=%u, %llu KiB at mc 0x%llx, hung=%u); quarantining range (%u BOs, %llu KiB leaked)",
             hi ? 1u : 0u, (unsigned long long)(a.size >> 10), (unsigned long long)a.gpu_va,
             n1c_hung() ? 1u : 0u, leakedBos, (unsigned long long)(leakedBytes >> 10));
}

namespace {

IOReturn sdma_linear_copy_vram_sys(BringupContext &ctx, uint64_t vramMc, uint64_t sysGartMc,
                                   uint32_t bytes, bool vramToSys) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled || bytes == 0u) return kIOReturnNotReady;
    const uint64_t src = vramToSys ? vramMc : sysGartMc;
    const uint64_t dst = vramToSys ? sysGartMc : vramMc;
    return n1c_sdma_copy_locked(ctx, src, dst, bytes, 1000000ull);
}

// Reserve one reusable 16 MiB GART staging window (4096 pages) for S3 high-VRAM
// eviction/restore so multi-page non-contiguous IOBufferMemoryDescriptors never
// fail getPhysicalSegment() and never leak GART bump space.
constexpr uint32_t kS3StageMaxPages = static_cast<uint32_t>(garnets3::kEvictChunkBytes >> kPageShift);

IOReturn ensure_s3_stage_gart_locked(BringupContext &ctx, uint64_t *outGartMc) {
    if (!outGartMc || !ctx.dev || !ctx.gmc.inited) return kIOReturnNotReady;
    ScopedLock vl(gVmidLock);
    if (gS3StageGartMc == 0ull) {
        const uint64_t stageBytes = static_cast<uint64_t>(kS3StageMaxPages) * kPage;
        if (ctx.gmc.gart_bump_offset < kPage) ctx.gmc.gart_bump_offset = kPage;
        if (ctx.gmc.gart_bump_offset + stageBytes > ctx.gmc.gart_size) {
            return kIOReturnNoSpace;
        }
        gS3StageGartMc = ctx.gmc.gart_start + ctx.gmc.gart_bump_offset;
        ctx.gmc.gart_bump_offset += stageBytes;
    }
    *outGartMc = gS3StageGartMc;
    return kIOReturnSuccess;
}

IOReturn s3_map_md_to_stage(BringupContext &ctx, IOBufferMemoryDescriptor *md,
                            uint64_t bytes, uint64_t stageMc, uint64_t *pageScratch) {
    if (!md || !pageScratch || bytes == 0ull || (bytes & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint32_t nPages = static_cast<uint32_t>(bytes >> kPageShift);
    if (nPages == 0u || nPages > kS3StageMaxPages) return kIOReturnBadArgument;

    struct StageSeg {
        IOMemoryDescriptor *md;
        uint64_t phys(uint64_t off, uint64_t *lenOut) const {
            IOByteCount segLen = 0;
            const addr64_t p = md->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
            if (lenOut) *lenOut = static_cast<uint64_t>(segLen);
            return static_cast<uint64_t>(p);
        }
    } seg { md };

    const uint32_t crc = collect_pages(seg, bytes, pageScratch, nPages);
    if (crc != kOk) return static_cast<IOReturn>(crc);

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0u; i < nPages; ++i) {
        if ((dramTop != 0ull && rdna4_rt_refuse(pageScratch[i], dramTop) != RDNA4_RT_ACCEPT) ||
            !sysmem_ramtop_range_allowed(pageScratch[i], kPage)) {
            return kIOReturnNotPermitted;
        }
    }

    // Write per-page GART PTEs directly into the reusable staging window and flush VMID 0.
    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) {
        return kIOReturnNoSpace;
    }
    for (uint32_t i = 0u; i < nPages; ++i) {
        const uint64_t pte = (pageScratch[i] & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    return gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
}

void s3_unmap_stage(BringupContext &ctx, uint64_t stageMc, uint64_t bytes) {
    if (!ctx.dev || stageMc == 0ull || ctx.gmc.dummy_page_bus == 0ull || bytes == 0ull) return;
    const uint32_t nPages = static_cast<uint32_t>((bytes + kPage - 1ull) >> kPageShift);
    if (nPages == 0u || nPages > kS3StageMaxPages) return;
    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) return;
    const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    for (uint32_t i = 0u; i < nPages; ++i) {
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return;
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    (void)gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
}

} // namespace

void deferred_frees_drain_locked(uint64_t gfxRetired, uint64_t kcqRetired) {
    if (!gCtx || gDeferredFreeCount == 0u) return;
    uint32_t out = 0u;
    bool freedAny = false;
    for (uint32_t i = 0u; i < gDeferredFreeCount; ++i) {
        const auto &e = gDeferredFrees[i];
        if (gfxRetired >= e.retireGfxSeq && kcqRetired >= e.retireKcqSeq) {
            if (e.hi) gCtx->gmc.vram_alloc_hi.free(e.a);
            else      gCtx->gmc.vram_alloc.free(e.a);
            freedAny = true;
        } else {
            gDeferredFrees[out++] = e;
        }
    }
    gDeferredFreeCount = out;
    if (freedAny) telemetry_v2_sync_vram(gCtx);
}

void bo_detach_sysmem(Bo &b, DetachedSysMem *out) {
    if (!out) return;
    out->gmd       = b.gmd;
    out->hmd       = b.hmd;
    out->hpages    = b.hpages;
    out->pageCount = b.pageCount;
    out->bytes     = b.size;
    out->isHost    = (b.kind == kBoHost);
    b.gmd       = nullptr;
    b.hmd       = nullptr;
    b.hpages    = nullptr;
    b.pageCount = 0u;
}

void detached_sys_release(const DetachedSysMem &d, uint32_t mode) {
    if (d.isHost) {
        if (d.hmd) {
            if (host_may_release(mode)) {
                const IODirection dir =
                    (d.hmd->getDirection() == kIODirectionOut) ? kIODirectionOut : kIODirectionInOut;
                d.hmd->complete(dir);
                d.hmd->release();
            } else {
                // Under kRelLeak (HUNG / failed TLB flush): keep pages & array pinned until reboot.
                return;
            }
        }
    } else if (d.gmd) {
        if (mode != kRelLeak) {
            d.gmd->complete(kIODirectionInOut);
            d.gmd->release();
        } else {
            return;
        }
    }
    if (d.hpages && d.pageCount > 0u) {
        IOFree(d.hpages, static_cast<size_t>(d.pageCount) * sizeof(uint64_t));
    }
    if (d.bytes != 0ull && mode != kRelLeak) {
        telemetry_v2_sub_sys(d.bytes);
    }
}

void bo_release_locked(Session *s, uint32_t handle, uint32_t mode, DetachedSysMem *detachedOut) {
    if (!s || handle == 0u || handle >= RDNA4N_MAX_BOS || !s->boUsed[handle]) return;
    Bo &b = s->bo[handle];
    const uint32_t vmdRefs = b.vmd ? static_cast<uint32_t>(b.vmd->getRetainCount()) : 0u;
    const bool vramReturnOk = rdna4native::g4::close_vram_return_ok(
        apps_on(), b.kind == kBoVis, b.vmd != nullptr, vmdRefs);
    const bool mappedLeak = (b.kind == kBoVis && !vramReturnOk);
    const bool leak = (mode == kRelLeak) || (b.pinLeak != 0u) || n1c_hung() || mappedLeak;

    // Release our BAR0 sub-descriptor reference; if another task still holds a
    // mapping (vmdRefs > 1), mappedLeak quarantines the VRAM range until reboot.
    if (b.vmd) {
        b.vmd->release();
        b.vmd = nullptr;
    }
    b.userMapped = 0u;

    if (mappedLeak) {
        const uint32_t leakedBos = __atomic_add_fetch(&gMappedLeakBos, 1u, __ATOMIC_ACQ_REL);
        const uint64_t leakedBytes = __atomic_add_fetch(&gMappedLeakBytes, b.size, __ATOMIC_ACQ_REL);
        RDNA4LOG("n1c: close slot %u BO %u (visible VRAM %llu KiB at mc 0x%llx) still CPU-mapped (%u refs); quarantining range (%u BOs, %llu KiB leaked)",
                 s->slot, handle, (unsigned long long)(b.size >> 10),
                 (unsigned long long)b.mc, vmdRefs, leakedBos,
                 (unsigned long long)(leakedBytes >> 10));
    }

    if (b.budgeted && !mappedLeak) {
        ScopedLock vp(gVramPoolLock);
        app_budget_drop(s, b.size, b.visCounted != 0u);
        b.budgeted = 0u;
    }

    if (b.sharedVramBo != nullptr) {
        void *svbo = b.sharedVramBo;
        b.sharedVramBo = nullptr;
        ioaccel_res::release_shared_bo(svbo, leak);
    } else if (b.kind == kBoVis || b.kind == kBoHi) {
        const bool isHi = (b.kind == kBoHi);
        if (isHi) {
            s->hiBytes = s->hiBytes >= b.size ? (s->hiBytes - b.size) : 0ull;
        } else {
            s->visBytes = s->visBytes >= b.size ? (s->visBytes - b.size) : 0ull;
        }
        if (!leak && gCtx && b.vram.size != 0ull) {
            const bool needGl2Inv = bo_needs_free_gl2_inv(!isHi, b.dcc != 0u);
            uint64_t invSeq = 0ull;
            bool invOk = true;
            if (needGl2Inv) {
                IOReturn irc = bo_gpu_gl2_inv_async(&invSeq);
                if (irc != kIOReturnSuccess && !n1c_hung()) {
                    const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                    if (curGfx > gfx_seq_read()) {
                        (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
                    }
                    irc = bo_gpu_gl2_inv_async(&invSeq);
                }
                if (irc != kIOReturnSuccess) {
                    if (n1c_hung()) {
                        invOk = false;
                    } else if (!gCtx->cp.inited) {
                        invOk = true;
                    } else {
                        const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                        const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
                        if (curGfx > gfx_seq_read()) (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
                        if (curKcq > kcq_seq_read()) (void)kcq_wait(curKcq, kWaitCapNs, nullptr);
                        invOk = !n1c_hung();
                    }
                }
            }
            if (invOk) {
                uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                if (invSeq > gfxE) gfxE = invSeq;
                const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
                vram_reclaim_or_defer(b.vram, isHi, gfxE, kcqE, needGl2Inv && invSeq != 0ull);
            } else {
                const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
                const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, b.vram.size, __ATOMIC_ACQ_REL);
                RDNA4LOG("n1c: BoRelease slot %u BO %u GL2 inv failed (%llu KiB at mc 0x%llx, hung=%u); quarantining (%u BOs, %llu KiB leaked)",
                         s->slot, handle, (unsigned long long)(b.vram.size >> 10),
                         (unsigned long long)b.mc, n1c_hung() ? 1u : 0u,
                         leakedBos, (unsigned long long)(leakedBytes >> 10));
            }
        }
    } else if (b.kind == kBoGtt || b.kind == kBoHost) {
        if (b.kind == kBoGtt) {
            if (!leak) gart_clear_fence_slots_for_bo(s, handle);
            s->gttBytes = s->gttBytes >= b.size ? (s->gttBytes - b.size) : 0ull;
        } else {
            s->hostBytes = import_after_free(s->hostBytes, b.size);
        }
        if (b.sysCounted) {
            ScopedLock vp(gVramPoolLock);
            gSysHeldBytes = gSysHeldBytes >= b.size ? (gSysHeldBytes - b.size) : 0ull;
            b.sysCounted = 0u;
        }
        DetachedSysMem tmp {};
        bo_detach_sysmem(b, detachedOut ? detachedOut : &tmp);
        if (!detachedOut) detached_sys_release(tmp, leak ? kRelLeak : mode);
    }

    session_free_bo_handle(s, handle);
}

void session_release_all_bos(Session *s, uint32_t mode) {
    if (!s || !s->boUsed || !s->bo) return;
    for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
        if (!s->boUsed[h]) continue;
        // Unpin any scanout slots held by this BO first.
        if (s->bo[h].scanPinMask != 0u) {
            const uint32_t sr = rdna4dcn::scanBoGone(s->bo[h].scanPinMask, s->bo[h].scanPinGen, true, nullptr);
            if (sr == 2u) s->bo[h].pinLeak = 1u;
            s->bo[h].scanPinMask = 0u;
        }
        bo_release_locked(s, h, mode, nullptr);
    }
}

// ---- BO Create / Free / Host Import / Map ----------------------------------
IOReturn n1c_bo_create(const N1cRef &ref, const rdna4n_gem_create_in *in, uint64_t out[4]) {
    if (!in || !out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const Place p = place_decide(in->bo_size, in->alignment, in->domains, in->domain_flags);
    if (p.rc != kOk) return static_cast<IOReturn>(p.rc);

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }

    const bool isWs = s->ws;
    const bool isApp = s->isApp;
    const uint64_t align = bo_alloc_align(p.size, p.align, n1c_hugepage_on());
    const bool useDcc = p.dcc && n1c_dcc_on();

    if (p.kind == kPlaceGtt) {
        const GttLimits lim = gtt_limits(host_physmem_bytes(), isWs);
        const uint64_t sysCap = host_cap_now();
        if (p.size > lim.maxBo || would_exceed(s->gttBytes, p.size, lim.cap)) {
            IOLockUnlock(s->lock);
            return kIOReturnNoMemory;
        }
        // Reserve global sysmem quota before dropping lock to allocate pages.
        {
            ScopedLock vp(gVramPoolLock);
            if (would_exceed(gSysHeldBytes + gSysPendingBytes, p.size, sysCap)) {
                IOLockUnlock(s->lock);
                return kIOReturnNoMemory;
            }
            gSysPendingBytes += p.size;
        }
        const uint32_t savedId = s->id;
        IOLockUnlock(s->lock);

        IOBufferMemoryDescriptor *gmd = nullptr;
        uint64_t *pages = nullptr;
        uint32_t pageCount = 0u;
        const IOReturn arc = gtt_alloc_pages(p.size, &gmd, &pages, &pageCount);

        IOLockLock(s->lock);
        const bool sessionAlive = session_unchanged(savedId, s->id) && s->open;
        IOReturn publishRc = sessionAlive ? gpu_gate(s) : kIOReturnAborted;
        if (publishRc == kIOReturnSuccess && would_exceed(s->gttBytes, p.size, lim.cap)) {
            publishRc = kIOReturnNoMemory;
        }
        {
            ScopedLock vp(gVramPoolLock);
            gSysPendingBytes = gSysPendingBytes >= p.size ? (gSysPendingBytes - p.size) : 0ull;
            if (arc == kIOReturnSuccess && publishRc == kIOReturnSuccess) {
                gSysHeldBytes += p.size;
            }
        }
        if (arc != kIOReturnSuccess) {
            IOLockUnlock(s->lock);
            return arc;
        }
        if (publishRc != kIOReturnSuccess) {
            DetachedSysMem d { gmd, nullptr, pages, pageCount, 0ull, false };
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return publishRc;
        }
        const uint32_t handle = session_alloc_bo_handle(s);
        if (handle == 0u) {
            {
                ScopedLock vp(gVramPoolLock);
                gSysHeldBytes = gSysHeldBytes >= p.size ? (gSysHeldBytes - p.size) : 0ull;
            }
            DetachedSysMem d { gmd, nullptr, pages, pageCount, 0ull, false };
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return kIOReturnNoResources;
        }
        Bo &b = s->bo[handle];
        b.kind       = kBoGtt;
        b.uc         = p.uc ? 1u : 0u;
        b.size       = p.size;
        b.flags      = in->domain_flags;
        b.gmd        = gmd;
        b.hpages     = pages;
        b.pageCount  = pageCount;
        b.sysCounted = 1u;
        s->gttBytes += p.size;
        telemetry_v2_add_sys(p.size);

        out[0] = handle;
        out[1] = p.size;
        out[2] = RDNA4N_GEM_DOMAIN_GTT;
        out[3] = RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED;
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    // VRAM allocation: small-BAR prefers non-visible hiPool first to preserve BAR0;
    // full-BAR allocates from the main visible pool first and only spills to hiPool.
    const bool fullBar = rdna4native::g4::is_full_bar_visible(gCtx->gmc.visible_vram_size);
    const bool hiAvail = p.hiOk && gCtx->gmc.vram_alloc_hi.is_inited();
    const bool hiFirst = rdna4native::g4::hi_first(fullBar, p.hiOk) && hiAvail;
    const uint32_t savedId = s->id;
    VRAMAllocation a {};
    bool allocatedHi = false;
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        uint64_t waitGfx = 0ull;
        uint64_t waitKcq = 0ull;
        {
            ScopedLock vp(gVramPoolLock);
            deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());

            auto tryAllocPools = [&]() {
                if (hiFirst) {
                    if (!isApp || app_budget_take(s, p.size, false)) {
                        if (gCtx->gmc.vram_alloc_hi.alloc(p.size, align, &a)) {
                            allocatedHi = true;
                        } else if (isApp) {
                            app_budget_drop(s, p.size, false);
                        }
                    }
                }
                if (a.size == 0ull) {
                    if (!isApp || app_budget_take(s, p.size, true)) {
                        if (gCtx->gmc.vram_alloc.alloc(p.size, align, &a)) {
                            allocatedHi = false;
                        } else if (isApp) {
                            app_budget_drop(s, p.size, true);
                        }
                    }
                }
                if (a.size == 0ull && !hiFirst && hiAvail) {
                    if (!isApp || app_budget_take(s, p.size, false)) {
                        if (gCtx->gmc.vram_alloc_hi.alloc(p.size, align, &a)) {
                            allocatedHi = true;
                        } else if (isApp) {
                            app_budget_drop(s, p.size, false);
                        }
                    }
                }
            };
            tryAllocPools();
            if (a.size == 0ull) {
                uint64_t poolWaitGfx = 0ull, poolWaitKcq = 0ull;
                ioaccel_res::flush_recycle_pool_pressure_locked(&poolWaitGfx, &poolWaitKcq);
                tryAllocPools();
                if (a.size == 0ull && attempt == 0u) {
                    if (poolWaitGfx > waitGfx) waitGfx = poolWaitGfx;
                    if (poolWaitKcq > waitKcq) waitKcq = poolWaitKcq;
                }
            }
            if (a.size != 0ull) {
                telemetry_v2_sync_vram(gCtx);
            } else if (attempt == 0u && gDeferredFreeCount > 0u) {
                for (uint32_t di = 0u; di < gDeferredFreeCount; ++di) {
                    if (gDeferredFrees[di].retireGfxSeq > waitGfx) waitGfx = gDeferredFrees[di].retireGfxSeq;
                    if (gDeferredFrees[di].retireKcqSeq > waitKcq) waitKcq = gDeferredFrees[di].retireKcqSeq;
                }
            }
        }
        if (a.size != 0ull) break;
        if (attempt == 0u && (waitGfx != 0ull || waitKcq != 0ull)) {
            // Wait for deferred frees (e.g. pending GL2 WB/INV) to retire, then retry once.
            IOLockUnlock(s->lock);
            uint64_t retired = 0ull;
            IOReturn wrc = kIOReturnSuccess;
            if (waitGfx > gfx_seq_read()) {
                wrc = wait_gfx_seq(waitGfx, kWaitCapNs, &retired);
            }
            if (wrc == kIOReturnSuccess && waitKcq > kcq_seq_read()) {
                wrc = kcq_wait(waitKcq, kWaitCapNs, &retired);
            }
            if (wrc != kIOReturnSuccess) return kIOReturnNoMemory;
            IOLockLock(s->lock);
            if (!session_unchanged(savedId, s->id) || !s->open || n1c_hung()) {
                IOLockUnlock(s->lock);
                return kIOReturnAborted;
            }
            continue;
        }
        IOLockUnlock(s->lock);
        return kIOReturnNoMemory;
    }

    // Fail fast if session BO handle table is already exhausted before zeroing VRAM.
    if (s->boFreeTop == 0u) {
        ScopedLock vp(gVramPoolLock);
        if (allocatedHi) gCtx->gmc.vram_alloc_hi.free(a);
        else             gCtx->gmc.vram_alloc.free(a);
        if (isApp) app_budget_drop(s, p.size, !allocatedHi);
        telemetry_v2_sync_vram(gCtx);
        IOLockUnlock(s->lock);
        return kIOReturnNoResources;
    }

    const uint64_t mc = a.gpu_va;
    const BoZeroKind zk = bo_zero_kind(!allocatedHi, useDcc);

    // Unconditionally zero EVERY newly allocated VRAM BO OUTSIDE all locks BEFORE
    // publishing s->boUsed[handle] = 1 to prevent cross-process VRAM disclosure.
    IOLockUnlock(s->lock);

    IOReturn zrc = kIOReturnSuccess;
    if (gCtx && gCtx->dev) {
        if (zk == kBoZeroBar0) {
            const uint64_t off = mc - gCtx->gmc.vram_start;
            if (bar0_range_ok(*gCtx->dev, off, a.size)) {
                bar0_memset_vram(*gCtx->dev, off, 0u, a.size);
                storeFence();
                (void)gmc_hdp_flush(*gCtx->dev);
            } else {
                zrc = bo_zero_sdma_unlocked(mc, a.size);
                if (zrc != kIOReturnSuccess &&
                    zrc != kIOReturnTimeout &&
                    !gCtx->sdma.instance[0].unresolved_fence) {
                    zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/false);
                }
            }
        } else if (zk == kBoZeroSdma) {
            zrc = bo_zero_sdma_unlocked(mc, a.size);
            if (zrc != kIOReturnSuccess &&
                zrc != kIOReturnTimeout &&
                !gCtx->sdma.instance[0].unresolved_fence) {
                zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/false);
            }
        } else {
            zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/true);
        }
    } else {
        zrc = kIOReturnNotReady;
    }

    IOLockLock(s->lock);
    const bool alive = session_unchanged(savedId, s->id) && s->open && !n1c_hung();
    const uint32_t handle = (zrc == kIOReturnSuccess && alive) ? session_alloc_bo_handle(s) : 0u;
    if (handle == 0u) {
        const bool sdmaUnconf = gCtx && (gCtx->sdma.instance[0].unresolved_fence ||
                                         gCtx->sdma.instance[0].dma_unconfirmed);
        const bool quarantineZero = (zrc == kIOReturnTimeout) ||
                                    (zrc != kIOReturnSuccess && sdmaUnconf);
        {
            ScopedLock vp(gVramPoolLock);
            if (!n1c_hung() && !quarantineZero && gCtx) {
                if (allocatedHi) gCtx->gmc.vram_alloc_hi.free(a);
                else             gCtx->gmc.vram_alloc.free(a);
                telemetry_v2_sync_vram(gCtx);
            }
            if (isApp) app_budget_drop(s, p.size, !allocatedHi);
        }
        if (quarantineZero) {
            const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
            const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, a.size, __ATOMIC_ACQ_REL);
            RDNA4LOG("n1c: BoCreate slot %u zero timed out/unconfirmed (rc=0x%x, %llu KiB at mc 0x%llx); quarantining (%u BOs, %llu KiB leaked)",
                     s->slot, static_cast<uint32_t>(zrc), (unsigned long long)(a.size >> 10),
                     (unsigned long long)mc, leakedBos, (unsigned long long)(leakedBytes >> 10));
        }
        IOLockUnlock(s->lock);
        if (zrc != kIOReturnSuccess) return zrc;
        return alive ? kIOReturnNoResources : kIOReturnAborted;
    }

    Bo &b = s->bo[handle];
    b.kind       = allocatedHi ? kBoHi : kBoVis;
    b.uc         = p.uc ? 1u : 0u;
    b.dcc        = useDcc ? 1u : 0u;
    b.size       = p.size;
    b.mc         = mc;
    b.flags      = in->domain_flags;
    b.vram       = a;
    b.visCounted = allocatedHi ? 0u : 1u;
    b.budgeted   = isApp ? 1u : 0u;
    if (allocatedHi) s->hiBytes += p.size;
    else             s->visBytes += p.size;
    IOLockUnlock(s->lock);

    const uint32_t placementBits =
        (allocatedHi ? RDNA4N_PLACED_HI_POOL
                     : (useDcc ? 0u : RDNA4N_PLACED_CPU_MAPPABLE)) |
        RDNA4N_PLACED_ZEROED;
    out[0] = handle;
    out[1] = p.size;
    out[2] = RDNA4N_GEM_DOMAIN_VRAM;
    out[3] = placementBits;
    return kIOReturnSuccess;
}

IOReturn n1c_bo_free(const N1cRef &ref, uint64_t handle64) {
    if (handle64 == 0ull || handle64 >= RDNA4N_MAX_BOS) return kIOReturnBadArgument;
    const uint32_t handle = static_cast<uint32_t>(handle64);

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->boUsed[handle]) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    if (s->bo[handle].umqPinCount > 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnBusy;
    }
    if (!n1c_hung()) {
        const Bo &b0 = s->bo[handle];
        const uint32_t mrc = rdna4native::g2::bofree_mapping_rc(
            multi_on(),
            b0.kind == kBoVis,
            b0.vmd != nullptr,
            b0.vmd ? static_cast<uint32_t>(b0.vmd->getRetainCount()) : 0u);
        if (mrc != kOk) {
            RDNA4LOG("n1c: BoFree refused (Busy): slot %u BO %u still CPU-mapped (%d refs)",
                     s->slot, handle, b0.vmd->getRetainCount());
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(mrc);
        }
    }

    // 1. If BO is mapped anywhere in GPU VA space, drain session GPU work, unmap all
    //    intervals belonging to this handle, and flush TLB BEFORE releasing memory!
    //    Retry transient wait / TLB-flush failures boundedly before failing closed to kRelLeak.
    bool waitOk = true;
    bool tlbFlushOk = true;
    IOReturn waitRc = kIOReturnSuccess;
    IOReturn flushRc = kIOReturnSuccess;
    if (s->bo[handle].mapCount > 0u) {
        for (uint32_t attempt = 0u; ; ++attempt) {
            waitRc = own_wait(s, kWaitCapNs);
            waitOk = (waitRc == kIOReturnSuccess);
            if (!rdna4native::g2::bofree_retry_flush(n1c_hung(), waitOk, attempt)) break;
            IODelay(200);
        }
        if (s->rootPa != 0ull && s->maps && s->vaOrder) {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ s };
            for (uint32_t i = 0u; i < s->vaCount; ++i) {
                const VaEnt &e = s->maps[s->vaOrder[i]];
                if (e.handle == handle) {
                    pt_unmap(s->rootPa, va_canonicalize(e.start), e.size >> kPageShift, mem);
                }
            }
            storeFence();
        }
        (void)va_idx_remove_handle(s->maps, s->vaOrder, s->vaCount, s->vaFreeHint, handle);
        s->bo[handle].mapCount = 0u;
        session_invalidate_exec_hints(s);
        if (waitOk) {
            for (uint32_t attempt = 0u; ; ++attempt) {
                flushRc = session_flush_if_bound(s);
                tlbFlushOk = (flushRc == kIOReturnSuccess);
                if (!rdna4native::g2::bofree_retry_flush(n1c_hung(), tlbFlushOk, attempt)) break;
                IODelay(200);
            }
        }
    }

    // 2. Unpin any scanout slots held by this BO (restores console if active/pending).
    if (s->bo[handle].scanPinMask != 0u) {
        const uint32_t sr = rdna4dcn::scanBoGone(s->bo[handle].scanPinMask, s->bo[handle].scanPinGen, false, nullptr);
        if (sr == 2u) s->bo[handle].pinLeak = 1u;
        s->bo[handle].scanPinMask = 0u;
    }

    const bool flushLeak = rdna4native::g2::bofree_release_leaks(n1c_hung(), waitOk, tlbFlushOk);
    if (flushLeak && (!waitOk || !tlbFlushOk)) {
        const Bo &bl = s->bo[handle];
        const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
        const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, bl.size, __ATOMIC_ACQ_REL);
        RDNA4LOG("n1c: BoFree slot %u BO %u (%llu KiB at mc 0x%llx) drain/flush failed (wait=0x%x flush=0x%x hung=%u); quarantining (%u BOs, %llu KiB leaked)",
                 s->slot, handle, (unsigned long long)(bl.size >> 10),
                 (unsigned long long)bl.mc, static_cast<uint32_t>(waitRc),
                 static_cast<uint32_t>(flushRc), n1c_hung() ? 1u : 0u,
                 leakedBos, (unsigned long long)(leakedBytes >> 10));
    }
    const uint32_t mode = flushLeak ? kRelLeak : kRelNormal;
    DetachedSysMem detached {};
    bo_release_locked(s, handle, mode, &detached);
    IOLockUnlock(s->lock);

    detached_sys_release(detached, mode);
    return kIOReturnSuccess;
}

IOReturn n1c_bo_import_host(const N1cRef &ref, task_t task, uint64_t hostVa,
                            uint64_t size, uint64_t flags, uint64_t gpuVa, uint64_t out[4]) {
    if (!out || !task) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }

    const uint64_t sysCap = host_cap_now();
    ImportChk chk {};
    {
        ScopedLock vp(gVramPoolLock);
        chk = import_check_sys(hostVa, size, flags, gpuVa, gSysHeldBytes + gSysPendingBytes, sysCap);
        if (chk.rc != kOk) {
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(chk.rc);
        }
        if (gPciBarCount == 0u) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
        // Reserve quota before dropping locks to wire caller pages.
        gSysPendingBytes += size;
    }
    const uint32_t savedId = s->id;
    IOLockUnlock(s->lock);

    // Wire caller pages with InOut first, falling back to device-read-only (kIODirectionOut)
    // for read-only CoreAnimation client backing (AssetCatalog icons/glyphs).
    bool hostRo = false;
    IOMemoryDescriptor *hmd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
        kIODirectionInOut, task);
    IOReturn prepRc = hmd ? hmd->prepare(kIODirectionInOut) : kIOReturnNoMemory;
    if (prepRc != kIOReturnSuccess) {
        if (hmd) { hmd->release(); hmd = nullptr; }
        hmd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
            kIODirectionOut, task);
        prepRc = hmd ? hmd->prepare(kIODirectionOut) : kIOReturnNoMemory;
        hostRo = true;
    }

    auto rollbackPending = [size]() {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;
    };

    if (prepRc != kIOReturnSuccess || !hmd) {
        if (hmd) hmd->release();
        rollbackPending();
        return prepRc != kIOReturnSuccess ? prepRc : kIOReturnNoMemory;
    }

    uint64_t *pages = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(chk.pages) * sizeof(uint64_t)));
    if (!pages) {
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        rollbackPending();
        return kIOReturnNoMemory;
    }

    struct HostSeg {
        IOMemoryDescriptor *md;
        uint64_t phys(uint64_t off, uint64_t *lenOut) const {
            IOByteCount segLen = 0;
            const addr64_t p = md->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
            if (lenOut) *lenOut = static_cast<uint64_t>(segLen);
            return static_cast<uint64_t>(p);
        }
    } seg { hmd };

    const uint32_t crc = collect_pages(seg, size, pages, static_cast<uint32_t>(chk.pages));
    if (crc != kOk) {
        IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        rollbackPending();
        return static_cast<IOReturn>(crc);
    }

    // Fail-closed security check: reject any page in PCI BARs, PCI hole, or >= EFI DRAM top.
    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    {
        ScopedLock tbl(gSessionTableLock);
        const uint64_t firstBad = import_first_refused(pages, chk.pages, gPciBars, gPciBarCount, dramTop);
        if (firstBad < chk.pages) {
            IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
            hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
            hmd->release();
            rollbackPending();
            return kIOReturnNotPermitted;
        }
    }
    for (uint64_t i = 0ull; i < chk.pages; ++i) {
        if ((dramTop != 0ull && rdna4_rt_refuse(pages[i], dramTop) != RDNA4_RT_ACCEPT) ||
            !sysmem_ramtop_range_allowed(pages[i], kPage)) {
            IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
            hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
            hmd->release();
            rollbackPending();
            return kIOReturnNotPermitted;
        }
    }

    // Re-acquire session lock, commit reservation, install BO, and optionally map at gpuVa.
    IOLockLock(s->lock);
    const bool alive = session_unchanged(savedId, s->id) && s->open && !n1c_hung();
    {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;
        if (alive) gSysHeldBytes += size;
    }
    if (!alive) {
        IOLockUnlock(s->lock);
        IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        return kIOReturnAborted;
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
        {
            ScopedLock vp(gVramPoolLock);
            gSysHeldBytes = gSysHeldBytes >= size ? (gSysHeldBytes - size) : 0ull;
        }
        IOLockUnlock(s->lock);
        IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        return kIOReturnNoResources;
    }

    Bo &b = s->bo[handle];
    b.kind       = kBoHost;
    b.hro        = hostRo ? 1u : 0u;
    b.size       = size;
    b.hmd        = hmd;
    b.hpages     = pages;
    b.pageCount  = static_cast<uint32_t>(chk.pages);
    b.sysCounted = 1u;
    s->hostBytes += size;
    telemetry_v2_add_sys(size);

    if (gpuVa != 0ull) {
        if (va_idx_overlap(s->maps, s->vaOrder, s->vaCount, chk.gpuStripped, size) >= 0 ||
            s->vaCount >= kMaxMaps) {
            DetachedSysMem d {};
            bo_release_locked(s, handle, kRelNormal, &d);
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return kIOReturnExclusiveAccess;
        }
        const uint32_t effFlags = host_vm_flags(static_cast<uint32_t>(flags), hostRo);
        const uint64_t lf = leaf_flags(effFlags, false, true, false);
        uint32_t ptRc = kOk;
        {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ s };
            ptRc = pt_map_pages_tx(s->rootPa, va_canonicalize(chk.gpuStripped), chk.pages, pages, lf, mem);
            storeFence();
        }
        if (ptRc != kOk) {
            DetachedSysMem d {};
            bo_release_locked(s, handle, kRelNormal, &d);
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return static_cast<IOReturn>(ptRc);
        }
        const uint32_t slot = va_idx_alloc_slot(s->maps, kMaxMaps, s->vaFreeHint);
        va_idx_insert_at(s->maps, s->vaOrder, s->vaCount, s->vaHighWater, slot,
                         VaEnt{ chk.gpuStripped, size, 0ull, handle, effFlags });
        b.mapCount = 1u;
        session_invalidate_exec_hints(s);
        (void)session_flush_if_bound(s);
    }

    out[0] = handle;
    out[1] = size;
    out[2] = (gpuVa != 0ull) ? va_canonicalize(chk.gpuStripped) : 0ull;
    out[3] = RDNA4N_PLACED_HOST_IMPORT;
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn n1c_memory_for_handle(const N1cRef &ref, uint32_t handle, IOOptionBits *options,
                               IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    *memory = nullptr;

    const uint32_t action = garnet_mem_map_classify(handle, RDNA4N_MAX_BOS);
    if (action == GARNET_MEM_ACTION_REFUSE_BAR2) {
        // Hard security boundary: BAR2 Page 0 contains every kernel doorbell (NBIF 6.3.1
        // S2A_DOORBELL_PORT2_RANGE_SIZE <= 1020 B < 4 KiB). Never mmap BAR2 into userspace.
        return kIOReturnNotPermitted;
    }
    if (action == GARNET_MEM_ACTION_BAD_ARG) {
        return kIOReturnBadArgument;
    }

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    if (action == GARNET_MEM_ACTION_MAP_SEQNO) {
        if (!s->seqnoMd || !s->seqnoPage) {
            IOLockUnlock(s->lock);
            return kIOReturnNotReady;
        }
        n1c_session_seqno_publish_locked(s);
        s->seqnoMd->retain();
        *memory = s->seqnoMd;
        if (options) {
            *options = garnet_seqno_page_map_options(
                static_cast<uint32_t>(*options), kIOMapReadOnly, kIOMapCacheMask);
        }
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    if (action == GARNET_MEM_ACTION_MAP_UMQ_DB) {
        if (!gCtx || !gCtx->dev || gCtx->dev->bar2Phys == 0ull) {
            IOLockUnlock(s->lock);
            return kIOReturnNotReady;
        }
        const uint64_t sessTok = make_session_token(ref);
        const uint64_t bar2Phys = gCtx->dev->bar2Phys;
        const uint64_t bar2Size = gCtx->dev->bar2Size;
        IOLockUnlock(s->lock);

        uint64_t dbByteOff = 0ull;
        uint64_t dbLen = 0ull;
        const IOReturn lrc = gMesUmq.lookupSessionDoorbellPage(sessTok, &dbByteOff, &dbLen);
        if (lrc != kIOReturnSuccess) return lrc;
        if (!garnet_umq_bar2_subrange_safe(dbByteOff, dbLen, bar2Size) ||
            bar2Phys > ~0ull - dbByteOff) {
            return kIOReturnNotPermitted;
        }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            static_cast<IOPhysicalAddress>(bar2Phys + dbByteOff),
            static_cast<IOByteCount>(dbLen), kIODirectionInOut);
        if (!md) return kIOReturnNoMemory;
        *memory = md;
        if (options) {
            *options = (*options & ~kIOMapCacheMask) | kIOMapInhibitCache;
        }
        return kIOReturnSuccess;
    }

    if (!s->boUsed[handle] || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    Bo &b = s->bo[handle];
    if (b.kind == kBoHost || b.kind == kBoHi || b.dcc || b.sharedVramBo != nullptr) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }

    if (b.kind == kBoGtt) {
        if (!b.gmd) { IOLockUnlock(s->lock); return kIOReturnNotReady; }
        b.gmd->retain();
        *memory = b.gmd;
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    // Visible VRAM: enforce strict 64-bit CPU mapping bounds before creating BAR0 sub-descriptor.
    uint64_t mapPhys = 0ull;
    const uint64_t vramBytes = gCtx->gmc.real_vram_size;
    if (!rdna4rebar::cpu_map_vram_ok(b.mc, b.size, gCtx->gmc.vram_start,
                                     gCtx->dev->vramBase, rdna4rebar::kVisAllocOffset,
                                     gCtx->dev->vramLimit, gCtx->dev->bar0Size,
                                     gCtx->dev->bar0Phys, vramBytes, &mapPhys)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    if (!b.vmd) {
        IODeviceMemory *created = IODeviceMemory::withRange(
            static_cast<IOPhysicalAddress>(mapPhys),
            static_cast<IOByteCount>(b.size));
        if (created && created->getLength() != b.size) {
            created->release();
            created = nullptr;
        }
        b.vmd = created;
        if (!b.vmd) {
            IOLockUnlock(s->lock);
            return kIOReturnNoMemory;
        }
    }
    b.userMapped = 1u;
    b.vmd->retain();
    *memory = b.vmd;
    if (options) {
        *options = (*options & ~kIOMapCacheMask) |
                   (b.uc ? kIOMapInhibitCache : kIOMapWriteCombineCache);
    }
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

uint32_t n1c_live_user_bar0_mmap_count() {
    // XNU drops b.vmd's retain count directly on IOConnectUnmapMemory64 without a
    // kext callback; scan live descriptors under Session::lock for ground truth.
    uint32_t live = 0u;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = __atomic_load_n(&gSlot[i], __ATOMIC_ACQUIRE);
        if (!s || !s->lock) continue;
        IOLockLock(s->lock);
        if (__atomic_load_n(&s->open, __ATOMIC_ACQUIRE) && s->boUsed && s->bo) {
            for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
                if (!s->boUsed[h]) continue;
                const Bo &b = s->bo[h];
                if (b.kind == kBoVis && b.vmd && b.vmd->getRetainCount() > 1) {
                    ++live;
                }
            }
        }
        IOLockUnlock(s->lock);
    }
    live += __atomic_load_n(&gMappedLeakBos, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gLiveUserBar0Mmaps, live, __ATOMIC_RELEASE);
    return live;
}

// ---- Exclusive kernel VRAM pool helpers (VCN / vramstat / bartest) ---------
bool n1c_vram_alloc_excl(BringupContext &ctx, uint64_t bytes, uint64_t align, VRAMAllocation *out) {
    if (!out) return false;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
    const bool ok = ctx.gmc.vram_alloc.alloc(bytes, align, out);
    if (ok) telemetry_v2_sync_vram(&ctx);
    return ok;
}

bool n1c_vram_alloc_at_excl(BringupContext &ctx, uint64_t mcAddr, uint64_t bytes, VRAMAllocation *out) {
    if (!out) return false;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    const bool ok = ctx.gmc.vram_alloc.alloc_at(mcAddr, bytes, out);
    if (ok) telemetry_v2_sync_vram(&ctx);
    return ok;
}

void n1c_vram_free_excl(BringupContext &ctx, const VRAMAllocation &a) {
    if (a.size == 0ull) return;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    ctx.gmc.vram_alloc.free(a);
    telemetry_v2_sync_vram(&ctx);
}

void n1c_vram_free_bytes_excl(BringupContext &ctx, uint64_t *visFree, uint64_t *hiFree) {
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
    if (visFree) *visFree = ctx.gmc.vram_alloc.is_inited() ? ctx.gmc.vram_alloc.bytes_free() : 0ull;
    if (hiFree)  *hiFree  = ctx.gmc.vram_alloc_hi.is_inited() ? ctx.gmc.vram_alloc_hi.bytes_free() : 0ull;
}

// ---- S3 / BACO VRAM Eviction & Restore -------------------------------------
void s3_evict_discard_locked() {
    if (gS3Evict) {
        for (uint32_t i = 0u; i < gS3EvictCount; ++i) {
            if (gS3Evict[i].md) {
                gS3Evict[i].md->complete(kIODirectionInOut);
                gS3Evict[i].md->release();
                gS3Evict[i].md = nullptr;
            }
        }
        if (gS3EvictCap != 0u) {
            IOFree(gS3Evict, static_cast<size_t>(gS3EvictCap) * sizeof(S3EvictChunk));
        }
        gS3Evict = nullptr;
        gS3EvictCap = 0u;
    }
    gS3EvictCount = 0u;
    gS3EvictBytes = 0ull;
}

void n1c_s3_discard_evicted() {
    if (!n1c_ensure_locks()) return;
    ScopedLock vp(gVramPoolLock);
    s3_evict_discard_locked();
}

IOReturn n1c_s3_evict_vram(BringupContext &ctx, uint64_t *outBytes, uint32_t *outChunks) {
    if (outBytes) *outBytes = 0ull;
    if (outChunks) *outChunks = 0u;
    if (!ctx.dev) return kIOReturnNotReady;
    if (!n1c_ensure_locks()) return kIOReturnNoMemory;

    struct S3EvictRange {
        uint64_t mc;
        uint64_t size;
        bool     hi;
    };
    S3EvictRange *ranges = nullptr;
    uint32_t rangeCount = 0u;
    uint32_t rangeCap = 0u;
    auto freeRanges = [&]() {
        if (ranges && rangeCap != 0u) {
            IOFree(ranges, static_cast<size_t>(rangeCap) * sizeof(S3EvictRange));
        }
        ranges = nullptr;
        rangeCount = 0u;
        rangeCap = 0u;
    };
    auto pushRange = [&](uint64_t mc, uint64_t size, bool hi) -> bool {
        if (size == 0ull) return true;
        if (rangeCount == rangeCap) {
            const uint32_t newCap = (rangeCap == 0u) ? 64u : (rangeCap * 2u);
            if (newCap <= rangeCap) return false;
            auto *grown = static_cast<S3EvictRange *>(
                IOMalloc(static_cast<size_t>(newCap) * sizeof(S3EvictRange)));
            if (!grown) return false;
            if (ranges && rangeCount != 0u) {
                memcpy(grown, ranges, static_cast<size_t>(rangeCount) * sizeof(S3EvictRange));
            }
            if (ranges && rangeCap != 0u) {
                IOFree(ranges, static_cast<size_t>(rangeCap) * sizeof(S3EvictRange));
            }
            ranges = grown;
            rangeCap = newCap;
        }
        ranges[rangeCount++] = S3EvictRange{ mc, size, hi };
        return true;
    };

    // Snapshot session slots under gSessionTableLock, then collect each session's live VRAM
    // BO ranges under s->lock (Rank 1) before taking gVramPoolLock (Rank 2) so concurrent
    // n1c_close() cannot free s->bo / s->boUsed mid-scan. Heap-allocate the 256-slot
    // snapshot to stay well under the kernel stack-frame limit.
    constexpr size_t kSlotsBytes = static_cast<size_t>(kMaxSessions) * sizeof(Session *);
    auto **slots = static_cast<Session **>(IOMalloc(kSlotsBytes));
    if (!slots) {
        freeRanges();
        return kIOReturnNoMemory;
    }
    bzero(slots, kSlotsBytes);
    {
        ScopedLock tbl(gSessionTableLock);
        for (uint32_t i = 0u; i < kMaxSessions; ++i) {
            slots[i] = gSlot[i];
        }
    }
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = slots[i];
        if (!s || !s->lock) continue;
        ScopedLock sl(s->lock);
        if (!s->open || !s->boUsed || !s->bo) continue;
        if (s->bufIbVram.size != 0ull && !pushRange(s->bufIbVram.gpu_va, s->bufIbVram.size, false)) {
            IOFree(slots, kSlotsBytes);
            freeRanges();
            return kIOReturnNoMemory;
        }
        for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
            if (s->boUsed[h] && s->bo[h].sharedVramBo == nullptr &&
                (s->bo[h].kind == kBoVis || s->bo[h].kind == kBoHi)) {
                if (!pushRange(s->bo[h].mc, s->bo[h].size, s->bo[h].kind == kBoHi)) {
                    IOFree(slots, kSlotsBytes);
                    freeRanges();
                    return kIOReturnNoMemory;
                }
            }
        }
    }
    IOFree(slots, kSlotsBytes);

    auto pushSharedCb = [](void *pCtx, uint64_t mc, uint64_t sz, bool hi) -> bool {
        auto *fn = static_cast<decltype(pushRange) *>(pCtx);
        return (*fn)(mc, sz, hi);
    };
    if (!ioaccel_res::s3_collect_vram_ranges(pushSharedCb, &pushRange)) {
        freeRanges();
        return kIOReturnNoMemory;
    }

    ScopedLock vp(gVramPoolLock);
    s3_evict_discard_locked();

    // Append global parked-root and PT arena reserve blocks under gVramPoolLock.
    if (gParkRootVram.size != 0ull && !pushRange(gParkRootVram.gpu_va, gParkRootVram.size, false)) {
        freeRanges();
        return kIOReturnNoMemory;
    }
    for (uint32_t i = 0u; i < gPtN; ++i) {
        if (gPt[i].size != 0ull && !pushRange(gPt[i].gpu_va, gPt[i].size, false)) {
            freeRanges();
            return kIOReturnNoMemory;
        }
    }

    // Pre-count total bytes and exact chunk descriptors needed (supports 32 GiB R9700 & >1024 BOs).
    uint64_t totalNeed = 0ull;
    uint32_t totalChunks = 0u;
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        totalNeed += ranges[i].size;
        uint64_t off = 0ull;
        while (off < ranges[i].size) {
            const uint64_t cl = garnets3::eviction_chunk_len(ranges[i].size, off);
            if (cl == 0ull || totalChunks == UINT32_MAX) {
                freeRanges();
                return kIOReturnNoResources;
            }
            ++totalChunks;
            off += cl;
        }
    }

    const auto bud = garnets3::check_eviction_budget(totalNeed, host_physmem_bytes());
    if (!bud.ok) {
        freeRanges();
        return kIOReturnNoMemory;
    }

    if (totalChunks == 0u) {
        freeRanges();
        return kIOReturnSuccess;
    }

    gS3Evict = static_cast<S3EvictChunk *>(
        IOMalloc(static_cast<size_t>(totalChunks) * sizeof(S3EvictChunk)));
    if (!gS3Evict) {
        freeRanges();
        return kIOReturnNoMemory;
    }
    bzero(gS3Evict, static_cast<size_t>(totalChunks) * sizeof(S3EvictChunk));
    gS3EvictCap = totalChunks;

    uint64_t *stagePages = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t)));
    if (!stagePages) {
        s3_evict_discard_locked();
        freeRanges();
        return kIOReturnNoMemory;
    }
    uint64_t stageMc = 0ull;

    auto evictRange = [&](uint64_t mc, uint64_t bytes, bool isHi) -> IOReturn {
        uint64_t off = 0ull;
        while (off < bytes) {
            if (gS3EvictCount >= gS3EvictCap) return kIOReturnNoResources;
            const uint64_t chunkLen = garnets3::eviction_chunk_len(bytes, off);
            IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut, static_cast<vm_size_t>(chunkLen), PAGE_SIZE);
            if (!md) return kIOReturnNoMemory;
            if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                md->release();
                return kIOReturnNoMemory;
            }
            const uint64_t vramOff = (mc + off) - ctx.gmc.vram_start;
            void *dstCpu = md->getBytesNoCopy();
            if (!isHi && dstCpu && bar0_range_ok(*ctx.dev, vramOff, chunkLen)) {
                uint8_t *dstBytes = static_cast<uint8_t *>(dstCpu);
                uint64_t pos = 0ull;
                while (pos + 8ull <= chunkLen) {
                    const uint64_t v = *reinterpret_cast<const volatile uint64_t *>(ctx.dev->bar0 + vramOff + pos);
                    memcpy(dstBytes + pos, &v, 8u);
                    pos += 8ull;
                }
                while (pos + 4ull <= chunkLen) {
                    const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(ctx.dev->bar0 + vramOff + pos);
                    memcpy(dstBytes + pos, &v, 4u);
                    pos += 4ull;
                }
                while (pos < chunkLen) {
                    dstBytes[pos] = *reinterpret_cast<const volatile uint8_t *>(ctx.dev->bar0 + vramOff + pos);
                    ++pos;
                }
            } else {
                // High-VRAM chunk: map non-contiguous 4 MiB host pages into reusable GART
                // staging window and stream via serialized SDMA0 linear sub-copies.
                if (stageMc == 0ull) {
                    const IOReturn grc = ensure_s3_stage_gart_locked(ctx, &stageMc);
                    if (grc != kIOReturnSuccess) {
                        md->complete(kIODirectionInOut);
                        md->release();
                        return grc;
                    }
                }
                const IOReturn mrc = s3_map_md_to_stage(ctx, md, chunkLen, stageMc, stagePages);
                if (mrc != kIOReturnSuccess) {
                    md->complete(kIODirectionInOut);
                    md->release();
                    return mrc;
                }
                uint64_t sub = 0ull;
                IOReturn sc = kIOReturnSuccess;
                while (sub < chunkLen) {
                    const uint32_t step = garnets3::sdma_subcopy_len(chunkLen - sub);
                    sc = sdma_linear_copy_vram_sys(ctx, mc + off + sub, stageMc + sub, step, true);
                    if (sc != kIOReturnSuccess) break;
                    sub += step;
                }
                s3_unmap_stage(ctx, stageMc, chunkLen);
                if (sc != kIOReturnSuccess) {
                    md->complete(kIODirectionInOut);
                    md->release();
                    return sc;
                }
            }
            gS3Evict[gS3EvictCount++] = S3EvictChunk{ md, mc + off, chunkLen, isHi };
            gS3EvictBytes += chunkLen;
            off += chunkLen;
        }
        return kIOReturnSuccess;
    };

    IOReturn evRc = kIOReturnSuccess;
    for (uint32_t i = 0u; evRc == kIOReturnSuccess && i < rangeCount; ++i) {
        evRc = evictRange(ranges[i].mc, ranges[i].size, ranges[i].hi);
    }
    IOFree(stagePages, static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t));
    freeRanges();
    if (evRc != kIOReturnSuccess) {
        s3_evict_discard_locked();
        return evRc;
    }

    if (outBytes) *outBytes = gS3EvictBytes;
    if (outChunks) *outChunks = gS3EvictCount;
    return kIOReturnSuccess;
}

IOReturn n1c_s3_restore_vram(BringupContext &ctx, uint64_t *outBytes) {
    if (outBytes) *outBytes = 0ull;
    if (!ctx.dev) return kIOReturnNotReady;
    if (!n1c_ensure_locks()) return kIOReturnNoMemory;

    ScopedLock vp(gVramPoolLock);
    if (!gS3Evict || gS3EvictCount == 0u) {
        s3_evict_discard_locked();
        return kIOReturnSuccess;
    }
    uint64_t *stagePages = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t)));
    if (!stagePages) {
        s3_evict_discard_locked();
        return kIOReturnNoMemory;
    }
    uint64_t stageMc = 0ull;
    uint64_t restored = 0ull;
    IOReturn resRc = kIOReturnSuccess;
    for (uint32_t i = 0u; i < gS3EvictCount; ++i) {
        const auto &c = gS3Evict[i];
        if (!c.md || c.size == 0ull) continue;
        const uint64_t vramOff = c.mc - ctx.gmc.vram_start;
        const void *srcCpu = c.md->getBytesNoCopy();
        if (!c.hi && srcCpu && bar0_range_ok(*ctx.dev, vramOff, c.size)) {
            bar0_memcpy_to_vram(*ctx.dev, vramOff, srcCpu, c.size);
        } else {
            if (stageMc == 0ull) {
                resRc = ensure_s3_stage_gart_locked(ctx, &stageMc);
                if (resRc != kIOReturnSuccess) break;
            }
            resRc = s3_map_md_to_stage(ctx, c.md, c.size, stageMc, stagePages);
            if (resRc != kIOReturnSuccess) break;
            uint64_t sub = 0ull;
            while (sub < c.size) {
                const uint32_t step = garnets3::sdma_subcopy_len(c.size - sub);
                resRc = sdma_linear_copy_vram_sys(ctx, c.mc + sub, stageMc + sub, step, false);
                if (resRc != kIOReturnSuccess) break;
                sub += step;
            }
            s3_unmap_stage(ctx, stageMc, c.size);
            if (resRc != kIOReturnSuccess) break;
        }
        restored += c.size;
    }
    IOFree(stagePages, static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t));
    if (resRc != kIOReturnSuccess) {
        s3_evict_discard_locked();
        return resRc;
    }
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    s3_evict_discard_locked();
    if (outBytes) *outBytes = restored;
    return kIOReturnSuccess;
}

// ---- Scanout & DAL selector bridges (retired mode-trial returns Unsupported) -
IOReturn n1c_scan_query(const N1cRef &ref, rdna4n_scan_query *out) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rdna4dcn::scanQuery(out));
}

IOReturn n1c_scan_acquire(const N1cRef &ref, uint64_t flags, uint64_t out[2]) {
    if (!out || flags != 0ull) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (s->id == 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const uint32_t rc = rdna4dcn::scanAcquire(out, s->id);
    if (rc == 0u) s->hasScanout = true;
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_scan_register(const N1cRef &ref, const rdna4n_scan_reg *in, uint64_t out[2]) {
    if (!in || !out || in->reserved0 != 0u ||
        in->handle == 0u || in->handle >= RDNA4N_MAX_BOS) {
        return kIOReturnBadArgument;
    }
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->hasScanout || s->id == 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    if (!s->boUsed[in->handle]) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    Bo &b = s->bo[in->handle];
    if (b.kind == kBoHost) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const uint32_t gen = rdna4dcn::scanGeneration();
    if (b.scanPinMask != 0u && b.scanPinGen != gen) b.scanPinMask = 0u;
    uint64_t tmp[2] {};
    const uint32_t rc = rdna4dcn::scanRegister(b.kind == kBoVis, b.mc, b.size, in->offset,
                                               in->pitch_bytes, in->width, in->height,
                                               in->format, tmp, b.dcc != 0u, s->id);
    if (rc == 0u) {
        b.scanPinMask |= (1u << (static_cast<uint32_t>(tmp[0]) & 31u));
        b.scanPinGen = gen;
        out[0] = tmp[0];
        out[1] = tmp[1];
    }
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_scan_present(const N1cRef &ref, uint64_t slotIdx, uint64_t flags, uint64_t out[3]) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->hasScanout || s->id == 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const uint32_t sid = s->id;
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rdna4dcn::scanPresent(slotIdx, flags, out, sid));
}

IOReturn n1c_scan_status(const N1cRef &ref, rdna4n_scan_status *out) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rdna4dcn::scanStatus(out));
}

IOReturn n1c_scan_release(const N1cRef &ref, uint64_t out[2]) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->hasScanout || s->id == 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const uint32_t rc = rdna4dcn::scanRelease("user-release", out, s->id);
    if (rc == 0u) s->hasScanout = false;
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

} // namespace amdgpu
