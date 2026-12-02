//
//  dcn.hpp — the kext's seam onto the DCN 4.1 display layer (src/dcn41).
//
//  Everything here is display-only and read-mostly. The ONE thing that can write a
//  register is dcn41's own wreg callback, which this file implements, and that callback
//  refuses anything the write allowlist (src/dcn41/dcn41_allow.h) does not permit.
//
#ifndef RDNA4Dcn_hpp
#define RDNA4Dcn_hpp

#include <stdint.h>
#include "dp_binding.h"

class GarnetDriver;
namespace amdgpu { struct BringupContext; }   // 0.0.635: disp2's plane op
struct rdna4_sf_dcn;   // build 0.0.542: dcn/scanout_full.h
struct rdna4n_scan_query;    // build 0.0.603: GarnetNativeABI.h
struct rdna4n_scan_status;
struct rdna4n_mode_result;   // build 0.0.605: GarnetNativeABI.h
struct dcn41_dmub_cmd;
namespace rdna4dal { struct ClockSnapshot; }
namespace rdna4dp { struct Snapshot; struct Timing; struct Bandwidth; struct AuxReader; }

namespace rdna4dcn {

// Read-only DIO stream -> DIG FE -> OTG and BE routing snapshot (dp_link.h).
// consoleOtg is the caller's observed console OTG, never a DP instance number.
// Returns 1 for a coherent route, 0 with an explicit status/unknown fields otherwise.
// Optional reader must satisfy dp_dpcd.h's pinned/serialized lease contract.
// Default queries the same-PCI FB with the observed OTG/FE/BE route. Only a
// verified direct encoder/HPD/AUX binding can supply console rate/coding.
// Kernel-only, synchronous, bounded; no user pointer or raw AUX command interface.
uint32_t dpBoundSnapshot(uint32_t dp, uint32_t dig, uint32_t otg, rdna4_bound_snapshot *out, uint64_t deadlineUs);
uint32_t dpConnectorSnapshot(uint32_t connector, rdna4_dpcd_snapshot *out, uint64_t deadlineUs);
uint32_t dpSnapshot(uint32_t consoleOtg, rdna4dp::Snapshot *out, const rdna4dp::AuxReader *reader = nullptr);
// Caller supplies the exact target timing, including its pixel clock, from its EDID.
// Always fills the bandwidth decision; a payload fit grants no write permission.
uint32_t dpPreflight(uint32_t consoleOtg, const rdna4dp::Timing *target,
                     rdna4dp::Snapshot *source, rdna4dp::Bandwidth *bandwidth, const rdna4dp::AuxReader *reader = nullptr);

// Bind to the bring-up service and arm the display layer: reads the DMU segment bases
// out of the card's own IP discovery table, arms the write allowlist against them, and
// initialises the dcn41 device. Idempotent; returns 0 on success, non-zero status
// otherwise. No register is written.
uint32_t bind(GarnetDriver *owner);

// `accel dcnstate` — read-only. Reports the allowlist counters, the allowlist's own
// on-hardware self-test, which OTG is lit, and the DCN interrupt counters.
uint32_t state(uint64_t arg, uint64_t *out, unsigned outCount);

// `accel dcnvbl <n>` — T2-VBL. 0 disable everything we enabled, 1 enable
// VUPDATE_NO_LOCK on the lit OTG, 2 enable VSTARTUP on the lit OTG. The only writes are
// the source's own enable/ack bits, and both are inside the allowlist.
uint32_t vbl(uint64_t arg, uint64_t *out, unsigned outCount);

// Stage 3A: primary framebuffer hardware VBLANK (DCN41_IRQ_VUPDATE_NO_LOCK, matching Linux amdgpu_dm),
// refcounted cleanly alongside `rdna4scan` and guarded by a 1000/s rate storm guard.
bool primaryVblIrqSet(GarnetDriver *owner, uint32_t otg, bool enable);
bool primaryVblIrqActive();
void primaryVblRecoverAckIfNeeded(uint32_t otg);
void primaryVblShutdown();
bool vupdateHealNeeded();
uint32_t healLatchedVupdateBeforeRelease();

// Primary framebuffer DisplayPort HPD / HPD_RX IRQ control, rate-storm guarded.
bool primaryHpdIrqSet(GarnetDriver *owner, uint32_t hpd, bool enable);
void primaryHpdRecoverAck(uint32_t hpd);
void primaryHpdShutdown();

// `accel dcnflip <n>` — T3-FLIP. 0 restore the console plane unconditionally (the escape hatch,
// idempotent, safe at any time), 1 the minimal machine-verified flip (one frame, CRC witness,
// immediate flip back), 2 the same but holding the test pattern ~5 s for the user to see. The
// geometry comes from the HUBP's own viewport/pitch/format registers, never from a constant; the
// buffer is inside the frame-buffer window the hardware reports; and the restore runs on EVERY
// path, including the interrupt watchdog described in the .cpp.
uint32_t flip(uint64_t arg, uint64_t *out, unsigned outCount);

// `accel dcnmode <n>` — the first mode-set: a SAME-MODE RE-TIMING of the lit output.
//   0        read-only: capture and decode the OTG timing set, and restore the boot-time capture if
//            the live registers have drifted from it. THE EMERGENCY COMMAND.
//   1        capture, write the identical values back, re-capture, require every dword to match.
//   2..30    the same with that many seconds of dwell, with a frame-counter stall watchdog.
// Nothing is computed, so nothing can be computed wrongly: the values written are the values read.
uint32_t mode(uint64_t arg, uint64_t *out, unsigned outCount);

// Called from GarnetDriver::handleInterrupt for EVERY drained IH entry. Returns true if
// the entry was a DCE (display) one and has been classified, acknowledged and counted, in
// which case the caller must not also count it as irqOther.
bool ihEntry(uint32_t clientId, uint32_t srcId, uint32_t srcData0);

// build 0.0.514 B2: the LIT OTG's raster, READ-ONLY (0.0.515: through attach()'s read-only device, never bind's) (OTG_CONTROL master enable, OTG_H/V_BLANK_START_END,
// OTG_H/V_TOTAL - no register written), with its pixel clock and porches taken from the sink's EDID row that has the SAME active
// size and totals (src/dcn41/dcn41_modes.h). 1 = a lit OTG was read AND an EDID row matched; 0 = unknown (the caller falls back).
uint32_t liveRaster(uint32_t *hAct, uint32_t *vAct, uint32_t *hTot, uint32_t *vTot, uint32_t *hFront, uint32_t *hSync,
                    uint32_t *vFront, uint32_t *vSync, uint64_t *pixelClockHz);

// build 0.0.515: build the READ-ONLY raster device liveRaster reads through (liveraster.h),
// once, from the device context and the IP-discovery DMU bases. No register is read or written here, and nothing is armed:
// liveRaster no longer depends on bind() (DCN verbs 74-77). Called from GarnetDriver::start, before any hook can call
// liveRaster. Idempotent.
void attach(GarnetDriver *owner);

// Opt-in (garnet-dmcub-fw=1) one-way fail-closed VBIOS -> DAL DMUB handoff and post-handoff CW4 ring seam.
// Default off (boot-arg absent or != 1) performs zero hardware accesses and leaves VBIOS DMUB untouched.
void handoffDalDmub(GarnetDriver *owner);
void dmubHandoffSuspend();
void dmubHandoffShutdown();
bool dcn_dal_dmub_active();
bool dcn_dal_dmub_faulted();
uint8_t dcn_dal_dmub_fams2_ver();
void dcn_dal_dmub_note_fams2_armed(bool armed);
void dcn_fams2_set_flip_route(bool active, uint32_t mainPipe, uint32_t phantomPipe);
uint32_t dcn_fams2_flip_route();
bool dcn_dal_clock_snapshot(rdna4dal::ClockSnapshot *out);
bool dcn_dal_refresh_clock_snapshot(GarnetDriver *owner, rdna4dal::ClockSnapshot *out);
int dcn_dal_dmub_submit_batch(const struct dcn41_dmub_cmd *cmds, uint32_t count,
                              uint32_t timeout_us, struct dcn41_dmub_cmd *reply_out = nullptr);

// build 0.0.518: flip mode's HUBP0 access, all through the BOUND device (bind() must have
// succeeded; every function answers DCN41_E_UNINIT otherwise). fmHubpGeom reads HUBP0's viewport, pitch, format and SW_MODE
// (refuses unless OTG0 is the lit OTG); fmReadFront = dcn41_hubp_is_flip_pending(0); fmReadPrimary = the programmed address;
// fmFlip = dcn41_hubp_program_flip(0, mc, vmid 0, tmz 0, immediate false) under `tag`; fmSetExact restricts flips to {a, b}
// (n 2) or lifts the restriction (n 0); fmFrameCount = OTG0's frame counter; fmTestFlipHeld = dcnflip's pattern is on screen.
uint32_t fmArmed();
uint32_t fmTestFlipHeld();
int fmHubpGeom(uint32_t *vpW, uint32_t *vpH, uint32_t *pitchPx, uint32_t *fmt, uint32_t *swMode);
int fmReadFront(uint32_t *pending, uint64_t *earliest);
int fmReadPrimary(uint64_t *mc);
int fmFlip(uint64_t mc, const char *tag);
int fmSetExact(uint64_t a, uint64_t b, uint32_t n);
int fmFrameCount(uint32_t *fc);
uint64_t fmAllowCounts(uint64_t *refused);
// build 0.0.519: the A/B test's witness, dcnflip's own OTG CRC on OTG0 (refused unless
// OTG0 is the lit OTG): fmCrcBegin enables it over the active raster (crc_enable, the same writes dcnflip makes) and waits 3
// frames; fmCrcRead waits `frames` frames (bounded, wait_frames) then reads CRC0 R/G and B; fmCrcEnd disables it (crc_disable).
int fmCrcBegin();
int fmCrcRead(uint32_t frames, uint32_t *rg, uint32_t *b);
void fmCrcEnd();

// build 0.0.542 (dcn/scanout_full.h, `accel scanout full`): what HUBP0 is scanning out, through the READ-ONLY device attach()
// built at start() (liveraster.h rdna4lr_scan_surface; no register is written, no bind() needed). 1 = every read made.
uint32_t roScanSurface(rdna4_sf_dcn *s);

// build 0.0.603 (native S2a; contract: ABI 1.1 scanout contract).
// The native scanout path behind the RDNA4N selectors 9..14. All of it needs bind() to have succeeded and a NATIVE boot (Acquire checks the
// S1b gate), and none of it runs unless a native client calls it. Return values are IOReturn codes (rdna4scan::k*); 0 = success.
//   LOCK ORDER: the native client's lock (gCliLock) is taken BEFORE the scanout lock, never after; the interrupt handler takes only the
//   scanout lock; nothing sleeps under it.
uint32_t scanQuery(struct rdna4n_scan_query *o);                       // read-only, valid before Acquire
uint32_t scanAcquire(uint64_t out[2], uint32_t sess);                // out: [0] console MC, [1] extended OTG frame count. sess = the native session (n1c_session_seq; 0 = none): only a row-120 HOLD (ABI 1.7) lets a session Acquire while the mode trial is busy
uint32_t scanRegister(bool boVis, uint64_t boMc, uint64_t boSize, uint64_t offset, uint32_t pitchBytes, uint32_t width, uint32_t height,
                      uint32_t format, uint64_t out[2], bool boDcc); // out: [0] slot id, [1] slot MC; every bound is checked before any state changes
uint32_t scanPresent(uint64_t slot, uint64_t flags, uint64_t out[3]); // out: [0] present id, [1] target frame, [2] VUPDATE count at program
uint32_t scanStatus(struct rdna4n_scan_status *o);
// THE console restore (one function): programs the console, waits for the latch by polling, verifies, tears the state down. Idempotent.
// out (may be null): [0] verified 1/0, [1] HUBP0's programmed address after.
uint32_t scanRelease(const char *why, uint64_t out[2]);
// A BO hosting scanout slots is going away (BoFree, the HUNG leak, the close of the session): rdna4scan::unpin_plan decides; alwaysFull (leak /
// close) or any slot that is shown or pending restores the console FIRST. Returns 0 = nothing to do or slots just dropped; 1 = the console was
// restored and VERIFIED; 2 = the restore did NOT verify (now or earlier this acquisition): the caller must LEAK the BO, never free it.
// pinGen: the scanGeneration() the pins were recorded under; a stale pin is a no-op. out (may be null) receives [verified, plane] when a restore ran.
uint32_t scanBoGone(uint32_t pinMask, uint32_t pinGen, bool alwaysFull, uint64_t *out);
// Kext stop: the restore, then wait without a timeout for every DCN watchdog/hold thread to quiesce
// (the per-thread 2 s polls are diagnostics only). Call BEFORE the registers are unmapped; a wedged
// thread keeps the mapping alive instead of allowing a post-unmap access.
void scanShutdown();
// Legacy modetrial busy query (always false after Task 3.1 retirement; kept for SMU DAL caller).
bool modeTrialBusy();
uint32_t scanGeneration();
uint32_t ddcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t scdcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubRing(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dispCensus(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t region4Read(uint64_t arg, uint64_t *out, unsigned outCount);
bool dmubCmdLatchedOn();
uint32_t dmubSend(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubMode(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubCtx(uint64_t arg, uint64_t *out, unsigned outCount);

// Primary framebuffer hardware-access helpers (allowlist-audited, display-lease-guarded).
uint32_t readSeg(uint32_t segIdx, uint32_t off);
bool     writeSegAllowlisted(uint32_t segIdx, uint32_t off, uint32_t val, const char *tag);
bool     writeAzaliaSeg2(uint32_t seg2Off, uint32_t val);
bool     dmubSubmitRaw(GarnetDriver *owner, const uint32_t cmdDwords[16]);
bool     ddcEdidRead(GarnetDriver *owner, uint32_t ddcLine, uint8_t out[256]);
bool     scdcProbeLine(GarnetDriver *owner, uint32_t ddcLine, uint8_t *sinkVersionOut);
bool dualDisplayLatchedOn();
void autoBringupSecondary(GarnetDriver *owner);
void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh);
void autoSecondarySuspendForS3(GarnetDriver *owner);
void autoSecondaryResumeFromS3(GarnetDriver *owner);
bool autoSecondaryIsActive();
void autoSecondaryShutdown();
bool scanActive();
bool vblSample(uint64_t *periodNs, uint64_t *delayNs, uint64_t *nowAbs);
void scanEscape(const char *why);
void scanEscapeModeChange(const char *why);
void scanLogState();

}  // namespace rdna4dcn

#endif /* RDNA4Dcn_hpp */
