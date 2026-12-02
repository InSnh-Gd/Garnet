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
        if (dramTop != 0ull && rdna4_rt_refuse(paArr[i], dramTop) != RDNA4_RT_ACCEPT) {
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

void deferred_free_push_locked(const VRAMAllocation &a, bool hi, uint64_t gfxSeq, uint64_t kcqSeq) {
    if (a.size == 0ull || !gCtx) return;
    if (gDeferredFreeCount < kMaxDeferredFrees) {
        gDeferredFrees[gDeferredFreeCount++] = DeferredVramFree{ a, hi, gfxSeq, kcqSeq };
        return;
    }
    // Queue full: drain retired entries first; if still full, release immediately if idle.
    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
    if (gDeferredFreeCount < kMaxDeferredFrees) {
        gDeferredFrees[gDeferredFreeCount++] = DeferredVramFree{ a, hi, gfxSeq, kcqSeq };
    } else if (gfx_seq_read() >= gfxSeq && kcq_seq_read() >= kcqSeq) {
        if (hi) gCtx->gmc.vram_alloc_hi.free(a);
        else    gCtx->gmc.vram_alloc.free(a);
        telemetry_v2_sync_vram(gCtx);
    }
}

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
        if (dramTop != 0ull && rdna4_rt_refuse(pageScratch[i], dramTop) != RDNA4_RT_ACCEPT) {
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
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    return gmc_flush_gpu_tlb(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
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
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    (void)gmc_flush_gpu_tlb(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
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
                d.hmd->complete(kIODirectionInOut);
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
    const bool leak = (mode == kRelLeak) || (b.pinLeak != 0u) || n1c_hung();

    // Release BAR0 sub-descriptor if created.
    if (b.vmd) {
        b.vmd->release();
        b.vmd = nullptr;
    }
    if (b.userMapped) {
        b.userMapped = 0u;
        uint32_t cur = __atomic_load_n(&gLiveUserBar0Mmaps, __ATOMIC_RELAXED);
        while (cur > 0u &&
               !__atomic_compare_exchange_n(&gLiveUserBar0Mmaps, &cur, cur - 1u,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }

    if (b.budgeted) {
        app_budget_drop(s, b.size, b.visCounted != 0u);
        b.budgeted = 0u;
    }

    if (b.kind == kBoVis || b.kind == kBoHi) {
        const bool isHi = (b.kind == kBoHi);
        if (isHi) {
            s->hiBytes = s->hiBytes >= b.size ? (s->hiBytes - b.size) : 0ull;
        } else {
            s->visBytes = s->visBytes >= b.size ? (s->visBytes - b.size) : 0ull;
        }
        if (!leak && gCtx && b.vram.size != 0ull) {
            const bool needGl2Inv = bo_needs_free_gl2_inv(!isHi, b.dcc != 0u);
            if (needGl2Inv) {
                bo_gpu_gl2_inv_async();
            }
            const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
            const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            ScopedLock vp(gVramPoolLock);
            if (gfx_seq_read() >= gfxE && kcq_seq_read() >= kcqE && !needGl2Inv) {
                if (isHi) gCtx->gmc.vram_alloc_hi.free(b.vram);
                else      gCtx->gmc.vram_alloc.free(b.vram);
                telemetry_v2_sync_vram(gCtx);
            } else {
                deferred_free_push_locked(b.vram, isHi, gfxE, kcqE);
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
        if (p.size > lim.maxBo) {
            IOLockUnlock(s->lock);
            return kIOReturnNoMemory;
        }
        // Reserve sysmem quota before dropping lock to allocate pages.
        {
            ScopedLock vp(gVramPoolLock);
            if (would_exceed(gSysHeldBytes + gSysPendingBytes, p.size, lim.cap)) {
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
        {
            ScopedLock vp(gVramPoolLock);
            gSysPendingBytes = gSysPendingBytes >= p.size ? (gSysPendingBytes - p.size) : 0ull;
            if (arc == kIOReturnSuccess && session_unchanged(savedId, s->id) && s->open && !n1c_hung()) {
                gSysHeldBytes += p.size;
            }
        }
        if (arc != kIOReturnSuccess) {
            IOLockUnlock(s->lock);
            return arc;
        }
        if (!session_unchanged(savedId, s->id) || !s->open || n1c_hung()) {
            DetachedSysMem d { gmd, nullptr, pages, pageCount, p.size, false };
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return kIOReturnAborted;
        }
        const uint32_t handle = session_alloc_bo_handle(s);
        if (handle == 0u) {
            {
                ScopedLock vp(gVramPoolLock);
                gSysHeldBytes = gSysHeldBytes >= p.size ? (gSysHeldBytes - p.size) : 0ull;
            }
            DetachedSysMem d { gmd, nullptr, pages, pageCount, p.size, false };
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
        out[3] = 0ull;
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    // VRAM allocation (high-VRAM preferred when p.hiOk && vram_alloc_hi inited).
    VRAMAllocation a {};
    bool allocatedHi = false;
    {
        ScopedLock vp(gVramPoolLock);
        deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());

        if (p.hiOk && gCtx->gmc.vram_alloc_hi.is_inited()) {
            if (!isApp || app_budget_take(s, p.size, false)) {
                if (gCtx->gmc.vram_alloc_hi.alloc(p.size, align, &a)) {
                    allocatedHi = true;
                } else if (isApp) {
                    app_budget_drop(s, p.size, false);
                }
            }
        }
        if (a.size == 0ull) {
            if (isApp && !app_budget_take(s, p.size, true)) {
                IOLockUnlock(s->lock);
                return kIOReturnNoMemory;
            }
            if (!gCtx->gmc.vram_alloc.alloc(p.size, align, &a)) {
                if (isApp) app_budget_drop(s, p.size, true);
                IOLockUnlock(s->lock);
                return kIOReturnNoMemory;
            }
            allocatedHi = false;
        }
        telemetry_v2_sync_vram(gCtx);
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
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
    const bool needZero = (in->domain_flags & RDNA4N_GEM_VRAM_CLEARED) != 0u || useDcc;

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

    const uint32_t savedId = s->id;
    IOLockUnlock(s->lock);

    // Zero newly allocated VRAM OUTSIDE all locks so concurrent sessions stay unblocked.
    if (needZero && gCtx && gCtx->dev) {
        IOReturn zrc = kIOReturnSuccess;
        if (zk == kBoZeroBar0) {
            const uint64_t off = mc - gCtx->gmc.vram_start;
            if (bar0_range_ok(*gCtx->dev, off, p.size)) {
                bar0_memset_vram(*gCtx->dev, off, 0u, p.size);
                storeFence();
            } else {
                zrc = bo_zero_sdma_unlocked(mc, p.size);
            }
        } else if (zk == kBoZeroSdma) {
            zrc = bo_zero_sdma_unlocked(mc, p.size);
        } else {
            zrc = bo_zero_gfx_pt_unlocked(mc, p.size);
        }
        if (zrc != kIOReturnSuccess) {
            IOLockLock(s->lock);
            if (session_unchanged(savedId, s->id) && s->open && s->boUsed[handle]) {
                bo_release_locked(s, handle, kRelNormal, nullptr);
            }
            IOLockUnlock(s->lock);
            return zrc;
        }
    }

    out[0] = handle;
    out[1] = p.size;
    out[2] = RDNA4N_GEM_DOMAIN_VRAM;
    out[3] = allocatedHi ? 1ull : 0ull;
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

    // 1. If BO is mapped anywhere in GPU VA space, drain session GPU work, unmap all
    //    intervals belonging to this handle, and flush TLB BEFORE releasing memory!
    bool flushFailed = false;
    if (s->bo[handle].mapCount > 0u) {
        const IOReturn wrc = own_wait(s, kWaitCapNs);
        if (wrc != kIOReturnSuccess) flushFailed = true;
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
        if (!flushFailed && session_flush_if_bound(s) != kIOReturnSuccess) {
            flushFailed = true;
        }
    }

    // 2. Unpin any scanout slots held by this BO (restores console if active/pending).
    if (s->bo[handle].scanPinMask != 0u) {
        const uint32_t sr = rdna4dcn::scanBoGone(s->bo[handle].scanPinMask, s->bo[handle].scanPinGen, false, nullptr);
        if (sr == 2u) s->bo[handle].pinLeak = 1u;
        s->bo[handle].scanPinMask = 0u;
    }

    const uint32_t mode = (flushFailed || n1c_hung()) ? kRelLeak : kRelNormal;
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

    // Wire caller pages with InOut first, falling back to read-only (In).
    bool hostRo = false;
    IOMemoryDescriptor *hmd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
        kIODirectionInOut, task);
    IOReturn prepRc = hmd ? hmd->prepare(kIODirectionInOut) : kIOReturnNoMemory;
    if (prepRc != kIOReturnSuccess) {
        if (hmd) { hmd->release(); hmd = nullptr; }
        hmd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
            kIODirectionIn, task);
        prepRc = hmd ? hmd->prepare(kIODirectionIn) : kIOReturnNoMemory;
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
        hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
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
        hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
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
            hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
            hmd->release();
            rollbackPending();
            return kIOReturnNotPermitted;
        }
    }
    if (dramTop != 0ull) {
        for (uint64_t i = 0ull; i < chk.pages; ++i) {
            if (rdna4_rt_refuse(pages[i], dramTop) != RDNA4_RT_ACCEPT) {
                IOFree(pages, static_cast<size_t>(chk.pages) * sizeof(uint64_t));
                hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
                hmd->release();
                rollbackPending();
                return kIOReturnNotPermitted;
            }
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
        hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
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
        hmd->complete(hostRo ? kIODirectionIn : kIODirectionInOut);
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

IOReturn n1c_memory_for_handle(const N1cRef &ref, uint32_t handle, IOMemoryDescriptor **memory) {
    if (!memory || handle == 0u || handle >= RDNA4N_MAX_BOS) return kIOReturnBadArgument;
    *memory = nullptr;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->boUsed[handle] || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    Bo &b = s->bo[handle];
    if (b.kind == kBoHost || b.kind == kBoHi || b.dcc) {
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
        b.vmd = IODeviceMemory::withRange(
            static_cast<IOPhysicalAddress>(mapPhys),
            static_cast<IOByteCount>(b.size));
        if (!b.vmd) {
            IOLockUnlock(s->lock);
            return kIOReturnNoMemory;
        }
    }
    if (!b.userMapped) {
        b.userMapped = 1u;
        __atomic_fetch_add(&gLiveUserBar0Mmaps, 1u, __ATOMIC_RELAXED);
    }
    b.vmd->retain();
    *memory = b.vmd;
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

uint32_t n1c_live_user_bar0_mmap_count() {
    return __atomic_load_n(&gLiveUserBar0Mmaps, __ATOMIC_ACQUIRE);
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
    for (uint32_t i = 0u; i < gS3EvictCount; ++i) {
        if (gS3Evict[i].md) {
            gS3Evict[i].md->complete(kIODirectionInOut);
            gS3Evict[i].md->release();
            gS3Evict[i].md = nullptr;
        }
    }
    gS3EvictCount = 0u;
    gS3EvictBytes = 0ull;
}

void n1c_s3_discard_evicted() {
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    s3_evict_discard_locked();
}

IOReturn n1c_s3_evict_vram(BringupContext &ctx, uint64_t *outBytes, uint32_t *outChunks) {
    if (outBytes) *outBytes = 0ull;
    if (outChunks) *outChunks = 0u;
    if (!ctx.dev) return kIOReturnNotReady;
    n1c_ensure_locks();

    ScopedLock vp(gVramPoolLock);
    s3_evict_discard_locked();

    // Tally live session VRAM BOs + PT reserve blocks + parked root + buffer-op IB pages.
    uint64_t totalNeed = static_cast<uint64_t>(gPtN) * kArenaBlockBytes + gParkRootVram.size;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = gSlot[i];
        if (!s || !s->open || !s->boUsed || !s->bo) continue;
        totalNeed += s->bufIbVram.size;
        for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
            if (s->boUsed[h] && (s->bo[h].kind == kBoVis || s->bo[h].kind == kBoHi)) {
                totalNeed += s->bo[h].size;
            }
        }
    }

    const auto bud = garnets3::check_eviction_budget(totalNeed, host_physmem_bytes());
    if (!bud.ok) return kIOReturnNoMemory;

    uint64_t *stagePages = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t)));
    if (!stagePages) return kIOReturnNoMemory;
    uint64_t stageMc = 0ull;

    auto evictRange = [&](uint64_t mc, uint64_t bytes, bool isHi) -> IOReturn {
        uint64_t off = 0ull;
        while (off < bytes) {
            if (gS3EvictCount >= kMaxS3EvictChunks) return kIOReturnNoResources;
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
    if (gParkRootVram.size != 0ull) {
        evRc = evictRange(gParkRootVram.gpu_va, gParkRootVram.size, false);
    }
    for (uint32_t i = 0u; evRc == kIOReturnSuccess && i < gPtN; ++i) {
        if (gPt[i].size != 0ull) {
            evRc = evictRange(gPt[i].gpu_va, gPt[i].size, false);
        }
    }
    for (uint32_t i = 0u; evRc == kIOReturnSuccess && i < kMaxSessions; ++i) {
        Session *s = gSlot[i];
        if (!s || !s->open || !s->boUsed || !s->bo) continue;
        if (s->bufIbVram.size != 0ull) {
            evRc = evictRange(s->bufIbVram.gpu_va, s->bufIbVram.size, false);
            if (evRc != kIOReturnSuccess) break;
        }
        for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
            if (s->boUsed[h] && (s->bo[h].kind == kBoVis || s->bo[h].kind == kBoHi)) {
                evRc = evictRange(s->bo[h].mc, s->bo[h].size, s->bo[h].kind == kBoHi);
                if (evRc != kIOReturnSuccess) break;
            }
        }
    }
    IOFree(stagePages, static_cast<size_t>(kS3StageMaxPages) * sizeof(uint64_t));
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
    n1c_ensure_locks();

    ScopedLock vp(gVramPoolLock);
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
IOReturn n1c_scan_query(const N1cRef &ref, uint64_t out[6]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    rdna4n_scan_query q {};
    const uint32_t rc = rdna4dcn::scanQuery(&q);
    IOLockUnlock(s->lock);
    if (rc != 0u) return static_cast<IOReturn>(rc);
    out[0] = q.h_active;
    out[1] = q.v_active;
    out[2] = static_cast<uint64_t>(q.pitch_px) * 4ull;
    out[3] = q.hubp_format;
    out[4] = q.flags;
    out[5] = q.console_mc;
    return kIOReturnSuccess;
}

IOReturn n1c_scan_acquire(const N1cRef &ref, uint64_t out[4]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    uint64_t tmp[2] {};
    const uint32_t rc = rdna4dcn::scanAcquire(tmp, s->id);
    if (rc == 0u) {
        s->hasScanout = true;
        out[0] = tmp[0];
        out[1] = tmp[1];
        out[2] = rdna4dcn::scanGeneration();
        out[3] = 0ull;
    }
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_scan_register(const N1cRef &ref, uint32_t slotIdx, uint32_t handle,
                           uint32_t width, uint32_t height, uint32_t stride,
                           uint32_t format, uint64_t out[4]) {
    if (!out || handle == 0u || handle >= RDNA4N_MAX_BOS) return kIOReturnBadArgument;
    (void)slotIdx;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->boUsed[handle]) { IOLockUnlock(s->lock); return kIOReturnNotFound; }
    Bo &b = s->bo[handle];
    uint64_t tmp[2] {};
    const uint32_t rc = rdna4dcn::scanRegister(b.kind == kBoVis, b.mc, b.size, 0ull,
                                               stride, width, height, format, tmp, b.dcc != 0u);
    if (rc == 0u) {
        b.scanPinMask |= (1u << (static_cast<uint32_t>(tmp[0]) & 31u));
        b.scanPinGen = rdna4dcn::scanGeneration();
        out[0] = tmp[0];
        out[1] = tmp[1];
        out[2] = b.scanPinGen;
        out[3] = 0ull;
    }
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_scan_present(const N1cRef &ref, uint32_t slotIdx, uint64_t waitSeq,
                          uint32_t flags, uint64_t out[4]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (waitSeq != 0ull) {
        uint64_t retired = 0ull;
        const IOReturn wrc = wait_gfx_seq(seq_raw(waitSeq), kWaitCapNs, &retired);
        if (wrc != kIOReturnSuccess) { IOLockUnlock(s->lock); return wrc; }
    }
    uint64_t tmp[3] {};
    const uint32_t rc = rdna4dcn::scanPresent(slotIdx, flags, tmp);
    if (rc == 0u) {
        out[0] = tmp[0];
        out[1] = tmp[1];
        out[2] = tmp[2];
        out[3] = 0ull;
    }
    IOLockUnlock(s->lock);
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_scan_status(const N1cRef &ref, uint64_t out[6]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    rdna4n_scan_status st {};
    const uint32_t rc = rdna4dcn::scanStatus(&st);
    IOLockUnlock(s->lock);
    if (rc != 0u) return static_cast<IOReturn>(rc);
    out[0] = st.acquired;
    out[1] = st.front_slot;
    out[2] = st.pending_slot;
    out[3] = st.frame_count;
    out[4] = st.presents;
    out[5] = st.flags;
    return kIOReturnSuccess;
}

IOReturn n1c_scan_release(const N1cRef &ref, uint64_t out[4]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    uint64_t tmp[2] {};
    const uint32_t rc = rdna4dcn::scanRelease("user-release", tmp);
    s->hasScanout = false;
    IOLockUnlock(s->lock);
    out[0] = tmp[0];
    out[1] = tmp[1];
    out[2] = 0ull;
    out[3] = 0ull;
    return static_cast<IOReturn>(rc);
}

IOReturn n1c_dal_step(const N1cRef &, uint64_t, uint64_t, uint64_t out[4]) {
    if (out) out[0] = out[1] = out[2] = out[3] = 0ull;
    return kIOReturnUnsupported;
}

IOReturn n1c_mode_trial(const N1cRef &, uint64_t, uint64_t, uint64_t, uint64_t out[4]) {
    if (out) out[0] = out[1] = out[2] = out[3] = 0ull;
    return kIOReturnUnsupported;
}

IOReturn n1c_mode_hold(const N1cRef &, uint64_t, uint64_t out[4]) {
    if (out) out[0] = out[1] = out[2] = out[3] = 0ull;
    return kIOReturnUnsupported;
}

IOReturn n1c_mode_release(const N1cRef &, uint64_t out[4]) {
    if (out) out[0] = out[1] = out[2] = out[3] = 0ull;
    return kIOReturnUnsupported;
}

} // namespace amdgpu
