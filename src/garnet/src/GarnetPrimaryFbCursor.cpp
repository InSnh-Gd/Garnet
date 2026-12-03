// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbCursor.cpp: Hardware cursor VRAM slot lifecycle, ARGB staging
// buffer packing, setCursorImage/setCursorState, and post-modeset/post-DPMS
// cursor reprogramming on fVblOtg.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/IOLib.h>
#include <string.h>

#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/native_s1c.h"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/scanout_pure.h"

bool AMDGarnetPrimaryFramebuffer::initCursorSlot(GarnetDriver *driver) {
    if (!driver || !driver->bringupContext() || !driver->deviceContext() || !fFbLock) return false;
    IOLockLock(fFbLock);
    if (fCursorReady) { IOLockUnlock(fFbLock); return true; }
    IOLockUnlock(fFbLock);

    amdgpu::VRAMAllocation a {};
    if (!amdgpu::n1c_vram_alloc_excl(*driver->bringupContext(),
                                     rdna4cursor::kCursorSlotBytes,
                                     rdna4cursor::kCursorSlotAlign, &a)) {
        return false;
    }
    uint32_t *stage = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    if (!stage) {
        amdgpu::n1c_vram_free_excl(*driver->bringupContext(), a);
        return false;
    }
    bzero(stage, rdna4cursor::kCursorSlotBytes);

    IOLockLock(fFbLock);
    fCursorVram  = a;
    fCursorStage = stage;
    fCursorReady = true;
    IOLockUnlock(fFbLock);
    return true;
}

void AMDGarnetPrimaryFramebuffer::teardownCursorSlot() {
    amdgpu::VRAMAllocation a {};
    uint32_t *stage = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        fCursorVisible = false;
        fCursorReady   = false;
        a = fCursorVram;
        fCursorVram = amdgpu::VRAMAllocation{};
        stage = fCursorStage;
        fCursorStage = nullptr;
        IOLockUnlock(fFbLock);
    }
    if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
    if (a.size != 0ull) {
        if (IOService *svc = garnet_driver_service_retained()) {
            amdgpu::n1c_vram_free_excl(*static_cast<GarnetDriver *>(svc)->bringupContext(), a);
            svc->release();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::programCursorHardwareLocked() {
    if (!fCursorReady || fCursorVram.gpu_va == 0ull) return;
    IOService *svc = garnet_driver_service_retained();
    if (!svc) return;
    GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) { svc->release(); return; }

    const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;

    rdna4_display_fast_txn txn(false, getRegistryEntryID());
    if (txn.ok) {
        struct CursorMmioCtx {
            GarnetDriver *drv;
            uint32_t      seg2;
        } mmioCtx { drv, dmuSeg2 };

        rdna4cursor::CursorHw hw {};
        hw.cookie = &mmioCtx;
        hw.rdSeg2 = [](void *c, uint32_t seg2Off) -> uint32_t {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg2 + seg2Off) : 0xFFFFFFFFu;
        };
        hw.wrSeg2 = [](void *c, uint32_t seg2Off, uint32_t val) -> bool {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            if (!ctx || !ctx->drv) return false;
            ctx->drv->mmioWrite32(ctx->seg2 + seg2Off, val);
            return true;
        };

        const uint32_t optcSrc = drv->mmioRead32(
            dmuSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + pipe * rdna4cursor::kSeg2OtgStride);
        const uint32_t hubp = rdna4scan::resolve_hubp_from_optc_src_sel(
            pipe, optcSrc, rdna4cursor::kCursorMaxPipes);
        if (hubp < rdna4cursor::kCursorMaxPipes) {
            rdna4edidmodes::DetailedTiming curTiming {};
            const uint32_t pixClkKhz = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)
                                           ? static_cast<uint32_t>((curTiming.pixelClockHz + 500ull) / 1000ull)
                                           : 0u;

            rdna4cursor::CursorPlaneConfig cfg {};
            cfg.pipe      = pipe;
            cfg.hubp      = hubp;
            cfg.mcAddr    = fCursorVram.gpu_va;
            cfg.width     = fCursorW ? fCursorW : 64u;
            cfg.height    = fCursorH ? fCursorH : 64u;
            cfg.x         = fCursorX;
            cfg.y         = fCursorY;
            cfg.hotX      = fCursorHotX;
            cfg.hotY      = fCursorHotY;
            cfg.pixClkKhz = pixClkKhz;
            cfg.enabled   = fCursorVisible;

            (void)rdna4cursor::program_cursor_plane(hw, cfg);
        }
    }
    svc->release();
}

void AMDGarnetPrimaryFramebuffer::reprogramCursorAfterModeset() {
    if (!fFbLock) return;
    IOLockLock(fFbLock);
    if (fCursorReady && fCursorVisible) {
        programCursorHardwareLocked();
    }
    IOLockUnlock(fFbLock);
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorImage(void *cursorImage) {
    if (!cursorImage || !fFbLock) return kIOReturnBadArgument;
    IOHardwareCursorDescriptor desc {};
    bzero(&desc, sizeof(desc));
    desc.majorVersion   = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion   = kHardwareCursorDescriptorMinorVersion;
    desc.height         = rdna4cursor::kCursorMaxDim;
    desc.width          = rdna4cursor::kCursorMaxDim;
    desc.bitDepth       = 32u;
    desc.supportedSpecialEncodings = 0u;

    IOHardwareCursorInfo info {};
    bzero(&info, sizeof(info));
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;

    IOLockLock(fFbLock);
    if (!fCursorReady || !fCursorStage) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStage);
    const bool conv = convertCursorImage(cursorImage, &desc, &info);
    if (!conv || info.cursorWidth == 0u || info.cursorHeight == 0u) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }

    fCursorW = info.cursorWidth <= rdna4cursor::kCursorMaxDim ? info.cursorWidth : rdna4cursor::kCursorMaxDim;
    fCursorH = info.cursorHeight <= rdna4cursor::kCursorMaxDim ? info.cursorHeight : rdna4cursor::kCursorMaxDim;

    if (IOService *svc = garnet_driver_service_retained()) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(svc);
        auto *dev = drv->deviceContext();
        auto *bc  = drv->bringupContext();
        if (dev && bc && fCursorVram.gpu_va >= bc->gmc.vram_start) {
            const uint64_t off = fCursorVram.gpu_va - bc->gmc.vram_start;
            if (amdgpu::bar0_range_ok(*dev, off, rdna4cursor::kCursorSlotBytes)) {
                amdgpu::bar0_memcpy_to_vram(*dev, off, fCursorStage, rdna4cursor::kCursorSlotBytes);
                amdgpu::storeFence();
                (void)amdgpu::gmc_hdp_flush(*dev);
            }
        }
        svc->release();
    }
    programCursorHardwareLocked();
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    if (!fFbLock) return kIOReturnNotReady;
    IOLockLock(fFbLock);
    if (!fCursorReady) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }
    fCursorX       = x;
    fCursorY       = y;
    fCursorVisible = visible;
    programCursorHardwareLocked();
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

#endif /* !GARNET_BOOTKC_LATEBIND */
