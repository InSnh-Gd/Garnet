// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>

#include "../GarnetDisplayOps.h"
#include "../GarnetDriver.hpp"
#include "../GarnetDriverInternal.hpp"
#include "../regs.hpp"
#include "../amd/amdgpu_init.h"
#include "../amd/amdgpu_regs.h"
#include "../amd/amdgpu_sdma.h"
#include "../amd/amdgpu_sysmem.h"
#include "../amd/native_disp.h"
#include "../amd/native_display_identity.h"
#include "../amd/sdma_dcc.h"
#include "../amd/sdma_gcr.h"
#include "dcn.hpp"
#include "scanout_copy.h"
#include "scanout_full.h"
#include "scanout_sdma.hpp"
#include "scanout_verify_pure.h"

#define gBringup (garnet_bringup_ctx())

// Geometry and batch limits for SDMA scanout copies.
static constexpr uint32_t kScanPcX = 64u;
static constexpr uint32_t kScanPcY = 96u;
static constexpr uint32_t kScanPcW = 256u;
static constexpr uint32_t kScanPcH = 64u;
static constexpr uint32_t kScanMaxRows = 256u;
static constexpr uint32_t kScanCopyMaxRows = 2160u;
static constexpr uint32_t kScanChunkRows = 200u;
static constexpr uint32_t kScanCopyLogBudget = 12u;
static constexpr uint32_t kScanCopyFailLogBudget = 24u;

// Status codes written to reply word 0 across scanout operations (0 indicates verified completion).
enum : uint32_t {
    kScanStOk = 0u,
    kScanStNoContext = 1u,
    kScanStNoFramebuffer = 2u,
    kScanStGeom = 3u,
    kScanStMcBase = 4u,
    kScanStQueue = 5u,
    kScanStQueueBusy = 6u,
    kScanStAlloc = 7u,
    kScanStSourceCtl = 8u,
    kScanStPreflight = 9u,
    kScanStFence = 10u,
    kScanStReadback = 11u,
    kScanStPlan = 12u,
    kScanStInterlock = 13u,
    kScanStRing = 14u,
    kScanStNoSave = 15u,
    kScanStGcrAlign = 18u,
    kScanStGcrRange = 19u,
    kScanStGcrOverlap = 20u,
    kScanStFlipMode = 21u,
    kScanStFull = 22u,
};

struct RDNA4VerifySource {
    uint64_t off;
    uint32_t stride;
    uint32_t surfW;
    uint32_t srcX;
    uint32_t srcY;
    int tiled;
};

struct RDNA4FullCase {
    uint32_t w;
    uint32_t h;
    uint32_t tileWrong;
    uint32_t tileSampled;
    uint32_t detWrong;
    uint32_t detSampled;
    uint32_t poison;
    uint32_t barMm;
    uint32_t barSampled;
    uint64_t map[4];
    uint32_t nfirst;
    uint32_t fdx[8];
    uint32_t fdy[8];
    uint32_t fgot[8];
    uint32_t fpx[8];
    uint32_t fpy[8];
    uint64_t probeOff;
    uint64_t tiledOff;
    uint64_t destOff;
    uint64_t probeMc;
    uint64_t tiledMc;
    uint64_t destMc;
    uint64_t linBytes;
    uint64_t tilBytes;
    uint64_t tileUs;
    uint64_t detUs;
    uint32_t tileStatus;
    uint32_t detStatus;
    uint32_t tileFence;
    uint32_t detFence;
    uint32_t st;
};

extern IOLock *gScanoutLock;
extern bool gScanoutPcPassed;
extern uint32_t gScanoutPcRuns;
extern uint32_t gScanoutCopies;
extern uint32_t gScanoutRefusals;
extern uint32_t gScanoutLastReason;
extern uint32_t *gScanoutSave;
extern uint32_t gScanoutSaveX;
extern uint32_t gScanoutSaveY;
extern uint32_t gScanoutSaveW;
extern uint32_t gScanoutSaveH;
extern uint32_t gScanoutCopyCalls;
extern uint32_t gScanoutCopyFailLogs;
extern volatile uint32_t gScanoutWrites;

inline uint64_t fm_displayed_off(uint64_t consoleVramOff, uint64_t) {
    return consoleVramOff;
}

void scanout_free_vram(amdgpu::VRAMAllocation &alloc);

uint32_t scanout_geometry(amdgpu::DeviceContext &ctx, RDNA4ScanoutGeom *geomOut);

uint32_t scanout_queue_check(const amdgpu::DeviceContext &ctx,
                             const amdgpu::SDMAInstance &sdma,
                             uint32_t *readPtrOut);

uint32_t scanout_sdma_copies(amdgpu::DeviceContext &ctx,
                             amdgpu::SDMAInstance &sdma,
                             const uint64_t *srcAddrList,
                             const uint64_t *dstAddrList,
                             const uint32_t *lenList,
                             uint32_t opCount,
                             uint32_t fenceToken,
                             uint32_t waitMs,
                             uint64_t *durationUsOut,
                             uint32_t *seenFenceOut);

uint32_t scanout_sdma_copies_chunked(amdgpu::DeviceContext &ctx,
                                     amdgpu::SDMAInstance &sdma,
                                     const uint64_t *srcAddrList,
                                     const uint64_t *dstAddrList,
                                     const uint32_t *lenList,
                                     uint32_t opCount,
                                     uint32_t baseFenceToken,
                                     uint32_t waitMs,
                                     uint64_t *durationUsOut,
                                     uint32_t *seenFenceOut,
                                     uint32_t *chunkCountOut);

uint32_t scanout_sdma_copy_linear_gcr(amdgpu::DeviceContext &ctx,
                                      amdgpu::SDMAInstance &sdma,
                                      uint64_t srcAddr,
                                      uint64_t dstAddr,
                                      uint32_t byteLen,
                                      bool flushGcr,
                                      uint32_t fenceToken,
                                      uint32_t waitMs,
                                      uint64_t *durationUsOut,
                                      uint32_t *seenFenceOut);

uint32_t scanout_sdma_tiled_copy(amdgpu::DeviceContext &ctx,
                                 amdgpu::SDMAInstance &sdma,
                                 const RDNA4ScanoutTiledPlan *plan,
                                 uint64_t tiledAddr,
                                 uint64_t linearAddr,
                                 bool toLinear,
                                 uint32_t fenceToken,
                                 uint32_t waitMs,
                                 uint64_t *durationUsOut,
                                 uint32_t *seenFenceOut,
                                 bool flushGcr = false);

uint32_t scanout_full_case(amdgpu::DeviceContext &ctx,
                           amdgpu::SDMAInstance &sdma,
                           uint32_t widthPx,
                           uint32_t heightPx,
                           uint32_t baseFenceToken,
                           RDNA4FullCase *resultOut,
                           bool uniformFill);

void rdna4_scanout_verify_cells(amdgpu::DeviceContext &ctx,
                                uint64_t fbVramOff,
                                uint32_t dstPosX,
                                uint32_t dstPosY,
                                uint32_t copyW,
                                uint32_t copyH,
                                uint32_t linearPitch,
                                const RDNA4VerifySource &srcInfo);

uint32_t rdna4_scanout_full(uint32_t captureMode, uint64_t *replyWords);
