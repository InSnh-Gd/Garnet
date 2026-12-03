// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel implementation of Zero-Trust Tier 2 IOSurface Shared VRAM Shadows.

#include "iosurface_shadow.hpp"

#include <string.h>
#include <IOKit/IOLib.h>

#ifdef KERNEL
#include <kern/clock.h>
#endif

#include "amdgpu_log.h"

#define SHADOW_LOG(fmt, ...) AMDGPU_LOG("iosurf-shadow", fmt, ##__VA_ARGS__)

namespace amdgpu {
namespace iosurf_shadow {

namespace {

inline kern_return_t pure_rc_to_kr(uint32_t rc) {
    switch (rc) {
    case GARNET_SHADOW_OK:            return kIOReturnSuccess;
    case GARNET_SHADOW_ERR_NO_MEMORY: return kIOReturnNoMemory;
    case GARNET_SHADOW_ERR_NO_RES:    return kShadowKrNoResources;
    case GARNET_SHADOW_ERR_NO_SPACE:  return kIOReturnNoSpace;
    case GARNET_SHADOW_ERR_NOT_PRIV:  return kShadowKrNotPrivileged;
    case GARNET_SHADOW_ERR_BAD_ARG:   return kIOReturnBadArgument;
    case GARNET_SHADOW_ERR_UNSUPP:    return kIOReturnUnsupported;
    case GARNET_SHADOW_ERR_BUSY:      return kShadowKrBusy;
    case GARNET_SHADOW_ERR_TIMEOUT:   return kIOReturnTimeout;
    case GARNET_SHADOW_ERR_NOT_READY: return kIOReturnNotReady;
    case GARNET_SHADOW_ERR_NOT_PERM:  return kShadowKrNotPermitted;
    case GARNET_SHADOW_ERR_ABORTED:   return kShadowKrAborted;
    case GARNET_SHADOW_ERR_NOT_FOUND: return kIOReturnNotFound;
    case GARNET_SHADOW_ERR_IO:        return kIOReturnIOError;
    default:                          return kIOReturnError;
    }
}

inline uint32_t kr_to_pure_rc(kern_return_t kr) {
    if (kr == kIOReturnSuccess)       return GARNET_SHADOW_OK;
    if (kr == kIOReturnNoMemory)      return GARNET_SHADOW_ERR_NO_MEMORY;
    if (kr == kShadowKrNoResources)   return GARNET_SHADOW_ERR_NO_RES;
    if (kr == kShadowKrNotPrivileged) return GARNET_SHADOW_ERR_NOT_PRIV;
    if (kr == kIOReturnBadArgument)   return GARNET_SHADOW_ERR_BAD_ARG;
    if (kr == kIOReturnUnsupported)   return GARNET_SHADOW_ERR_UNSUPP;
    if (kr == kShadowKrNotPermitted)  return GARNET_SHADOW_ERR_NOT_PERM;
    if (kr == kShadowKrAborted)       return GARNET_SHADOW_ERR_ABORTED;
    if (kr == kIOReturnNotReady)      return GARNET_SHADOW_ERR_NOT_READY;
    if (kr == kIOReturnNotFound)      return GARNET_SHADOW_ERR_NOT_FOUND;
    if (kr == kIOReturnTimeout)       return GARNET_SHADOW_ERR_TIMEOUT;
    if (kr == kShadowKrBusy)          return GARNET_SHADOW_ERR_BUSY;
    return static_cast<uint32_t>(kr);
}

inline void lock_acquire(IOLock *l, volatile uint32_t *diag) {
    IOLockLock(l);
    __atomic_store_n(diag, 1u, __ATOMIC_RELEASE);
}

inline void lock_release(IOLock *l, volatile uint32_t *diag) {
    __atomic_store_n(diag, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(l);
}

} // namespace

bool IosurfaceShadowManager::enterActiveOp() {
    __atomic_fetch_add(&inFlight_, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&quiescing_, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_fetch_sub(&inFlight_, 1u, __ATOMIC_SEQ_CST);
        return false;
    }
    return true;
}

void IosurfaceShadowManager::leaveActiveOp() {
    __atomic_fetch_sub(&inFlight_, 1u, __ATOMIC_SEQ_CST);
}

uint64_t IosurfaceShadowManager::nowNs() const {
    if (clockFn_) return clockFn_(clockCtx_);
#ifdef KERNEL
    uint64_t ticks = 0ull, ns = 0ull;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
#else
    return 0ull;
#endif
}

uint64_t IosurfaceShadowManager::freeVramBytes(const GMCContext &gmc) const {
    if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
    uint64_t total = 0ull;
    if (gmc.vram_alloc.is_inited()) {
        total += gmc.vram_alloc.bytes_free();
    }
    if (gmc.vram_alloc_hi.is_inited()) {
        const uint64_t hiFree = gmc.vram_alloc_hi.bytes_free();
        total = (hiFree > UINT64_MAX - total) ? UINT64_MAX : (total + hiFree);
    }
    if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    return total;
}

bool IosurfaceShadowManager::isLockHeldForDiagnostics() const {
    return __atomic_load_n(&lockHeldDiag_, __ATOMIC_ACQUIRE) != 0u;
}

kern_return_t IosurfaceShadowManager::init(const DeviceContext &dev,
                                           const GMCContext &gmc,
                                           ShadowDrainFn drainFn,
                                           void *drainCtx) {
    if (!gmc.vram_alloc.is_inited()) return kIOReturnNotReady;
    if (dev.graphicsPowerQuarantined()) return kShadowKrAborted;

    if (!lock_) {
        lock_ = IOLockAlloc();
        if (!lock_) return kIOReturnNoMemory;
    }

    const bool fullBar = rdna4rebar::is_full_bar_aperture(
        static_cast<uint64_t>(dev.bar0Size), dev.vramLimit);

    lock_acquire(lock_, &lockHeldDiag_);
    garnet_shadow_table_init(&table_, fullBar);
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        rt_[i] = ShadowSlotRuntime{};
    }
    for (uint32_t i = 0u; i < kMaxRetiredShadows; ++i) {
        retired_[i] = RetiredShadow{};
    }
    drainFn_ = drainFn;
    drainCtx_ = drainCtx;
    __atomic_store_n(&quiescing_, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&inFlight_, 0u, __ATOMIC_SEQ_CST);
    inited_ = true;
    lock_release(lock_, &lockHeldDiag_);

    SHADOW_LOG("init: full_bar=%u bar0=%lluMiB vram_limit=%lluMiB free=%lluMiB",
               fullBar ? 1u : 0u,
               static_cast<unsigned long long>(dev.bar0Size >> 20),
               static_cast<unsigned long long>(dev.vramLimit >> 20),
               static_cast<unsigned long long>(freeVramBytes(gmc) >> 20));
    return kIOReturnSuccess;
}

void IosurfaceShadowManager::shutdown(const DeviceContext &dev, GMCContext &gmc) {
    if (!inited_) return;
    (void)s3Quiesce(dev, gmc, 200000u);

    // Drain any remaining active operations unconditionally before freeing lock_.
    while (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u) {
        IOSleep(1);
    }

    lock_acquire(lock_, &lockHeldDiag_);
    inited_ = false;
    lock_release(lock_, &lockHeldDiag_);

    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
}

void IosurfaceShadowManager::setDeviceMemoryGuard(const rdna4native::s1c::PciBar *bars,
                                                  uint32_t nBars,
                                                  uint64_t dramTop) {
    if (!lock_) return;
    lock_acquire(lock_, &lockHeldDiag_);
    nBars_ = 0u;
    if (bars && nBars > 0u) {
        const uint32_t cap = (nBars <= rdna4native::s1c::kMaxPciBars)
                                 ? nBars
                                 : rdna4native::s1c::kMaxPciBars;
        for (uint32_t i = 0u; i < cap; ++i) {
            bars_[i] = bars[i];
        }
        nBars_ = cap;
    }
    dramTop_ = dramTop;
    lock_release(lock_, &lockHeldDiag_);
}

void IosurfaceShadowManager::setClockHook(ShadowClockNsFn fn, void *ctx) {
    clockFn_ = fn;
    clockCtx_ = ctx;
}

void IosurfaceShadowManager::setPageVerifyHook(ShadowPageVerifyFn fn, void *ctx) {
    verifyFn_ = fn;
    verifyCtx_ = ctx;
}

bool IosurfaceShadowManager::isCapable() const {
    return inited_ && table_.full_bar_enabled && !table_.quarantined && !table_.s3_quiesced;
}

bool IosurfaceShadowManager::isFullBar() const {
    return inited_ && table_.full_bar_enabled;
}

bool IosurfaceShadowManager::isQuarantined() const {
    return table_.quarantined;
}

bool IosurfaceShadowManager::isS3Quiesced() const {
    return table_.s3_quiesced || __atomic_load_n(&quiescing_, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t IosurfaceShadowManager::activeCount() const {
    return table_.active_count;
}

kern_return_t IosurfaceShadowManager::verifyPageOwnershipUnlocked(
    const ShadowCaller &caller,
    uint64_t hostVa,
    uint64_t allocSize,
    GarnetShadowPageFingerprint *outFp) const {
    if (!outFp) return kIOReturnBadArgument;
    memset(outFp, 0, sizeof(*outFp));

    // Caller task identity check (mirrors BoImportHost review item B):
    // a Mach port passed to a foreign task cannot verify/bind under the original owner.
    if (caller.owning_task == nullptr || caller.current_task != caller.owning_task) {
        return kShadowKrNotPermitted;
    }

    if (verifyFn_) {
        GarnetShadowPageFingerprint fp{};
        const kern_return_t kr = verifyFn_(verifyCtx_, caller.owning_task, hostVa, allocSize, &fp);
        if (kr != kIOReturnSuccess) return kr;
        if (!garnet_shadow_fingerprint_valid(&fp)) return kIOReturnBadArgument;
        if (nBars_ > 0u) {
            if (!rdna4native::s1c::import_page_allowed(fp.first_pa, bars_, nBars_, dramTop_) ||
                !rdna4native::s1c::import_page_allowed(fp.mid_pa, bars_, nBars_, dramTop_) ||
                !rdna4native::s1c::import_page_allowed(fp.last_pa, bars_, nBars_, dramTop_)) {
                return kIOReturnBadArgument;
            }
        }
        *outFp = fp;
        return kIOReturnSuccess;
    }

#ifdef KERNEL
    uint64_t firstOff = 0ull, midOff = 0ull, lastOff = 0ull, pages = 0ull;
    if (!garnet_shadow_fingerprint_offsets(allocSize, &firstOff, &midOff, &lastOff, &pages)) {
        return kIOReturnBadArgument;
    }

    // Wire caller task's virtual range outside all manager locks, extract 3 physical page
    // fingerprints (first / middle / last), and immediately complete() + release().
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(hostVa),
        static_cast<mach_vm_size_t>(allocSize),
        kIODirectionOut,
        caller.owning_task);
    if (!md) {
        return kIOReturnBadArgument;
    }

    const IOReturn prepRc = md->prepare(kIODirectionOut);
    if (prepRc != kIOReturnSuccess) {
        md->release();
        return kIOReturnBadArgument;
    }

    IOByteCount seg0 = 0, seg1 = 0, seg2 = 0;
    const uint64_t pa0 = static_cast<uint64_t>(
        md->getPhysicalSegment(static_cast<IOByteCount>(firstOff), &seg0, kIOMemoryMapperNone));
    const uint64_t pa1 = static_cast<uint64_t>(
        md->getPhysicalSegment(static_cast<IOByteCount>(midOff), &seg1, kIOMemoryMapperNone));
    const uint64_t pa2 = static_cast<uint64_t>(
        md->getPhysicalSegment(static_cast<IOByteCount>(lastOff), &seg2, kIOMemoryMapperNone));

    md->complete(kIODirectionOut);
    md->release();

    if (pa0 == 0ull || pa1 == 0ull || pa2 == 0ull ||
        seg0 < GARNET_SHADOW_PAGE_BYTES ||
        seg1 < GARNET_SHADOW_PAGE_BYTES ||
        seg2 < GARNET_SHADOW_PAGE_BYTES) {
        return kIOReturnBadArgument;
    }

    if (nBars_ > 0u) {
        if (!rdna4native::s1c::import_page_allowed(pa0, bars_, nBars_, dramTop_) ||
            !rdna4native::s1c::import_page_allowed(pa1, bars_, nBars_, dramTop_) ||
            !rdna4native::s1c::import_page_allowed(pa2, bars_, nBars_, dramTop_)) {
            return kIOReturnBadArgument;
        }
    }

    if (!garnet_shadow_fingerprint_make(pa0, pa1, pa2, pages, outFp)) {
        return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
#else
    // Fail-closed in host builds without a page-ownership verifier hook.
    return kIOReturnUnsupported;
#endif
}

bool IosurfaceShadowManager::allocVramBoLocked(GMCContext &gmc, uint64_t boSize,
                                               VRAMAllocation *outAlloc, bool *outFromHi) {
    if (!outAlloc || !outFromHi || boSize == 0ull) return false;
    *outAlloc = VRAMAllocation{};
    *outFromHi = false;

    if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
    bool ok = false;
    if (gmc.vram_alloc.is_inited() &&
        gmc.vram_alloc.alloc(boSize, GARNET_SHADOW_VRAM_ALIGN, outAlloc)) {
        *outFromHi = false;
        ok = true;
    } else if (gmc.vram_alloc_hi.is_inited() &&
               gmc.vram_alloc_hi.alloc(boSize, GARNET_SHADOW_VRAM_ALIGN, outAlloc)) {
        *outFromHi = true;
        ok = true;
    }
    if (ok && vramHooks_.on_change) vramHooks_.on_change(vramHooks_.ctx);
    if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    return ok;
}

uint32_t IosurfaceShadowManager::selectUnpinnedVictimLocked(uint64_t sessionToken,
                                                            bool *outNeedEvict) const {
    if (outNeedEvict) *outNeedEvict = false;
    const bool sessFull = (garnet_shadow_session_count(&table_, sessionToken) >= GARNET_SHADOW_MAX_PER_SESSION);
    const bool globFull = (table_.active_count >= GARNET_SHADOW_MAX_GLOBAL);
    if (!sessFull && !globFull) return GARNET_SHADOW_SLOT_NONE;
    if (outNeedEvict) *outNeedEvict = true;

    uint32_t bestNoConsumer = GARNET_SHADOW_SLOT_NONE;
    uint64_t bestNoConsumerTick = UINT64_MAX;
    uint32_t bestAny = GARNET_SHADOW_SLOT_NONE;
    uint64_t bestAnyTick = UINT64_MAX;

    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        const GarnetShadowEntry &e = table_.entries[i];
        if (!e.occupied) continue;
        if (sessFull && e.owner_session != sessionToken) continue;
        // Never evict a shadow BO with live GPU-VM page-table mappings.
        if (rt_[i].gpu_vm_pins > 0u) continue;
        if (e.consumer_refcnt == 0u && e.lru_tick < bestNoConsumerTick) {
            bestNoConsumerTick = e.lru_tick;
            bestNoConsumer = i;
        }
        if (e.lru_tick < bestAnyTick) {
            bestAnyTick = e.lru_tick;
            bestAny = i;
        }
    }
    return (bestNoConsumer != GARNET_SHADOW_SLOT_NONE) ? bestNoConsumer : bestAny;
}

void IosurfaceShadowManager::detachSlotLocked(uint32_t idx, bool forceLeak,
                                              DetachedBacking *detached,
                                              uint32_t *detachedCount,
                                              uint32_t detachedCap) {
    if (idx >= GARNET_SHADOW_MAX_GLOBAL) return;
    const GarnetShadowEntry &e = table_.entries[idx];
    const ShadowSlotRuntime &rt = rt_[idx];

    if (!forceLeak && !table_.quarantined && rt.vram.size != 0ull) {
        if (rt.gpu_vm_pins > 0u) {
            // Keep VRAM owned and un-reallocated until every GPU-VM PTE is unmapped + TLB-flushed.
            for (uint32_t r = 0u; r < kMaxRetiredShadows; ++r) {
                if (!retired_[r].active) {
                    retired_[r].vram               = rt.vram;
                    retired_[r].from_hi_pool       = rt.from_hi_pool;
                    retired_[r].active             = true;
                    retired_[r].producer_bo_handle = e.producer_bo_handle;
                    retired_[r].consumer_bo_handle = e.consumer_bo_handle;
                    retired_[r].gpu_vm_pins        = rt.gpu_vm_pins;
                    retired_[r].last_seqno         = e.last_seqno;
                    break;
                }
            }
            // If retired_[] is full, fail-closed: leak VRAM rather than ever causing GPU UAF.
        } else if (detached && detachedCount && *detachedCount < detachedCap) {
            DetachedBacking &d = detached[(*detachedCount)++];
            d.vram         = rt.vram;
            d.from_hi_pool = rt.from_hi_pool;
            d.last_seqno   = e.last_seqno;
            d.valid        = true;
        }
    }
    rt_[idx] = ShadowSlotRuntime{};
}

void IosurfaceShadowManager::drainAndFreeDetached(GMCContext &gmc,
                                                  const DetachedBacking *items,
                                                  uint32_t count) {
    if (!items || count == 0u) return;

    // Drain outside lock_ so GPU waits never stall concurrent shadow lookups.
    bool safeToFree[GARNET_SHADOW_MAX_GLOBAL];
    for (uint32_t i = 0u; i < count && i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        safeToFree[i] = false;
        if (!items[i].valid || items[i].vram.size == 0ull) continue;
        if (drainFn_) {
            const kern_return_t drc = drainFn_(drainCtx_, items[i].last_seqno);
            safeToFree[i] = (drc == kIOReturnSuccess);
        } else {
            safeToFree[i] = true;
        }
    }

    lock_acquire(lock_, &lockHeldDiag_);
    const bool hung = table_.quarantined;
    if (!hung) {
        if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
        bool freedAny = false;
        for (uint32_t i = 0u; i < count && i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
            if (!safeToFree[i]) continue;
            if (items[i].from_hi_pool) {
                gmc.vram_alloc_hi.free(items[i].vram);
            } else {
                gmc.vram_alloc.free(items[i].vram);
            }
            freedAny = true;
        }
        if (freedAny && vramHooks_.on_change) vramHooks_.on_change(vramHooks_.ctx);
        if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    }
    lock_release(lock_, &lockHeldDiag_);
}

kern_return_t IosurfaceShadowManager::bindShadow(const DeviceContext &dev,
                                                 GMCContext &gmc,
                                                 const ShadowCaller &caller,
                                                 const garnet_iosurf_shadow_bind_in &in,
                                                 garnet_iosurf_shadow_bind_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_) {
        out->status = GARNET_SHADOW_ERR_NOT_READY;
        return kIOReturnNotReady;
    }
    if (caller.session_token == 0ull) {
        out->status = GARNET_SHADOW_ERR_NOT_PERM;
        return kShadowKrNotPermitted;
    }
    if (dev.graphicsPowerQuarantined() || table_.quarantined) {
        out->status = GARNET_SHADOW_ERR_ABORTED;
        return kShadowKrAborted;
    }

    const uint32_t vrc = garnet_shadow_validate_bind_in(&in);
    if (vrc != GARNET_SHADOW_OK) {
        out->status = vrc;
        return pure_rc_to_kr(vrc);
    }

    if (!enterActiveOp()) {
        const kern_return_t kr = table_.quarantined ? kShadowKrAborted : kIOReturnNotReady;
        out->status = kr_to_pure_rc(kr);
        return kr;
    }

    // Hard-enforce WindowServer-only consumer role before touching table or locks.
    const bool canConsumeWs = garnet_shadow_can_consume_ws(caller.route, caller.is_ws_or_admin);
    if (in.flags == GARNET_SHADOW_F_CONSUMER_WS && !canConsumeWs) {
        lock_acquire(lock_, &lockHeldDiag_);
        table_.total_refusals_perm++;
        lock_release(lock_, &lockHeldDiag_);
        out->status = GARNET_SHADOW_ERR_NOT_PERM;
        leaveActiveOp();
        return kShadowKrNotPermitted;
    }

    // Zero-trust page ownership proof runs OUTSIDE lock_ before producer admission.
    GarnetShadowPageFingerprint verifiedFp{};
    if (in.flags == GARNET_SHADOW_F_PRODUCER) {
        const kern_return_t pkr = verifyPageOwnershipUnlocked(
            caller, in.host_va, in.alloc_size, &verifiedFp);
        if (pkr != kIOReturnSuccess) {
            out->status = kr_to_pure_rc(pkr);
            leaveActiveOp();
            return pkr;
        }
    }

    DetachedBacking detached[2] {};
    uint32_t detachedCount = 0u;
    kern_return_t rc = kIOReturnSuccess;

    lock_acquire(lock_, &lockHeldDiag_);

    if (table_.quarantined) {
        rc = kShadowKrAborted;
    } else if (table_.s3_quiesced) {
        rc = kIOReturnNotReady;
    } else if (in.flags == GARNET_SHADOW_F_CONSUMER_WS) {
        if (!table_.full_bar_enabled) {
            rc = kIOReturnUnsupported;
        } else {
            const uint32_t idx = garnet_shadow_find_by_iosurface(&table_, in.iosurface_id);
            if (idx == GARNET_SHADOW_SLOT_NONE) {
                rc = kIOReturnNotFound;
            } else {
                GarnetShadowEntry &e = table_.entries[idx];
                if (e.consumer_refcnt > 0u && e.consumer_session != caller.session_token) {
                    // Do not overwrite an active consumer's session token.
                    rc = kShadowKrBusy;
                } else {
                    if (e.consumer_bo_handle == 0u) {
                        e.consumer_bo_handle = garnet_shadow_alloc_handle(&table_);
                    }
                    // Idempotent same-session rebind: keep consumer_refcnt == 1 so per-frame
                    // shadow_seed updates never leak consumer references.
                    e.consumer_session = caller.session_token;
                    e.consumer_refcnt  = 1u;
                    e.lru_tick = ++table_.lru_clock;

                    out->bo_handle   = e.consumer_bo_handle;
                    out->status      = GARNET_SHADOW_OK;
                    out->shadow_seed = e.shadow_seed;
                    out->bo_size     = e.bo_size;
                    out->reserved    = 0ull;
                    rc = kIOReturnSuccess;
                }
            }
        }
    } else if (in.flags == GARNET_SHADOW_F_UNBIND) {
        const uint32_t idx = garnet_shadow_find_by_iosurface(&table_, in.iosurface_id);
        if (idx == GARNET_SHADOW_SLOT_NONE) {
            rc = kIOReturnNotFound;
        } else {
            GarnetShadowEntry &e = table_.entries[idx];
            if (e.owner_session == caller.session_token) {
                detachSlotLocked(idx, /*forceLeak=*/false, detached, &detachedCount, 2u);
                garnet_shadow_clear_slot(&table_, idx);
                out->status = GARNET_SHADOW_OK;
                rc = kIOReturnSuccess;
            } else if (canConsumeWs && e.consumer_session == caller.session_token) {
                if (e.consumer_refcnt > 0u) e.consumer_refcnt--;
                if (e.consumer_refcnt == 0u) e.consumer_session = 0ull;
                out->status = GARNET_SHADOW_OK;
                rc = kIOReturnSuccess;
            } else {
                table_.total_refusals_perm++;
                rc = kShadowKrNotPermitted;
            }
        }
    } else {
        // GARNET_SHADOW_F_PRODUCER
        const uint64_t boSize = garnet_shadow_align_bo_size(in.alloc_size);
        const uint32_t existingIdx = garnet_shadow_find_by_iosurface(&table_, in.iosurface_id);

        if (existingIdx != GARNET_SHADOW_SLOT_NONE) {
            GarnetShadowEntry &e = table_.entries[existingIdx];
            // Foreign session attempting to rebind an active shadow (mismatched fingerprint or hijack).
            if (e.owner_session != caller.session_token) {
                table_.total_refusals_perm++;
                rc = kShadowKrNotPermitted;
            } else if (e.width == in.width &&
                       e.height == in.height &&
                       e.pitch_bytes == in.pitch_bytes &&
                       e.mtl_format == in.mtl_format &&
                       e.alloc_size == in.alloc_size) {
                // Same session, identical geometry: require exact physical page fingerprint match.
                if (!garnet_shadow_fingerprint_equal(&e.fingerprint, &verifiedFp)) {
                    table_.total_refusals_perm++;
                    rc = kShadowKrNotPermitted;
                } else {
                    e.lru_tick = ++table_.lru_clock;
                    out->bo_handle   = e.producer_bo_handle;
                    out->status      = GARNET_SHADOW_OK;
                    out->shadow_seed = e.shadow_seed;
                    out->bo_size     = e.bo_size;
                    out->reserved    = 0ull;
                    rc = kIOReturnSuccess;
                }
            } else {
                // Same session resized the IOSurface: require full 512 MiB headroom BEFORE
                // allocating the replacement BO (reclaimable_bytes = 0) so free VRAM never
                // dips below the 512 MiB floor while old + new BOs coexist prior to drain.
                const uint32_t adm = garnet_shadow_check_admission(
                    &table_, freeVramBytes(gmc), boSize, 0ull);
                if (adm != GARNET_SHADOW_OK) {
                    if (adm == GARNET_SHADOW_ERR_NO_MEMORY) table_.total_refusals_headroom++;
                    rc = pure_rc_to_kr(adm);
                } else {
                    VRAMAllocation newVram{};
                    bool newHi = false;
                    if (!allocVramBoLocked(gmc, boSize, &newVram, &newHi)) {
                        table_.total_refusals_headroom++;
                        rc = kIOReturnNoMemory;
                    } else {
                        detachSlotLocked(existingIdx, /*forceLeak=*/false, detached, &detachedCount, 2u);

                        rt_[existingIdx].vram         = newVram;
                        rt_[existingIdx].from_hi_pool = newHi;
                        rt_[existingIdx].gpu_vm_pins  = 0u;

                        e.width              = in.width;
                        e.height             = in.height;
                        e.pitch_bytes        = in.pitch_bytes;
                        e.mtl_format         = in.mtl_format;
                        e.alloc_size         = in.alloc_size;
                        e.bo_size            = newVram.size;
                        e.vram_gpu_va        = newVram.gpu_va;
                        e.fingerprint        = verifiedFp;
                        e.producer_bo_handle = garnet_shadow_alloc_handle(&table_);
                        e.consumer_bo_handle = 0u;
                        e.consumer_session   = 0u;
                        e.consumer_refcnt    = 0u;
                        e.dram_coherent      = 0u;
                        e.shadow_seed        = (e.shadow_seed < UINT64_MAX) ? (e.shadow_seed + 1ull) : 1ull;
                        e.last_submit_ns     = nowNs();
                        e.lru_tick           = ++table_.lru_clock;

                        out->bo_handle   = e.producer_bo_handle;
                        out->status      = GARNET_SHADOW_OK;
                        out->shadow_seed = e.shadow_seed;
                        out->bo_size     = e.bo_size;
                        out->reserved    = 0ull;
                        rc = kIOReturnSuccess;
                    }
                }
            }
        } else {
            // New shadow entry: select an UNPINNED LRU victim if per-session (8) or global (32) cap is full.
            bool needEvict = false;
            const uint32_t victimIdx = selectUnpinnedVictimLocked(caller.session_token, &needEvict);
            if (needEvict && victimIdx == GARNET_SHADOW_SLOT_NONE) {
                // Every candidate shadow has active GPU-VM page-table mappings -> refuse rather than UAF.
                rc = kShadowKrBusy;
            } else {
            const uint64_t reclaimBytes = (victimIdx != GARNET_SHADOW_SLOT_NONE)
                                              ? table_.entries[victimIdx].bo_size
                                              : 0ull;

            const uint32_t adm = garnet_shadow_check_admission(
                &table_, freeVramBytes(gmc), boSize, reclaimBytes);
            if (adm != GARNET_SHADOW_OK) {
                if (adm == GARNET_SHADOW_ERR_NO_MEMORY) table_.total_refusals_headroom++;
                rc = pure_rc_to_kr(adm);
            } else {
                // If an eviction is required to stay within bounds (or make VRAM room),
                // detach victim first and drain+free it before allocating the replacement BO.
                if (victimIdx != GARNET_SHADOW_SLOT_NONE) {
                    detachSlotLocked(victimIdx, /*forceLeak=*/false, detached, &detachedCount, 2u);
                    garnet_shadow_clear_slot(&table_, victimIdx);
                    table_.total_evictions++;

                    // Release lock, drain victim GPU work, free victim VRAM, then re-lock.
                    lock_release(lock_, &lockHeldDiag_);
                    drainAndFreeDetached(gmc, detached, detachedCount);
                    detachedCount = 0u;
                    lock_acquire(lock_, &lockHeldDiag_);

                    // Re-check state, per-session/global caps, and headroom after lock drop.
                    if (table_.quarantined) {
                        rc = kShadowKrAborted;
                    } else if (table_.s3_quiesced) {
                        rc = kIOReturnNotReady;
                    } else if (garnet_shadow_find_by_iosurface(&table_, in.iosurface_id) != GARNET_SHADOW_SLOT_NONE ||
                               garnet_shadow_session_count(&table_, caller.session_token) >= GARNET_SHADOW_MAX_PER_SESSION ||
                               table_.active_count >= GARNET_SHADOW_MAX_GLOBAL) {
                        rc = kShadowKrBusy;
                    } else {
                        const uint32_t postAdm = garnet_shadow_check_admission(
                            &table_, freeVramBytes(gmc), boSize, 0ull);
                        if (postAdm != GARNET_SHADOW_OK) {
                            if (postAdm == GARNET_SHADOW_ERR_NO_MEMORY) table_.total_refusals_headroom++;
                            rc = pure_rc_to_kr(postAdm);
                        }
                    }
                }

                if (rc == kIOReturnSuccess) {
                    const uint32_t slot = garnet_shadow_find_free_slot(&table_);
                    if (slot == GARNET_SHADOW_SLOT_NONE) {
                        rc = kShadowKrNoResources;
                    } else {
                        VRAMAllocation newVram{};
                        bool newHi = false;
                        if (!allocVramBoLocked(gmc, boSize, &newVram, &newHi)) {
                            table_.total_refusals_headroom++;
                            rc = kIOReturnNoMemory;
                        } else {
                            rt_[slot].vram         = newVram;
                            rt_[slot].from_hi_pool = newHi;

                            GarnetShadowEntry &e = table_.entries[slot];
                            e.occupied           = true;
                            e.iosurface_id       = in.iosurface_id;
                            e.width              = in.width;
                            e.height             = in.height;
                            e.pitch_bytes        = in.pitch_bytes;
                            e.mtl_format         = in.mtl_format;
                            e.alloc_size         = in.alloc_size;
                            e.bo_size            = newVram.size;
                            e.vram_gpu_va        = newVram.gpu_va;
                            e.producer_bo_handle = garnet_shadow_alloc_handle(&table_);
                            e.consumer_bo_handle = 0u;
                            e.owner_session      = caller.session_token;
                            e.consumer_session   = 0u;
                            e.consumer_refcnt    = 0u;
                            e.dram_coherent      = 0u;
                            e.shadow_seed        = 1ull;
                            e.last_submit_ns     = nowNs();
                            e.last_seqno         = 0ull;
                            e.lru_tick           = ++table_.lru_clock;
                            e.fingerprint        = verifiedFp;
                            table_.active_count++;

                            out->bo_handle   = e.producer_bo_handle;
                            out->status      = GARNET_SHADOW_OK;
                            out->shadow_seed = e.shadow_seed;
                            out->bo_size     = e.bo_size;
                            out->reserved    = 0ull;
                            rc = kIOReturnSuccess;
                        }
                    }
                }
            }
            }
        }
    }

    lock_release(lock_, &lockHeldDiag_);

    if (detachedCount > 0u) {
        drainAndFreeDetached(gmc, detached, detachedCount);
    }

    if (rc != kIOReturnSuccess) {
        out->status = kr_to_pure_rc(rc);
    }
    leaveActiveOp();
    return rc;
}

kern_return_t IosurfaceShadowManager::handleSeed(const DeviceContext &dev,
                                                 const ShadowCaller &caller,
                                                 const garnet_iosurf_shadow_seed_in &in,
                                                 garnet_iosurf_shadow_seed_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_) {
        out->status = GARNET_SHADOW_ERR_NOT_READY;
        return kIOReturnNotReady;
    }
    if (caller.session_token == 0ull) {
        out->status = GARNET_SHADOW_ERR_NOT_PERM;
        return kShadowKrNotPermitted;
    }
    if (dev.graphicsPowerQuarantined() || table_.quarantined) {
        out->status = GARNET_SHADOW_ERR_ABORTED;
        return kShadowKrAborted;
    }

    const uint32_t vrc = garnet_shadow_validate_seed_in(&in);
    if (vrc != GARNET_SHADOW_OK) {
        out->status = vrc;
        return pure_rc_to_kr(vrc);
    }

    if (!enterActiveOp()) {
        const kern_return_t kr = table_.quarantined ? kShadowKrAborted : kIOReturnNotReady;
        out->status = kr_to_pure_rc(kr);
        return kr;
    }

    const bool canConsumeWs = garnet_shadow_can_consume_ws(caller.route, caller.is_ws_or_admin);
    kern_return_t rc = kIOReturnSuccess;

    lock_acquire(lock_, &lockHeldDiag_);

    if (table_.quarantined) {
        rc = kShadowKrAborted;
    } else if (table_.s3_quiesced) {
        rc = kIOReturnNotReady;
    } else {
        const uint32_t idx = garnet_shadow_find_by_iosurface(&table_, in.iosurface_id);
        if (idx == GARNET_SHADOW_SLOT_NONE) {
            rc = kIOReturnNotFound;
        } else {
            GarnetShadowEntry &e = table_.entries[idx];
            const bool isOwner = (e.owner_session == caller.session_token);

            if (in.flags == GARNET_SHADOW_SEED_F_BUMP) {
                if (!isOwner) {
                    table_.total_refusals_perm++;
                    rc = kShadowKrNotPermitted;
                } else {
                    e.shadow_seed = (e.shadow_seed < UINT64_MAX) ? (e.shadow_seed + 1ull) : 1ull;
                    e.last_submit_ns = nowNs();
                    if (in.seqno > e.last_seqno) e.last_seqno = in.seqno;
                    e.dram_coherent = 0u;
                    e.lru_tick = ++table_.lru_clock;

                    out->shadow_seed    = e.shadow_seed;
                    out->last_submit_ns = e.last_submit_ns;
                    out->dram_coherent  = e.dram_coherent;
                    out->status         = GARNET_SHADOW_OK;
                    rc = kIOReturnSuccess;
                }
            } else if (in.flags == GARNET_SHADOW_SEED_F_DRAM_SYNCED) {
                if (!isOwner && !canConsumeWs) {
                    table_.total_refusals_perm++;
                    rc = kShadowKrNotPermitted;
                } else {
                    if (in.seqno == 0ull || in.seqno >= e.last_seqno) {
                        e.dram_coherent = 1u;
                    }
                    out->shadow_seed    = e.shadow_seed;
                    out->last_submit_ns = e.last_submit_ns;
                    out->dram_coherent  = e.dram_coherent;
                    out->status         = GARNET_SHADOW_OK;
                    rc = kIOReturnSuccess;
                }
            } else {
                // GARNET_SHADOW_SEED_F_QUERY: owner or WindowServer only.
                if (!isOwner && !canConsumeWs) {
                    table_.total_refusals_perm++;
                    rc = kShadowKrNotPermitted;
                } else {
                    e.lru_tick = ++table_.lru_clock;
                    out->shadow_seed    = e.shadow_seed;
                    out->last_submit_ns = e.last_submit_ns;
                    out->dram_coherent  = e.dram_coherent;
                    out->status         = GARNET_SHADOW_OK;
                    rc = kIOReturnSuccess;
                }
            }
        }
    }

    lock_release(lock_, &lockHeldDiag_);

    if (rc != kIOReturnSuccess) {
        out->status = kr_to_pure_rc(rc);
    }
    leaveActiveOp();
    return rc;
}

bool IosurfaceShadowManager::pinBoForVm(uint64_t sessionToken, uint32_t boHandle,
                                        uint64_t *outVramGpuVa, uint64_t *outBoSize,
                                        bool *outReadOnly) {
    if (!inited_ || !lock_ || sessionToken == 0ull || boHandle < kShadowHandleBase ||
        !outVramGpuVa || !outBoSize || !outReadOnly) {
        return false;
    }
    if (!enterActiveOp()) return false;

    bool found = false;
    lock_acquire(lock_, &lockHeldDiag_);
    if (!table_.quarantined && !table_.s3_quiesced) {
        for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
            const GarnetShadowEntry &e = table_.entries[i];
            if (!e.occupied || e.vram_gpu_va == 0ull) continue;
            if (e.owner_session == sessionToken && e.producer_bo_handle == boHandle) {
                if (rt_[i].gpu_vm_pins < UINT32_MAX) {
                    rt_[i].gpu_vm_pins++;
                    *outVramGpuVa = e.vram_gpu_va;
                    *outBoSize    = e.bo_size;
                    *outReadOnly  = false;
                    found         = true;
                }
                break;
            }
            if (e.consumer_refcnt > 0u && e.consumer_session == sessionToken &&
                e.consumer_bo_handle == boHandle) {
                if (rt_[i].gpu_vm_pins < UINT32_MAX) {
                    rt_[i].gpu_vm_pins++;
                    *outVramGpuVa = e.vram_gpu_va;
                    *outBoSize    = e.bo_size;
                    *outReadOnly  = true;
                    found         = true;
                }
                break;
            }
        }
    }
    lock_release(lock_, &lockHeldDiag_);
    leaveActiveOp();
    return found;
}

void IosurfaceShadowManager::bumpVmPin(uint32_t boHandle) {
    if (!inited_ || !lock_ || boHandle < kShadowHandleBase) return;
    if (!enterActiveOp()) return;
    lock_acquire(lock_, &lockHeldDiag_);
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        const GarnetShadowEntry &e = table_.entries[i];
        if (!e.occupied) continue;
        if (e.producer_bo_handle == boHandle || e.consumer_bo_handle == boHandle) {
            if (rt_[i].gpu_vm_pins < UINT32_MAX) rt_[i].gpu_vm_pins++;
            lock_release(lock_, &lockHeldDiag_);
            leaveActiveOp();
            return;
        }
    }
    for (uint32_t r = 0u; r < kMaxRetiredShadows; ++r) {
        if (!retired_[r].active) continue;
        if (retired_[r].producer_bo_handle == boHandle ||
            retired_[r].consumer_bo_handle == boHandle) {
            if (retired_[r].gpu_vm_pins < UINT32_MAX) retired_[r].gpu_vm_pins++;
            break;
        }
    }
    lock_release(lock_, &lockHeldDiag_);
    leaveActiveOp();
}

void IosurfaceShadowManager::unpinBoForVm(GMCContext &gmc, uint32_t boHandle, uint32_t count) {
    if (!inited_ || !lock_ || boHandle < kShadowHandleBase || count == 0u) return;
    if (!enterActiveOp()) return;

    DetachedBacking db{};
    lock_acquire(lock_, &lockHeldDiag_);
    bool handled = false;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        const GarnetShadowEntry &e = table_.entries[i];
        if (!e.occupied) continue;
        if (e.producer_bo_handle == boHandle || e.consumer_bo_handle == boHandle) {
            rt_[i].gpu_vm_pins = (rt_[i].gpu_vm_pins > count) ? (rt_[i].gpu_vm_pins - count) : 0u;
            handled = true;
            break;
        }
    }
    if (!handled) {
        for (uint32_t r = 0u; r < kMaxRetiredShadows; ++r) {
            if (!retired_[r].active) continue;
            if (retired_[r].producer_bo_handle == boHandle ||
                retired_[r].consumer_bo_handle == boHandle) {
                retired_[r].gpu_vm_pins = (retired_[r].gpu_vm_pins > count)
                                              ? (retired_[r].gpu_vm_pins - count)
                                              : 0u;
                if (retired_[r].gpu_vm_pins == 0u) {
                    if (!table_.quarantined && retired_[r].vram.size != 0ull) {
                        db.vram         = retired_[r].vram;
                        db.from_hi_pool = retired_[r].from_hi_pool;
                        db.last_seqno   = retired_[r].last_seqno;
                        db.valid        = true;
                    }
                    retired_[r] = RetiredShadow{};
                }
                break;
            }
        }
    }
    lock_release(lock_, &lockHeldDiag_);

    if (db.valid) {
        drainAndFreeDetached(gmc, &db, 1u);
    }
    leaveActiveOp();
}

void IosurfaceShadowManager::releaseSession(GMCContext &gmc, uint64_t sessionToken, bool forceLeak) {
    if (!inited_ || sessionToken == 0ull) return;
    // Participate in the Dekker quiesce barrier so s3Quiesce() / shutdown() wait
    // for active session teardown before tearing down GMC or freeing lock_.
    // If quiescing_ is already latched, s3Quiesce()/quarantineOnHang() owns cleanup.
    if (!enterActiveOp()) return;

    DetachedBacking detached[GARNET_SHADOW_MAX_GLOBAL] {};
    uint32_t detachedCount = 0u;

    lock_acquire(lock_, &lockHeldDiag_);
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        GarnetShadowEntry &e = table_.entries[i];
        if (!e.occupied) continue;

        if (e.owner_session == sessionToken) {
            detachSlotLocked(i, forceLeak, detached, &detachedCount, GARNET_SHADOW_MAX_GLOBAL);
            garnet_shadow_clear_slot(&table_, i);
        } else if (e.consumer_session == sessionToken) {
            e.consumer_session = 0u;
            e.consumer_refcnt  = 0u;
        }
    }
    lock_release(lock_, &lockHeldDiag_);

    if (detachedCount > 0u) {
        drainAndFreeDetached(gmc, detached, detachedCount);
    }
    leaveActiveOp();
}

void IosurfaceShadowManager::quarantineOnHang() {
    if (!inited_ || !lock_) return;

    __atomic_store_n(&quiescing_, 1u, __ATOMIC_SEQ_CST);
    lock_acquire(lock_, &lockHeldDiag_);
    table_.quarantined = true;
    // Fail-closed: drop table visibility and intentionally leak VRAM BOs so a hung GPU
    // can never experience a use-after-free on reallocated shadow pages.
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        if (table_.entries[i].occupied) {
            rt_[i] = ShadowSlotRuntime{};
            garnet_shadow_clear_slot(&table_, i);
        }
    }
    for (uint32_t r = 0u; r < kMaxRetiredShadows; ++r) {
        retired_[r] = RetiredShadow{};
    }
    lock_release(lock_, &lockHeldDiag_);
    SHADOW_LOG("quarantined on GPU hang (active shadows leaked safely)");
}

kern_return_t IosurfaceShadowManager::s3Quiesce(const DeviceContext &dev,
                                                GMCContext &gmc,
                                                uint64_t timeoutUs) {
    (void)dev;
    if (!inited_ || !lock_) return kIOReturnNotReady;

    // Dekker quiesce: block new entries first, then drain active callers.
    __atomic_store_n(&quiescing_, 1u, __ATOMIC_SEQ_CST);
    uint64_t waitedUs = 0ull;
    while (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u && waitedUs < timeoutUs) {
        IOSleep(1u);
        waitedUs += 1000ull;
    }
    if (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u) {
        return kIOReturnTimeout;
    }

    DetachedBacking detached[GARNET_SHADOW_MAX_GLOBAL] {};
    uint32_t detachedCount = 0u;

    lock_acquire(lock_, &lockHeldDiag_);
    table_.s3_quiesced = true;
    for (uint32_t i = 0u; i < GARNET_SHADOW_MAX_GLOBAL; ++i) {
        if (!table_.entries[i].occupied) continue;
        detachSlotLocked(i, /*forceLeak=*/false, detached, &detachedCount, GARNET_SHADOW_MAX_GLOBAL);
        garnet_shadow_clear_slot(&table_, i);
    }
    lock_release(lock_, &lockHeldDiag_);

    if (detachedCount > 0u) {
        drainAndFreeDetached(gmc, detached, detachedCount);
    }
    return kIOReturnSuccess;
}

kern_return_t IosurfaceShadowManager::s3Resume(const DeviceContext &dev) {
    if (!inited_ || !lock_) return kIOReturnNotReady;
    if (dev.graphicsPowerQuarantined()) return kShadowKrAborted;

    lock_acquire(lock_, &lockHeldDiag_);
    if (table_.quarantined) {
        lock_release(lock_, &lockHeldDiag_);
        return kShadowKrAborted;
    }
    table_.s3_quiesced = false;
    table_.generation++;
    __atomic_store_n(&quiescing_, 0u, __ATOMIC_SEQ_CST);
    lock_release(lock_, &lockHeldDiag_);
    return kIOReturnSuccess;
}

} // namespace iosurf_shadow
} // namespace amdgpu
