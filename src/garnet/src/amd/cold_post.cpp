//
//  cold_post.cpp — Cohesive secondary GPU cold-POST & S3 wake POST bridge.
//
#include "cold_post.h"

#ifdef KERNEL
#include "amdgpu_regs.h"
#include "regs.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <string.h>
#endif

namespace amdgpu {

ColdPostReport cold_post_run(const ColdPostPlan &plan,
                             AtomVm &vm,
                             uint8_t *romBuf,
                             size_t romCap) {
    return cold_post_execute(plan, vm, romBuf, romCap);
}

#ifdef KERNEL
namespace {

uint32_t cp_read_smn_dword(const ColdPostKernelHw &hw, uint32_t smnDword) {
    if (!hw.rmmio || hw.rmmioSize < 0x40u) return 0xFFFFFFFFu;
    if (hw.mmLock) IOLockLock(hw.mmLock);
    hw.rmmio[NBIORegs::BIF_BX1_PCIE_INDEX2] = smnDword << 2;
    (void)hw.rmmio[NBIORegs::BIF_BX1_PCIE_INDEX2];
    const uint32_t val = hw.rmmio[NBIORegs::BIF_BX1_PCIE_DATA2];
    if (hw.mmLock) IOLockUnlock(hw.mmLock);
    return val;
}

uint32_t cp_read_mmio_dword(const ColdPostKernelHw &hw, uint32_t regDword) {
    if (!hw.rmmio) return 0xFFFFFFFFu;
    if ((static_cast<uint64_t>(regDword) * 4ull + 4ull) <= hw.rmmioSize) {
        return hw.rmmio[regDword];
    }
    if (!hw.mmLock || hw.rmmioSize < 0x1cu) return 0xFFFFFFFFu;
    IOLockLock(hw.mmLock);
    hw.rmmio[rdna4::kMMIndexHiDword] = regDword >> 30;
    hw.rmmio[rdna4::kMMIndexDword]   = (regDword << 2) & 0x7FFFFFFCu;
    const uint32_t val = hw.rmmio[rdna4::kMMDataDword];
    IOLockUnlock(hw.mmLock);
    return val;
}

void cp_write_mmio_dword(const ColdPostKernelHw &hw, uint32_t regDword, uint32_t value) {
    if (!hw.rmmio) return;
    if ((static_cast<uint64_t>(regDword) * 4ull + 4ull) <= hw.rmmioSize) {
        hw.rmmio[regDword] = value;
        return;
    }
    if (!hw.mmLock || hw.rmmioSize < 0x1cu) return;
    IOLockLock(hw.mmLock);
    hw.rmmio[rdna4::kMMIndexHiDword] = regDword >> 30;
    hw.rmmio[rdna4::kMMIndexDword]   = (regDword << 2) & 0x7FFFFFFCu;
    hw.rmmio[rdna4::kMMDataDword]    = value;
    IOLockUnlock(hw.mmLock);
}

} // namespace

EarlyReadyResult cold_post_wait_early_ready(const ColdPostKernelHw &hw,
                                            uint32_t timeoutMs,
                                            uint32_t pollIntervalMs) {
    ColdPostKernelHw localHw = hw;
    EarlyReadyOps ops {};
    ops.ctx = &localHw;
    ops.read_psp_c2pmsg33 = [](void *c) -> uint32_t {
        const auto *h = static_cast<const ColdPostKernelHw *>(c);
        constexpr uint32_t kPspByteOff = kMp0C2pMsg33Dword * 4u;
        if (h->rmmio && (static_cast<uint64_t>(kPspByteOff) + 4ull) <= h->rmmioSize) {
            return h->rmmio[kMp0C2pMsg33Dword];
        }
        return cp_read_smn_dword(*h, kMp0C2pMsg33Dword);
    };
    ops.read_rcc_memsize = [](void *c) -> uint32_t {
        const auto *h = static_cast<const ColdPostKernelHw *>(c);
        if (!h->rmmio || (h->memsizeByteOff & 3u) != 0u ||
            (static_cast<uint64_t>(h->memsizeByteOff) + 4ull) > h->rmmioSize) {
            return 0xFFFFFFFFu;
        }
        return h->rmmio[h->memsizeByteOff / 4u];
    };
    ops.sleep_ms = [](void *, uint32_t ms) { IOSleep(ms); };
    return vbios_wait_early_ready(ops, timeoutMs, pollIntervalMs);
}

bool cold_post_acquire_vbios_kernel(const ColdPostKernelHw &hw,
                                    const VbiosPciIdentity &pciId,
                                    const SmuioRomConfig *smuioCfg,
                                    uint8_t **outRom,
                                    uint32_t *outSize,
                                    VbiosSource *outSource,
                                    VbiosInfo *outInfo) {
    if (outRom) *outRom = nullptr;
    if (outSize) *outSize = 0u;
    if (outSource) *outSource = VbiosSource::None;
    if (outInfo) *outInfo = VbiosInfo{};
    if (!hw.pci || !outRom || !outSize) return false;

    // 1. ACPI VFCT table lookup.
    OSObject *acpiProp = nullptr;
    const uint8_t *vfctBytes = nullptr;
    size_t vfctLen = 0u;
    if (OSDictionary *match = IOService::serviceMatching("AppleACPIPlatformExpert")) {
        if (IOService *expert = IOService::waitForMatchingService(match, 0)) {
            acpiProp = expert->copyProperty("ACPI Tables");
            expert->release();
        }
        match->release();
    }
    if (auto *tables = OSDynamicCast(OSDictionary, acpiProp)) {
        if (auto *vfctData = OSDynamicCast(OSData, tables->getObject("VFCT"))) {
            vfctBytes = static_cast<const uint8_t *>(vfctData->getBytesNoCopy());
            vfctLen = vfctData->getLength();
        }
    }

    // 2. PCI Expansion ROM BAR temporary enable/map/read/disable.
    const uint32_t origRomBar = hw.pci->configRead32(kIOPCIConfigExpansionROMBase);
    bool toggledRomBar = false;
    IOMemoryMap *expRomMap = nullptr;
    if (origRomBar != UINT32_MAX && (origRomBar & ~0x7FFu) != 0u) {
        if ((origRomBar & 1u) == 0u) {
            hw.pci->configWrite32(kIOPCIConfigExpansionROMBase, origRomBar | 1u);
            toggledRomBar = true;
        }
        if (IODeviceMemory *romMem = hw.pci->getDeviceMemoryWithRegister(kIOPCIConfigExpansionROMBase)) {
            expRomMap = romMem->map();
        }
    }

    // 3. SMUIO indirect ROM MMIO reader.
    ColdPostKernelHw smuioHw = hw;
    SmuioRomOps smuioOps {};
    smuioOps.ctx = &smuioHw;
    smuioOps.reg_read32 = [](void *c, uint32_t regDword) -> uint32_t {
        return cp_read_mmio_dword(*static_cast<const ColdPostKernelHw *>(c), regDword);
    };
    smuioOps.reg_write32 = [](void *c, uint32_t regDword, uint32_t val) {
        cp_write_mmio_dword(*static_cast<const ColdPostKernelHw *>(c), regDword, val);
    };
    smuioOps.smn_read32 = [](void *c, uint32_t smnDword) -> uint32_t {
        return cp_read_smn_dword(*static_cast<const ColdPostKernelHw *>(c), smnDword);
    };

    VbiosAcquireSources sources {};
    sources.vfctBytes    = vfctBytes;
    sources.vfctLength   = vfctLen;
    sources.expRomBytes  = expRomMap ? reinterpret_cast<const uint8_t *>(expRomMap->getVirtualAddress()) : nullptr;
    sources.expRomLength = expRomMap ? expRomMap->getLength() : 0u;
    sources.smuioOps     = (smuioCfg != nullptr && smuioCfg->smuioBase0 != 0u) ? &smuioOps : nullptr;
    sources.smuioCfg     = (smuioCfg != nullptr && smuioCfg->smuioBase0 != 0u) ? smuioCfg : nullptr;

    bool ok = false;
    if (auto *scratch = static_cast<uint8_t *>(IOMalloc(kVbiosMaxBytes))) {
        size_t acquiredSize = 0u;
        VbiosInfo acquiredInfo {};
        const VbiosSource src =
            vbios_acquire(sources, pciId, scratch, kVbiosMaxBytes, acquiredSize, acquiredInfo);
        if (src != VbiosSource::None && acquiredSize > 0u) {
            if (auto *copy = static_cast<uint8_t *>(IOMalloc(acquiredSize))) {
                memcpy(copy, scratch, acquiredSize);
                *outRom = copy;
                *outSize = static_cast<uint32_t>(acquiredSize);
                if (outSource) *outSource = src;
                if (outInfo) *outInfo = acquiredInfo;
                ok = true;
            }
        }
        IOFree(scratch, kVbiosMaxBytes);
    }

    if (expRomMap) expRomMap->release();
    if (toggledRomBar) hw.pci->configWrite32(kIOPCIConfigExpansionROMBase, origRomBar);
    if (acpiProp) acpiProp->release();
    return ok;
}

AtomExecResult cold_post_exec_asic_init_kernel(const ColdPostKernelHw &hw,
                                               const uint8_t *rom,
                                               size_t romSize,
                                               bool fbReset,
                                               uint32_t maxSteps) {
    AtomExecResult res {};
    res.tableIndex = kAtomCmdAsicInit;
    if (!hw.rmmio || !rom || romSize == 0u) {
        res.status = AtomStatus::InvalidImage;
        return res;
    }

    auto *vm = static_cast<AtomVm *>(IOMalloc(sizeof(AtomVm)));
    if (!vm) {
        res.status = AtomStatus::NullCallback;
        return res;
    }

    ColdPostKernelHw atomHw = hw;
    AtomHwOps ops {};
    ops.ctx = &atomHw;
    ops.reg_read32 = [](void *c, uint32_t regDword) -> uint32_t {
        return cp_read_mmio_dword(*static_cast<const ColdPostKernelHw *>(c), regDword);
    };
    ops.reg_write32 = [](void *c, uint32_t regDword, uint32_t val) {
        cp_write_mmio_dword(*static_cast<const ColdPostKernelHw *>(c), regDword, val);
    };
    ops.pci_read32 = [](void *c, uint32_t offset) -> uint32_t {
        const auto *h = static_cast<const ColdPostKernelHw *>(c);
        if (!h->pci || (offset & 3u) != 0u || offset >= 0x1000u) return 0xFFFFFFFFu;
        return offset >= 0x100u ? h->pci->extendedConfigRead32(offset)
                                : h->pci->configRead32(static_cast<UInt8>(offset));
    };
    ops.pci_write32 = [](void *c, uint32_t offset, uint32_t val) {
        const auto *h = static_cast<const ColdPostKernelHw *>(c);
        if (!h->pci || (offset & 3u) != 0u || offset >= 0x1000u) return;
        if (offset >= 0x100u) h->pci->extendedConfigWrite32(offset, val);
        else h->pci->configWrite32(static_cast<UInt8>(offset), val);
    };
    ops.delay_us = [](void *, uint32_t us) { IODelay(us); };
    ops.delay_ms = [](void *, uint32_t ms) { IOSleep(ms); };
    ops.maxRegDword = kColdPostDefaultMaxRegDword;
    ops.reg_allowed = [](void *, uint32_t regDword, bool isWrite) -> bool {
        return cold_post_reg_access_allowed(regDword, isWrite);
    };

    res = atom_exec_asic_init(*vm, rom, romSize, fbReset, ops, maxSteps);
    IOFree(vm, sizeof(AtomVm));
    return res;
}
#endif

} // namespace amdgpu
