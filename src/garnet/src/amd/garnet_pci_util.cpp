// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_pci_util.cpp: Thin PCIe MMIO liveness and S5 quiesce wrappers shared
// between Garnet.kext and GarnetHDAU.kext.

#include "garnet_pci_util.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "garnet_s3_driver_pure.h"

namespace amdgpu {

bool pci_mmio_accessible(IOPCIDevice *pci) {
    if (!pci) return false;
    return garnets3::pci_mmio_accessible_pure(
        [pci](uint8_t off) -> uint8_t { return pci->configRead8(off); },
        [pci](uint8_t off) -> uint16_t { return pci->configRead16(off); });
}

bool pci_s5_quiesce_device(IOPCIDevice *pci, bool enterD3hot) {
    if (!pci) return false;
    const garnets3::PciS5QuiesceResult res = garnets3::pci_s5_quiesce_pure(
        [pci](uint8_t off) -> uint8_t { return pci->configRead8(off); },
        [pci](uint8_t off) -> uint16_t { return pci->configRead16(off); },
        [pci](uint8_t off, uint16_t val) { pci->configWrite16(off, val); },
        [](uint32_t ms) { IOSleep(ms); },
        enterD3hot);
    if (!res.linkAlive) {
        IOLog("Garnet: s5-pci: link dead (cmd=0xFFFF) - skipping PCIe quiesce\n");
        return false;
    }
    IOLog("Garnet: s5-pci: cmd 0x%04x->0x%04x pmOff=0x%02x pmcsr 0x%04x->0x%04x (%s)\n",
          res.cmdBefore, res.cmdAfter, res.pmCapOff,
          res.pmcsrBefore, res.pmcsrAfter,
          res.enteredD3 ? "D3hot" : "D0");
    return res.cmdUpdated;
}

} // namespace amdgpu
