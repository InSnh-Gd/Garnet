// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverStages.cpp: On-die IP discovery loading (VRAM_end - 64 KiB),
// DeviceContext assembly, PSP SOS pre-boot chain, full bring-up ladder
// execution, boot-time GFX12 VM self-test (native_s1b_run), and S3 cold-post
// / PSP re-init helpers.

#include "GarnetDriver.hpp"
#include "GarnetDriverInternal.hpp"

#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "GarnetNativeClient.hpp"
#include "psp.hpp"
#include "regs.hpp"
#include "fw/fw_table.h"
#include "amd/amdgpu_discovery.h"
#include "amd/amdgpu_ip_dispatch.hpp"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/cold_post.h"
#include "amd/fw_loader.h"
#include "amd/garnet_boot_watchdog_pure.h"
#include "amd/garnet_display_vm.h"
#include "amd/garnet_display_vm_pure.h"
#include "amd/garnet_fw_loader_pure.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/garnet_vram_slab.hpp"
#include "amd/native_disp.h"
#include "amd/native_s1b.h"
#include "amd/garnet_trace_ring.hpp"
#include "amd/mes_kern_gfx.hpp"
#include "amd/vbios_rom.h"
#include "dcn/dcn41_hdcp_hw.hpp"

namespace {

constexpr uint32_t kDiscReadBytes = 10u * 1024u; // 10 KiB IP discovery table
constexpr uint64_t kDiscOffsetFromTop = 64ull * 1024ull;
constexpr uint32_t kMmhubFbLocationBaseDword = 0x0554u;

void publish_gfxoff_ioreg(IOService *svc, const char *statusStr, const amdgpu::GfxOffTelemetry &snap) {
    if (!svc) return;
    if (snap.lateDisabled) {
        svc->setProperty("Garnet,GfxOff", "disabled-late-allow");
    } else if (snap.faulted) {
        svc->setProperty("Garnet,GfxOff", "faulted");
    } else if (statusStr) {
        svc->setProperty("Garnet,GfxOff", statusStr);
    }
    const bool gfxOffActive = snap.hwEnabled && !snap.hwDisallowed && !snap.faulted && !snap.lateDisabled;
    svc->setProperty("Garnet,GfxOffActive", gfxOffActive);
    svc->setProperty("Garnet,GfxOffPendingAllow", snap.pendingAllow);
    svc->setProperty("Garnet,GfxOffRefCount", static_cast<uint64_t>(snap.disallowCount), 32);
    svc->setProperty("Garnet,GfxOffAllowCount", static_cast<uint64_t>(snap.allowOps), 32);
    svc->setProperty("Garnet,GfxOffDisallowCount", static_cast<uint64_t>(snap.disallowOps), 32);
    svc->setProperty("Garnet,GfxOffIdleArms", static_cast<uint64_t>(snap.idleTimerArms), 32);
    svc->setProperty("Garnet,GfxOffIdleCancels", static_cast<uint64_t>(snap.idleTimerCancels), 32);
    svc->setProperty("Garnet,GfxOffUnderflowCount", static_cast<uint64_t>(snap.underflowCount), 32);
    svc->setProperty("Garnet,GfxOffFaultCount", static_cast<uint64_t>(snap.faultCount), 32);
    svc->setProperty("Garnet,GfxOffLateAllowCount", static_cast<uint64_t>(snap.lateAllowCount), 32);
    svc->setProperty("Garnet,GfxOffMaxAllowUs", snap.maxAllowUs, 64);
    svc->setProperty("Garnet,GfxOffDisabledReason", snap.disabledReason ? snap.disabledReason : "none");
}

void gfxoff_telemetry_ioreg_cb(void *, const amdgpu::GfxOffTelemetry &snap) {
    if (IOService *svc = garnet_driver_service_retained()) {
        publish_gfxoff_ioreg(svc, nullptr, snap);
        svc->release();
    }
}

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
        if (drv->hasVerifiedBar0() && off <= drv->bar0Limit && len <= drv->bar0Limit - off) {
            volatile uint8_t *dst = drv->bar0Base() + off;
            const uint8_t *s = static_cast<const uint8_t *>(src);
            size_t i = 0u;
            for (; i + 4u <= len; i += 4u) {
                uint32_t w = 0u;
                memcpy(&w, s + i, 4u);
                *reinterpret_cast<volatile uint32_t *>(dst + i) = w;
            }
            for (; i < len; ++i) dst[i] = s[i];
            amdgpu::storeFence();
            (void)drv->mmioRead32(rdna4::regs::kRccConfigMemsize);
            return true;
        }
        const uint32_t wholeDwords = static_cast<uint32_t>(len / 4u);
        const size_t wholeBytes = static_cast<size_t>(wholeDwords) * 4u;
        if (wholeDwords > 0u && !drv->vramWriteMM(off, static_cast<const uint32_t *>(src), wholeDwords)) {
            return false;
        }
        if (wholeBytes < len) {
            uint32_t tail = 0u;
            memcpy(&tail, static_cast<const uint8_t *>(src) + wholeBytes, len - wholeBytes);
            return drv->vramWriteMM(off + wholeBytes, &tail, 1u);
        }
        return true;
    }
    bool vramMemset(uint64_t off, uint8_t val, size_t len) override {
        if (!drv || len == 0u) return false;
        if (drv->hasVerifiedBar0() && off <= drv->bar0Limit && len <= drv->bar0Limit - off) {
            volatile uint8_t *dst = drv->bar0Base() + off;
            const uint32_t pattern = static_cast<uint32_t>(val) * 0x01010101u;
            size_t i = 0u;
            for (; i + 4u <= len; i += 4u) {
                *reinterpret_cast<volatile uint32_t *>(dst + i) = pattern;
            }
            for (; i < len; ++i) dst[i] = val;
            amdgpu::storeFence();
            (void)drv->mmioRead32(rdna4::regs::kRccConfigMemsize);
            return true;
        }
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
    if (!parsed) {
        IOFree(buf, kDiscReadBytes);
        RDNA4LOG("discovery: failed to parse IP discovery at VRAM+%#llx", (unsigned long long)discOff);
        return false;
    }

    // IpDiscovery keeps a non-owning pointer into buf; retain discBuf until GarnetDriver::free().
    if (discBuf) {
        IOFree(discBuf, discBufSize);
    }
    discBuf = buf;
    discBufSize = kDiscReadBytes;
    RDNA4LOG("discovery: parsed IP table (%u blocks)", disc.ipCount());
    return true;
}

bool GarnetDriver::assembleDeviceContext() {
    if (!mmioBase || !disc.isValid()) return false;

    bzero(&devCtx, sizeof(devCtx));
    for (int i = 0; i < static_cast<int>(amdgpu::IPBlock::Count); ++i) {
        for (int j = 0; j < amdgpu::IPBaseTable::kMaxBaseSegments; ++j) {
            devCtx.ip.base[i][j] = 0xFFFFFFFFu;
        }
    }
    devCtx.gfxoffGuardNeeded = true;
    devCtx.doorbell = amdgpu::DoorbellState{};
    devCtx.rmmio         = mmioBase;
    devCtx.rmmioSize     = bar5Size;
    devCtx.bar2          = reinterpret_cast<volatile uint8_t *>(doorbellBase);
    devCtx.bar2Size      = bar2Size;
    devCtx.bar2Phys      = bar2Phys;
    devCtx.bar0          = vramMapBase;
    devCtx.bar0Size      = bar0Size;
    devCtx.bar0Phys      = bar0Phys;
    devCtx.vramLimit     = bar0Limit;
    devCtx.vramSizeBytes = static_cast<uint64_t>(vramMB) << 20;
    devCtx.vramBase      = vramBase;
    devCtx.pciDeviceId     = pciDeviceId;
    devCtx.pciRevId        = pciRevId;
    devCtx.mmIndexLock     = gMmIndexWindowLock;
    devCtx.psoCAlive       = pspSosAlive;
    devCtx.linkConfirmReg  = amdgpu::BootstrapRegs::RCC_CONFIG_MEMSIZE;
    devCtx.pciConfigRead32 = (pciDevice != nullptr)
        ? +[](void *opaque, uint8_t off) -> uint32_t {
              auto *p = static_cast<IOPCIDevice *>(opaque);
              return p ? p->configRead32(off) : 0xFFFFFFFFu;
          }
        : nullptr;
    devCtx.pciConfigCtx    = pciDevice;
    amdgpu::pcie_link_reset(devCtx);

    if (!amdgpu::fill_ip_base_table(disc, devCtx.ip, devCtx.vcnDiscovery)) {
        RDNA4LOG("dev: IP base table incomplete");
        return false;
    }

    uint32_t fbBaseByteOff = 0u;
    if (!disc.regByteOffset(IpDiscovery::HwMmhub, 0u, 0u, kMmhubFbLocationBaseDword, fbBaseByteOff)) {
        RDNA4LOG("dev: MMHUB FB_LOCATION_BASE offset unavailable");
        return false;
    }
    const uint32_t fbBase = mmioRead32(fbBaseByteOff >> 2);
    if (fbBase == 0xFFFFFFFFu) {
        RDNA4LOG("dev: cannot read MMHUB FB_LOCATION_BASE");
        return false;
    }
    devCtx.vramMcBase = static_cast<uint64_t>(fbBase & 0x00FFFFFFu) << 24;

    amdgpu::GcGeometry gc {};
    if (amdgpu::gc_info_parse(disc.binary(), disc.binaryLength(), gc)) {
        RDNA4LOG("asic: gc_info v%u.%u: %u SE x %u SA x %u CU, %u RB/SE, %u GL2C",
                 gc.gcInfoMajor, gc.gcInfoMinor,
                 gc.max_shader_engines, gc.max_sh_per_se, gc.max_cu_per_sh,
                 gc.max_backends_per_se, gc.num_gl2c);
    } else if (asicInfo) {
        gc = asicInfo->fallbackGeometry;
        RDNA4LOG("asic: gc_info unavailable; fallback geometry %u SE x %u SA x %u CU",
                 gc.max_shader_engines, gc.max_sh_per_se, gc.max_cu_per_sh);
    }
    devCtx.gc = gc;
    setProperty("ASIC,GeometryFromDiscovery", gc.fromDiscovery);
    setProperty("ASIC,ShaderEngines", static_cast<uint64_t>(gc.max_shader_engines), 32);
    setProperty("ASIC,CUs", static_cast<uint64_t>(gc.max_shader_engines * gc.max_sh_per_se * gc.max_cu_per_sh), 32);

    if (pciDevice && vramMB > 0u) {
        const uint64_t vramBytes = static_cast<uint64_t>(vramMB) << 20;
        pciDevice->setProperty("VRAM,totalMB", static_cast<uint64_t>(vramMB), 32);
        if (OSData *szData = OSData::withBytes(&vramBytes, sizeof(vramBytes))) {
            pciDevice->setProperty("VRAM,totalsize", szData);
            szData->release();
        }
    }

    bringup.dev = &devCtx;
    bringup.v030IpOps = garnet::v030::ResolvedIpOps {};
    bringup.v030IpDispatchActive = false;

    const bool ipDispOn = amdgpu::ip_dispatch_boot_on();
    setProperty("Garnet,IpDispatchEnabled", ipDispOn);
    if (!ipDispOn) {
        setProperty("Garnet,IpDispatchStatus", "disabled-by-boot-arg");
        RDNA4LOG("dev: garnet-ip-dispatch=0 — bypassing v0.3.0 multi-GPU IP dispatch table");
    } else {
        amdgpu::ip_dispatch_unregister_gpu(engineHandle);
        const uint64_t totalVram = static_cast<uint64_t>(vramMB) << 20;
        const uint64_t visVram = rdna4rebar::visible_size(
            bar0Limit, bar0Size, totalVram, amdgpu::kFallbackVisibleVRAM);
        amdgpu::IpDispatchRegisterIn regIn {};
        regIn.pciRegistryId    = pciRegistryEntryId;
        regIn.pciDomain        = 0u;
        regIn.pciBus           = static_cast<uint8_t>((pciBdf >> 16u) & 0xFFu);
        regIn.pciDevice        = static_cast<uint8_t>((pciBdf >> 8u) & 0x1Fu);
        regIn.pciFunction      = static_cast<uint8_t>(pciBdf & 0x07u);
        regIn.pciVendorId      = pciVendor;
        regIn.pciDeviceId      = pciDeviceId;
        regIn.pciRevId         = pciRevId;
        regIn.totalVramBytes   = totalVram;
        regIn.visibleVramBytes = visVram;
        regIn.bar0Phys         = bar0Phys;
        regIn.bar0Size         = (bar0Size >= visVram) ? bar0Size : visVram;
        regIn.hasActiveVcn     = (devCtx.vcnDiscovery.activeMask != 0u);
        regIn.hasDcn           = devCtx.ip.isResolved(amdgpu::IPBlock::DMU);
        regIn.ipTable          = &devCtx.ip;
        regIn.driverCtx        = this;
        regIn.bringupCtx       = &bringup;

        amdgpu::IpDispatchRegisterOut regOut {};
        if (!amdgpu::ip_dispatch_register_gpu(regIn, regOut)) {
            setProperty("Garnet,IpDispatchStatus", regOut.statusLabel ? regOut.statusLabel : "failed");
            RDNA4LOG("dev: v0.3.0 IP dispatch registration failed (%s) — failing closed",
                     regOut.statusLabel ? regOut.statusLabel : "unknown");
            return false;
        }
        engineHandle = regOut.handle;
        bringup.v030IpOps = regOut.resolvedOps;
        bringup.v030IpDispatchActive = true;
        setProperty("Garnet,IpDispatchStatus", "active");
        setProperty("Garnet,EngineInstanceSlot", static_cast<uint64_t>(regOut.handle.index), 32);
        setProperty("Garnet,EngineGeneration", regOut.handle.generation, 64);
        setProperty("Garnet,EngineCapabilities", regOut.capabilities, 64);
        setProperty("Garnet,EngineActiveCount", static_cast<uint64_t>(regOut.activeCount), 32);
        if (regOut.sku && regOut.sku->marketingName) {
            setProperty("Garnet,EngineSkuName", regOut.sku->marketingName);
        }
        const auto *gfxOps = regOut.resolvedOps.get(garnet::v030::IpBlockKind::kGfx);
        const auto *dcnOps = regOut.resolvedOps.get(garnet::v030::IpBlockKind::kDcn);
        setProperty("Garnet,IpGfxBackend", (gfxOps && gfxOps->name) ? gfxOps->name : "none");
        setProperty("Garnet,IpDcnBackend", (dcnOps && dcnOps->name) ? dcnOps->name : "none");
    }

    if (amdgpu::bringup_ip_discovery(bringup) != kIOReturnSuccess) {
        amdgpu::ip_dispatch_unregister_gpu(engineHandle);
        bringup.v030IpDispatchActive = false;
        bringup.v030IpOps = garnet::v030::ResolvedIpOps {};
        RDNA4LOG("dev: bringup_ip_discovery failed");
        return false;
    }
    bringup.reached = amdgpu::BringupStage::IPDiscovery;
    RDNA4LOG("dev: context ready — MC base %#llx, region vram+[%#llx, %#llx), GC %#x MP0 %#x MMHUB %#x vcnMask=%#x",
             (unsigned long long)devCtx.vramMcBase,
             (unsigned long long)devCtx.vramBase,
             (unsigned long long)devCtx.vramLimit,
             devCtx.ip.get(amdgpu::IPBlock::GC),
             devCtx.ip.get(amdgpu::IPBlock::MP0),
             devCtx.ip.get(amdgpu::IPBlock::MMHUB),
             static_cast<unsigned>(devCtx.vcnDiscovery.activeMask));
    return true;
}

bool GarnetDriver::stagePSP() {
    firmwareReady = false;
    if (!mmioBase || !asicInfo || !disc.isValid()) return false;

    // Ensure external VFS firmware blobs are loaded even when PSP SOS is already live
    // from warm reboot, so SMU/IMU/RLC/CP/MES/SDMA/VCN/DCN blobs remain available under EMBED_FW=0.
    // Coordinate mount-wait ceiling with the boot-hang deadline so slow SATA/FileVault/APFS
    // mounts (up to 25 s) never falsely trip the default 30 s GPU-hang watchdog.
    const char *fwStatus = nullptr;
    const char *fwSource = nullptr;
    const bool extFw = amdgpu::fw_is_externalized();
    const uint32_t fwWaitBudgetMs = extFw
        ? garnet_boot_deadline_begin_fw_wait(garnet_fw::kFwMountWaitBudgetMs)
        : 0u;
    const bool fwReady = amdgpu::fw_ensure_loaded(asicInfo, &fwStatus, &fwSource, fwWaitBudgetMs);
    if (extFw) {
        garnet_boot_deadline_end_fw_wait(kBootPhaseStagePsp);
    }
    firmwareReady = fwReady;
    if (fwStatus) setProperty("Garnet,FirmwareStatus", fwStatus);
    if (fwSource) setProperty("ASIC,FirmwareSource", fwSource);
    if (!fwReady) {
        RDNA4LOG("psp: firmware load failed (status=%s source=%s)",
                 fwStatus ? fwStatus : "unknown", fwSource ? fwSource : "unknown");
        setProperty("PSP,Stage", "no-firmware");
        return false;
    }

    // BootKC start() runs before /Library/Application Support/Garnet is mounted.
    // Re-check emulated-NVRAM disk strikes now that fw_ensure_loaded() confirmed
    // the volume is mounted, before touching PSP/GMC/SMU/MES/SDMA/VCN/DCN hardware.
    if (!garnet_recheck_boot_watchdog_after_mount(this)) {
        setProperty("PSP,Stage", "watchdog-parked");
        return false;
    }

    uint32_t c2p81ByteOff = 0u;
    if (disc.regByteOffset(IpDiscovery::HwMp0, 0u, 0u, rdna4::regs::kMp0C2pMsg81, c2p81ByteOff)) {
        const uint32_t sol = mmioRead32(c2p81ByteOff >> 2);
        if (sol != 0u && sol != 0xFFFFFFFFu) {
            RDNA4LOG("psp: SOS already alive on entry (C2PMSG_81=%#010x)", sol);
            setProperty("PSP,Stage", "sos-alive");
            return true;
        }
    }
    const amdgpu::FwBlob *sosBlob = amdgpu::fw_get(amdgpu::FwId::PSP_SOS);
    if (!sosBlob || !sosBlob->data || sosBlob->size == 0u) {
        RDNA4LOG("psp: PSP SOS firmware blob unavailable");
        setProperty("PSP,Stage", "no-firmware");
        return false;
    }
    DriverHwAccess hw {};
    hw.drv = this;
    rdna4::PspLoader loader(hw);
    if (!loader.parseContainer(sosBlob->data, sosBlob->size)) {
        RDNA4LOG("psp: failed to parse SOS container");
        setProperty("PSP,Stage", "bad-container");
        return false;
    }
    const uint64_t stageOff = (vramBase != 0ull) ? vramBase : (32ull << 20);
    if (!loader.setFwPriOffset(stageOff)) return false;
    const bool ok = loader.loadAll();
    setProperty("PSP,Stage", ok ? "sos-alive" : "chain-failed");
    RDNA4LOG("psp: stagePSP(off=%#llx, fastBar0=%u) -> %s",
             (unsigned long long)stageOff, hasVerifiedBar0() ? 1u : 0u, ok ? "OK" : "FAILED");
    return ok;
}

void GarnetDriver::publishGfxOffProperties() {
    amdgpu::GfxOffTelemetry snap {};
    (void)amdgpu::gfx_off_telemetry_snapshot(bringup.smu, &snap);
    publish_gfxoff_ioreg(this, bringup.gfxOffStatus ? bringup.gfxOffStatus : "off", snap);
}

void GarnetDriver::runStages() {
    amdgpu::gfx_off_set_telemetry_cb(&gfxoff_telemetry_ioreg_cb, nullptr);
    amdgpu::gfx_off_set_transition_cb(&gfxoff_telemetry_ioreg_cb, nullptr);
    bringup.dev = &devCtx;
    bringup.wantInterrupts = (irqArmed != 0u);

    uint32_t stageArg = static_cast<uint32_t>(amdgpu::BringupStage::ComputeDispatch);
    (void)PE_parse_boot_argn("garnet-stage", &stageArg, sizeof(stageArg));
    if (stageArg > static_cast<uint32_t>(amdgpu::BringupStage::Max)) {
        stageArg = static_cast<uint32_t>(amdgpu::BringupStage::Max);
    }
    const amdgpu::BringupStage target = static_cast<amdgpu::BringupStage>(stageArg);

    // Configure bring-up boot options before entering the ladder.
    uint32_t fullArg = 0u, basicArg = 0u, mnfArg = 0u, legacyRbArg = 0u;
    bringup.smuFullSetup = (PE_parse_boot_argn("garnet-smu-full", &fullArg, sizeof(fullArg)) && fullArg != 0u) ||
                           (stageArg >= static_cast<uint32_t>(amdgpu::BringupStage::RLCInit) &&
                            !(PE_parse_boot_argn("garnet-smu-basic", &basicArg, sizeof(basicArg)) && basicArg != 0u));
    bringup.mesNonFatal = PE_parse_boot_argn("garnet-mes-nonfatal", &mnfArg, sizeof(mnfArg)) && mnfArg != 0u;
    bringup.cpLegacyRb  = PE_parse_boot_argn("garnet-cp-legacy-rb", &legacyRbArg, sizeof(legacyRbArg)) && legacyRbArg != 0u;

    uint32_t clampArg = 0u, idleDpmArg = 1u, kcqArg = 1u, hsaArg = 0u, legacyDbArg = 0u;
    const bool clampPresent   = PE_parse_boot_argn("garnet-idle-clamp", &clampArg, sizeof(clampArg));
    const bool idleDpmPresent = PE_parse_boot_argn("garnet-idle-dpm", &idleDpmArg, sizeof(idleDpmArg));
    bringup.idleClamp      = rdna4pwr::idle_clamp_enabled(clampPresent, clampArg);
    bringup.idleDpmEnabled = rdna4pwr::idle_dpm_enabled(idleDpmPresent, idleDpmArg);
    (void)PE_parse_boot_argn("garnet-kcq", &kcqArg, sizeof(kcqArg));
    bringup.wantKcq        = (kcqArg != 0u);
    bringup.hsaAbi         = PE_parse_boot_argn("garnet-hsa-abi", &hsaArg, sizeof(hsaArg)) && hsaArg != 0u;
    bringup.doorbellLegacy = PE_parse_boot_argn("garnet-doorbell-legacy", &legacyDbArg, sizeof(legacyDbArg)) && legacyDbArg != 0u;
    devCtx.doorbell.index.legacy_map = bringup.doorbellLegacy;

    uint32_t gartHighArg = 0u, pdb0Arg = 0u;
    bringup.gmc.gart_high_bump = PE_parse_boot_argn("garnet-gart-high", &gartHighArg, sizeof(gartHighArg)) && gartHighArg != 0u;
    bringup.gmc.pdb0_want      = PE_parse_boot_argn("garnet-pdb0", &pdb0Arg, sizeof(pdb0Arg)) && pdb0Arg != 0u;

    IOAccelGarnetNativeClient::latchBootArgs();
    rdna4disp_latch_boot_args();
    setProperty("Garnet,StageTarget", static_cast<uint64_t>(stageArg), 32);

    uint32_t hdcpArg = 1u;
    const bool hdcpPresent = PE_parse_boot_argn("garnet-hdcp", &hdcpArg, sizeof(hdcpArg));
    amdgpu::psp_ta_set_hdcp_policy(bringup.psp, hdcpPresent, hdcpArg);
    garnet::dcn::sharedDisplayHdcpController().setBootPolicy(hdcpPresent, hdcpArg);
    const bool hdcpPolicyOn = amdgpu::psp_ta::hdcp_policy_enabled(hdcpPresent, hdcpArg);
    setProperty("Garnet,HdcpPolicy", hdcpPolicyOn ? "enabled" : "disabled-by-boot-arg");
    if (!hdcpPolicyOn) {
        RDNA4LOG("stages: garnet-hdcp=0 — HDCP 1.4/2.3 disabled by boot-arg kill-switch");
    }

    bringup.adoptProvisioned = pciDevice && pciDevice->getProperty("Garnet,ProvisionedThisBoot") != nullptr;
    if (bringup.adoptProvisioned) {
        RDNA4LOG("stages: refusing re-init — GPU already provisioned this boot");
        setProperty("Garnet,LadderSkipped", "already-run-this-boot");
        setProperty("Garnet,StageReached", static_cast<uint64_t>(bringup.reached), 32);
        return;
    }

    // Run full bring-up ladder (stagePSP already ensured SOS alive during start()).
    const kern_return_t kr = amdgpu::bringup_to(bringup, target);
    if (pciDevice && bringup.reached >= amdgpu::BringupStage::PSPFwLoad) {
        pciDevice->setProperty("Garnet,ProvisionedThisBoot", true);
    }
    setProperty("Garnet,StageReached", static_cast<uint64_t>(bringup.reached), 32);
    setProperty("Garnet,StageReachedName", amdgpu::stage_name(bringup.reached));
    setProperty("Garnet,StageResult", static_cast<uint64_t>(kr), 32);
    if (bringup.reached >= amdgpu::BringupStage::GMCInit) {
        amdgpu::vram_slab_publish_ioreg(this, bringup.gmc);
    }
    setProperty("Garnet,PspTaPresent", bringup.fw.pspTaPresent);
    setProperty("Garnet,PspTaHdcpPresent", bringup.fw.pspTaHdcpPresent);
    setProperty("Garnet,PspTaDtmPresent", bringup.fw.pspTaDtmPresent);
    setProperty("Garnet,PspAsdLoaded", bringup.psp.asd.loaded);
    if (bringup.psp.asd.loaded) {
        setProperty("Garnet,PspAsdSessionId", static_cast<uint64_t>(bringup.psp.asd.session_id), 32);
    } else if (bringup.psp.asd.resp_status != 0u) {
        setProperty("Garnet,PspAsdRespStatus", static_cast<uint64_t>(bringup.psp.asd.resp_status), 32);
    }
    if (bringup.fw.pspTaHdcpVersion != 0u) {
        setProperty("Garnet,PspTaHdcpVersion", static_cast<uint64_t>(bringup.fw.pspTaHdcpVersion), 32);
    }
    if (bringup.fw.pspTaDtmVersion != 0u) {
        setProperty("Garnet,PspTaDtmVersion", static_cast<uint64_t>(bringup.fw.pspTaDtmVersion), 32);
    }
    publishGfxOffProperties();
    if (kr != kIOReturnSuccess) {
        setProperty("Garnet,StageFailed", amdgpu::stage_name(bringup.failedAt));
    }
    if (bringup.smuOnline) {
        setProperty("SMU,FirmwareVersion", static_cast<uint64_t>(bringup.smuVersion), 32);
        if (devCtx.smuDriverIfVersion == 0u) {
            uint32_t ifVer = 0u;
            if (amdgpu::smu_get_driver_if_version(devCtx, &ifVer) == kIOReturnSuccess) {
                devCtx.smuDriverIfVersion = ifVer;
            }
        }
        if (devCtx.smuDriverIfVersion != 0u) {
            setProperty("SMU,DriverIfVersion", static_cast<uint64_t>(devCtx.smuDriverIfVersion), 32);
            setProperty("SMU,MetricsLayoutVerified",
                        amdgpu::smu_driver_if_verified(devCtx.smuDriverIfVersion,
                                                       amdgpu::smu_version_from_device(devCtx)));
        }
    }
    if (bringup.gfx.num_active_cus != 0u) {
        setProperty("ASIC,ActiveCUs", static_cast<uint64_t>(bringup.gfx.num_active_cus), 32);
    }
    if (bringup.mesFailed) setProperty("Garnet,MESFailed", true);
    if (bringup.reached >= amdgpu::BringupStage::ComputeDispatch ||
        bringup.failedAt == amdgpu::BringupStage::ComputeDispatch) {
        setProperty("Garnet,ComputeDispatch", bringup.computePassed ? "passed" : "failed");
        setProperty("Garnet,IBTest", bringup.computeResult.ib_test_passed ? "passed" : "failed");
    }

    RDNA4LOG("stages: bringup_to(%s) -> kr=0x%x reached=%s failedAt=%s smuFull=%u",
             amdgpu::stage_name(target), kr,
             amdgpu::stage_name(bringup.reached), amdgpu::stage_name(bringup.failedAt),
             bringup.smuFullSetup ? 1u : 0u);

    if (bringup.reached >= amdgpu::BringupStage::SDMAInit) {
        rdna4_sdmadcc_default();
        amdgpu::n1c_sdma_user_init(bringup);
        amdgpu::n1c_timeline_init(bringup);
        amdgpu::trace_ring_init(&bringup);
        amdgpu::mes_kern_gfx_init(bringup, 0ull);
    }

    if (kr == kIOReturnSuccess && bringup.reached >= amdgpu::BringupStage::ComputeDispatch) {
        amdgpu::native_s1b_run(bringup);
        const amdgpu::NativeS1bState &s1b = amdgpu::native_s1b_state();
        char s1bBuf[192] {};
        snprintf(s1bBuf, sizeof(s1bBuf),
                 "gate=%u ran=%u pos=%u fault=%u failLeg=%u vmid=%u status=0x%x",
                 s1b.gate, s1b.ran ? 1u : 0u, s1b.positivePass ? 1u : 0u,
                 s1b.faultPass ? 1u : 0u, s1b.failLeg, s1b.faultVmid, s1b.faultStatus);
        setProperty("Garnet,NativeS1b", s1bBuf);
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

    // garnet-vmid15-probe=1 executes in GarnetDriver::start() immediately after
    // rdna4dcn::attach(this) so both GMC/MMHUB and DCN display pipes are armed.
}

bool GarnetDriver::coldReinitAfterS3(bool abortedS3) {
    if (abortedS3) {
        // Live PSP TOS after aborted S3 requires Mode-1 reset before cold re-init; fail closed on error.
        if (amdgpu::smu_mode1_reset(devCtx) != kIOReturnSuccess) {
            RDNA4LOG("s3: Mode-1 reset after aborted S3 FAILED — failing closed to quarantine");
            return false;
        }
        rdna4_sdmadcc_reset();
        garnets3::WakeVerifyResult postMode1Res = garnets3::WakeVerifyResult::Ok;
        if (!amdgpu::s3_restore_and_verify_pci(pciDevice, s3PciSnap, &postMode1Res)) {
            RDNA4LOG("s3: post-Mode1 PCI/ReBAR restore FAILED (%s) — failing closed",
                     garnets3::wake_verify_name(postMode1Res));
            return false;
        }
    }

    uint32_t memOff = rdna4::regs::kRccConfigMemsize * 4u;
    uint32_t discMemOff = 0u;
    if (disc.isValid() &&
        disc.regByteOffset(IpDiscovery::HwNbif, 0u, 0u, rdna4::regs::kRccConfigMemsize, discMemOff)) {
        memOff = discMemOff;
    }
    amdgpu::ColdPostKernelHw cpHw {};
    cpHw.rmmio          = mmioBase;
    cpHw.rmmioSize      = bar5Size;
    cpHw.mmLock         = gMmIndexWindowLock;
    cpHw.pci            = pciDevice;
    cpHw.memsizeByteOff = memOff;

    const auto ready = amdgpu::cold_post_wait_early_ready(cpHw);
    if (!ready.ready) {
        RDNA4LOG("s3-wake: cold_post_wait_early_ready timed out");
        return false;
    }

    uint32_t nbioBase1 = 0u;
    IpDiscovery::IpEntry nbifIp {};
    const bool haveNbif = disc.isValid() && disc.findIp(IpDiscovery::HwNbif, 0u, nbifIp);
    if (haveNbif && nbifIp.numBases > amdgpu::kNbifBiosScratchBaseIdx) {
        nbioBase1 = nbifIp.bases[amdgpu::kNbifBiosScratchBaseIdx];
    }

    amdgpu::VbiosPciIdentity pciId {};
    pciId.bus      = pciDevice ? static_cast<uint8_t>(pciDevice->getBusNumber()) : 0u;
    pciId.slot     = pciDevice ? static_cast<uint8_t>(pciDevice->getDeviceNumber()) : 0u;
    pciId.function = pciDevice ? static_cast<uint8_t>(pciDevice->getFunctionNumber()) : 0u;
    pciId.vendor   = pciVendor;
    pciId.device   = pciDeviceId;
    if (pciDevice) {
        const uint32_t sub = pciDevice->configRead32(kIOPCIConfigSubSystemVendorID);
        if (sub != 0xFFFFFFFFu) {
            pciId.subVendor = static_cast<uint16_t>(sub & 0xFFFFu);
            pciId.subDevice = static_cast<uint16_t>(sub >> 16);
        }
    }

    amdgpu::VbiosInfo vbiosInfo {};
    const bool haveVbiosInfo = (vfctCopy && vfctSize > 0u) &&
                               amdgpu::vbios_validate(vfctCopy, vfctSize, &pciId, vbiosInfo);
    const uint32_t scratch7Dword = amdgpu::vbios_resolve_scratch7_dword(
        haveVbiosInfo ? &vbiosInfo : nullptr, nbioBase1);
    const uint32_t scratch7 = mmioRead32(scratch7Dword);
    const amdgpu::VbiosPostDecision dec = amdgpu::vbios_evaluate_post(
        amdgpu::VbiosPostProbe{ scratch7, vramMB, /*anyOtgActive=*/false, /*bootFbInBar0=*/false });
    if (dec == amdgpu::VbiosPostDecision::Indeterminate) {
        RDNA4LOG("s3-wake: POST status indeterminate (scratch7[0x%x]=0x%08x) — failing closed",
                 scratch7Dword, scratch7);
        return false;
    }
    if (dec == amdgpu::VbiosPostDecision::NeedsColdPost) {
        const uint8_t *rom = vfctCopy;
        size_t romSize = vfctSize;
        uint8_t *acquiredRom = nullptr;
        uint32_t acquiredSize = 0u;
        if (!rom || romSize == 0u) {
            amdgpu::SmuioRomConfig smuioCfg {};
            bool haveSmuioCfg = false;
            if (disc.isValid() && haveNbif) {
                IpDiscovery::IpEntry smuioIp {};
                const bool haveSmuio = disc.findIp(amdgpu::kSmuioHwId, 0u, smuioIp) &&
                                       smuioIp.numBases > 0u &&
                                       smuioIp.bases[0] != 0u &&
                                       smuioIp.bases[0] != 0xFFFFFFFFu;
                if (haveSmuio) {
                    const bool needBase5 = amdgpu::vbios_nbif_uses_rom_offset(
                        nbifIp.major, nbifIp.minor, nbifIp.revision);
                    const bool base5Ok = !needBase5 ||
                                         (nbifIp.numBases > amdgpu::kNbifRomOffsetCtrlBaseIdx &&
                                          nbifIp.bases[amdgpu::kNbifRomOffsetCtrlBaseIdx] != 0u &&
                                          nbifIp.bases[amdgpu::kNbifRomOffsetCtrlBaseIdx] != 0xFFFFFFFFu);
                    if (base5Ok) {
                        smuioCfg.smuioBase0 = smuioIp.bases[0];
                        smuioCfg.nbioBase5  = needBase5 ? nbifIp.bases[amdgpu::kNbifRomOffsetCtrlBaseIdx] : 0u;
                        smuioCfg.nbioMajor  = nbifIp.major;
                        smuioCfg.nbioMinor  = nbifIp.minor;
                        smuioCfg.nbioRev    = nbifIp.revision;
                        haveSmuioCfg = true;
                    }
                }
            }
            amdgpu::VbiosSource src = amdgpu::VbiosSource::None;
            amdgpu::VbiosInfo info {};
            if (amdgpu::cold_post_acquire_vbios_kernel(cpHw, pciId,
                                                       haveSmuioCfg ? &smuioCfg : nullptr,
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
