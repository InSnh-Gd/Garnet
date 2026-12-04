// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverIrq.cpp: MSI IOInterruptEventSource setup/teardown on a
// dedicated IOWorkLoop, IH ring draining, CP EOP -> n1c_irq_notify(),
// bounded per-boot UTCL2/VM fault logging, and DCE display IRQ forwarding.

#include "GarnetDriver.hpp"

#include "amd/amdgpu_ih.h"
#include "amd/amdgpu_log.h"
#include "amd/garnet_irq_wait_pure.h"
#include "amd/native_s1c.h"
#include "dcn/dcn.hpp"

namespace {
constexpr uint32_t kIrqSrc0LogLines = 128u;
} // namespace

bool GarnetDriver::setupInterrupts() {
    if (!pciDevice) return false;

    int msiIndex = -1;
    for (int i = 0; i < 8; ++i) {
        int intrType = 0;
        if (pciDevice->getInterruptType(i, &intrType) != kIOReturnSuccess) break;
        if ((intrType & kIOInterruptTypePCIMessaged) != 0) {
            msiIndex = i;
            break;
        }
    }
    if (msiIndex < 0) {
        RDNA4LOG("irq: no MSI interrupt source found (polled fallback)");
        return false;
    }

    irqWorkLoop = IOWorkLoop::workLoop();
    if (!irqWorkLoop) return false;

    irqSource = IOInterruptEventSource::interruptEventSource(
        this, &GarnetDriver::handleInterruptTrampoline, pciDevice, msiIndex);
    if (!irqSource || irqWorkLoop->addEventSource(irqSource) != kIOReturnSuccess) {
        if (irqSource) { irqSource->release(); irqSource = nullptr; }
        irqWorkLoop->release();
        irqWorkLoop = nullptr;
        return false;
    }

    irqSource->enable();
    __atomic_store_n(&irqArmed, 1u, __ATOMIC_RELEASE);
    RDNA4LOG("irq: armed MSI index %d", msiIndex);
    return true;
}

void GarnetDriver::teardownInterrupts() {
    __atomic_store_n(&irqArmed, 0u, __ATOMIC_RELEASE);
    if (irqSource) {
        irqSource->disable();
        if (irqWorkLoop) irqWorkLoop->removeEventSource(irqSource);
        irqSource->release();
        irqSource = nullptr;
    }
    if (irqWorkLoop) {
        irqWorkLoop->release();
        irqWorkLoop = nullptr;
    }
}

void GarnetDriver::publishInterruptCounters() {
    setProperty("Garnet,IRQArmed", __atomic_load_n(&irqArmed, __ATOMIC_ACQUIRE) != 0u);
    setProperty("Garnet,IRQCount", irqTotal, 64);
    setProperty("Garnet,IRQEntries", irqTotal, 64);
    setProperty("Garnet,IRQTotal", irqTotal, 64);
    setProperty("Garnet,IRQEop", irqCpEop, 64);
    setProperty("Garnet,IRQCpEop", irqCpEop, 64);
    setProperty("Garnet,IRQFaults", irqVmFaults, 64);
    setProperty("Garnet,IRQCPErrors", irqCpErrors, 64);
    setProperty("Garnet,IRQCpErrors", irqCpErrors, 64);
    setProperty("Garnet,IRQDce", irqDce, 64);
    setProperty("Garnet,IRQVcn", irqVcn, 64);
    setProperty("Garnet,IRQOther", irqOther, 64);
}

void GarnetDriver::handleInterruptTrampoline(OSObject *target, IOInterruptEventSource *src, int count) {
    GarnetDriver *self = OSDynamicCast(GarnetDriver, target);
    if (self) self->handleInterrupt(src, count);
}

void GarnetDriver::handleInterrupt(IOInterruptEventSource *, int) {
    if (__atomic_load_n(&irqArmed, __ATOMIC_ACQUIRE) == 0u || !bringup.ih.enabled || !devCtx.rmmio) {
        return;
    }

    struct IrqBatch {
        GarnetDriver *self;
        bool          wakeWaiters;
    } batch { this, false };

    (void)amdgpu::ih_drain(
        devCtx, bringup.ih,
        [](const amdgpu::IHEntry &entry, void *user) {
            auto *b = static_cast<IrqBatch *>(user);
            GarnetDriver *self = b->self;
            ++self->irqTotal;

            const uint8_t clientId = static_cast<uint8_t>(entry.client_id & 0xFFu);
            const uint8_t srcId    = static_cast<uint8_t>(entry.src_id & 0xFFu);

            // 1. Display interrupts (DCE -> VBL / HPD callbacks routed per GPU instance).
            const uint32_t irqGpuIdx = (self->gpuIndex < garnet_inst::kMaxGarnetGpus) ? self->gpuIndex : 0u;
            if (rdna4dcn::ihEntryForGpu(irqGpuIdx, clientId, srcId, entry.src_data[0])) {
                ++self->irqDce;
                return;
            }

            // 2. CP EOP (src 181), UTCL2/VM faults (src 0), CP errors (183..185), VCN (src 119).
            if (srcId == 181u) {
                ++self->irqCpEop;
                b->wakeWaiters = true;
            } else if (srcId == 0u) {
                ++self->irqVmFaults;
                b->wakeWaiters = true;
                if (self->irqFaultLogs < kIrqSrc0LogLines) {
                    ++self->irqFaultLogs;
                    RDNA4LOG("irq: VM fault client=0x%02x vmid=%u ring=%u data0=0x%08x data1=0x%08x",
                             clientId, entry.vmid, entry.ring_id, entry.src_data[0], entry.src_data[1]);
                }
                amdgpu::n1c_handle_utcl2_fault(entry);
            } else if (srcId >= 183u && srcId <= 185u) {
                ++self->irqCpErrors;
                b->wakeWaiters = true;
                if (self->irqFaultLogs < kIrqSrc0LogLines) {
                    ++self->irqFaultLogs;
                    RDNA4LOG("irq: CP error src=%u client=0x%02x vmid=%u data0=0x%08x",
                             srcId, clientId, entry.vmid, entry.src_data[0]);
                }
            } else if (rdna4native::irqwait::should_wake_on_vcn_iv(clientId, srcId)) {
                ++self->irqVcn;
                b->wakeWaiters = true;
            } else {
                ++self->irqOther;
            }
        },
        &batch);

    if (batch.wakeWaiters) {
        amdgpu::n1c_irq_notify();
    }
}
