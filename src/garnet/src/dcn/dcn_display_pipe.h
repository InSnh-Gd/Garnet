// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_display_pipe.h: Unified GarnetDisplayPipe flip, VBL sampling, and dynamic
// BPP DML 2.1 planning declarations for DCN 4.01.
#pragma once

#include <stdint.h>

namespace rdna4dcn {

bool vblSampleForOtg(uint32_t otg,
                     uint64_t fallbackPixClkHz,
                     uint64_t *periodNsOut,
                     uint64_t *delayNsOut,
                     uint64_t *nowAbsOut);
void vblInvalidateOtg(uint32_t otg);

struct DispPipeHwInfo {
    bool     ready           { false };
    bool     transitionBusy  { false };
    bool     hdr10Active     { false };
    bool     fp16DmlReady    { false };
    bool     vblArmed        { false };
    uint32_t otg             { 0u };
    uint32_t nHubps          { 0u };
    uint32_t hubps[4]        {};
    uint32_t width           { 0u };
    uint32_t height          { 0u };
    uint32_t pitchPx         { 0u };
    uint32_t fmt             { 0u };
    uint32_t fallbackFmt     { 0u };
    uint32_t sw              { 0u };
    bool     dcc             { false };
    uint64_t scanoutLo       { 0ull };
    uint64_t scanoutHi       { 0ull };
    uint64_t fallbackMc      { 0ull };
    uint64_t fallbackBytes   { 0ull };
    uint32_t fallbackPitchPx { 0u };
    uint64_t currentMc       { 0ull };
};

bool dispQueryPipeHw(uint32_t dispIdx, DispPipeHwInfo *out);
bool dispProgramFlip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                     uint32_t nHubps, uint64_t targetMc, bool isPrimary,
                     uint32_t pitchPx = 0u, bool isRestore = false,
                     uint32_t targetCnvcFmt = 0u, bool swapRb = false,
                     bool hdr10Fp16 = false);
bool dispPollFlipStatus(uint32_t hubp, uint64_t expectedMc,
                        bool *outLatched, uint64_t *outEarliestMc);
bool dispProgramVmidFlip(uint32_t otg, const uint32_t *hubps, uint32_t nHubps,
                         uint64_t targetAddr, uint32_t vmid);
bool dispReadHubpUnderflow(uint32_t hubp, uint32_t *outSticky, bool clearSticky = false);
void dispSetVramFlipOwned(bool owned);
bool dispSamplePrimaryFrameCount(uint32_t *frameCountOut);

// Dynamic 4-BPP <-> 8-BPP (dml2_444_64) DML 2.1 planner & RQ/DLG/TTU/DET transition.
// Must be called strictly outside flipLock, DisplayPipe pipe lock, fFbLock, and display leases.
bool     dispEnsurePipeBppDml(uint32_t dispIdx, uint8_t targetBpp, uint32_t pitchPixels);
uint8_t  dispQueryPipeBppDml(uint32_t dispIdx);
void     dispResetPipeBppDml(uint32_t dispIdx);

} // namespace rdna4dcn
