//
//  cold_post.h — Cohesive secondary GPU cold-POST & S3 wake POST bridge.
//  Shared across early boot (selectAsic) and S3 cold wake (s3PostIfNeeded).
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cold_post_pure.h"

#ifdef KERNEL
#include <IOKit/IOLocks.h>
#include <IOKit/pci/IOPCIDevice.h>
#endif

namespace amdgpu {

#ifdef KERNEL
struct ColdPostKernelHw {
    volatile uint32_t *rmmio;
    size_t             rmmioSize;
    IOLock            *mmLock;
    IOPCIDevice       *pci;
    uint32_t           memsizeByteOff;
};

// Bounded early-boot / S3-wake readiness poll for MP0_SMN_C2PMSG_33 and RCC_CONFIG_MEMSIZE.
EarlyReadyResult cold_post_wait_early_ready(const ColdPostKernelHw &hw,
                                            uint32_t timeoutMs = kEarlyReadyTimeoutMs,
                                            uint32_t pollIntervalMs = kEarlyReadyPollMs);

// Acquire a validated, PCI-identity-matched VBIOS image in explicit fallback order:
//   1. ACPI VFCT  ->  2. PCI Expansion ROM BAR (enable/read/disable)  ->  3. SMUIO MMIO ROM.
// On success, allocates *outRom with IOMalloc(*outSize) and populates *outInfo / *outSource.
bool cold_post_acquire_vbios_kernel(const ColdPostKernelHw &hw,
                                    const VbiosPciIdentity &pciId,
                                    const SmuioRomConfig *smuioCfg,
                                    uint8_t **outRom,
                                    uint32_t *outSize,
                                    VbiosSource *outSource,
                                    VbiosInfo *outInfo);

// Execute AtomBIOS asic_init with bounded steps, register-access bounds enforcement,
// and proper standard (< 0x100) + extended (>= 0x100) PCIe config space dispatch.
AtomExecResult cold_post_exec_asic_init_kernel(const ColdPostKernelHw &hw,
                                               const uint8_t *rom,
                                               size_t romSize,
                                               bool fbReset = true,
                                               uint32_t maxSteps = kAtomDefaultMaxSteps);
#endif

// Host-testable wrapper for the cohesive cold-POST pipeline.
ColdPostReport cold_post_run(const ColdPostPlan &plan,
                             AtomVm &vm,
                             uint8_t *romBuf,
                             size_t romCap);

} // namespace amdgpu
