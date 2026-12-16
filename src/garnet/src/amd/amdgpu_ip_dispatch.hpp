// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel wiring for garnet::v030::GarnetEngineRegistry (up to 8 independent GPUs)
// and table-driven IP Discovery ops dispatch (garnet-ip-dispatch=0 kill-switch).
// Large registry/table structures are strictly heap-allocated to preserve the
// <= 1536 B kernel stack frame invariant.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_ip_dispatch_pure.h"

namespace amdgpu {

struct BringupContext;

struct IpDispatchRegisterIn {
    uint64_t        pciRegistryId { 0ull };
    uint16_t        pciDomain     { 0u };
    uint8_t         pciBus        { 0u };
    uint8_t         pciDevice     { 0u };
    uint8_t         pciFunction   { 0u };
    uint16_t        pciVendorId   { 0u };
    uint16_t        pciDeviceId   { 0u };
    uint8_t         pciRevId      { 0u };
    uint64_t        totalVramBytes   { 0ull };
    uint64_t        visibleVramBytes { 0ull };
    uint64_t        bar0Phys         { 0ull };
    uint64_t        bar0Size         { 0ull };
    bool            hasActiveVcn     { false };
    bool            hasDcn           { false };
    const IPBaseTable *ipTable       { nullptr };
    void           *driverCtx        { nullptr };
    BringupContext *bringupCtx       { nullptr };
};

struct IpDispatchRegisterOut {
    garnet::v030::RegistryStatus regStatus      { garnet::v030::RegistryStatus::kInvalidArgs };
    garnet::v030::DispatchStatus dispatchStatus { garnet::v030::DispatchStatus::kOk };
    garnet::v030::IpBlockKind    failedBlock    { garnet::v030::IpBlockKind::kCount };
    garnet::v030::InstanceHandle handle         {};
    garnet::v030::ResolvedIpOps  resolvedOps    {};
    const garnet::v030::SkuInfo *sku            { nullptr };
    uint64_t                     capabilities   { garnet::v030::GpuCap::kNone };
    uint32_t                     activeCount    { 0u };
    const char                  *statusLabel    { "uninitialized" };
};

// Default-ON; returns false only when garnet-ip-dispatch=0 is set in boot-args.
bool ip_dispatch_boot_on();

// Register a GPU instance in the heap-allocated multi-GPU GarnetEngineRegistry
// and resolve table-driven IP Discovery ops (fail-closed on unsupported IPs or
// reserved GFX 13.x slots).
bool ip_dispatch_register_gpu(const IpDispatchRegisterIn &in, IpDispatchRegisterOut &out);

// Unregister a previously registered GPU instance on stop()/free()/unwind.
void ip_dispatch_unregister_gpu(garnet::v030::InstanceHandle &handle);

// Active registered GPU count across the multi-GPU registry.
uint32_t ip_dispatch_active_count();

// Invoke earlyInit on every resolved IP block in BringupContext::v030IpOps.
kern_return_t ip_dispatch_run_early_init(BringupContext &ctx);

} // namespace amdgpu
