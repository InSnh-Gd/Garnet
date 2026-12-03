// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverStages.cpp: On-die IP discovery loading (VRAM_end - 64 KiB),
// DeviceContext assembly, PSP SOS pre-boot chain, full bring-up ladder
// execution, boot-time GFX12 VM self-test (native_s1b_run), and S3 cold-post
// / PSP re-init helpers.

#include "GarnetDriver.hpp"

#include <pexpert/pexpert.h>
#include <string.h>

#include "psp.hpp"
#include "regs.hpp"
#include "fw/fw_table.h"
#include "amd/amdgpu_log.h"
#include "amd/cold_post.h"
#include "amd/fw_loader.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_s1b.h"
#include "amd/vbios_rom.h"

namespace {

constexpr uint32_t kDiscReadBytes = 10u * 1024u; // 10 KiB IP discovery table
constexpr uint64_t kDiscOffsetFromTop = 64ull * 1024ull;

struct DriverHwAccess : rdna4::HwAccess {
    GarnetDriver *drv { nullptr };

    uint32_t regReadIp(uint16_t hwId, uint8_t instance, uint8_t seg, uint32_t reg) override {
        if (!drv) return 0xFFFFFFFFu;
        uint32_t byteOff = 0u;
        if (!drv->ipDisc().regByteOffset(hwId, instance, seg, reg, byteOff)) return 0xFFFFFFFFu;
        return drv->mmioRead32(byteOff >> 2);
    }
    bool regWriteIp(uint16_t hwId, uint8_t instance, uint8_t seg, uint32_t reg, uint32_t val) override {
        if (!drv) return false;
        uint32_t byteOff = 0u;
        if (!drv->ipDisc().regByteOffset(hwId, instance, seg, reg, byteOff)) return false;
        drv->mmioWrite32(byteOff >> 2, val);
        return true;
    }
    bool vramWrite(uint64_t off, const void *src, size_t len) override {
        if (!drv || !src || len == 0u) return false;
        const uint32_t dwords = static_cast<uint32_t>((len + 3u) / 4u);
        return drv->vramWriteMM(off, static_cast<const uint32_t *>(src), dwords);
    }
    bool vramMemset(uint64_t off, uint8_t val, size_t len) override {
        if (!drv || len == 0u) return false;
        const uint32_t pattern = static_cast<uint32_t>(val) * 0x01010101u;
        uint32_t zeros[64];
        for (uint32_t i = 0u; i < 64u; ++i) zeros[i] = pattern;
        uint64_t cur = off;
        size_t rem = (len + 3u) & ~size_t(3u);
        while (rem > 0u) {
            const uint32_t dwords = static_cast<uint32_t>((rem / 4u) < 64u ? (rem / 4u) : 64u);
            if (!drv->vramWriteMM(cur, zeros, dwords)) return false;
            cur += static_cast<uint64_t>(dwords) * 4ull;
            rem -= static_cast<size_t>(dwords) * 4u;
        }
        return true;
    }
    void delayUs(uint32_t us) override {
        if (us >= 1000u) IOSleep(us / 1000u);
        else IODelay(us);
    }
};

} // namespace

bool GarnetDriver::loadIpDiscovery() {
    if (!mmioBase || vramMB == 0u) return false;
    const uint64_t vramBytes = static_cast<uint64_t>(vramMB) << 20;
    if (vramBytes <= kDiscOffsetFromTop) return false;
    const uint64_t discOff = vramBytes - kDiscOffsetFromTop;

    uint8_t *buf = static_cast<uint8_t *>(IOMalloc(kDiscReadBytes));
    if (!buf) return false;
    bzero(buf, kDiscReadBytes);

    const bool rdOk = vramReadMM(discOff, reinterpret_cast<uint32_t *>(buf), kDiscReadBytes / 4u);
    bool parsed = false;
    if (rdOk) {
        parsed = disc.init(buf, kDiscReadBytes);
    }
    IOFree(buf, kDiscReadBytes);

    if (!parsed) {
        RDNA4LOG("discovery: failed to parse IP discovery at VRAM+%#llx", (unsigned long long)discOff);
        return false;
    }
    RDNA4LOG("discovery: parsed IP table (%u blocks)", disc.ipCount());
    return true;
}

void GarnetDriver::assembleDeviceContext() {
    devCtx = amdgpu::DeviceContext{};
    devCtx.rmmio         = mmioBase;
    devCtx.rmmioSize     = bar5Size;
    devCtx.bar2          = reinterpret_cast<volatile uint8_t *>(doorbellBase);
    devCtx.bar2Size      = bar2Size;
    devCtx.bar2Phys      = bar2Phys;
    devCtx.bar0          = vramMapBase;
    devCtx.bar0Phys      = bar0Phys;
    devCtx.bar0Size      = bar0Size;
    devCtx.vramLimit     = bar0Limit;
    devCtx.vramSizeBytes = static_cast<uint64_t>(vramMB) << 20;
    devCtx.vramBase      = vramBase;
    devCtx.pciDeviceId   = pciDeviceId;
    devCtx.pciRevId      = pciRevId;

    // Populate DeviceContext::ip from parsed IpDiscovery.
    bringup.dev = &devCtx;
    (void)amdgpu::bringup_ip_discovery(bringup);
}

bool GarnetDriver::stagePSP() {
    if (!mmioBase || !asicInfo) return false;
    if (amdgpu::psp_is_sos_alive(devCtx)) {
        RDNA4LOG("psp: SOS already alive on entry");
        return true;
    }
    const amdgpu::FwBlob *sosBlob = amdgpu::fw_get(amdgpu::FwId::PSP_SOS);
    if (!sosBlob || !sosBlob->data || sosBlob->size == 0u) {
        RDNA4LOG("psp: PSP SOS firmware blob unavailable");
        return false;
    }
    DriverHwAccess hw {};
    hw.drv = this;
    rdna4::PspLoader loader(hw);
    if (!loader.parseContainer(sosBlob->data, sosBlob->size)) {
        RDNA4LOG("psp: failed to parse SOS container");
        return false;
    }
    const uint64_t stageOff = (vramBase != 0ull) ? (vramBase + (16ull << 20)) : (32ull << 20);
    if (!loader.setFwPriOffset(stageOff)) return false;
    const bool ok = loader.loadAll();
    RDNA4LOG("psp: stagePSP -> %s", ok ? "OK" : "FAILED");
    return ok;
}

void GarnetDriver::runStages() {
    bringup.dev = &devCtx;
    bringup.wantInterrupts = (irqArmed != 0u);

    uint32_t stageArg = static_cast<uint32_t>(amdgpu::BringupStage::ComputeDispatch);
    (void)PE_parse_boot_argn("garnet-stage", &stageArg, sizeof(stageArg));
    if (stageArg > static_cast<uint32_t>(amdgpu::BringupStage::Max)) {
        stageArg = static_cast<uint32_t>(amdgpu::BringupStage::Max);
    }
    const amdgpu::BringupStage target = static_cast<amdgpu::BringupStage>(stageArg);

    // Run full bring-up ladder (stagePSP already ensured SOS alive during start()).
    const kern_return_t kr = amdgpu::bringup_to(bringup, target);
    RDNA4LOG("stages: bringup_to(%s) -> kr=0x%x reached=%s failedAt=%s",
             amdgpu::stage_name(target), kr,
             amdgpu::stage_name(bringup.reached), amdgpu::stage_name(bringup.failedAt));

    if (bringup.gmc.vram_alloc.is_inited()) {
        amdgpu::n1c_iosurf_shadow_init(bringup);
    }

    if (bringup.reached >= amdgpu::BringupStage::SDMAInit) {
        rdna4_sdmadcc_default();
        amdgpu::n1c_sdma_user_init(bringup);
        amdgpu::n1c_timeline_init(bringup);
    }

    if (kr == kIOReturnSuccess && bringup.reached >= amdgpu::BringupStage::ComputeDispatch) {
        amdgpu::native_s1b_run(bringup);
    }

    // VCN 5.0 boot bringup: default ON unless garnet-vcn=0; DPG dynamic power gating
    // controlled by garnet-vcn-dpg (default ON unless =0).
    if (bringup.reached >= amdgpu::BringupStage::SDMAInit && devCtx.vcnDiscovery.activeMask != 0u) {
        uint32_t vcnArg = 1u;
        const bool vcnPresent = PE_parse_boot_argn("garnet-vcn", &vcnArg, sizeof(vcnArg));
        const bool vcnEnabled = !vcnPresent || vcnArg != 0u;
        if (vcnEnabled) {
            uint32_t dpgArg = 1u;
            const bool dpgPresent = PE_parse_boot_argn("garnet-vcn-dpg", &dpgArg, sizeof(dpgArg));
            const bool dpgEnabled = !dpgPresent || dpgArg != 0u;
            const kern_return_t vkr = amdgpu::vcn5::boot_probe(bringup, dpgEnabled);
            RDNA4LOG("stages: vcn5::boot_probe(dpg=%u) -> kr=0x%x submitMask=0x%x",
                     dpgEnabled ? 1u : 0u, vkr, amdgpu::vcn5::submit_mask(bringup));
        } else {
            RDNA4LOG("stages: garnet-vcn=0 — VCN 5.0 boot probe skipped");
        }
    }
}

bool GarnetDriver::coldReinitAfterS3(bool abortedS3) {
    if (abortedS3) {
        // Live PSP TOS after aborted S3 requires Mode-1 reset before cold re-init; fail closed on error.
        if (amdgpu::smu_mode1_reset(devCtx) != kIOReturnSuccess) {
            RDNA4LOG("s3: Mode-1 reset after aborted S3 FAILED — failing closed to quarantine");
            return false;
        }
        IOSleep(50);
    }
    // Check BIOS_SCRATCH_7 (offset 0x35C7 dword) before running cold POST; fail closed on Indeterminate (0xFFFFFFFF).
    const uint32_t scratch7 = mmioRead32(0x35C7u);
    if (scratch7 == 0xFFFFFFFFu) {
        RDNA4LOG("s3-wake: POST status indeterminate (BIOS_SCRATCH_7=0xFFFFFFFF) — failing closed");
        return false;
    }
    if ((scratch7 & 0x200u) == 0u) {
        amdgpu::ColdPostKernelHw cpHw {};
        cpHw.rmmio          = mmioBase;
        cpHw.rmmioSize      = bar5Size;
        cpHw.mmLock         = gVramMmLock;
        cpHw.pci            = pciDevice;
        cpHw.memsizeByteOff = rdna4::regs::kRccConfigMemsize * 4u;
        const auto ready = amdgpu::cold_post_wait_early_ready(cpHw);
        if (!ready.ready) {
            RDNA4LOG("s3-wake: cold_post_wait_early_ready timed out");
            return false;
        }
        const uint8_t *rom = vfctCopy;
        size_t romSize = vfctSize;
        uint8_t *acquiredRom = nullptr;
        uint32_t acquiredSize = 0u;
        if (!rom || romSize == 0u) {
            amdgpu::VbiosPciIdentity pciId {};
            pciId.bus      = pciDevice ? static_cast<uint8_t>(pciDevice->getBusNumber()) : 0u;
            pciId.slot     = pciDevice ? static_cast<uint8_t>(pciDevice->getDeviceNumber()) : 0u;
            pciId.function = pciDevice ? static_cast<uint8_t>(pciDevice->getFunctionNumber()) : 0u;
            pciId.vendor   = pciVendor;
            pciId.device   = pciDeviceId;
            amdgpu::VbiosSource src = amdgpu::VbiosSource::None;
            amdgpu::VbiosInfo info {};
            if (amdgpu::cold_post_acquire_vbios_kernel(cpHw, pciId, nullptr,
                                                       &acquiredRom, &acquiredSize, &src, &info)) {
                rom = acquiredRom;
                romSize = acquiredSize;
            }
        }
        bool postOk = false;
        if (rom && romSize > 0u) {
            const auto res = amdgpu::cold_post_exec_asic_init_kernel(cpHw, rom, romSize);
            postOk = (res.status == amdgpu::AtomStatus::Ok);
        }
        if (acquiredRom && acquiredSize > 0u) IOFree(acquiredRom, acquiredSize);
        if (!postOk) {
            RDNA4LOG("s3-wake: cold_post_exec_asic_init_kernel failed");
            return false;
        }
    }
    return stagePSP();
}

bool GarnetDriver::coldPspReinitTrampoline(void *ctx) {
    GarnetDriver *d = static_cast<GarnetDriver *>(ctx);
    return d ? d->coldReinitAfterS3(false) : false;
}
