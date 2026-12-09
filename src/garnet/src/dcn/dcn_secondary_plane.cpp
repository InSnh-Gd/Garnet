// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_secondary_plane.cpp: Kernel secondary display scanout plane allocator,
// allowlist-enforced bringup/rollback driver, and BAR0 write helper.
#include "dcn_secondary_plane.h"
#include "dcn_internal.hpp"
#include "dcn41_hdmi_auto_pure.h"

namespace rdna4dcn {
namespace {

struct PlaneSlot {
	SecondaryPlaneInfo     info {};
	GarnetDriver          *owner { nullptr };
	amdgpu::VRAMAllocation allocA {};
	amdgpu::VRAMAllocation allocB {};
	bool                   hasAllocA { false };
	bool                   hasAllocB { false };
};

IOLock *gSecPlaneLock = nullptr;
PlaneSlot gSecSlots[GARNET_DISP_INDEX_MAX] {};

void ensure_sec_lock() {
	if (gSecPlaneLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gSecPlaneLock)) IOLockFree(l);
}

bool sec_hw_ready() {
	return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && gDcn.dev != nullptr;
}

uint32_t sec_rd_seg(void *, uint32_t segIdx, uint32_t off) {
	if (!sec_hw_ready() || segIdx >= DCN41_NUM_SEGS || rdna4secplane::is_hazard_seg(segIdx, off)) {
		return 0xFFFFFFFFu;
	}
	const uint32_t absDw = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absDw == DCN41_BAD_OFFSET) return 0xFFFFFFFFu;
	return dcn_rreg(&gDcn, absDw);
}

bool sec_wr_seg(void *, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!sec_hw_ready() || segIdx >= DCN41_NUM_SEGS || rdna4secplane::is_hazard_seg(segIdx, off)) {
		return false;
	}
	if (!dcn_display_txn_ok("secondary plane register write")) return false;
	const uint32_t absDw = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absDw == DCN41_BAD_OFFSET) return false;
	if (!dcn41_allow_write(&gDcn.allow, absDw, val, "secplane")) {
		RDNA4LOG("secplane: blocked write seg%u+%#x (abs %#010x) = %#010x",
		         segIdx, off, absDw, val);
		return false;
	}
	amdgpu::WREG32(*gDcn.dev, absDw, val);
	return true;
}

void sec_delay_us(void *, uint32_t us) {
	if (us >= 1000u) IOSleep(us / 1000u);
	const uint32_t rem = us % 1000u;
	if (rem > 0u) dcn_udelay(nullptr, rem);
}

rdna4secplane::PlaneHw make_hw() {
	rdna4secplane::PlaneHw hw {};
	hw.cookie = nullptr;
	hw.rdSeg = sec_rd_seg;
	hw.wrSeg = sec_wr_seg;
	hw.delayUs = sec_delay_us;
	return hw;
}

void zero_vram_bar0(GarnetDriver *owner, uint64_t vramOff, uint64_t bytes) {
	if (!owner || bytes == 0ULL) return;
	uint8_t zeros[1024] {};
	uint64_t done = 0ULL;
	while (done < bytes) {
		const uint64_t rem = bytes - done;
		const size_t chunk = (rem > sizeof(zeros)) ? sizeof(zeros) : static_cast<size_t>(rem);
		if (!owner->vramWrite(vramOff + done, zeros, chunk)) break;
		done += chunk;
	}
}

void read_primary_surface_span(uint32_t primaryPipe, uint64_t *mcOut, uint64_t *bytesOut) {
	*mcOut = 0ULL;
	*bytesOut = 0ULL;
	if (!sec_hw_ready() || primaryPipe >= rdna4secplane::kNumPipes) return;
	const uint32_t hb = primaryPipe * rdna4secplane::kSeg2HubpStride;
	const uint32_t lo = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0PriAddrLo + hb);
	const uint32_t hi = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0PriAddrHi + hb);
	const uint32_t vp = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2Hubp0PriVpDim + hb);
	const uint32_t pitch = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0SurfPitch + hb);
	if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu || vp == 0xFFFFFFFFu || pitch == 0xFFFFFFFFu) return;
	const uint64_t mc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | lo;
	const uint32_t h = (vp >> 16) & 0xFFFFu;
	const uint32_t pitchPx = (pitch & 0xFFFFu) + 1u;
	if (mc != 0ULL && h != 0u && pitchPx != 0u) {
		*mcOut = mc;
		*bytesOut = static_cast<uint64_t>(pitchPx) * 4ULL * static_cast<uint64_t>(h);
	}
}

} // namespace

rdna4secplane::Status bringupSecondaryPlane(GarnetDriver *owner,
                                            uint32_t displayIndex,
                                            uint32_t pipe,
                                            uint32_t otg,
                                            uint32_t primaryPipe,
                                            const rdna4edidmodes::DetailedTiming &timing,
                                            uint32_t plannedDetSegs,
                                            SecondaryPlaneInfo *outInfo) {
	if (outInfo) *outInfo = SecondaryPlaneInfo {};
	if (!owner || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX ||
	    !owner->hasVerifiedBar0() || owner->bar0Phys == 0ULL) {
		return rdna4secplane::Status::InvalidArgs;
	}
	amdgpu::BringupContext *ctx = owner->bringupContext();
	if (!ctx || bind(owner) != 0u) {
		return rdna4secplane::Status::InvalidArgs;
	}

	rdna4hdmiauto::OtgTimingWords otgWords {};
	if (!rdna4hdmiauto::otg_timing_from_mode(timing, &otgWords)) {
		return rdna4secplane::Status::InvalidArgs;
	}

	const uint32_t pitchPx = rdna4secplane::aligned_pitch_px(timing.width);
	const uint32_t pitchBytes = pitchPx * 4u;
	const uint64_t rawFrameBytes = static_cast<uint64_t>(pitchBytes) * static_cast<uint64_t>(timing.height);
	const uint64_t allocBytes = (rawFrameBytes + (rdna4secplane::kBufferAlignBytes - 1ULL)) &
	                            ~(rdna4secplane::kBufferAlignBytes - 1ULL);
	if (allocBytes == 0ULL || allocBytes > rdna4secplane::kMaxFrameBytes) {
		return rdna4secplane::Status::InvalidArgs;
	}

	// Tear down any previous plane occupying this display index first.
	(void)teardownSecondaryPlane(owner, displayIndex);

	amdgpu::VRAMAllocation allocA {};
	amdgpu::VRAMAllocation allocB {};
	if (!amdgpu::n1c_vram_alloc_excl(*ctx, allocBytes, rdna4secplane::kBufferAlignBytes, &allocA)) {
		RDNA4LOG("secplane: index=%u VRAM allocA (%llu B) failed",
		         displayIndex, static_cast<unsigned long long>(allocBytes));
		return rdna4secplane::Status::BufferOutsideBar0;
	}
	if (!amdgpu::n1c_vram_alloc_excl(*ctx, allocBytes, rdna4secplane::kBufferAlignBytes, &allocB)) {
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		RDNA4LOG("secplane: index=%u VRAM allocB (%llu B) failed",
		         displayIndex, static_cast<unsigned long long>(allocBytes));
		return rdna4secplane::Status::BufferOutsideBar0;
	}

	const uint64_t vramMc = ctx->gmc.vram_start;
	if (vramMc == 0ULL) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		return rdna4secplane::Status::InvalidArgs;
	}
	uint64_t priMc = 0ULL;
	uint64_t priBytes = 0ULL;
	read_primary_surface_span(primaryPipe, &priMc, &priBytes);

	// Also guard against boot console region if primary HUBP readback was unavailable.
	uint64_t conOff = 0ULL, conLen = 0ULL;
	if (priMc == 0ULL && owner->consoleGeometry(&conOff, &conLen, nullptr, nullptr, nullptr) &&
	    rdna4secplane::bar0_off_to_mc(vramMc, conOff, owner->bar0Limit, &priMc)) {
		priBytes = conLen;
	}

	rdna4atom::Board atomBoard {};
	const uint32_t refClkKhz =
		(owner->validatedAtomBoard(&atomBoard) && atomBoard.crystalKhz != 0u)
		    ? atomBoard.crystalKhz
		    : rdna4secplane::kDefaultRefClkKhz;

	rdna4secplane::BringupConfig cfg {};
	cfg.pipe = pipe;
	cfg.otg = otg;
	cfg.primaryPipe = primaryPipe;
	cfg.width = timing.width;
	cfg.height = timing.height;
	cfg.pitchPx = pitchPx;
	cfg.hTotal = timing.width + timing.hBlank;
	cfg.vTotal = timing.height + timing.vBlank;
	cfg.hBlankStart = otgWords.hBlankStartEnd & 0xFFFFu;
	cfg.hBlankEnd = (otgWords.hBlankStartEnd >> 16) & 0xFFFFu;
	cfg.vBlankStart = otgWords.vBlankStartEnd & 0xFFFFu;
	cfg.vBlankEnd = (otgWords.vBlankStartEnd >> 16) & 0xFFFFu;
	cfg.pixelClockKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ULL) / 1000ULL);
	cfg.refClkKhz = refClkKhz;
	cfg.plannedDetSegs = (plannedDetSegs >= rdna4det::kDisp2DetSegs)
	                         ? plannedDetSegs
	                         : rdna4det::kDisp2DetSegs;
	cfg.buffers.mcA = allocA.gpu_va;
	cfg.buffers.mcB = allocB.gpu_va;
	cfg.buffers.frameBytes = allocBytes;
	cfg.buffers.vramMcBase = vramMc;
	cfg.buffers.bar0LimitBytes = owner->bar0Limit;
	cfg.buffers.primaryMc = priMc;
	cfg.buffers.primaryBytes = priBytes;

	const rdna4secplane::Status bufCheck = rdna4secplane::validate_secondary_buffers(cfg.buffers);
	if (bufCheck != rdna4secplane::Status::Ok) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		RDNA4LOG("secplane: index=%u buffer validation failed (%s) mcA=%#llx mcB=%#llx bar0Lim=%#llx",
		         displayIndex, rdna4secplane::status_name(bufCheck),
		         static_cast<unsigned long long>(allocA.gpu_va),
		         static_cast<unsigned long long>(allocB.gpu_va),
		         static_cast<unsigned long long>(owner->bar0Limit));
		return bufCheck;
	}

	uint64_t vramOffA = 0ULL;
	uint64_t vramOffB = 0ULL;
	if (!rdna4secplane::mc_to_bar0_off(vramMc, allocA.gpu_va, allocBytes, owner->bar0Limit, &vramOffA) ||
	    !rdna4secplane::mc_to_bar0_off(vramMc, allocB.gpu_va, allocBytes, owner->bar0Limit, &vramOffB)) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		return rdna4secplane::Status::BufferOutsideBar0;
	}
	zero_vram_bar0(owner, vramOffA, rawFrameBytes);
	zero_vram_bar0(owner, vramOffB, rawFrameBytes);

	rdna4secplane::BringupResult hwRes {};
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			amdgpu::n1c_vram_free_excl(*ctx, allocB);
			amdgpu::n1c_vram_free_excl(*ctx, allocA);
			return rdna4secplane::Status::LockTimeout;
		}
		hwRes = rdna4secplane::bringup_secondary_plane(make_hw(), cfg);
	}

	if (hwRes.status != rdna4secplane::Status::Ok) {
		if (hwRes.drainedOk) {
			amdgpu::n1c_vram_free_excl(*ctx, allocB);
			amdgpu::n1c_vram_free_excl(*ctx, allocA);
		} else {
			RDNA4LOG("secplane: index=%u rollback NO_OUTSTANDING_REQ timeout; retaining VRAM to avoid DMA UAF",
			         displayIndex);
		}
		RDNA4LOG("secplane: index=%u pipe=%u otg=%u bringup FAILED (%s, drained=%u, earliest=%#llx, det=%u)",
		         displayIndex, pipe, otg, rdna4secplane::status_name(hwRes.status),
		         hwRes.drainedOk ? 1u : 0u,
		         static_cast<unsigned long long>(hwRes.observedEarliestMc),
		         hwRes.observedDetCur);
		return hwRes.status;
	}

	SecondaryPlaneInfo info {};
	info.active = true;
	info.blanked = false;
	info.displayIndex = displayIndex;
	info.pipe = pipe;
	info.otg = otg;
	info.width = timing.width;
	info.height = timing.height;
	info.pitchBytes = pitchBytes;
	info.hTotal = cfg.hTotal;
	info.vTotal = cfg.vTotal;
	info.pixHz = timing.pixelClockHz;
	info.frameBytes = rawFrameBytes;
	info.vramOffA = vramOffA;
	info.vramOffB = vramOffB;
	info.mcA = allocA.gpu_va;
	info.mcB = allocB.gpu_va;
	info.aperPhysA = owner->bar0Phys + vramOffA;
	info.plannedDetSegs = cfg.plannedDetSegs;

	ensure_sec_lock();
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	slot.info = info;
	slot.owner = owner;
	slot.allocA = allocA;
	slot.allocB = allocB;
	slot.hasAllocA = true;
	slot.hasAllocB = true;
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);

	if (outInfo) *outInfo = info;
	RDNA4LOG("secplane: index=%u pipe=%u otg=%u %ux%u pitch=%u mcA=%#llx mcB=%#llx det=%u READY",
	         displayIndex, pipe, otg, info.width, info.height, info.pitchBytes,
	         static_cast<unsigned long long>(info.mcA),
	         static_cast<unsigned long long>(info.mcB),
	         hwRes.observedDetCur);
	return rdna4secplane::Status::Ok;
}

bool teardownSecondaryPlane(GarnetDriver *owner, uint32_t displayIndex) {
	if (displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX) return false;
	ensure_sec_lock();
	PlaneSlot snap {};
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	if (!slot.info.active && !slot.hasAllocA && !slot.hasAllocB) {
		if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
		return true;
	}
	snap = slot;
	slot = PlaneSlot {};
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);

	GarnetDriver *drv = owner ? owner : snap.owner;
	bool drained = true;
	if (snap.info.active && sec_hw_ready()) {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (txn.ok) {
			const rdna4secplane::RollbackResult rb = rdna4secplane::rollback_secondary_plane(
				make_hw(), snap.info.pipe, snap.info.otg, snap.info.width, snap.info.height);
			drained = rb.drainedOk;
		} else {
			drained = false;
		}
	}

	amdgpu::BringupContext *ctx = drv ? drv->bringupContext() : nullptr;
	if (ctx && drained) {
		if (snap.hasAllocB) amdgpu::n1c_vram_free_excl(*ctx, snap.allocB);
		if (snap.hasAllocA) amdgpu::n1c_vram_free_excl(*ctx, snap.allocA);
	} else if (!drained && (snap.hasAllocA || snap.hasAllocB)) {
		RDNA4LOG("secplane: index=%u teardown drain incomplete; retaining VRAM safely", displayIndex);
	}
	return drained;
}

void teardownAllSecondaryPlanes(GarnetDriver *owner) {
	for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
		(void)teardownSecondaryPlane(owner, idx);
	}
}

bool setSecondaryPlanePower(GarnetDriver *owner, uint32_t displayIndex, bool on) {
	if (displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX) return false;
	ensure_sec_lock();
	SecondaryPlaneInfo info {};
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	info = gSecSlots[displayIndex - 1u].info;
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
	if (!info.active || !sec_hw_ready()) return false;
	(void)owner;

	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return false;
	const bool ok = rdna4secplane::set_secondary_plane_blank(make_hw(), info.pipe, !on);
	if (ok) {
		if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
		if (gSecSlots[displayIndex - 1u].info.active &&
		    gSecSlots[displayIndex - 1u].info.pipe == info.pipe) {
			gSecSlots[displayIndex - 1u].info.blanked = !on;
		}
		if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
	}
	return ok;
}

bool querySecondaryPlane(uint32_t displayIndex, SecondaryPlaneInfo *outInfo) {
	if (!outInfo || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX) return false;
	*outInfo = SecondaryPlaneInfo {};
	if (!gSecPlaneLock) return false;
	IOLockLock(gSecPlaneLock);
	const SecondaryPlaneInfo info = gSecSlots[displayIndex - 1u].info;
	IOLockUnlock(gSecPlaneLock);
	if (!info.active) return false;
	*outInfo = info;
	return true;
}

bool writeSecondaryPlaneRegion(uint32_t displayIndex, uint64_t offset, const void *src, size_t len) {
	if (!src || len == 0u || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX || !gSecPlaneLock) {
		return false;
	}
	IOLockLock(gSecPlaneLock);
	const PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	const bool active = slot.info.active;
	GarnetDriver *drv = slot.owner;
	const uint64_t vramOffA = slot.info.vramOffA;
	const uint64_t frameBytes = slot.info.frameBytes;
	IOLockUnlock(gSecPlaneLock);
	if (!active || !drv || offset > frameBytes || len > frameBytes - offset) return false;
	return drv->vramWrite(vramOffA + offset, src, len);
}

} // namespace rdna4dcn
