//
//  garnet_s3_lifecycle.hpp — Kernel PCIe/ReBAR S3 wake verification,
//  companion Func 1 HDA audio D3 inspection, and opt-in Runtime PM
//  (BAMACO preferred / BACO fallback) controller.
//
#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "amdgpu_init.h"
#include "garnet_pcie_atomic_pure.h"
#include "garnet_s3_driver_pure.h"

namespace amdgpu {

// Walk parent IOPCIDevice chain up to the Root Port and evaluate AtomicOp safety.
bool s3_eval_pcie_atomic_chain(IOPCIDevice *pci, bool optIn,
                               PcieAtomicResult *outResult,
                               uint8_t *outCapOff = nullptr,
                               uint16_t *outEndpointDevCtl2 = nullptr);

// Snapshot BAR0..5, PCIe ReBAR (Ext Cap 0x15), command, and DEVCTL2.
bool s3_snapshot_pci(IOPCIDevice *pci, uint64_t bar0Len, garnets3::PciConfigSnapshot *out);

// Read upstream PCI-to-PCI bridge Type-1 PFM64 window enclosing BAR0.
bool s3_read_upstream_pfm64(IOPCIDevice *pci, garnets3::Pfm64Window *out);

// Actively restore ReBAR (0x15), BAR0..5, and DEVCTL2.ATOMIC_REQ on wake,
// then verify BAR0..5 + upstream PFM64 BEFORE any BAR0 or MMIO access.
bool s3_restore_and_verify_pci(IOPCIDevice *pci,
                               const garnets3::PciConfigSnapshot &saved,
                               garnets3::WakeVerifyResult *outResult,
                               bool *outRebarRestored = nullptr);

// Inspect companion PCI Function 1 AMD HDA audio device (1002:AB40, class 0x04).
void s3_inspect_companion_audio(IOPCIDevice *gpuPci, bool *outPresent, bool *outInD3);

// Return true iff PCI function is live, has Command.MSE enabled, and PMCSR is in D0.
bool pci_mmio_accessible(IOPCIDevice *pci);

// Quiesce a PCIe function for S5 shutdown or warm restart: clear BME, set INTX_DIS,
// clear PMCSR.PME_En, RW1C-clear PMCSR.PME_Status, and enter D3hot only on power-off.
bool pci_s5_quiesce_device(IOPCIDevice *pci, bool enterD3hot);

// Runtime PM (garnet-runpm=1) controller state owned by GarnetDriver.
struct RuntimePmController {
    using ColdPspFn = bool (*)(void *);

    IOService                *owner            { nullptr };
    IOPCIDevice              *pci              { nullptr };
    BringupContext           *bringup          { nullptr };
    IOLock                   *lock             { nullptr };
    IOWorkLoop               *workLoop         { nullptr };
    IOTimerEventSource       *timer            { nullptr };
    ColdPspFn                 coldPspFn        { nullptr };
    void                     *coldPspCtx       { nullptr };
    BringupStage              targetStage      { BringupStage::Max };
    garnets3::PciConfigSnapshot pciSnap        {};
    garnets3::RunPmMode       mode             { garnets3::RunPmMode::None };
    uint32_t                  platformCaps     { 0u };
    garnets3::RunPmHysteresis hysteresis       {};
    uint32_t                  enterCount       { 0u };
    uint32_t                  wakeCount        { 0u };
    volatile uint32_t         activeDisplays   { 1u };
    volatile uint32_t         s3Inhibited      { 0u };
    volatile uint32_t         stopping         { 1u };
    volatile uint32_t         inFlight         { 0u };
    bool                      optIn            { false };
    bool                      suspended        { false };
    bool                      quarantined      { false };
    bool                      audioPresent     { false };
    bool                      audioInD3        { true };
    bool                      usedArmD3        { false };
};

void     runpm_start(RuntimePmController &ctl,
                     IOService *owner,
                     IOPCIDevice *pci,
                     BringupContext &bringup,
                     const garnets3::PciConfigSnapshot &snap,
                     BringupStage targetStage,
                     RuntimePmController::ColdPspFn coldPspFn,
                     void *coldPspCtx,
                     bool optInEnabled);
void     runpm_stop(RuntimePmController &ctl);
IOReturn runpm_ensure_awake(RuntimePmController &ctl);
void     runpm_set_s3_inhibit(RuntimePmController &ctl, bool inhibit);
void     runpm_refresh_pci_snapshot(RuntimePmController &ctl, const garnets3::PciConfigSnapshot &snap);
void     runpm_note_active_displays(RuntimePmController &ctl, uint32_t activeCount);
void     runpm_publish_status(RuntimePmController &ctl, const char *detail);

} // namespace amdgpu
