// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverCore.cpp: IOKit lifecycle (probe/start/willTerminate/stop/free),
// IORegistry publishing (including NUL-terminated OSData "model"), user-client
// routing (type 0 diagnostic + type 'GRNT' native), callPlatformFunction
// ("garnet.metal.ops"), lockless cached ABI 5 thermal telemetry, and internal
// driver-to-subsystem bridges (GarnetDriverInternal.hpp).

#include "GarnetDriver.hpp"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IONVRAM.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "GarnetAccelLink.hpp"
#include "GarnetBootSequencer.hpp"
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "GarnetUserClient.hpp"
#include "garnet_version.h"
#include "syskc_latebind.hpp"
#include "webkit_mmap_hook.hpp"
#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_sysmem.h"
#include "amd/garnet_boot_seq_pure.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/gmc_tlb83_pure.h"
#include "amd/native_disp.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/sdma_dcc.h"
#include "amd/thm_telemetry_pure.h"
#include "dcn/dcn.hpp"
#include "fw/fw_table.h"

#define super IOService

OSDefineMetaClassAndStructors(GarnetDriver, IOService)

IOLock *gVramMmLock { nullptr };

namespace {

IOLock                             *gInstanceRegistryLock { nullptr };
garnet_inst::GarnetInstanceRegistry gGpuRegistry {};
uint32_t                            gWatchdogArmedThisBoot { 0u };

void ensure_lock_once(IOLock **slot) {
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE)) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, slot)) {
        IOLockFree(l);
    }
}

void ensure_driver_locks() {
    ensure_lock_once(&gInstanceRegistryLock);
    ensure_lock_once(&gVramMmLock);
}

GarnetDriver *primary_driver_unlocked() {
    return static_cast<GarnetDriver *>(gGpuRegistry.primaryDriver());
}

void release_driver_slot(GarnetDriver *self) {
    if (!self) return;
    if (!gInstanceRegistryLock) {
        (void)gGpuRegistry.releaseDriver(self);
        return;
    }
    IOLockLock(gInstanceRegistryLock);
    (void)gGpuRegistry.releaseDriver(self);
    IOLockUnlock(gInstanceRegistryLock);
}

uint32_t read_watchdog_nvram_count() {
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return 0u;
    OSObject *prop = options->copyProperty(GARNET_WATCHDOG_NVRAM_KEY);
    options->release();
    if (!prop) return 0u;
    uint32_t count = 0u;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        count = garnet_watchdog_parse_count(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        count = garnet_watchdog_parse_count(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength());
    }
    prop->release();
    return count;
}

void write_watchdog_nvram_count(uint32_t count) {
    char buf[8] {};
    const size_t len = garnet_watchdog_format_count(count, buf, sizeof(buf));
    if (len == 0u) return;
    IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
    if (!options) return;
    if (OSData *data = OSData::withBytes(buf, static_cast<unsigned int>(len))) {
        (void)options->setProperty(GARNET_WATCHDOG_NVRAM_KEY, data);
        data->release();
        if (IODTNVRAM *nvram = OSDynamicCast(IODTNVRAM, options)) {
            nvram->sync();
        }
    }
    options->release();
}

const char *probe_verdict_name(garnetboot::ProbeVerdict v) {
    switch (v) {
    case garnetboot::ProbeVerdict::Admit:              return "admit";
    case garnetboot::ProbeVerdict::KillSwitch:         return "kill-switch";
    case garnetboot::ProbeVerdict::UnsupportedPci:     return "unsupported-pci";
    case garnetboot::ProbeVerdict::KickerSilicon:      return "kicker-silicon";
    case garnetboot::ProbeVerdict::FirmwareIncomplete: return "firmware-incomplete";
    case garnetboot::ProbeVerdict::WatchdogParked:     return "watchdog-parked";
    }
    return "unknown";
}

uint64_t core_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

} // namespace

// ---- GarnetDriverInternal.hpp per-instance & primary bridges ---------------
amdgpu::BringupContext &garnet_bringup_ctx(void) {
    static amdgpu::BringupContext sEmpty {};
    GarnetDriver *d = nullptr;
    if (gInstanceRegistryLock) {
        IOLockLock(gInstanceRegistryLock);
        d = primary_driver_unlocked();
        IOLockUnlock(gInstanceRegistryLock);
    }
    return d ? *d->bringupContext() : sEmpty;
}

IOService *garnet_driver_pci(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    IOService *pci = d ? d->pci() : nullptr;
    IOLockUnlock(gInstanceRegistryLock);
    return pci;
}

IOService *garnet_driver_service(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

IOService *garnet_driver_service_retained(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

IOService *garnet_driver_for_index_retained(uint32_t gpuIdx) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = static_cast<GarnetDriver *>(gGpuRegistry.driverAt(gpuIdx));
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

IOService *garnet_driver_for_pci_reg_id_retained(uint64_t pciRegId) {
    if (!gInstanceRegistryLock || pciRegId == 0ull) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = static_cast<GarnetDriver *>(gGpuRegistry.driverForPciRegId(pciRegId));
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

uint32_t garnet_driver_count(void) {
    if (!gInstanceRegistryLock) return 0u;
    IOLockLock(gInstanceRegistryLock);
    const uint32_t count = gGpuRegistry.activeDriverCount();
    IOLockUnlock(gInstanceRegistryLock);
    return count;
}

bool garnet_registry_claim_primary_fb(uint64_t pciRegId, IOService *fb, uint32_t *outIdx) {
    ensure_driver_locks();
    if (!gInstanceRegistryLock || !fb || pciRegId == 0ull) return false;
    IOLockLock(gInstanceRegistryLock);
    // Fail-closed single-active-GPU gate until per-GPU n1c/DCN/ASIC teardown isolation lands:
    // allow FB to join the already-claimed PCI device or claim the first slot, but decline a 2nd GPU.
    const bool otherGpuActive =
        (gGpuRegistry.occupiedSlotCount() != 0u) &&
        (gGpuRegistry.findByPciRegId(pciRegId) == garnet_inst::kInvalidGpuIndex);
    const bool ok = !otherGpuActive && gGpuRegistry.claimPrimaryFb(pciRegId, fb, outIdx);
    IOLockUnlock(gInstanceRegistryLock);
    return ok;
}

void garnet_registry_release_primary_fb(IOService *fb) {
    if (!fb) return;
    if (!gInstanceRegistryLock) {
        (void)gGpuRegistry.releasePrimaryFb(fb);
        return;
    }
    IOLockLock(gInstanceRegistryLock);
    (void)gGpuRegistry.releasePrimaryFb(fb);
    IOLockUnlock(gInstanceRegistryLock);
}

IOService *garnet_registry_primary_fb_retained(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFb());
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

IOService *garnet_registry_primary_fb_for_pci_retained(uint64_t pciRegId) {
    if (!gInstanceRegistryLock || pciRegId == 0ull) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFbForPciRegId(pciRegId));
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

IOService *garnet_registry_primary_fb_for_index_retained(uint32_t gpuIdx) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFbAt(gpuIdx));
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

bool garnet_registry_attach_dcn(uint32_t gpuIdx, void *dcnState) {
    if (!gInstanceRegistryLock) return false;
    IOLockLock(gInstanceRegistryLock);
    const bool ok = gGpuRegistry.attachDcnState(gpuIdx, dcnState);
    IOLockUnlock(gInstanceRegistryLock);
    return ok;
}

bool garnet_probe_admit_pci(IOPCIDevice *pci, const char *who,
                            const amdgpu::AsicInfo **outAsic,
                            uint16_t *outDevice, uint8_t *outRev) {
    if (!pci) return false;
    const uint32_t vd = pci->configRead32(kIOPCIConfigVendorID);
    const uint16_t vendor = static_cast<uint16_t>(vd & 0xFFFFu);
    const uint16_t device = static_cast<uint16_t>(vd >> 16);
    const uint8_t rev = static_cast<uint8_t>(pci->configRead32(kIOPCIConfigRevisionID) & 0xFFu);
    if (vendor != 0x1002u) return false;
    const amdgpu::AsicInfo *info = amdgpu::asic_from_pci(vendor, device);

    uint32_t garnetArg = 1u;
    const bool garnetPresent = PE_parse_boot_argn("garnet", &garnetArg, sizeof(garnetArg));
    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    const bool wdArmed = (__atomic_load_n(&gWatchdogArmedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t wdCount = wdArmed ? 0u : read_watchdog_nvram_count();

    const garnetboot::ProbeGateIn gateIn {
        garnetPresent,
        garnetArg,
        info != nullptr,
        amdgpu::asic_is_kicker(device, rev),
        info ? amdgpu::fw_chip_complete(info) : false,
        wdBypass,
        wdArmed,
        wdCount,
    };
    const garnetboot::ProbeVerdict verdict = garnetboot::probe_gate(gateIn);
    if (verdict != garnetboot::ProbeVerdict::Admit) {
        if (info || verdict != garnetboot::ProbeVerdict::UnsupportedPci) {
            RDNA4LOG("%s: declined PCI 1002:%04x rev 0x%02x (%s, watchdog=%u)",
                     who ? who : "probe", device, rev, probe_verdict_name(verdict), wdCount);
        }
        return false;
    }

    if (outAsic) *outAsic = info;
    if (outDevice) *outDevice = device;
    if (outRev) *outRev = rev;
    const char *cardName = amdgpu::asic_pci_name_rev(info, device, rev);
    RDNA4LOG("%s: admitted PCI 1002:%04x rev 0x%02x (%s)",
             who ? who : "probe", device, rev, cardName ? cardName : "RDNA4");
    return true;
}

uint32_t rdna4_gc_base(void) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return 0u;
    GarnetDriver *d = static_cast<GarnetDriver *>(svc);
    const uint32_t base = d->deviceContext() ? d->deviceContext()->ip.getBase(amdgpu::IPBlock::GC, 0) : 0u;
    svc->release();
    return base;
}

uint32_t rdna4_reg_read32(uint32_t reg) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return 0xFFFFFFFFu;
    const uint32_t val = static_cast<GarnetDriver *>(svc)->mmioRead32(reg);
    svc->release();
    return val;
}

bool rdna4_vram_read_mm(uint64_t vramOffset, uint32_t *dst, uint32_t dwords) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return false;
    const bool ok = static_cast<GarnetDriver *>(svc)->vramReadMM(vramOffset, dst, dwords);
    svc->release();
    return ok;
}

bool rdna4_vram_write_mm(uint64_t vramOffset, const uint32_t *src, uint32_t dwords) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return false;
    const bool ok = static_cast<GarnetDriver *>(svc)->vramWriteMM(vramOffset, src, dwords);
    svc->release();
    return ok;
}

uint32_t rdna4_vram_apple_dest_check(uint64_t off, uint64_t len) {
    IOService *svc = garnet_driver_service_retained();
    if (!svc || len == 0ull || off > ~0ull - len) {
        if (svc) svc->release();
        return 1u;
    }
    GarnetDriver *d = static_cast<GarnetDriver *>(svc);
    const uint32_t rc = (d->bar0Limit != 0ull && off + len > d->bar0Limit) ? 2u : 0u;
    svc->release();
    return rc;
}

static bool gSdmaDccDefaultDone { false };
static bool gSdmaDccCaptured { false };
static uint32_t gSdmaDccRestore { 0u };
static bool gSdma1DccCaptured { false };
static uint32_t gSdma1DccRestore { 0u };

void rdna4_sdmadcc_default(void) {
    if (gSdmaDccDefaultDone) {
        RDNA4LOG("sdmadcc: DEFAULT already handled earlier this boot - no second write");
        return;
    }
    uint32_t ba = 1u;
    const bool present = PE_parse_boot_argn("garnet-sdmadcc", &ba, sizeof(ba));
    if (!rdna4_sdma_dcc_default_on(present, ba)) {
        gSdmaDccDefaultDone = true;
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - garnet-sdmadcc=0");
        return;
    }
    IOService *drvSvc = garnet_driver_service_retained();
    GarnetDriver *d = static_cast<GarnetDriver *>(drvSvc);
    if (!d || !d->deviceContext() || !d->deviceContext()->rmmio) {
        if (drvSvc) drvSvc->release();
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - no DeviceContext");
        return;
    }
    auto &dev = *d->deviceContext();
    if (!dev.ip.isResolved(amdgpu::IPBlock::GC, 0)) {
        drvSvc->release();
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - GC BASE_IDX 0 did not resolve");
        return;
    }
    const uint32_t gcBase0 = dev.ip.getBase(amdgpu::IPBlock::GC, 0);
    const uint32_t reg0 = gcBase0 + RDNA4_SDMA0_DCC_CNTL_OFF;
    const uint32_t before = d->mmioRead32(reg0);
    if (before != 0xFFFFFFFFu) {
        if (!gSdmaDccCaptured) {
            gSdmaDccRestore = before;
            gSdmaDccCaptured = true;
        }
        const uint32_t target = rdna4_sdma_dcc_cleared(before);
        d->mmioWrite32(reg0, target);
        gSdmaDccDefaultDone = true;
        (void)d->mmioRead32(reg0);
    }
    if (dev.ip.isResolved(amdgpu::IPBlock::SDMA1)) {
        const uint32_t reg1 = gcBase0 + RDNA4_SDMA1_DCC_CNTL_OFF;
        const uint32_t before1 = d->mmioRead32(reg1);
        if (before1 != 0xFFFFFFFFu) {
            if (!gSdma1DccCaptured) {
                gSdma1DccRestore = before1;
                gSdma1DccCaptured = true;
            }
            const uint32_t target1 = rdna4_sdma_dcc_cleared(before1);
            d->mmioWrite32(reg1, target1);
            (void)d->mmioRead32(reg1);
        }
    }
    drvSvc->release();
}

// ---- GarnetDriver IOKit lifecycle ------------------------------------------
IOService *GarnetDriver::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (!garnet_probe_admit_pci(pci, "GarnetDriver::probe", &asicInfo, &pciDeviceId, &pciRevId)) {
        return nullptr;
    }
    pciVendor = 0x1002u;
    if (score) *score = 10000;
    return this;
}

bool GarnetDriver::start(IOService *provider) {
    if (!super::start(provider)) return false;
    ensure_driver_locks();
    if (!gInstanceRegistryLock || !gVramMmLock) return false;

    pciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!pciDevice) return false;
    if (!garnet_probe_admit_pci(pciDevice, "GarnetDriver::start", &asicInfo, &pciDeviceId, &pciRevId)) {
        return false;
    }
    pciVendor = 0x1002u;
    const uint64_t regId = pciDevice->getRegistryEntryID()
                               ? pciDevice->getRegistryEntryID()
                               : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pciDevice));

    // Bounded registry claim with fail-closed single-active-GPU admission gate
    // until per-GPU n1c/DCN/ASIC/stop isolation lands.
    {
        uint32_t claimedIdx = garnet_inst::kInvalidGpuIndex;
        IOLockLock(gInstanceRegistryLock);
        const bool otherGpuActive =
            (gGpuRegistry.activeDriverCount() != 0u) ||
            ((gGpuRegistry.occupiedSlotCount() != 0u) &&
             (gGpuRegistry.findByPciRegId(regId) == garnet_inst::kInvalidGpuIndex));
        const bool claimed = !otherGpuActive && gGpuRegistry.claimDriver(
            regId, pciVendor, pciDeviceId, pciRevId, this, &bringup, asicInfo, &claimedIdx);
        IOLockUnlock(gInstanceRegistryLock);
        if (!claimed) {
            RDNA4LOG("start: declining secondary RDNA4 GPU 1002:%04x rev 0x%02x (active GPU gate / duplicate regId=%#llx)",
                     pciDeviceId, pciRevId, static_cast<unsigned long long>(regId));
            return false;
        }
        gpuIndex = claimedIdx;
        pciRegistryEntryId = regId;
    }

    if (!amdgpu::asic_is_selected() || gpuIndex == 0u) {
        amdgpu::asic_select(asicInfo);
    }
    amdgpu::sysmem_ramtop_init();

    // Arm the NVRAM boot-failure watchdog once per boot before touching GPU MMIO/BARs.
    {
        uint32_t wdArg = 1u;
        const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&gWatchdogArmedThisBoot, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const WatchdogDecisionResult wd = garnet_watchdog_decide(true, wdBypass, read_watchdog_nvram_count());
            if (wd.decision == kWatchdogPark) {
                RDNA4LOG("start: parked by boot watchdog before hardware bring-up");
                release_driver_slot(this);
                gpuIndex = garnet_inst::kInvalidGpuIndex;
                return false;
            }
            if (wd.decision == kWatchdogArm) {
                write_watchdog_nvram_count(wd.nextCount);
                setProperty("Garnet,Watchdog", "armed");
                setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(wd.nextCount), 32);
            } else if (wd.decision == kWatchdogBypassed) {
                setProperty("Garnet,Watchdog", "bypassed");
            }
        }
    }

    displayPeerLock = IOLockAlloc();
    pmLock          = IOLockAlloc();
    if (!displayPeerLock || !pmLock) {
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        return false;
    }

    if (!amdgpu::gTlb83Lock) amdgpu::gTlb83Lock = IOLockAlloc();
    uint32_t tlb83Arg = 1u;
    (void)PE_parse_boot_argn("garnet-tlb83", &tlb83Arg, sizeof(tlb83Arg));
    __atomic_store_n(&amdgpu::gTlb83On,
                     rdna4_tlb83_boot_mode(amdgpu::gTlb83Lock != nullptr, tlb83Arg),
                     __ATOMIC_RELEASE);

    pciDevice->setMemoryEnable(true);
    pciDevice->setBusMasterEnable(true);

    // Publish NUL-terminated OSData "model" on provider so About This Mac /
    // Metal / System Information display the real GPU name.
    const char *modelName = amdgpu::asic_pci_name_rev(asicInfo, pciDeviceId, pciRevId);
    if (!modelName) modelName = "AMD Radeon RX 9000 Series";
    if (OSData *modelData = OSData::withBytes(modelName, static_cast<unsigned int>(strlen(modelName) + 1u))) {
        pciDevice->setProperty("model", modelData);
        setProperty("model", modelData);
        modelData->release();
    }
    setProperty("Garnet,Version", GARNET_KEXT_VERSION_STR);
    setProperty("Garnet,Build", static_cast<uint64_t>(GARNET_KEXT_BUILD), 32);
    setProperty("Garnet,GpuIndex", static_cast<uint64_t>(gpuIndex), 32);

    // Hold WindowServer busy until boot sequencer finishes or caps at 15 s.
    garnet_boot_hold(this);
    publishDisplayPeer(rdna4peer::kStateStarting);

    if (!mapBars()) {
        RDNA4LOG("start: BAR mapping failed");
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        return false;
    }

    locateBootFramebuffer();
    latchHostRamTopAndPciBars();
    configurePatWcIfRequested();
    enablePcieAtomicReq();
    loadVfctAndAtomBoard();

    if (!loadIpDiscovery()) {
        RDNA4LOG("start: IP discovery failed");
        unmapBars();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        return false;
    }

    assembleDeviceContext();
    (void)stagePSP();
    rdna4dcn::attach(this);

    if (!verifyBar0VsMmWindow()) {
        RDNA4LOG("start: BAR0 vs MM window verification failed — latching bar0 conflict");
        amdgpu::n1c_latch_bar0_conflict(true);
    }

    // Install WebKit/VT executable-mmap MACF allowlist hook before user clients open.
    garnet_webkit::install(this);

    // Arm MSI interrupts before bringing up IH / CP / MES / VCN.
    (void)setupInterrupts();

    // Run full hardware bring-up ladder and boot VM self-test.
    runStages();

    // Initialize lockless ABI 5 thermal telemetry + ABI 6 async SMU/THM telemetry v2.
    telemThmBaseDw = devCtx.ip.isResolved(amdgpu::IPBlock::THM, 0)
                         ? devCtx.ip.getBase(amdgpu::IPBlock::THM, 0) : 0u;
    __atomic_store_n(&telemReady, (telemThmBaseDw != 0u && mmioBase != nullptr) ? 1u : 0u, __ATOMIC_RELEASE);
    amdgpu::telemetry_v2_init(devCtx, bringup.smu, telemThmBaseDw, bar5Size);
    amdgpu::telemetry_v2_sync_vram(&bringup);

    // Optional DAL DMUB handoff (inert unless garnet-dmcub-fw=1).
    rdna4dcn::handoffDalDmub(this);

    // Mark display peer READY and notify AMDGarnetPrimaryFramebuffer.
    publishDisplayPeer(rdna4peer::kStateReady);
    garnet_primary_fb_notify_driver_ready(this);

    // Optional BootKC latebind (no-op when GARNET_BOOTKC_LATEBIND=0).
    (void)garnet_latebind::on_driver_ready(this);
    setProperty("Garnet,BootKCLateBind", garnet_latebind::runtime_status_string());

    // Power management & S3 / Runtime PM controller.
    initPowerManagement();

    registerService();
    RDNA4LOG("start: ready (build %u, vram %u MiB, stage %s)",
             GARNET_KEXT_BUILD, vramMB, amdgpu::stage_name(bringup.reached));

    // Launch asynchronous boot sequencer to link GarnetAccelerator.
    garnet_boot_run(this);
    return true;
}

bool GarnetDriver::willTerminate(IOService *provider, IOOptionBits options) {
    isStopping = true;
    garnet_boot_cancel(this);
    publishDisplayPeer(rdna4peer::kStateStopping);
    return super::willTerminate(provider, options);
}

void GarnetDriver::stop(IOService *provider) {
    isStopping = true;
    garnet_boot_cancel(this);
    publishDisplayPeer(rdna4peer::kStateStopping);

    quiesceThermalTelemetry();
    amdgpu::telemetry_v2_teardown();
    teardownPowerManagement();

    // Disarm and drain MSI interrupts BEFORE tearing down n1c, VCN5, or DCN handlers.
    teardownInterrupts();

    garnet_accel_link::shutdown(this);
    amdgpu::n1c_sdma_user_shutdown(bringup);
    amdgpu::n1c_shutdown();
    amdgpu::n1c_iosurf_shadow_shutdown(bringup);
    (void)amdgpu::vcn5::teardown(bringup);
    rdna4dcn::scanShutdown();
    rdna4dcn::primaryVblShutdown();
    rdna4dcn::primaryHpdShutdown();
    rdna4dcn::dmubHandoffShutdown();
    rdna4dcn::detach(this);

    (void)waitForDisplayLeasesAndReleasePrimary();
    publishDisplayPeer(rdna4peer::kStateStopped);

    garnet_latebind::on_driver_stop();
    garnet_webkit::uninstall();

    (void)amdgpu::bringup_teardown(bringup);
    restorePcieAtomicReq();
    unmapBars();

    release_driver_slot(this);
    gpuIndex = garnet_inst::kInvalidGpuIndex;

    super::stop(provider);
}

void GarnetDriver::free(void) {
    release_driver_slot(this);
    gpuIndex = garnet_inst::kInvalidGpuIndex;
    if (vfctCopy) {
        IOFree(vfctCopy, vfctSize);
        vfctCopy = nullptr;
        vfctSize = 0u;
    }
    if (displayPeerLock) { IOLockFree(displayPeerLock); displayPeerLock = nullptr; }
    if (pmLock)          { IOLockFree(pmLock);          pmLock = nullptr; }
    super::free();
}

// ---- User-client & platform-function dispatch ------------------------------
IOReturn GarnetDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                     OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (isStopping) return kIOReturnNotReady;

    if (type == RDNA4N_UC_TYPE) {
        IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::create(
            this, owningTask, securityID, type, rdna4native::policy::kRouteBringup);
        if (!nc) return kIOReturnNotPrivileged;
        *handler = nc;
        return kIOReturnSuccess;
    }

    if (type == 0u) {
        GarnetUserClient *uc = GarnetUserClient::withDriver(this, owningTask);
        if (!uc) return kIOReturnNotPrivileged;
        if (!uc->attach(this) || !uc->start(this)) {
            uc->detach(this);
            uc->release();
            return kIOReturnError;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }

    (void)properties;
    return kIOReturnUnsupported;
}

IOReturn GarnetDriver::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                            void *param1, void *param2, void *param3, void *param4) {
    if (functionName && strcmp(functionName->getCStringNoCopy(), GARNET_METAL_FN_SYMBOL) == 0) {
        if (!param1) return kIOReturnBadArgument;
        *static_cast<const GarnetMetalOps **>(param1) = garnet_accel_link::ops();
        return kIOReturnSuccess;
    }
    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---- Console geometry, VFCT, AtomBIOS accessors ----------------------------
bool GarnetDriver::consoleGeometry(uint64_t *off, uint64_t *len,
                                   uint32_t *w, uint32_t *h, uint32_t *row) const {
    if (bootFbPhys == 0ull || bar0Phys == 0ull || bootFbPhys < bar0Phys) return false;
    const uint64_t rel = bootFbPhys - bar0Phys;
    const uint64_t fbBytes = static_cast<uint64_t>(bootFbRowBytes) * static_cast<uint64_t>(bootFbHeight);
    const uint64_t bytes = bootFbSize >= fbBytes ? bootFbSize : fbBytes;
    if (bytes == 0ull || rel > bar0Size || bytes > bar0Size - rel) return false;
    if (off) *off = rel;
    if (len) *len = bytes;
    if (w)   *w   = bootFbWidth;
    if (h)   *h   = bootFbHeight;
    if (row) *row = bootFbRowBytes;
    return true;
}

bool GarnetDriver::validatedVfctRom(const uint8_t **outData, uint32_t *outSize) const {
    if (!vfctCopy || vfctSize == 0u) return false;
    if (outData) *outData = vfctCopy;
    if (outSize) *outSize = static_cast<uint32_t>(vfctSize);
    return true;
}

bool GarnetDriver::validatedAtomBoard(rdna4atom::Board *out) const {
    if (!atomBoardOk || !out) return false;
    *out = atomBoard;
    return true;
}

// ---- Lockless cached ABI 5 thermal telemetry (>= 2 s rate limit, 0 SMU RPCs) -
IOReturn GarnetDriver::readThermalTelemetry(int32_t *tempC, uint32_t *fanRpm, uint32_t *validMask) {
    if (!tempC || !fanRpm || !validMask) return kIOReturnBadArgument;
    *tempC = 0;
    *fanRpm = 0u;
    *validMask = 0u;

    if (__atomic_load_n(&telemReady, __ATOMIC_SEQ_CST) == 0u || !mmioBase || telemThmBaseDw == 0u) {
        return kIOReturnNotReady;
    }
    if (devCtx.graphicsPowerQuarantined() || amdgpu::n1c_hung() || s3SuspendedOrQuarantined()) {
        return kIOReturnNotReady;
    }

    const uint64_t nowNs = core_now_ns();
    constexpr uint64_t kCacheTtlNs = 2000000000ull; // >= 2 s rate limit
    const uint64_t prevNs = __atomic_load_n(&telemLastNs, __ATOMIC_ACQUIRE);

    if (prevNs == 0ull || nowNs < prevNs || (nowNs - prevNs) >= kCacheTtlNs) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&telemRefreshing, &exp, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (__atomic_load_n(&telemReady, __ATOMIC_SEQ_CST) != 0u &&
                !devCtx.graphicsPowerQuarantined() && !s3SuspendedOrQuarantined()) {
                uint32_t tempOff = 0u, tachOff = 0u;
                if (garnetthm::reg_byte_offset(telemThmBaseDw, amdgpu::THMRegs::TCON_CUR_TMP, bar5Size, &tempOff) &&
                    garnetthm::reg_byte_offset(telemThmBaseDw, amdgpu::THMRegs::CG_TACH_STATUS, bar5Size, &tachOff)) {
                    const uint32_t rawT = mmioBase[tempOff >> 2];
                    const uint32_t rawF = mmioBase[tachOff >> 2];
                    int32_t t = 0;
                    uint32_t f = 0u;
                    uint32_t mask = 0u;
                    if (garnetthm::decode_temp_c(rawT, &t)) {
                        __atomic_store_n(&telemTempC, t, __ATOMIC_RELAXED);
                        mask |= GARNET_TELEM_TEMP;
                    }
                    if (garnetthm::decode_fan_rpm(rawF, &f)) {
                        __atomic_store_n(&telemFanRpm, f, __ATOMIC_RELAXED);
                        mask |= GARNET_TELEM_FAN;
                    }
                    __atomic_store_n(&telemValidMask, mask, __ATOMIC_RELEASE);
                    __atomic_store_n(&telemLastNs, nowNs, __ATOMIC_RELEASE);
                }
            }
            __atomic_store_n(&telemRefreshing, 0u, __ATOMIC_RELEASE);
        }
    }

    const uint32_t mask = __atomic_load_n(&telemValidMask, __ATOMIC_ACQUIRE);
    if (mask == 0u) return kIOReturnNotReady;
    *tempC = __atomic_load_n(&telemTempC, __ATOMIC_RELAXED);
    *fanRpm = __atomic_load_n(&telemFanRpm, __ATOMIC_RELAXED);
    *validMask = mask;
    return kIOReturnSuccess;
}

void GarnetDriver::quiesceThermalTelemetry() {
    __atomic_store_n(&telemReady, 0u, __ATOMIC_SEQ_CST);
    uint32_t spins = 0u;
    while (__atomic_load_n(&telemRefreshing, __ATOMIC_SEQ_CST) != 0u) {
        if (spins++ < 100u) IODelay(10);
        else IOSleep(1);
    }
}
