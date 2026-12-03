// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbCursor.cpp: Hardware cursor VRAM slot lifecycle, ARGB staging
// and premultiplied surface packing, setCursorImage/setCursorState, DPMS
// suspend/resume, and post-modeset reprogramming on fVblOtg.

#include "GarnetPrimaryFramebufferInternal.hpp"

#if !GARNET_BOOTKC_LATEBIND

#include <IOKit/IOLib.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/native_s1c.h"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/scanout_pure.h"

namespace {

uint32_t resolve_cursor_hubp(GarnetDriver *drv, uint32_t dmuSeg2, uint32_t pipe) {
    const uint32_t optcSrc = drv->mmioRead32(
        dmuSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + pipe * rdna4cursor::kSeg2OtgStride);
    return rdna4scan::resolve_hubp_from_optc_src_sel(pipe, optcSrc, rdna4cursor::kCursorMaxPipes);
}

} // namespace

bool AMDGarnetPrimaryFramebuffer::initCursorSlot(GarnetDriver *driver) {
    if (!driver || !driver->bringupContext() || !driver->deviceContext() || !fCursorLock) return false;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return false;

    uint32_t hwCursorArg = 1u;
    if (PE_parse_boot_argn("garnet-hwcursor", &hwCursorArg, sizeof(hwCursorArg)) && hwCursorArg == 0u) {
        RDNA4LOG("primary-fb: hwcursor disabled by boot-arg garnet-hwcursor=0");
        return false;
    }

    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(fCursorLock);
        return true;
    }
    IOLockUnlock(fCursorLock);

    amdgpu::VRAMAllocation a {};
    if (!amdgpu::n1c_vram_alloc_excl(*driver->bringupContext(),
                                     rdna4cursor::kCursorSlotBytes,
                                     rdna4cursor::kCursorSlotAlign, &a)) {
        return false;
    }
    uint32_t *stage = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    uint32_t *packed = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    if (!stage || !packed) {
        if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
        if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
        amdgpu::n1c_vram_free_excl(*driver->bringupContext(), a);
        return false;
    }
    bzero(stage, rdna4cursor::kCursorSlotBytes);
    bzero(packed, rdna4cursor::kCursorSlotBytes);

    bool published = false;
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        fCursorVram   = a;
        fCursorStage  = stage;
        fCursorPacked = packed;
        __atomic_store_n(&fCursorReady, 1u, __ATOMIC_RELEASE);
        published = true;
    }
    IOLockUnlock(fCursorLock);

    if (!published) {
        IOFree(stage, rdna4cursor::kCursorSlotBytes);
        IOFree(packed, rdna4cursor::kCursorSlotBytes);
        amdgpu::n1c_vram_free_excl(*driver->bringupContext(), a);
        return __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u;
    }
    return true;
}

void AMDGarnetPrimaryFramebuffer::teardownCursorSlot() {
    amdgpu::VRAMAllocation a {};
    uint32_t *stage = nullptr;
    uint32_t *packed = nullptr;
    if (fCursorLock) {
        IOLockLock(fCursorLock);
        fCursorVisible = false;
        __atomic_store_n(&fCursorReady, 0u, __ATOMIC_RELEASE);
        a = fCursorVram;
        fCursorVram = amdgpu::VRAMAllocation{};
        stage = fCursorStage;
        fCursorStage = nullptr;
        packed = fCursorPacked;
        fCursorPacked = nullptr;
        IOLockUnlock(fCursorLock);
    }
    if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
    if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
    if (a.size != 0ull) {
        if (GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained())) {
            if (drv->bringupContext()) {
                amdgpu::n1c_vram_free_excl(*drv->bringupContext(), a);
            }
            drv->release();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::disableCursorLocked(GarnetDriver *driver) {
    const bool wasVisible = fCursorVisible;
    fCursorVisible = false;
    if (!wasVisible) return;

    GarnetDriver *drv = driver ? driver : static_cast<GarnetDriver *>(garnet_driver_service_retained());
    const bool ownDrv = (driver == nullptr && drv != nullptr);
    if (!drv) return;
    auto *dev = drv->deviceContext();
    if (dev && dev->rmmio) {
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
            const uint32_t hubp = resolve_cursor_hubp(drv, dmuSeg2, pipe);
            if (hubp < rdna4cursor::kCursorMaxPipes) {
                rdna4cursor::CursorPlaneConfig cfg {};
                cfg.pipe    = pipe;
                cfg.hubp    = hubp;
                cfg.width   = fCursorW ? fCursorW : 64u;
                cfg.height  = fCursorH ? fCursorH : 64u;
                cfg.enabled = false;
                (void)rdna4cursor::move_cursor_plane(hw, cfg, /*visibilityChanged=*/true);
            }
        }
    }
    if (ownDrv) drv->release();
}

void AMDGarnetPrimaryFramebuffer::suspendCursorForDpms(GarnetDriver *driver) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    fDpmsSavedCursorVisible = fCursorVisible;
    fCursorDpmsSuspended = true;
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        disableCursorLocked(driver);
        fCursorNeedsProgram = true;
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::restoreCursorAfterDpms(GarnetDriver *driver) {
    (void)driver;
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    fCursorDpmsSuspended = false;
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        fCursorNeedsProgram = true;
        if (fDpmsSavedCursorVisible && fCursorW > 0u && fCursorH > 0u) {
            fCursorVisible = true;
            (void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
        }
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::markCursorNeedsProgram() {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        fCursorNeedsProgram = true;
    }
    IOLockUnlock(fCursorLock);
}

bool AMDGarnetPrimaryFramebuffer::programCursorHardwareLocked(bool moveOnly, bool visibilityChanged) {
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u || fCursorVram.gpu_va == 0ull) {
        return false;
    }
    if (fCursorW == 0u || fCursorH == 0u) {
        return true;
    }

    GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
    if (!drv) return false;
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) {
        drv->release();
        return false;
    }

    const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;

    bool ok = false;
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

        const uint32_t hubp = resolve_cursor_hubp(drv, dmuSeg2, pipe);
        if (hubp < rdna4cursor::kCursorMaxPipes) {
            rdna4cursor::CursorPlaneConfig cfg {};
            cfg.pipe      = pipe;
            cfg.hubp      = hubp;
            cfg.mcAddr    = fCursorVram.gpu_va;
            cfg.width     = fCursorW;
            cfg.height    = fCursorH;
            cfg.x         = fCursorX;
            cfg.y         = fCursorY;
            // IOFramebuffer::setCursorState() passes hotspot-adjusted top-left coordinates;
            // encode_cursor_position() converts negative top-left into HW CURSOR_HOT_SPOT clipping.
            cfg.hotX      = 0u;
            cfg.hotY      = 0u;
            cfg.pixClkKhz = __atomic_load_n(&fActivePixClkKhz, __ATOMIC_ACQUIRE);
            cfg.enabled   = fCursorVisible;

            if (moveOnly && !fCursorNeedsProgram) {
                ok = rdna4cursor::move_cursor_plane(hw, cfg, visibilityChanged);
            } else {
                ok = rdna4cursor::program_cursor_plane(hw, cfg);
                if (ok) fCursorNeedsProgram = false;
            }
        }
    }
    drv->release();
    return ok;
}

void AMDGarnetPrimaryFramebuffer::reprogramCursorAfterModeset() {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u &&
        !fCursorDpmsSuspended && fCursorVisible && fCursorW > 0u && fCursorH > 0u) {
        fCursorNeedsProgram = true;
        (void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
    }
    IOLockUnlock(fCursorLock);
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorImage(void *cursorImage) {
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fCursorLock) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        !fCursorStage || !fCursorPacked) {
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    if (!cursorImage) {
        disableCursorLocked(drv);
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    // Zero staging buffer before convertCursorImage so trailing pixels stay transparent.
    bzero(fCursorStage, rdna4cursor::kCursorSlotBytes);

    IOHardwareCursorDescriptor desc {};
    bzero(&desc, sizeof(desc));
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.height       = rdna4cursor::kCursorMaxDim;
    desc.width        = rdna4cursor::kCursorMaxDim;
    desc.bitDepth     = kIO32ARGBPixelFormat;

    IOHardwareCursorInfo info {};
    bzero(&info, sizeof(info));
    info.majorVersion       = kHardwareCursorInfoMajorVersion;
    info.minorVersion       = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStage);

    const bool conv = convertCursorImage(cursorImage, &desc, &info);
    if (!conv || info.cursorWidth == 0u || info.cursorHeight == 0u ||
        info.cursorWidth > rdna4cursor::kCursorMaxDim ||
        info.cursorHeight > rdna4cursor::kCursorMaxDim) {
        disableCursorLocked(drv);
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    // Premultiply ARGB alpha and re-stride rows to DCN 64/128-px HW pitch into fCursorPacked.
    rdna4cursor::pack_cursor_surface(fCursorStage, info.cursorWidth, info.cursorHeight, fCursorPacked);

    fCursorW            = info.cursorWidth;
    fCursorH            = info.cursorHeight;
    fCursorHotX         = info.cursorHotSpotX;
    fCursorHotY         = info.cursorHotSpotY;
    fCursorNeedsProgram = true;

    if (drv) {
        auto *dev = drv->deviceContext();
        auto *bc  = drv->bringupContext();
        if (dev && bc && fCursorVram.gpu_va >= bc->gmc.vram_start) {
            const uint64_t off = fCursorVram.gpu_va - bc->gmc.vram_start;
            if (amdgpu::bar0_range_ok(*dev, off, rdna4cursor::kCursorSlotBytes)) {
                amdgpu::bar0_memcpy_to_vram(*dev, off, fCursorPacked, rdna4cursor::kCursorSlotBytes);
                amdgpu::storeFence();
                (void)amdgpu::gmc_hdp_flush(*dev);
            }
        }
    }

    bool ok = true;
    const bool dpmsBlanked = fCursorDpmsSuspended ||
                             (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    if (fCursorVisible && !dpmsBlanked) {
        ok = programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/false);
    }

    const bool curVis = fCursorVisible && !dpmsBlanked;
    const uint32_t curW = fCursorW;
    const uint32_t curH = fCursorH;
    IOLockUnlock(fCursorLock);

    checkSubvpCursorEligibility(drv, curVis, curW, curH);
    if (drv) drv->release();
    return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fCursorLock) {
        return kIOReturnUnsupported;
    }

    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(fCursorLock);
        return kIOReturnUnsupported;
    }

    const bool visibilityChanged = (visible != fCursorVisible);
    const bool posChanged = (x != fCursorX || y != fCursorY);
    fCursorX = x;
    fCursorY = y;

    if (fCursorDpmsSuspended || __atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u) {
        fDpmsSavedCursorVisible = visible;
        fCursorNeedsProgram = true;
        IOLockUnlock(fCursorLock);
        return kIOReturnSuccess;
    }

    fCursorVisible = visible;
    if (fCursorW == 0u || fCursorH == 0u ||
        (!visibilityChanged && !fCursorNeedsProgram && (!visible || !posChanged))) {
        IOLockUnlock(fCursorLock);
        return kIOReturnSuccess;
    }

    // Use lightweight move_cursor_plane on pointer motion; full program only when image/mode changed.
    const bool ok = programCursorHardwareLocked(/*moveOnly=*/!fCursorNeedsProgram, visibilityChanged);
    const bool curVis = fCursorVisible;
    const uint32_t curW = fCursorW;
    const uint32_t curH = fCursorH;
    IOLockUnlock(fCursorLock);

    if (visibilityChanged) {
        GarnetDriver *drv = static_cast<GarnetDriver *>(garnet_driver_service_retained());
        checkSubvpCursorEligibility(drv, curVis, curW, curH);
        if (drv) drv->release();
    }
    return ok ? kIOReturnSuccess : kIOReturnError;
}

#endif /* !GARNET_BOOTKC_LATEBIND */
