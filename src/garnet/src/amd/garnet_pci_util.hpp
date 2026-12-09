// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_pci_util.hpp: Thin PCIe MMIO liveness and S5 quiesce wrappers shared
// between Garnet.kext and GarnetHDAU.kext.
#pragma once

#include <stdint.h>

class IOPCIDevice;

namespace amdgpu {

// Return true iff PCI function is live, has Command.MSE enabled, and PMCSR is in D0.
bool pci_mmio_accessible(IOPCIDevice *pci);

// Quiesce a PCIe function for S5 shutdown or warm restart: clear BME, set INTX_DIS,
// clear PMCSR.PME_En, RW1C-clear PMCSR.PME_Status, and enter D3hot only on power-off.
bool pci_s5_quiesce_device(IOPCIDevice *pci, bool enterD3hot);

} // namespace amdgpu
