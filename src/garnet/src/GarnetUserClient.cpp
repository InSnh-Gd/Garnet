// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetUserClient.cpp: Root-only diagnostic user client (selectors 0..20,
// per-client VRAM allocation table, legacy refusal when native VM is armed,
// and strictly read-only 'FBSC'/'FBVR' diagnostic memory mappings).

#include "GarnetUserClient.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <string.h>

#include "GarnetDriver.hpp"
#include "garnet_version.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_smu.h"
#include "amd/native_s1c.h"
#include "amd/rdna4_cap.h"
#include "amd/rdna4_log.h"

#define super IOUserClient

namespace {
constexpr uint32_t kMemFBScanout = 0x46425343u; // 'FBSC'
constexpr uint32_t kMemFBVram    = 0x46425652u; // 'FBVR'
} // namespace

OSDefineMetaClassAndStructors(GarnetUserClient, IOUserClient)

GarnetUserClient *GarnetUserClient::withDriver(GarnetDriver *driver, task_t task) {
    if (!driver || !task) return nullptr;
    if (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
        return nullptr;
    }
    GarnetUserClient *uc = OSTypeAlloc(GarnetUserClient);
    if (!uc) return nullptr;
    if (!uc->initWithTask(task, nullptr, 0u, nullptr)) {
        uc->release();
        return nullptr;
    }
    driver->retain();
    uc->fDriver = driver;
    uc->fTask   = task;
    uc->fLock   = IOLockAlloc();
    if (!uc->fLock) {
        uc->release();
        return nullptr;
    }
    return uc;
}

bool GarnetUserClient::start(IOService *provider) {
    if (!super::start(provider)) return false;
    if (!fDriver) {
        GarnetDriver *drv = OSDynamicCast(GarnetDriver, provider);
        if (drv) {
            drv->retain();
            fDriver = drv;
        }
    }
    return fDriver != nullptr;
}

void GarnetUserClient::releaseAllAllocs() {
    if (!fLock || !fDriver) return;
    IOLockLock(fLock);
    auto *ctx = fDriver->bringupContext();
    for (uint32_t i = 0u; i < kMaxAllocs; ++i) {
        if (fAllocs[i].used) {
            if (ctx) amdgpu::n1c_vram_free_excl(*ctx, fAllocs[i].a);
            fAllocs[i].used = false;
            fAllocs[i].a = amdgpu::VRAMAllocation{};
        }
    }
    IOLockUnlock(fLock);
}

IOReturn GarnetUserClient::clientClose(void) {
    releaseAllAllocs();
    terminate();
    return kIOReturnSuccess;
}

IOReturn GarnetUserClient::clientDied(void) {
    return clientClose();
}

void GarnetUserClient::stop(IOService *provider) {
    releaseAllAllocs();
    super::stop(provider);
}

void GarnetUserClient::free(void) {
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    if (fDriver) {
        fDriver->release();
        fDriver = nullptr;
    }
    super::free();
}

IOReturn GarnetUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args || !fDriver || !fLock) return kIOReturnBadArgument;
    if (args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
        return kIOReturnBadArgument;
    }
    if ((args->scalarInputCount > 0u && args->scalarInput == nullptr) ||
        (args->scalarOutputCount > 0u && args->scalarOutput == nullptr) ||
        (args->structureInputSize > 0u && args->structureInput == nullptr) ||
        (args->structureOutputSize > 0u && args->structureOutput == nullptr)) {
        return kIOReturnBadArgument;
    }
    auto *ctx = fDriver->bringupContext();
    auto *dev = fDriver->deviceContext();
    if (!ctx || !dev) return kIOReturnNotReady;

    switch (selector) {
    case kRDNA4SelGetInfo: {
        if (args->scalarOutputCount < 6u) return kIOReturnBadArgument;
        args->scalarOutput[0] = RDNA4_UC_ABI_VERSION;
        args->scalarOutput[1] = GARNET_KEXT_BUILD;
        args->scalarOutput[2] = static_cast<uint64_t>(fDriver->vramMB) << 20;
        args->scalarOutput[3] = fDriver->bar0Limit;
        args->scalarOutput[4] = static_cast<uint64_t>(ctx->reached);
        args->scalarOutput[5] = amdgpu::n1c_hung() ? 1ull : 0ull;
        return kIOReturnSuccess;
    }

    case kRDNA4SelAllocVRAM: {
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteAllocVRAM)) return kIOReturnNotPermitted;
        if (args->scalarInputCount < 2u || args->scalarOutputCount < 2u) return kIOReturnBadArgument;
        const uint64_t size = args->scalarInput[0];
        const uint64_t align = args->scalarInput[1] ? args->scalarInput[1] : 4096ull;
        IOLockLock(fLock);
        uint32_t slot = kMaxAllocs;
        for (uint32_t i = 0u; i < kMaxAllocs; ++i) {
            if (!fAllocs[i].used) { slot = i; break; }
        }
        if (slot >= kMaxAllocs) { IOLockUnlock(fLock); return kIOReturnNoResources; }
        amdgpu::VRAMAllocation a {};
        if (!amdgpu::n1c_vram_alloc_excl(*ctx, size, align, &a)) {
            IOLockUnlock(fLock);
            return kIOReturnNoMemory;
        }
        fAllocs[slot].used = true;
        fAllocs[slot].a = a;
        IOLockUnlock(fLock);
        args->scalarOutput[0] = slot + 1u;
        args->scalarOutput[1] = a.gpu_va;
        return kIOReturnSuccess;
    }

    case kRDNA4SelFreeVRAM: {
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteFreeVRAM)) return kIOReturnNotPermitted;
        if (args->scalarInputCount < 1u) return kIOReturnBadArgument;
        const uint64_t h = args->scalarInput[0];
        if (h == 0ull || h > kMaxAllocs) return kIOReturnBadArgument;
        IOLockLock(fLock);
        if (!fAllocs[h - 1u].used) { IOLockUnlock(fLock); return kIOReturnNotFound; }
        amdgpu::n1c_vram_free_excl(*ctx, fAllocs[h - 1u].a);
        fAllocs[h - 1u].used = false;
        fAllocs[h - 1u].a = amdgpu::VRAMAllocation{};
        IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    case kRDNA4SelWriteVRAM:
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteWriteVRAM)) return kIOReturnNotPermitted;
        return kIOReturnUnsupported;

    case kRDNA4SelReadVRAM: {
        if (args->scalarInputCount < 1u || !args->structureOutput ||
            args->structureOutputSize == 0u || args->structureOutputSize > RDNA4_UC_MAX_XFER ||
            (args->structureOutputSize & 3u) != 0u) {
            return kIOReturnBadArgument;
        }
        const uint64_t off = args->scalarInput[0];
        if ((off & 3ull) != 0ull) return kIOReturnBadArgument;
        const bool ok = fDriver->vramReadMM(off, static_cast<uint32_t *>(args->structureOutput),
                                            static_cast<uint32_t>(args->structureOutputSize >> 2));
        return ok ? kIOReturnSuccess : kIOReturnIOError;
    }

    case kRDNA4SelReadReg: {
        if (args->scalarInputCount < 1u || args->scalarOutputCount < 1u) return kIOReturnBadArgument;
        args->scalarOutput[0] = fDriver->mmioRead32(static_cast<uint32_t>(args->scalarInput[0]));
        return kIOReturnSuccess;
    }

    case kRDNA4SelGetLog: {
        if (!args->structureOutput || args->structureOutputSize == 0u) return kIOReturnBadArgument;
        uint32_t cap = static_cast<uint32_t>(args->structureOutputSize);
        if (cap > RDNA4_UC_MAX_XFER) cap = RDNA4_UC_MAX_XFER;
        const bool consume = (args->scalarInputCount >= 1u && args->scalarInput[0] != 0ull);
        uint32_t got = 0u;
        uint64_t aux0 = 0ull, dropped = 0ull;
        if (consume) {
            got = amdgpu::rdna4_log_consume(args->structureOutput, cap, &aux0, &dropped);
        } else {
            const uint32_t off = (args->scalarInputCount >= 2u) ? static_cast<uint32_t>(args->scalarInput[1]) : 0u;
            got = amdgpu::rdna4_log_read(off, args->structureOutput, cap, &aux0, &dropped);
        }
        if (args->scalarOutputCount >= 1u) args->scalarOutput[0] = got;
        if (args->scalarOutputCount >= 2u) args->scalarOutput[1] = aux0;
        if (args->scalarOutputCount >= 3u) args->scalarOutput[2] = dropped;
        args->structureOutputSize = got;
        return kIOReturnSuccess;
    }

    case kRDNA4SelAccelExperiment: {
        if (args->scalarInputCount < 2u || args->scalarOutputCount == 0u) return kIOReturnBadArgument;
        return fDriver->accelExperiment(static_cast<uint32_t>(args->scalarInput[0]),
                                        args->scalarInput[1],
                                        args->scalarOutput,
                                        args->scalarOutputCount);
    }

    case kRDNA4SelGetComputeTelemetry: {
        if (!args->structureOutput || args->structureOutputSize < sizeof(RDNA4ComputeTelemetry)) {
            return kIOReturnBadArgument;
        }
        RDNA4ComputeTelemetry t {};
        t.abi_version = RDNA4_UC_ABI_VERSION;
        t.flags       = ctx->kcq.mapped ? 1u : 0u;
        amdgpu::n1c_compute_telemetry_counts(&t.kcq_submits, &t.gfx_submits,
                                             &t.kcq_emitted, &t.kcq_retired);
        amdgpu::n1c_compute_telemetry_detail(&t.kcq_waits, &t.kcq_timeouts,
                                             &t.kcq_recoveries, &t.kcq_recovery_fails,
                                             &t.gfx_emitted, &t.gfx_retired);
        memcpy(args->structureOutput, &t, sizeof(t));
        args->structureOutputSize = sizeof(t);
        return kIOReturnSuccess;
    }

    case kRDNA4SelSubmitIB:
    case kRDNA4SelSelfTest:
        if (amdgpu::n1c_refuse_legacy(amdgpu::kN1cSiteSelfTest)) return kIOReturnNotPermitted;
        return kIOReturnUnsupported;

    default:
        return kIOReturnUnsupported;
    }
}

IOReturn GarnetUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                               IOMemoryDescriptor **memory) {
    if (!memory || !fDriver) return kIOReturnBadArgument;
    *memory = nullptr;
    if (options) *options = kIOMapReadOnly;

    if (type == kMemFBScanout) {
        uint64_t off = 0ull, len = 0ull;
        if (!fDriver->consoleGeometry(&off, &len, nullptr, nullptr, nullptr)) {
            return kIOReturnNotReady;
        }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            static_cast<IOPhysicalAddress>(fDriver->bar0Phys + off),
            static_cast<IOByteCount>(len), kIODirectionIn);
        if (!md) return kIOReturnNoMemory;
        *memory = md;
        return kIOReturnSuccess;
    }

    if (type == kMemFBVram) {
        if (fDriver->bar0Phys == 0ull || fDriver->bar0Limit == 0ull) return kIOReturnNotReady;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            static_cast<IOPhysicalAddress>(fDriver->bar0Phys),
            static_cast<IOByteCount>(fDriver->bar0Limit), kIODirectionIn);
        if (!md) return kIOReturnNoMemory;
        *memory = md;
        return kIOReturnSuccess;
    }

    return kIOReturnUnsupported;
}
