// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Zero-Trust Kernel Tier 2 IOSurface Shared VRAM Shadow Manager.
//
// Integration notes for GarnetNativeClient.cpp / GarnetDriver.cpp (<25 lines total):
//   1. GarnetNativeABI.h: append RDNA4N_CAP_IOSURF_SHADOW (1u << 16),
//      RDNA4N_SEL_IOSURF_SHADOW_BIND (44u), RDNA4N_SEL_IOSURF_SHADOW_SEED (45u),
//      and the 4 wire structs from iosurface_shadow_pure.h.
//   2. native_open_policy_pure.h: allow selectors 44..45 in selector_allowed_for_app()
//      and selector_allowed_for_windowserver() (manager enforces kRouteBringup for CONSUMER_WS).
//   3. GarnetDriver::init / S3 / Hang:
//        - After gmc_init:   gIosurfShadow.init(dev, gmc, drainFn, drainCtx);
//        - In S3 quiesce:    gIosurfShadow.s3Quiesce(dev, gmc, 200000u);
//        - In S3 resume:     gIosurfShadow.s3Resume(dev);
//        - On GPU hang:      gIosurfShadow.quarantineOnHang();
//   4. GarnetNativeClient::externalMethod / clientClose:
//        - RDNA4N_SEL_QUERYINFO: set RDNA4N_CAP_IOSURF_SHADOW when gIosurfShadow.isCapable().
//        - SEL 44 (SHADOW_BIND): gIosurfShadow.bindShadow(dev, gmc, caller, in, out);
//        - SEL 45 (SHADOW_SEED): gIosurfShadow.handleSeed(dev, caller, in, out);
//        - Session teardown:     gIosurfShadow.releaseSession(gmc, token);
//   Lock ordering: IosurfaceShadowManager owns its own IOLock; IOMemoryDescriptor wiring
//   and GPU drain callbacks ALWAYS run outside the manager lock.

#pragma once

#include <stdint.h>

#include "GarnetNativeABI.h"
#include "amdgpu_gmc.h"
#include "amdgpu_regs.h"
#include "amdgpu_vram.h"
#include "iosurface_shadow_pure.h"
#include "native_hostimport_pure.h"
#include "rebar_pure.h"

#ifdef KERNEL
#include <IOKit/IOMemoryDescriptor.h>
#endif

namespace amdgpu {
namespace iosurf_shadow {

inline constexpr uint32_t kShadowHandleBase = 0x40000001u;

#ifdef KERNEL
using ShadowTask = task_t;
inline constexpr kern_return_t kShadowKrNoResources   = kIOReturnNoResources;
inline constexpr kern_return_t kShadowKrNotPrivileged = kIOReturnNotPrivileged;
inline constexpr kern_return_t kShadowKrNotPermitted  = kIOReturnNotPermitted;
inline constexpr kern_return_t kShadowKrAborted       = kIOReturnAborted;
inline constexpr kern_return_t kShadowKrBusy          = kIOReturnBusy;
#else
using ShadowTask = void *;
inline constexpr kern_return_t kShadowKrNoResources   = static_cast<kern_return_t>(GARNET_SHADOW_ERR_NO_RES);
inline constexpr kern_return_t kShadowKrNotPrivileged = static_cast<kern_return_t>(GARNET_SHADOW_ERR_NOT_PRIV);
inline constexpr kern_return_t kShadowKrNotPermitted  = static_cast<kern_return_t>(GARNET_SHADOW_ERR_NOT_PERM);
inline constexpr kern_return_t kShadowKrAborted       = static_cast<kern_return_t>(GARNET_SHADOW_ERR_ABORTED);
inline constexpr kern_return_t kShadowKrBusy          = static_cast<kern_return_t>(GARNET_SHADOW_ERR_BUSY);
#endif

// Caller identity & route context supplied by GarnetNativeClient.
struct ShadowCaller {
    uint64_t   session_token { 0ull };
    ShadowTask owning_task   { nullptr };
    ShadowTask current_task  { nullptr };
    uint32_t   route         { GARNET_SHADOW_ROUTE_ACCELERATOR };
    bool       is_ws_or_admin { false };
};

// Optional callback to drain/quiesce in-flight GPU work referencing a shadow BO before VRAM free.
// Always invoked OUTSIDE the manager lock. Returning non-zero fails closed (leaks BO safely).
using ShadowDrainFn = kern_return_t (*)(void *ctx, uint64_t lastSeqno);

// Optional monotonic nanosecond clock override (kernel uses clock_get_uptime by default).
using ShadowClockNsFn = uint64_t (*)(void *ctx);

// Host-testable page-ownership verifier callback (kernel uses IOMemoryDescriptor::withAddressRange).
// Always invoked OUTSIDE the manager lock.
using ShadowPageVerifyFn = kern_return_t (*)(void *ctx,
                                             ShadowTask task,
                                             uint64_t hostVa,
                                             uint64_t allocSize,
                                             GarnetShadowPageFingerprint *outFp);

// Optional timeline fence resolver callback (resolves producer's syncobj_handle -> export_token).
// Always invoked OUTSIDE the manager lock.
using ShadowFenceResolveFn = kern_return_t (*)(void *ctx,
                                               uint64_t sessionToken,
                                               uint32_t syncobjHandle,
                                               uint64_t *outExportToken);

// Optional VRAM pool serialization hooks (lock order: IosurfaceShadowManager::lock_ -> vramLock).
// Never held across blocking GPU drainFn_ calls; on_change runs while vramLock is held.
struct ShadowVramLockHooks {
    void (*lock)(void *ctx) { nullptr };
    void (*unlock)(void *ctx) { nullptr };
    void (*on_change)(void *ctx) { nullptr };
    void *ctx { nullptr };
};

struct ShadowPagePins {
#ifdef KERNEL
    IOMemoryDescriptor *pages[3] { nullptr, nullptr, nullptr };
#else
    uint32_t            pin_count { 0u };
#endif
};

struct ShadowSlotRuntime {
    VRAMAllocation vram {};
    bool           from_hi_pool { false };
    uint32_t       gpu_vm_pins { 0u };
    ShadowPagePins page_pins {};
};

class IosurfaceShadowManager {
public:
    IosurfaceShadowManager() = default;

    void setVramLockHooks(const ShadowVramLockHooks &hooks) { vramHooks_ = hooks; }

    kern_return_t init(const DeviceContext &dev,
                       const GMCContext &gmc,
                       ShadowDrainFn drainFn = nullptr,
                       void *drainCtx = nullptr);

    void shutdown(const DeviceContext &dev, GMCContext &gmc);

    // Optional PCI BAR / DRAM-top guard for sampled physical pages (mirrors BoImportHost review item A).
    void setDeviceMemoryGuard(const rdna4native::s1c::PciBar *bars,
                              uint32_t nBars,
                              uint64_t dramTop);

    // Optional hooks for host testing (and custom kernel clock/drain/fence wiring).
    void setClockHook(ShadowClockNsFn fn, void *ctx);
    void setPageVerifyHook(ShadowPageVerifyFn fn, void *ctx);
    void setFenceResolveHook(ShadowFenceResolveFn fn, void *ctx);

    bool isCapable() const;
    bool isFullBar() const;
    bool isQuarantined() const;
    bool isS3Quiesced() const;
    uint32_t activeCount() const;
    uint64_t shadowStateNoLock() const;

    // Selector 44: PRODUCER bind, CONSUMER_WS read-only bind, or UNBIND.
    kern_return_t bindShadow(const DeviceContext &dev,
                             GMCContext &gmc,
                             const ShadowCaller &caller,
                             const garnet_iosurf_shadow_bind_in &in,
                             garnet_iosurf_shadow_bind_out *out);

    // Selector 45: BUMP (producer only), QUERY (owner or WindowServer), DRAM_SYNCED (owner or WS).
    kern_return_t handleSeed(const DeviceContext &dev,
                             const ShadowCaller &caller,
                             const garnet_iosurf_shadow_seed_in &in,
                             garnet_iosurf_shadow_seed_out *out);

    // Locked GPU-VM page-table pin lifecycle (lock order: Session::lock -> shadow.lock_).
    // pinBoForVm() atomically resolves a shadow BO handle and pins its VRAM against
    // eviction/free until every session unmaps its PTEs, flushes TLB, and calls unpinBoForVm().
    bool pinBoForVm(uint64_t sessionToken, uint32_t boHandle,
                    uint64_t *outVramGpuVa, uint64_t *outBoSize, bool *outReadOnly);
    void bumpVmPin(uint32_t boHandle);
    // Must be called OUTSIDE Session::lock (and AFTER TLB flush) because draining the last pin
    // on a retired shadow invokes drainFn_ outside lock_ before freeing VRAM under vramHooks_.
    void unpinBoForVm(GMCContext &gmc, uint32_t boHandle, uint32_t count = 1u);

    // Session teardown on clientClose: drops all shadows owned by sessionToken and detaches WS consumer.
    // When forceLeak is true (hung/unclean close), shadow VRAM is quarantined/leaked rather than freed.
    void releaseSession(GMCContext &gmc, uint64_t sessionToken, bool forceLeak = false);

    // GPU-hang quarantine: latches fail-closed and leaks active VRAM allocations without UAF.
    void quarantineOnHang();

    // S3 suspend/resume: Dekker quiesce, invalidate & drop transient shadows; resume re-enables cleanly.
    kern_return_t s3Quiesce(const DeviceContext &dev, GMCContext &gmc, uint64_t timeoutUs);
    kern_return_t s3Resume(const DeviceContext &dev);

    // Read-only diagnostics for host tests and telemetry.
    const GarnetShadowTable &tableState() const { return table_; }
    const ShadowSlotRuntime &slotRuntime(uint32_t slot) const { return rt_[slot]; }
    bool isLockHeldForDiagnostics() const;

private:
    static constexpr uint32_t kMaxRetiredShadows = 128u;

    struct DetachedBacking {
        VRAMAllocation vram {};
        bool           from_hi_pool { false };
        uint64_t       last_seqno { 0ull };
        bool           valid { false };
        ShadowPagePins page_pins {};
    };

    struct RetiredShadow {
        VRAMAllocation vram {};
        bool           from_hi_pool { false };
        bool           active { false };
        uint32_t       producer_bo_handle { 0u };
        uint32_t       consumer_bo_handles[GARNET_SHADOW_MAX_CONSUMERS] {};
        uint32_t       gpu_vm_pins { 0u };
        uint64_t       last_seqno { 0ull };
    };

    bool enterActiveOp();
    void leaveActiveOp();
    uint64_t nowNs() const;
    uint64_t freeVramBytes(const GMCContext &gmc) const;

    kern_return_t verifyPageOwnershipUnlocked(const ShadowCaller &caller,
                                              uint64_t hostVa,
                                              uint64_t allocSize,
                                              bool acquirePins,
                                              GarnetShadowPageFingerprint *outFp,
                                              ShadowPagePins *outPins = nullptr) const;
    static void releasePagePinsUnlocked(ShadowPagePins &pins);

    bool allocVramBoLocked(GMCContext &gmc, uint64_t boSize,
                           VRAMAllocation *outAlloc, bool *outFromHi);
    uint32_t selectUnpinnedVictimLocked(uint64_t sessionToken, bool *outNeedEvict) const;
    void detachSlotLocked(uint32_t idx, bool forceLeak,
                          DetachedBacking *detached, uint32_t *detachedCount, uint32_t detachedCap);
    void drainAndFreeDetached(GMCContext &gmc, const DetachedBacking *items, uint32_t count);
    void publishShadowStateLocked();

    IOLock              *lock_ { nullptr };
    ShadowVramLockHooks  vramHooks_ {};
    bool                 inited_ { false };
    GarnetShadowTable    table_ {};
    ShadowSlotRuntime    rt_[GARNET_SHADOW_MAX_GLOBAL] {};
    RetiredShadow        retired_[kMaxRetiredShadows] {};

    ShadowDrainFn        drainFn_ { nullptr };
    void                *drainCtx_ { nullptr };
    ShadowClockNsFn      clockFn_ { nullptr };
    void                *clockCtx_ { nullptr };
    ShadowPageVerifyFn   verifyFn_ { nullptr };
    void                *verifyCtx_ { nullptr };
    ShadowFenceResolveFn fenceResolveFn_ { nullptr };
    void                *fenceResolveCtx_ { nullptr };

    rdna4native::s1c::PciBar bars_[rdna4native::s1c::kMaxPciBars] {};
    uint32_t             nBars_ { 0u };
    uint64_t             dramTop_ { 0ull };

    volatile uint32_t    quiescing_ { 0u };
    volatile uint32_t    inFlight_ { 0u };
    volatile uint32_t    lockHeldDiag_ { 0u };
    volatile uint64_t    atomicShadowState_ { 0ull };
};

} // namespace iosurf_shadow
} // namespace amdgpu
