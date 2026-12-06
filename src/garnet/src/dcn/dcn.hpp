// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_HPP
#define GARNET_DCN_HPP

#include <stdint.h>
#include "dp_binding.h"

class GarnetDriver;
struct dcn41_dmub_cmd;
struct rdna4_sf_dcn;
struct rdna4n_mode_result;
struct rdna4n_scan_query;
struct rdna4n_scan_status;

namespace amdgpu {
struct BringupContext;
}

namespace rdna4dal {
struct ClockSnapshot;
}

namespace rdna4dp {
struct AuxReader;
struct Bandwidth;
struct Snapshot;
struct Timing;
}

namespace rdna4dcn {

// Initialization, per-GPU teardown, and read-only raster attachment.
void attach(GarnetDriver *drv);
void detach(GarnetDriver *drv);
uint32_t bind(GarnetDriver *drv);
bool ihEntry(uint32_t clientId, uint32_t srcId, uint32_t srcData0);
bool ihEntryForGpu(uint32_t gpuIdx, uint32_t clientId, uint32_t srcId, uint32_t srcData0);

uint32_t liveRaster(uint32_t *hActiveOut,
                    uint32_t *vActiveOut,
                    uint32_t *hTotalOut,
                    uint32_t *vTotalOut,
                    uint32_t *hFrontOut,
                    uint32_t *hSyncOut,
                    uint32_t *vFrontOut,
                    uint32_t *vSyncOut,
                    uint64_t *pixelClkHzOut);
uint32_t roScanSurface(rdna4_sf_dcn *surfaceOut);

// DisplayPort topology snapshot and link bandwidth preflight.
uint32_t dpBoundSnapshot(uint32_t dpInst,
                         uint32_t digInst,
                         uint32_t otgInst,
                         rdna4_bound_snapshot *snapOut,
                         uint64_t deadlineUs);
uint32_t dpConnectorSnapshot(uint32_t connectorIdx,
                             rdna4_dpcd_snapshot *snapOut,
                             uint64_t deadlineUs);
uint32_t dpSnapshot(uint32_t observedOtg,
                    rdna4dp::Snapshot *snapOut,
                    const rdna4dp::AuxReader *auxReader = nullptr);
uint32_t dpPreflight(uint32_t observedOtg,
                     const rdna4dp::Timing *modeTiming,
                     rdna4dp::Snapshot *srcSnapOut,
                     rdna4dp::Bandwidth *bwOut,
                     const rdna4dp::AuxReader *auxReader = nullptr);

// Diagnostic control verbs (allowlist-enforced).
uint32_t state(uint64_t verbArg, uint64_t *replyOut, unsigned replyCap);
uint32_t vbl(uint64_t verbArg, uint64_t *replyOut, unsigned replyCap);
uint32_t flip(uint64_t verbArg, uint64_t *replyOut, unsigned replyCap);
uint32_t mode(uint64_t verbArg, uint64_t *replyOut, unsigned replyCap);

// Primary framebuffer VBLANK and HPD interrupt controls.
bool primaryVblIrqSet(GarnetDriver *drv, uint32_t pipeIdx, bool enable);
bool primaryVblIrqActive();
void primaryVblRecoverAckIfNeeded(uint32_t pipeIdx);
void primaryVblShutdown();
bool vupdateHealNeeded();
uint32_t healLatchedVupdateBeforeRelease();

bool primaryHpdIrqSet(GarnetDriver *drv, uint32_t hpdPin, bool enable);
void primaryHpdRecoverAck(uint32_t hpdPin);
void primaryHpdShutdown();

// DAL DMUB firmware handoff, FAMS2 routing, and clock snapshot bridge.
void handoffDalDmub(GarnetDriver *drv);
void dmubHandoffSuspend();
void dmubHandoffShutdown();
bool dcn_dal_dmub_active();
bool dcn_dal_dmub_faulted();
uint8_t dcn_dal_dmub_fams2_ver();
void dcn_dal_dmub_note_fams2_armed(bool isArmed);
void dcn_fams2_set_flip_route(bool isActive, uint32_t primaryPipe, uint32_t phantomPipe);
uint32_t dcn_fams2_flip_route();
bool dcn_dal_clock_snapshot(rdna4dal::ClockSnapshot *snapOut);
bool dcn_dal_refresh_clock_snapshot(GarnetDriver *drv, rdna4dal::ClockSnapshot *snapOut);
int dcn_dal_dmub_submit_batch(const struct dcn41_dmub_cmd *cmdList,
                              uint32_t cmdCount,
                              uint32_t waitUs,
                              struct dcn41_dmub_cmd *replyOut = nullptr);

// Bound HUBP0 flip-mode and OTG0 CRC helpers.
uint32_t fmArmed();
uint32_t fmTestFlipHeld();
int fmHubpGeom(uint32_t *vpWidth, uint32_t *vpHeight, uint32_t *pitchPixels, uint32_t *pixFmt, uint32_t *tilingMode);
int fmReadFront(uint32_t *pendingOut, uint64_t *earliestMcOut);
int fmReadPrimary(uint64_t *primaryMcOut);
int fmFlip(uint64_t targetMc, const char *auditTag);
int fmSetExact(uint64_t addrA, uint64_t addrB, uint32_t addrCount);
int fmFrameCount(uint32_t *frameOut);
uint64_t fmAllowCounts(uint64_t *refusedCountOut);
int fmCrcBegin();
int fmCrcRead(uint32_t waitFrames, uint32_t *rgOut, uint32_t *bOut);
void fmCrcEnd();

// Native scanout session lifecycle and surface presentation.
uint32_t scanQuery(struct rdna4n_scan_query *queryOut);
uint32_t scanAcquire(uint64_t replyOut[2], uint32_t sessionId);
uint32_t scanRegister(bool hostVisible,
                      uint64_t boMcAddr,
                      uint64_t boByteSize,
                      uint64_t byteOffset,
                      uint32_t pitchBytes,
                      uint32_t widthPx,
                      uint32_t heightPx,
                      uint32_t pixelFormat,
                      uint64_t replyOut[2],
                      bool hasDcc,
                      uint32_t sessionId = 0u);
uint32_t scanPresent(uint64_t slotIdx, uint64_t presentFlags, uint64_t replyOut[3], uint32_t sessionId = 0u);
uint32_t scanPresentAt(uint64_t slotIdx,
                       uint64_t presentFlags,
                       uint64_t targetPresentNs,
                       uint64_t replyOut[3],
                       uint32_t sessionId = 0u);
void vrrPacingConfigure(uint32_t otg,
                        uint32_t minHz,
                        uint32_t maxHz,
                        uint32_t vTotalMin,
                        uint32_t vTotalMax,
                        uint32_t nominalVTotal,
                        uint64_t pixelClockHz,
                        uint64_t hTotal);
void vrrPacingDisable();
void vrrPacingObserveVbl(uint32_t otg, uint64_t nowNs);
uint32_t scanStatus(struct rdna4n_scan_status *statusOut);
uint32_t scanRelease(const char *reason, uint64_t replyOut[2], uint32_t sessionId = 0u);
uint32_t scanBoGone(uint32_t pinBitmask, uint32_t pinGen, bool forceFullRestore, uint64_t *replyOut);
void scanShutdown();
bool modeTrialBusy();
uint32_t scanGeneration();
bool scanActive();
uint32_t planeFormatForOtg(uint32_t otg);
uint32_t primaryPlaneFormat();
void displayTransitionBegin();
void displayTransitionEnd();
bool displayTransitionBusy();

struct ScopedDisplayTransition {
    bool active { false };
    ScopedDisplayTransition() {
        displayTransitionBegin();
        active = true;
    }
    void release() {
        if (active) {
            displayTransitionEnd();
            active = false;
        }
    }
    ~ScopedDisplayTransition() { release(); }
    ScopedDisplayTransition(const ScopedDisplayTransition &) = delete;
    ScopedDisplayTransition &operator=(const ScopedDisplayTransition &) = delete;
};

bool vblSample(uint64_t *periodNsOut, uint64_t *delayNsOut, uint64_t *nowAbsOut);
void scanEscape(const char *reason);
void scanEscapeModeChange(const char *reason);
void scanLogState();

// Read-only telemetry and DMUB command verbs.
uint32_t ddcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubRing(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t scdcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dispCensus(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t region4Read(uint64_t arg, uint64_t *out, unsigned outCount);

bool dmubCmdLatchedOn();
uint32_t dmubSend(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubMode(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t dmubCtx(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);

// Allowlist-audited hardware helpers for primary framebuffer and multi-display bringup.
uint32_t readSeg(uint32_t segIdx, uint32_t dwordOff);
bool writeSegAllowlisted(uint32_t segIdx, uint32_t dwordOff, uint32_t value, const char *auditTag);
bool writeAzaliaSeg2(uint32_t seg2Off, uint32_t value);
bool dmubSubmitRaw(GarnetDriver *drv, const uint32_t cmdWords[16]);
bool ddcEdidRead(GarnetDriver *drv, uint32_t lineIdx, uint8_t edidBuf[256]);
bool scdcProbeLine(GarnetDriver *drv, uint32_t lineIdx, uint8_t *sinkVerOut);

bool dualDisplayLatchedOn();
void autoBringupSecondary(GarnetDriver *drv);
void autoSecondaryOnHpd(GarnetDriver *drv, uint32_t hpdPin, bool senseActive);
void autoSecondarySuspendForS3(GarnetDriver *drv);
void autoSecondaryResumeFromS3(GarnetDriver *drv);
bool autoSecondaryIsActive();
void autoSecondaryShutdown();

} // namespace rdna4dcn

#endif // GARNET_DCN_HPP
