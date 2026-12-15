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
#include "dcn_display_pipe_pure.h"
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

// DCN 4.1 instance-0 register offsets within BASE_IDX 2 (DMU seg2).
enum : uint32_t {
    kOffSurfConfig   = 0x05e5,
    kOffTilingConfig = 0x05e7,
    kOffViewportDim  = 0x05eb,
    kOffSurfPitch    = 0x0607,
    kOffSurfControl  = 0x0612u,
    kOffFlipControl  = 0x0613u,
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
    // Per-OTG bitmask (bits 0..3) of pipes needing deferred VUPDATE_NO_LOCK ACK recovery.
    volatile uint32_t irqAckRecoveryMask { 0u };
    rdna4vbl::RateStormGuard primaryVblStorm {};

    // Secondary display nub hardware VUPDATE_NO_LOCK IRQ state (bitmask by OTG 0..3).
    volatile uint32_t secondaryVblMask { 0u };
    rdna4vbl::RateStormGuard secondaryVblStorm[DCN41_NUM_PIPES] {};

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

    // Boot-time OTG timing capture.
    bool goldenValid { false };
    struct dcn41_otg_timing golden {};
};

extern DcnState gDcnInstances[garnet_inst::kMaxGarnetGpus];
extern rdna4lr_ro gLrInstances[garnet_inst::kMaxGarnetGpus];
extern DcnState &gDcn;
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

bool recoverVupdateAckUnderTxn(uint32_t pipeIdx, bool verifyPending);
void dispatchHealedVblMask(uint32_t otgMask);

void publishDalClockSnapshot(GarnetDriver *drv);
void dcn_dal_clear_clock_snapshot();
uint32_t dcn_ddc_edid_read_blocks(uint32_t lineIdx, uint8_t *edidOut, size_t maxBlocks,
                                  size_t *outLen, bool *outSegNack = nullptr);
uint32_t dcn_ddc_edid_read(uint32_t lineIdx, uint8_t edidOut[256]);

} // namespace rdna4dcn

#endif // GARNET_DCN_INTERNAL_HPP
