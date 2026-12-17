// Kernel runtime adapter for DCN 4.01 DML2.1 solve, CRB/DET/WM/TTU programming,
// FAMS2 v2.1 ring control, SubVP phantom-pipe setup, and cursor MALL checks.
#pragma once

#include "dcn41_fams2_runtime_pure.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

class GarnetDriver;

namespace rdna4fams2rt {

struct KernelCursorSnapshot {
	bool     visible { false };
	uint32_t width { 0u };
	uint32_t height { 0u };
};

struct KernelArmParams {
	GarnetDriver *driver { nullptr };
	rdna4det::Hw  hw {};
	uint64_t      ownerId { 0u };
	uint64_t      modeGeneration { 0u };
	rdna4aux::ActiveOutput output {};
	rdna4aux::DpcdCaps     dpcd {};
	rdna4edidmodes::DetailedTiming timing {};
	uint32_t      pitchPixels { 0u };
	uint8_t       activeLinkRate { 0u };
	uint8_t       bpc { 8u };
	bool          outputYCbCr420 { false };
	uint8_t       dscSlices { 0u };
	uint16_t      dscBppX16 { 0u };
	bool          dscEnabled { false };
	bool          isHdmiFrl { false };
	bool          odmCombined { false };
	uint32_t      partnerPipe { kNoPipe };
	bool          det0Allowed { true };
	bool          fams2Allowed { true };
	bool          mallAllowed { false };
	rdna4pwr::SubvpStage subvpStage { rdna4pwr::SubvpStage::kOff };
	KernelCursorSnapshot cursor {};
};

// Heap-allocated soft-float DML2.1 solve (strictly outside rdna4_display_txn / SMU lock / IRQ)
// followed by A3 + FAMS2 v2.1 + SubVP + Cursor MALL hardware programming under the caller's
// fDpmsLock (taking kLeaseLocalDisplay internally while keeping UCLK pinned at top DPM).
ArmResult kernel_configure_mode(RuntimeState &state, const KernelArmParams &params);

// Exact 4-step disarm/circuit-breaker sequence:
//   1. Re-pin UCLK to top DPM outside rdna4_display_txn when pinUclk is true.
//   2. Acquire (or ride) a display lease and submit FAMS2 disable (ring subtype 4) when DAL DMUB is active.
//   3. Disarm phantom OTG/HUBP and clear MALL/SubVP registers under that lease.
//   4. Latch sticky underflow flag on DisarmReason::Underflow.
DisarmResult kernel_disarm(RuntimeState &state, GarnetDriver *driver, uint64_t ownerId,
                           const rdna4det::Hw &hw, DisarmReason reason, bool pinUclk);

// Build generation-bound Fams2ModeProof from live DAL DMUB status and RuntimeState.
rdna4pwr::Fams2ModeProof kernel_build_proof(const RuntimeState &state, bool fams2Allowed,
                                            uint64_t liveModeGeneration, bool externalUnderflowLatched);

} // namespace rdna4fams2rt
