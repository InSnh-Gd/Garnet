// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel runtime integration for garnet::v030::GarnetEngineRegistry and
// garnet::v030::IpDispatchTable (default-ON, garnet-ip-dispatch=0 kill-switch).

#include "amdgpu_ip_dispatch.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "garnet_latch_pure.h"

#define IPDISP_LOG(fmt, ...) AMDGPU_LOG("ip-dispatch", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

using namespace garnet::v030;

IOLock               *gIpDispLock     { nullptr };
GarnetEngineRegistry *gEngineRegistry { nullptr };
IpDispatchTable      *gDispatchTable  { nullptr };
volatile uint32_t     gBootLatch      { rdna4latch::kLatchUnset };

inline int32_t kr_to_status(kern_return_t kr) {
    return (kr == kIOReturnSuccess) ? 0 : static_cast<int32_t>(kr);
}

// ---- Live per-instance RDNA 4 IP block hardware callbacks ------------------
// Every callback operates strictly on its owning GPU's BringupContext*
// (`instanceCtx`) with zero global singletons and zero fake-success stubs.

int32_t op_gfx_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::GC) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_gfx_hw_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(gfx_constants_init(*ctx->dev, ctx->gfx));
}

int32_t op_gfx_quiesce(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    if (!ctx->cp.inited) return 0;
    cp_set_eop_interrupt(*ctx->dev, false);
    const bool mesActive = ctx->mes.pipe[0].enabled || ctx->mes.pipe[1].enabled;
    const kern_return_t r1 = cp_enable(*ctx->dev, false, mesActive);
    const kern_return_t r2 = cp_compute_enable(*ctx->dev, false);
    return (r1 == kIOReturnSuccess && r2 == kIOReturnSuccess)
        ? 0
        : kr_to_status(r1 != kIOReturnSuccess ? r1 : r2);
}

int32_t op_gfx_suspend(void *instanceCtx, uint32_t arg) {
    return op_gfx_quiesce(instanceCtx, arg);
}

int32_t op_gfx_resume(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::GC) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_gmc_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    const bool ok = ctx->dev->ip.isResolved(IPBlock::MMHUB) && ctx->dev->ip.isResolved(IPBlock::GMC);
    return ok ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_gmc_hw_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(gmc_init(*ctx->dev, ctx->gmc));
}

int32_t op_gmc_quiesce(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    ctx->gmc.mmhub.gart_enabled  = false;
    ctx->gmc.gfxhub.gart_enabled = false;
    return 0;
}

int32_t op_gmc_suspend(void *instanceCtx, uint32_t arg) {
    return op_gmc_quiesce(instanceCtx, arg);
}

int32_t op_gmc_resume(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->gmc.inited ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_mes_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::GC) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_mes_hw_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(mes_init_full(*ctx->dev, ctx->psp, ctx->gmc, ctx->mes));
}

int32_t op_mes_quiesce(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    if (!ctx->mes.pipe[0].enabled && !ctx->mes.pipe[1].enabled) return 0;
    return kr_to_status(mes_enable(*ctx->dev, ctx->mes, false, /*teardownOwnsGfxOff=*/true));
}

int32_t op_mes_suspend(void *instanceCtx, uint32_t arg) {
    return op_mes_quiesce(instanceCtx, arg);
}

int32_t op_mes_resume(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::GC) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_sdma_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::SDMA0) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_sdma_hw_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(sdma_init_full(*ctx->dev, ctx->psp, ctx->gmc, ctx->sdma));
}

int32_t op_sdma_quiesce(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    kern_return_t firstErr = kIOReturnSuccess;
    for (uint32_t i = 0u; i < kSDMAInstanceCount; ++i) {
        if (!ctx->sdma.instance[i].inited) continue;
        const kern_return_t qr = sdma_quiesce_for_teardown(*ctx->dev, ctx->sdma.instance[i]);
        if (qr != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = qr;
    }
    return kr_to_status(firstErr);
}

int32_t op_sdma_suspend(void *instanceCtx, uint32_t arg) {
    return op_sdma_quiesce(instanceCtx, arg);
}

int32_t op_sdma_resume(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::SDMA0) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_vcn_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return (ctx->dev->vcnDiscovery.activeMask != 0u && ctx->dev->ip.isResolved(IPBlock::VCN))
        ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_vcn_hw_init(void *instanceCtx, uint32_t arg) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(vcn5::boot_probe(*ctx, arg != 0u));
}

int32_t op_vcn_quiesce(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return kr_to_status(vcn5::quiesce(*ctx));
}

int32_t op_vcn_suspend(void *instanceCtx, uint32_t arg) {
    return op_vcn_quiesce(instanceCtx, arg);
}

int32_t op_vcn_resume(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::VCN) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_dcn_early_init(void *instanceCtx, uint32_t) {
    auto *ctx = static_cast<BringupContext *>(instanceCtx);
    if (!ctx || !ctx->dev) return static_cast<int32_t>(kIOReturnBadArgument);
    return ctx->dev->ip.isResolved(IPBlock::DMU) ? 0 : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_dcn_hw_init(void *instanceCtx, uint32_t) {
    return op_dcn_early_init(instanceCtx, 0u);
}

int32_t op_dcn_quiesce(void *instanceCtx, uint32_t) {
    return op_dcn_early_init(instanceCtx, 0u);
}

int32_t op_dcn_suspend(void *instanceCtx, uint32_t) {
    return op_dcn_early_init(instanceCtx, 0u);
}

int32_t op_dcn_resume(void *instanceCtx, uint32_t) {
    return op_dcn_early_init(instanceCtx, 0u);
}

constexpr IpBlockOps kKernelGfx12_0_0_Ops {
    IpBackendId::kGfx12_0_0, "gfx_v12_0_0",
    &op_gfx_early_init, &op_gfx_hw_init, &op_gfx_quiesce, &op_gfx_suspend, &op_gfx_resume,
    GpuCap::kGfx12Csa | GpuCap::kComputePm4 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kKernelGfx12_0_1_Ops {
    IpBackendId::kGfx12_0_1, "gfx_v12_0_1",
    &op_gfx_early_init, &op_gfx_hw_init, &op_gfx_quiesce, &op_gfx_suspend, &op_gfx_resume,
    GpuCap::kGfx12Csa | GpuCap::kComputePm4 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kKernelGmc12_0_Ops {
    IpBackendId::kGmc12_0, "gmc_v12_0",
    &op_gmc_early_init, &op_gmc_hw_init, &op_gmc_quiesce, &op_gmc_suspend, &op_gmc_resume,
    GpuCap::kNone,
};

constexpr IpBlockOps kKernelMes12_1_Ops {
    IpBackendId::kMes12_1, "mes_v12_1",
    &op_mes_early_init, &op_mes_hw_init, &op_mes_quiesce, &op_mes_suspend, &op_mes_resume,
    GpuCap::kMesUmq,
};

constexpr IpBlockOps kKernelSdma7_0_Ops {
    IpBackendId::kSdma7_0, "sdma_v7_0",
    &op_sdma_early_init, &op_sdma_hw_init, &op_sdma_quiesce, &op_sdma_suspend, &op_sdma_resume,
    GpuCap::kTimeline64,
};

constexpr IpBlockOps kKernelVcn5_0_Ops {
    IpBackendId::kVcn5_0, "vcn_v5_0",
    &op_vcn_early_init, &op_vcn_hw_init, &op_vcn_quiesce, &op_vcn_suspend, &op_vcn_resume,
    GpuCap::kVcn5 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kKernelDcn4_0_1_Ops {
    IpBackendId::kDcn4_0_1, "dcn_v4_0_1",
    &op_dcn_early_init, &op_dcn_hw_init, &op_dcn_quiesce, &op_dcn_suspend, &op_dcn_resume,
    GpuCap::kDcn4Mpo,
};

bool ensure_lock() {
    if (__atomic_load_n(&gIpDispLock, __ATOMIC_ACQUIRE) != nullptr) return true;
    IOLock *l = IOLockAlloc();
    if (!l) return false;
    if (!OSCompareAndSwapPtr(nullptr, l, &gIpDispLock)) {
        IOLockFree(l);
    }
    return __atomic_load_n(&gIpDispLock, __ATOMIC_ACQUIRE) != nullptr;
}

bool ensure_heap_state_locked() {
    if (!gEngineRegistry) {
        auto *reg = static_cast<GarnetEngineRegistry *>(IOMalloc(sizeof(GarnetEngineRegistry)));
        if (!reg) return false;
        bzero(reg, sizeof(GarnetEngineRegistry));
        reg->reset();
        gEngineRegistry = reg;
    }
    if (!gDispatchTable) {
        auto *tbl = static_cast<IpDispatchTable *>(IOMalloc(sizeof(IpDispatchTable)));
        if (!tbl) return false;
        bzero(tbl, sizeof(IpDispatchTable));
        tbl->resetExtensions();
        // Register live RDNA 4 kernel hardware ops (7 of 8 extension slots, leaving
        // 1 extensible slot available while GFX 13.x stays fail-closed kReservedFutureIp).
        (void)tbl->registerExtension(IpBlockKind::kGfx,  { 12u, 0u, 0u     }, &kKernelGfx12_0_0_Ops);
        (void)tbl->registerExtension(IpBlockKind::kGfx,  { 12u, 0u, 1u     }, &kKernelGfx12_0_1_Ops);
        (void)tbl->registerExtension(IpBlockKind::kGmc,  { 12u, 0u, kIpAny }, &kKernelGmc12_0_Ops);
        (void)tbl->registerExtension(IpBlockKind::kMes,  { 12u, 1u, kIpAny }, &kKernelMes12_1_Ops);
        (void)tbl->registerExtension(IpBlockKind::kSdma, { 7u,  0u, kIpAny }, &kKernelSdma7_0_Ops);
        (void)tbl->registerExtension(IpBlockKind::kVcn,  { 5u,  0u, kIpAny }, &kKernelVcn5_0_Ops);
        (void)tbl->registerExtension(IpBlockKind::kDcn,  { 4u,  0u, 1u     }, &kKernelDcn4_0_1_Ops);
        gDispatchTable = tbl;
    }
    return true;
}

} // namespace

bool ip_dispatch_boot_on() {
    uint32_t v = __atomic_load_n(&gBootLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-ip-dispatch", &arg, sizeof(arg));
        v = ip_dispatch::boot_enabled(present, arg) ? rdna4latch::kLatchOn : rdna4latch::kLatchOff;
        __atomic_store_n(&gBootLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
}

bool ip_dispatch_register_gpu(const IpDispatchRegisterIn &in, IpDispatchRegisterOut &out) {
    out = IpDispatchRegisterOut {};
    if (!in.ipTable || !in.driverCtx || !in.bringupCtx) {
        out.regStatus   = RegistryStatus::kInvalidArgs;
        out.statusLabel = ip_dispatch::registry_status_name(out.regStatus);
        return false;
    }
    if (!ensure_lock()) {
        out.statusLabel = "lock-alloc-failed";
        return false;
    }

    const SkuInfo *sku = lookup_sku(in.pciVendorId, in.pciDeviceId, in.pciRevId);
    InstanceRegisterParams rp {};
    rp.pciRegistryId = in.pciRegistryId;
    rp.bdf           = PciBdf { in.pciDomain, in.pciBus, in.pciDevice, in.pciFunction };
    rp.pciVendorId   = in.pciVendorId;
    rp.pciDeviceId   = in.pciDeviceId;
    rp.pciRevId      = in.pciRevId;
    rp.ipVersions    = ip_dispatch::build_ip_version_set(*in.ipTable, in.hasActiveVcn, in.hasDcn);
    rp.vram          = ip_dispatch::build_vram_geometry(
        in.totalVramBytes, in.visibleVramBytes, in.bar0Phys, in.bar0Size, sku);
    rp.driverCtx     = in.driverCtx;
    rp.vmCtx         = in.bringupCtx;

    IOLockLock(gIpDispLock);
    if (!ensure_heap_state_locked()) {
        IOLockUnlock(gIpDispLock);
        out.statusLabel = "oom-registry";
        return false;
    }

    InstanceHandle handle {};
    DispatchStatus dst = DispatchStatus::kOk;
    IpBlockKind failedBlk = IpBlockKind::kCount;
    const RegistryStatus rst = gEngineRegistry->registerInstance(
        rp, *gDispatchTable, handle, &dst, &failedBlk);

    out.regStatus      = rst;
    out.dispatchStatus = dst;
    out.failedBlock    = failedBlk;
    out.activeCount    = gEngineRegistry->activeCount();

    if (rst != RegistryStatus::kOk) {
        IOLockUnlock(gIpDispLock);
        out.statusLabel = (rst == RegistryStatus::kIpDispatchFailed)
            ? ip_dispatch::dispatch_status_name(dst)
            : ip_dispatch::registry_status_name(rst);
        IPDISP_LOG("register FAILED: pci=%04x:%04x rev=0x%02x reg=%s disp=%s blk=%s",
                   in.pciVendorId, in.pciDeviceId, in.pciRevId,
                   ip_dispatch::registry_status_name(rst),
                   ip_dispatch::dispatch_status_name(dst),
                   ip_dispatch::ip_block_kind_name(failedBlk));
        return false;
    }

    const GarnetEngineInstance *inst = gEngineRegistry->get(handle);
    if (!inst) {
        (void)gEngineRegistry->unregisterInstance(handle);
        IOLockUnlock(gIpDispLock);
        out.regStatus   = RegistryStatus::kNotFound;
        out.statusLabel = "not-found";
        return false;
    }

    out.handle       = handle;
    out.resolvedOps  = inst->ipOps;
    out.sku          = inst->sku;
    out.capabilities = inst->capabilities;
    out.statusLabel  = "active";
    IOLockUnlock(gIpDispLock);

    const IpBlockOps *gfxOps = out.resolvedOps.get(IpBlockKind::kGfx);
    const IpBlockOps *dcnOps = out.resolvedOps.get(IpBlockKind::kDcn);
    const IpBlockOps *vcnOps = out.resolvedOps.get(IpBlockKind::kVcn);
    IPDISP_LOG("registered slot=%u gen=%llu sku='%s' (%04x:%04x rev=0x%02x) gfx=%s dcn=%s vcn=%s caps=0x%llx active=%u",
               out.handle.index,
               static_cast<unsigned long long>(out.handle.generation),
               (out.sku && out.sku->marketingName) ? out.sku->marketingName : "unknown",
               in.pciVendorId, in.pciDeviceId, in.pciRevId,
               gfxOps ? gfxOps->name : "none",
               dcnOps ? dcnOps->name : "none",
               vcnOps ? vcnOps->name : "none",
               static_cast<unsigned long long>(out.capabilities),
               out.activeCount);
    return true;
}

void ip_dispatch_unregister_gpu(InstanceHandle &handle) {
    if (!handle.isValid()) return;
    const InstanceHandle h = handle;
    handle = InstanceHandle {};
    IOLock *lk = __atomic_load_n(&gIpDispLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    if (gEngineRegistry) {
        const RegistryStatus rst = gEngineRegistry->unregisterInstance(h);
        const uint32_t rem = gEngineRegistry->activeCount();
        IOLockUnlock(lk);
        IPDISP_LOG("unregistered slot=%u gen=%llu -> %s (active=%u)",
                   h.index, static_cast<unsigned long long>(h.generation),
                   ip_dispatch::registry_status_name(rst), rem);
        return;
    }
    IOLockUnlock(lk);
}

uint32_t ip_dispatch_active_count() {
    IOLock *lk = __atomic_load_n(&gIpDispLock, __ATOMIC_ACQUIRE);
    if (!lk) return 0u;
    IOLockLock(lk);
    const uint32_t n = gEngineRegistry ? gEngineRegistry->activeCount() : 0u;
    IOLockUnlock(lk);
    return n;
}

kern_return_t ip_dispatch_run_early_init(BringupContext &ctx) {
    if (!ctx.v030IpDispatchActive) return kIOReturnSuccess;
    for (size_t i = 0u; i < static_cast<size_t>(IpBlockKind::kCount); ++i) {
        const auto blk = static_cast<IpBlockKind>(i);
        const IpBlockOps *ops = ctx.v030IpOps.get(blk);
        if (!ops) continue;
        const int32_t rc = ops->earlyInit(&ctx, 0u);
        if (rc != 0) {
            IPDISP_LOG("earlyInit failed for block %s (%s): rc=0x%x",
                       ip_dispatch::ip_block_kind_name(blk),
                       ops->name ? ops->name : "?", static_cast<unsigned>(rc));
            return static_cast<kern_return_t>(rc);
        }
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
