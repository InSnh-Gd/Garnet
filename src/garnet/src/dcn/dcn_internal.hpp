// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_INTERNAL_HPP
#define GARNET_DCN_INTERNAL_HPP

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>

#include "GarnetDisplayOps.h"
#include "GarnetDriver.hpp"
#include "GarnetNativeABI.h"
#include "ipdiscovery.hpp"
#include "amd/amdgpu_regs.h"
#include "amd/garnet_instance_table.h"
#include "amd/native_disp.h"
#include "amd/native_disp_pure.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/smu_dal.h"
#include "dcn.hpp"
#include "dcn41_hpd_pure.h"
#include "dcn41_vbl_irq_pure.h"
#include "scanout_pure.h"
#include "vrr_pacing_pure.h"

extern "C" {
#include "dcn41.h"
#include "dcn41_allow.h"
#include "dcn41_dmub.h"
#include "dcn41_modes.h"
#include "dcn41_otg_timing.h"
}

#include "dispread_flow.h"
#include "dmubcmd_flow.h"
#include "dp_aux_transport.h"
#include "dp_link.h"
#include "liveraster.h"

void garnet_primary_fb_notify_vbl(uint32_t otgIdx);
void garnet_primary_fb_notify_hpd(uint32_t hpdIdx, bool shortPulse, bool senseActive);
void garnet_primary_fb_notify_vbl_for_gpu(uint32_t gpuIdx, uint32_t otgIdx);
void garnet_primary_fb_notify_hpd_for_gpu(uint32_t gpuIdx, uint32_t hpdIdx, bool shortPulse, bool senseActive);

bool rdna4_vram_read_mm(uint64_t vramOffset, uint32_t *dst, uint32_t dwords);
bool rdna4_vram_write_mm(uint64_t vramOffset, const uint32_t *src, uint32_t dwords);

namespace rdna4dcn {

inline constexpr uint32_t kDceLogBudget = 12u;
inline constexpr uint64_t kDceStormCap = 200000ULL;
inline constexpr int32_t kVTotalDeltaLines = 20;

// DCN 4.1 instance-0 register offsets within BASE_IDX 2 (DMU seg2).
enum : uint32_t {
    kOffSurfConfig   = 0x05e5,
    kOffTilingConfig = 0x05e7,
    kOffViewportStart = 0x05e9u,
    kOffViewportDim  = 0x05eb,
    kOffSurfPitch    = 0x0607,
    kOffVmidSettings = 0x0609u,
    kOffSurfControl  = 0x0612u,
    kOffFlipControl  = 0x0613u,
    kOffCrcCntl      = 0x1b65u,
    kOffCrcWinAX     = 0x1b66u,
    kOffCrcWinAY     = 0x1b67u,
    kOffCrcWinBX     = 0x1b68u,
    kOffCrcWinBY     = 0x1b69u,
    kOffCrcDataRG    = 0x1b6au,
    kOffCrcDataB     = 0x1b6bu,
};

struct ScanGeom {
    uint32_t w;
    uint32_t h;
    uint32_t pitchPx;
    uint32_t fmt;
    uint32_t sw;
    bool dcc;
};

struct DcnState {
    GarnetDriver *owner { nullptr };
    amdgpu::DeviceContext *dev { nullptr };
    bool armed { false };
    uint32_t initStatus { 0xFFFFFFFFu };
    uint32_t seg[DCN41_NUM_SEGS] { 0u, 0u, 0u, 0u, 0u };
    struct dcn41_dev d {};
    struct dcn41_allow_state allow {};
    const char *tag { "?" };

    // Interrupt source tracking for disable/storm rollback.
    bool srcEnabled { false };
    uint8_t srcKind { 0u };
    uint8_t srcInst { 0u };
    uint64_t enabledAtNs { 0ULL };
    uint64_t entriesAtEnable { 0ULL };
    bool stormTripped { false };

    // Primary framebuffer hardware VUPDATE_NO_LOCK IRQ state.
    bool primaryVblEnabled { false };
    uint8_t primaryVblOtg { 0u };
    bool irqAckRecoveryNeeded { false };
    rdna4vbl::RateStormGuard primaryVblStorm {};

    // Primary framebuffer HPD / HPD_RX IRQ state.
    bool primaryHpdEnabled { false };
    uint8_t primaryHpdPin { 0u };
    uint32_t primaryHpdMask { 0u }; // bitmask of armed HPD pins (bits 0..3)
    bool hpdAckRecoveryNeeded { false };
    rdna4hpd::HpdStormGuard primaryHpdStorm[DCN41_NUM_HPD] {};

    // Interrupt handler statistics.
    uint64_t dceEntries { 0ULL };
    uint64_t dceByKind[DCN41_IRQ_KIND_COUNT] {};
    uint64_t dceVupdate[DCN41_NUM_PIPES] {};
    uint64_t dceVstartup[DCN41_NUM_PIPES] {};
    uint64_t dceUnclassified { 0ULL };
    uint64_t ackFailures { 0ULL };
    uint64_t irqRefusals { 0ULL };
    uint32_t irqRefusalLogs { 0u };
    uint64_t firstEntryNs { 0ULL };
    uint64_t lastEntryNs { 0ULL };
    uint32_t logBudget { 0u };

    // Diagnostic plane flip state.
    bool flipPrepared { false };
    uint64_t origMc { 0ULL };
    uint64_t testMc { 0ULL };
    uint64_t testVramOff { 0ULL };
    uint64_t testBytes { 0ULL };
    uint32_t fbWidth { 0u };
    uint32_t fbHeight { 0u };
    uint32_t fbPitchPx { 0u };
    uint32_t fbPixFmt { 0u };
    uint32_t fbSwMode { 0xFFFFFFFFu };
    uint32_t flipHubp { 0u };
    uint32_t flipOtg { 0u };
    bool flipHeld { false };
    uint32_t heldFrames { 0u };
    uint32_t heldFrameCap { 0u };
    uint64_t flipsIn { 0ULL };
    uint64_t flipsOut { 0ULL };
    uint64_t watchdogRestores { 0ULL };

    // Boot-time OTG timing capture for same-mode verification and restore.
    bool goldenValid { false };
    struct dcn41_otg_timing golden {};
    uint64_t retimings { 0ULL };
    uint64_t retimingStalls { 0ULL };
    uint64_t goldenRestores { 0ULL };
};

// Lock hierarchy: native client lock -> gScan.lock (never reversed).
// Interrupt handlers acquire only gScan.lock and never sleep while holding it.
struct ScanState {
    IOLock *lock { nullptr };
    volatile uint32_t active { 0u };
    bool acquired { false };
    bool restoring { false };
    bool modeChangeRestoring { false };
    bool modeChangeRelease { false };
    bool haveConsole { false };
    bool geomWarned { false };
    bool wantRestore { false };
    const char *wantWhy { nullptr };
    uint64_t consoleMc { 0ULL };
    uint64_t consoleBytes { 0ULL };
    uint32_t width { 0u };
    uint32_t height { 0u };
    uint32_t pitchPx { 0u };
    uint32_t fmt { 0u };
    uint32_t otg { 0u };
    uint32_t hubp { 0u };
    uint32_t ownerSessionId { 0u };
    uint32_t gen { 0u };
    rdna4scan::Table tbl {};
    rdna4scan::FcExt fc {};
    rdna4scan::Storm storm {};
    uint64_t presentSeq { 0ULL };
    uint64_t vupdates { 0ULL };
    uint64_t latchIrq { 0ULL };
    uint64_t latchPoll { 0ULL };
    uint64_t refused { 0ULL };
    uint64_t geomRefused { 0ULL };
    uint64_t wdRestores { 0ULL };
    uint64_t stormTrips { 0ULL };
    uint64_t acquires { 0ULL };
    uint64_t restores { 0ULL };
    uint64_t restoreFailures { 0ULL };
    bool restoreFailed { false };
    volatile uint32_t watchdogAlive { 0u };
    uint64_t firstLatchNs { 0ULL };
    uint64_t lastLatchNs { 0ULL };
    uint64_t lastActivityNs { 0ULL };
    rdna4vrrpace::PacerState vrrPacer {};
    rdna4vrrpace::PresentPlan lastVrrPlan {};
};

extern DcnState gDcnInstances[garnet_inst::kMaxGarnetGpus];
extern rdna4lr_ro gLrInstances[garnet_inst::kMaxGarnetGpus];
extern DcnState &gDcn;
extern ScanState gScan;
extern rdna4lr_ro &gLr;

uint64_t now_ns();
bool dm_latched_on();
bool dcn_display_txn_ok(const char *reason);

uint32_t dcn_rreg(void *ctx, uint32_t regDword);
void dcn_wreg(void *ctx, uint32_t regDword, uint32_t regVal);
void dcn_udelay(void *ctx, uint32_t microsecs);

int lit_otg();
uint32_t otg_reg(uint32_t baseOff, uint32_t pipeIdx);
uint32_t hubp_reg(uint32_t baseOff, uint32_t planeIdx);

IOLock *scan_lock();
void scan_read_geom(ScanGeom *geomOut);
bool scanIrq(const struct dcn41_irq &evt, uint64_t timestampNs, int *ackRcOut);
void recoverVupdateAckUnderTxn(uint32_t pipeIdx, bool verifyPending);

void publishDalClockSnapshot(GarnetDriver *drv);
void dcn_dal_clear_clock_snapshot();
uint32_t dcn_ddc_edid_read(uint32_t lineIdx, uint8_t edidOut[256]);
void dcn_log_dp_preflight(uint32_t pipeIdx, const rdna4dp::Timing &modeTiming, const char *reason);

} // namespace rdna4dcn

#endif // GARNET_DCN_INTERNAL_HPP
