//
//  dcn_dmub_handoff.cpp — default-ON (garnet-dmcub-fw=0 disables) one-way fail-closed
//  VBIOS -> DAL DMUB handoff and post-handoff BAR0 CW4 inbox ring seam.
//
//  When disabled via garnet-dmcub-fw=0, performs zero hardware accesses and leaves VBIOS DMUB
//  completely untouched. Any pre-STOP check failure (including absent dcn_4_0_1_dmcub.bin) aborts
//  cleanly with zero register writes, keeping VBIOS DMUB intact. Any post-STOP failure (including
//  PSP auth failure) latches fail-closed (dalActive=false, dalFaulted=true), leaves active
//  scanout raster undisturbed, pins the allocated VRAM arena, and logs DMCUB diagnostic registers.
//
#include "dcn_internal.hpp"
#include "amd/amdgpu_smu.h"
#include "dcn41_dmub_boot_pure.h"
#include "dcn41_fams2_pure.h"
#include "dcn41_regs.h"

namespace rdna4dcn {

namespace {

struct DalDmubState {
	IOLock *lock { nullptr };
	volatile uint32_t active { 0 };
	volatile uint32_t faulted { 0 };
	volatile uint32_t suspended { 0 };
	volatile uint32_t shutdown { 0 };
	volatile uint32_t fams2Ver { 0 };
	volatile uint32_t fams2Armed { 0 };
	amdgpu::DeviceContext *dev { nullptr };
	amdgpu::VRAMAllocation arena {};
	bool hasArena { false };
	uint64_t arenaVramOff { 0 };
	uint32_t arenaBytes { 0 };
	uint64_t mailboxMc { 0 };
	uint32_t mailboxSize { 0 };
	uint32_t fwVersion { 0 };
	dcn41_dmub_feature_caps caps {};
	struct dcn41_dmub_ring ring {};
};

DalDmubState gDalDmub {};
volatile uint32_t gFams2FlipRoute { 0u };

IOLock *dal_dmub_lock() {
	IOLock *lock = __atomic_load_n(&gDalDmub.lock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *fresh = IOLockAlloc();
		if (fresh && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gDalDmub.lock)))
			IOLockFree(fresh);
		lock = __atomic_load_n(&gDalDmub.lock, __ATOMIC_ACQUIRE);
	}
	return lock;
}

bool bar0_mc_to_off(const amdgpu::DeviceContext &dev, uint64_t gpuAddr, uint64_t bytes, uint64_t *offOut) {
	if (!dev.bar0 || !dev.vramMcBase || gpuAddr < dev.vramMcBase) return false;
	const uint64_t off = gpuAddr - dev.vramMcBase;
	if (!amdgpu::bar0_range_ok(dev, off, bytes)) return false;
	if (offOut) *offOut = off;
	return true;
}

bool cw4_addr_to_off(const DalDmubState *st, uint64_t gpuAddr, uint64_t *offOut) {
	if (!st || !st->dev || st->mailboxSize < 4u) return false;
	if (gpuAddr < st->mailboxMc || gpuAddr - st->mailboxMc > st->mailboxSize - 4u) return false;
	return bar0_mc_to_off(*st->dev, gpuAddr, 4u, offOut);
}

uint32_t cw4_mread(void *cookie, uint64_t gpuAddr) {
	const auto *st = static_cast<const DalDmubState *>(cookie);
	uint64_t off = 0;
	if (!cw4_addr_to_off(st, gpuAddr, &off)) return 0xFFFFFFFFu;
	return amdgpu::RBAR0_32(*st->dev, off);
}

void cw4_mwrite(void *cookie, uint64_t gpuAddr, uint32_t value) {
	const auto *st = static_cast<const DalDmubState *>(cookie);
	uint64_t off = 0;
	if (!cw4_addr_to_off(st, gpuAddr, &off)) return;
	amdgpu::WBAR0_32(*st->dev, off, value);
	// Flush HDP after the last dword of each 64-byte command slot before ring_stage readback and WPTR move.
	if ((gpuAddr & (DCN41_DMUB_CMD_SIZE - 1u)) == (DCN41_DMUB_CMD_SIZE - 4u))
		amdgpu::amdgpu_hdp_flush(*st->dev);
}

void zero_ring_locked() {
	auto *bytes = reinterpret_cast<uint8_t *>(&gDalDmub.ring);
	for (uint32_t i = 0; i < sizeof(gDalDmub.ring); ++i) bytes[i] = 0;
}

void log_dmcub_fault_regs(const char *reason) {
	dcn41_dmub_state diag {};
	if (dcn41_dmub_probe(&gDcn.d, &diag) == DCN41_OK) {
		RDNA4LOG("dmcub-fw: FAIL-CLOSED (%s) SCRATCH0=%#010x SCRATCH7=%#010x SCRATCH14=%#010x SCRATCH15=%#010x "
		         "CNTL=%#010x CNTL2=%#010x SEC_CNTL=%#010x FAULT_ADDR=%#010x",
		         reason ? reason : "?", diag.scratch0, diag.scratch7, diag.scratch14, diag.scratch15,
		         diag.cntl, diag.cntl2, diag.sec_cntl, diag.fault_addr);
	} else {
		RDNA4LOG("dmcub-fw: FAIL-CLOSED (%s) diagnostic register probe unavailable", reason ? reason : "?");
	}
}

void latch_fault_locked(const char *reason) {
	__atomic_store_n(&gFams2FlipRoute, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.active, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.fams2Ver, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.fams2Armed, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.faulted, 1u, __ATOMIC_RELEASE);
	zero_ring_locked();
	log_dmcub_fault_regs(reason);
}

struct LiveHandoffOps {
	amdgpu::DeviceContext *dev;
	amdgpu::BringupContext *bringup;
	const uint8_t *vfctRom;
	uint32_t vfctRomSize;
	rdna4dmub::DmubHandoffEntryMode entryMode;

	bool prepare_handoff(const rdna4dmub::RegionLayout &layout) {
		bool supported = false;
		if (dcn41_dmub_is_supported(&gDcn.d, &supported) != DCN41_OK || !supported) {
			RDNA4LOG("dmcub-fw: preflight refused: CC_DC_PIPE_DIS.DC_DMCUB_ENABLE clear or unreadable (zero writes)");
			return false;
		}
		dcn41_dmub_state st {};
		if (dcn41_dmub_probe(&gDcn.d, &st) != DCN41_OK) {
			RDNA4LOG("dmcub-fw: preflight refused: DMUB register probe failed (zero writes)");
			return false;
		}
		const bool stateOk =
		    (entryMode == rdna4dmub::DmubHandoffEntryMode::StopAndResetVbios)
		        ? (st.verdict == DCN41_DMUB_ALIVE_IDLE && !st.dal_fw)
		        : (entryMode == rdna4dmub::DmubHandoffEntryMode::ColdResetHalted &&
		           (st.verdict == DCN41_DMUB_NOT_RUNNING || st.verdict == DCN41_DMUB_IN_RESET));
		if (!stateOk) {
			RDNA4LOG("dmcub-fw: preflight refused: DMUB state mismatch (mode=%u verdict=%u dal_fw=%u; zero writes)",
			         static_cast<unsigned>(entryMode), static_cast<unsigned>(st.verdict),
			         static_cast<unsigned>(st.dal_fw));
			return false;
		}
		if (!vfctRom || !vfctRomSize || vfctRomSize > layout.cw3Size) {
			RDNA4LOG("dmcub-fw: preflight refused: VFCT ROM invalid for CW3 window (zero writes)");
			return false;
		}
		if (!bar0_mc_to_off(*dev, layout.cw3GpuAddr, layout.cw3Size, nullptr) ||
		    !bar0_mc_to_off(*dev, layout.mailboxGpuAddr, layout.mailboxSize, nullptr) ||
		    !bar0_mc_to_off(*dev, layout.traceGpuAddr, layout.traceSize, nullptr) ||
		    !bar0_mc_to_off(*dev, layout.cw6GpuAddr, layout.cw6Size, nullptr) ||
		    !bar0_mc_to_off(*dev, layout.sharedStateGpuAddr, layout.sharedStateSize, nullptr)) {
			RDNA4LOG("dmcub-fw: preflight refused: arena windows outside BAR0 visible aperture (zero writes)");
			return false;
		}
		return true;
	}

	int stop_and_reset(uint32_t timeoutUs) {
		if (entryMode == rdna4dmub::DmubHandoffEntryMode::ColdResetHalted) {
			gDcn.tag = "dmubrst";
			return dcn41_dmub_prepare_cold_reset(&gDcn.d);
		}
		gDcn.tag = "dmubstop";
		return dcn41_dmub_stop_and_reset(&gDcn.d, timeoutUs);
	}

	bool psp_load_dmub_fw() {
		return amdgpu::psp_load_dmub_fw(*dev, bringup->psp, amdgpu::fw_loader_make(bringup->fw)) == kIOReturnSuccess;
	}

	int verify_post_psp_reset() {
		return dcn41_dmub_verify_reset(&gDcn.d);
	}

	bool prepare_vram(const rdna4dmub::RegionLayout &layout) {
		uint64_t cw3Off = 0, cw4Off = 0, cw5Off = 0, cw6Off = 0, r6Off = 0;
		if (!bar0_mc_to_off(*dev, layout.cw3GpuAddr, layout.cw3Size, &cw3Off) ||
		    !bar0_mc_to_off(*dev, layout.mailboxGpuAddr, layout.mailboxSize, &cw4Off) ||
		    !bar0_mc_to_off(*dev, layout.traceGpuAddr, layout.traceSize, &cw5Off) ||
		    !bar0_mc_to_off(*dev, layout.cw6GpuAddr, layout.cw6Size, &cw6Off) ||
		    !bar0_mc_to_off(*dev, layout.sharedStateGpuAddr, layout.sharedStateSize, &r6Off))
			return false;
		amdgpu::bar0_memset_vram(*dev, cw3Off, 0u, layout.cw3Size);
		amdgpu::bar0_memcpy_to_vram(*dev, cw3Off, vfctRom, vfctRomSize);
		amdgpu::bar0_memset_vram(*dev, cw4Off, 0u, layout.mailboxSize);
		amdgpu::bar0_memset_vram(*dev, cw5Off, 0u, layout.traceSize);
		amdgpu::bar0_memset_vram(*dev, cw6Off, 0u, layout.cw6Size);
		amdgpu::bar0_memset_vram(*dev, r6Off, 0u, layout.sharedStateSize);
		amdgpu::amdgpu_hdp_flush(*dev);
		return true;
	}

	int program_windows(const dcn41_dmub_handoff_windows &w) {
		gDcn.tag = "dmubwin";
		return dcn41_dmub_program_windows(&gDcn.d, &w);
	}

	int write_boot_options(uint32_t bootOpts) {
		gDcn.tag = "dmubopt";
		return dcn41_dmub_write_boot_options(&gDcn.d, bootOpts);
	}

	int release_and_wait(uint32_t sosFwVersion, uint32_t timeoutUs) {
		gDcn.tag = "dmubrel";
		return dcn41_dmub_release_and_wait(&gDcn.d, sosFwVersion, timeoutUs);
	}

	bool attach_cw4_ring(const rdna4dmub::RegionLayout &layout) {
		dcn41_dmub_state post {};
		if (dcn41_dmub_probe(&gDcn.d, &post) != DCN41_OK) return false;
		if (post.verdict != DCN41_DMUB_ALIVE_IDLE || !post.dal_fw ||
		    post.ring_map != DCN41_DMUB_MAP_CW4 || post.ring_addr != layout.mailboxGpuAddr ||
		    post.inbox1_size != DCN41_DMUB_RB_SIZE)
			return false;
		gDalDmub.dev = dev;
		gDalDmub.mailboxMc = layout.mailboxGpuAddr;
		gDalDmub.mailboxSize = layout.mailboxSize;
		return dcn41_dmub_ring_attach(&gDalDmub.ring, &gDcn.d, &post, cw4_mread, cw4_mwrite, &gDalDmub) == DCN41_OK;
	}

	bool submit_and_read_reply(dcn41_dmub_cmd &cmd, uint32_t timeoutUs) {
		gDcn.tag = "dmubcap";
		if (dcn41_dmub_ring_submit(&gDalDmub.ring, &cmd) != DCN41_OK) return false;
		if (dcn41_dmub_ring_wait_idle(&gDalDmub.ring, timeoutUs) != DCN41_OK) return false;
		amdgpu::amdgpu_hdp_flush(*dev);
		return dcn41_dmub_ring_return_data(&gDalDmub.ring, &cmd) == DCN41_OK;
	}

	void on_post_stop_fault(rdna4dmub::HandoffStage stage) {
		latch_fault_locked(rdna4dmub::handoff_stage_name(stage));
	}
};

} // namespace

void handoffDalDmub(GarnetDriver *owner) {
	uint32_t optIn = 1u;
	const bool present = PE_parse_boot_argn("garnet-dmcub-fw", &optIn, sizeof(optIn));
	if (!rdna4dmub::dmcub_fw_opt_in(present, optIn)) return;
	if (!owner) return;

	// Collect optional read-only SMU DAL clock snapshot outside any display transaction lease
	// so SMU serialization never nests inside rdna4_display_txn.
	IpDiscovery::IpEntry dmu {};
	const IpDiscovery &disc = owner->ipDisc();
	const bool hasDcn401 = disc.isValid() && disc.findIp(IpDiscovery::HwDmu, 0, dmu) &&
	                       dmu.major == 4u && dmu.minor == 1u && dmu.revision == 0u;
	if (hasDcn401 && gLr.state == RDNA4LR_READY) publishDalClockSnapshot(owner);
	if (!hasDcn401) {
		RDNA4LOG("dmcub-fw: preflight refused: DCN 4.1.0 DMU not found (zero writes)");
		return;
	}

	IOLock *lock = dal_dmub_lock();
	auto *dev = owner->deviceContext();
	auto *bringup = owner->bringupContext();
	if (!lock || !dev || !dev->rmmio || !dev->bar0 || !dev->bar0Size || !dev->vramMcBase || !bringup ||
	    bringup->dev != dev || bringup->adoptProvisioned || !bringup->psp.ringCreated ||
	    !bringup->psp.tmrSetUp || !bringup->psp.sosAlive || !bringup->fw.dmubPresent ||
	    bringup->fw.dev != dev || bringup->fw.psp != &bringup->psp ||
	    !bringup->gmc.vram_alloc.is_inited() || bringup->gmc.vram_start != dev->vramMcBase) {
		RDNA4LOG("dmcub-fw: preflight refused: PSP, BAR0, or visible VRAM allocator not ready (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:preflight-not-ready");
		return;
	}

	const uint8_t *vfctRom = nullptr;
	uint32_t vfctRomSize = 0;
	if (!owner->validatedVfctRom(&vfctRom, &vfctRomSize)) {
		RDNA4LOG("dmcub-fw: preflight refused: no validated VFCT ROM for this PCI device (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:no-vfct");
		return;
	}

	const auto *dmubEntry = amdgpu::fw_loader_find(bringup->fw, amdgpu::PSPGfxFwType::DMUB);
	dcn41_dmub_fw_meta_info meta {};
	uint32_t codeBytes = 0;
	if (!dmubEntry || !dmubEntry->src || !dmubEntry->size ||
	    dcn41_dmub_fw_meta_from_psp(dmubEntry->src, dmubEntry->size, &meta, &codeBytes) != DCN41_OK ||
	    meta.dal_fw != 1u) {
		RDNA4LOG("dmcub-fw: preflight refused: DAL DMUB payload missing or malformed (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:invalid-fw");
		return;
	}
	if (!dmubEntry->staged) {
		const uint64_t nextSlot = (bringup->psp.fwBufBumpOffset + 0xFFFull) & ~0xFFFull;
		const uint64_t slotSize = (static_cast<uint64_t>(dmubEntry->size) + 0xFFFull) & ~0xFFFull;
		if (nextSlot > bringup->psp.fwBufSize || slotSize > bringup->psp.fwBufSize - nextSlot) {
			RDNA4LOG("dmcub-fw: preflight refused: PSP fw_buf lacks space for DMUB staging (zero writes)");
			owner->setProperty("Garnet,DalDmub", "vbios:fwbuf-full");
			return;
		}
	}

	const uint32_t arenaNeed = rdna4dmub::measure_arena_bytes(codeBytes, 0u, meta, vfctRomSize);
	if (arenaNeed == 0u) {
		RDNA4LOG("dmcub-fw: preflight refused: invalid DMUB region layout (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:invalid-layout");
		return;
	}

	if (bind(owner) != 0u) {
		RDNA4LOG("dmcub-fw: preflight refused: display allowlist bind failed (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:bind-failed");
		return;
	}

	if (__atomic_load_n(&gDalDmub.shutdown, __ATOMIC_ACQUIRE) != 0u ||
	    __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) != 0u) {
		RDNA4LOG("dmcub-fw: preflight aborted: system sleep/shutdown already in progress (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:suspended");
		return;
	}
	if (__atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) != 0u) {
		RDNA4LOG("dmcub-fw: preflight refused: prior post-STOP fault latched fail-closed (zero writes)");
		owner->setProperty("Garnet,DalDmub", "faulted");
		return;
	}

	// Snapshot any previously allocated persistent VRAM arena so S3/RunPM resumes
	// reuse the same arena and aborted sleeps can re-attach a still-running DAL CW4 ring.
	bool savedHasArena = false;
	amdgpu::VRAMAllocation savedArena {};
	uint64_t savedMailboxMc = 0ull;
	uint32_t savedFwVersion = 0u;
	IOLockLock(lock);
	savedHasArena  = gDalDmub.hasArena;
	savedArena     = gDalDmub.arena;
	savedMailboxMc = gDalDmub.mailboxMc;
	savedFwVersion = gDalDmub.fwVersion;
	IOLockUnlock(lock);

	// Verify CC_DC_PIPE_DIS and classify DMUB entry state before allocating VRAM.
	bool supported = false;
	dcn41_dmub_state pre {};
	if (dcn41_dmub_is_supported(&gDcn.d, &supported) != DCN41_OK || !supported ||
	    dcn41_dmub_probe(&gDcn.d, &pre) != DCN41_OK) {
		RDNA4LOG("dmcub-fw: preflight refused: supported=%u probe failed (zero writes)",
		         supported ? 1u : 0u);
		owner->setProperty("Garnet,DalDmub", "vbios:preflight-state");
		return;
	}
	const rdna4dmub::DmubHandoffEntryMode entryMode = rdna4dmub::classify_dmub_handoff_entry(
	    pre.verdict, pre.dal_fw, savedHasArena, pre.ring_map, pre.ring_addr,
	    savedMailboxMc, pre.inbox1_size);
	if (entryMode == rdna4dmub::DmubHandoffEntryMode::Refuse) {
		RDNA4LOG("dmcub-fw: preflight refused: supported=%u verdict=%u dal_fw=%u ring_map=%u (zero writes)",
		         supported ? 1u : 0u, static_cast<unsigned>(pre.verdict),
		         static_cast<unsigned>(pre.dal_fw), static_cast<unsigned>(pre.ring_map));
		owner->setProperty("Garnet,DalDmub", "vbios:preflight-state");
		return;
	}

	// Aborted S3 / WillNotSleep path: DAL DMUB stayed alive on our own CW4 arena.
	// Re-attach the ring and re-verify QUERY_FEATURE_CAPS with zero FW reload.
	if (entryMode == rdna4dmub::DmubHandoffEntryMode::ReattachRunningDal) {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			RDNA4LOG("dmcub-fw: reattach refused: display transaction lease unavailable");
			owner->setProperty("Garnet,DalDmub", "vbios:lease-unavailable");
			return;
		}
		IOLockLock(lock);
		if (__atomic_load_n(&gDalDmub.shutdown, __ATOMIC_ACQUIRE) != 0u ||
		    __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) != 0u ||
		    __atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) != 0u) {
			IOLockUnlock(lock);
			owner->setProperty("Garnet,DalDmub", "vbios:suspended");
			return;
		}
		dcn41_dmub_state post {};
		bool reattached = false;
		dcn41_dmub_feature_caps caps {};
		uint8_t fams2Ver = 0u;
		if (dcn41_dmub_probe(&gDcn.d, &post) == DCN41_OK &&
		    rdna4dmub::classify_dmub_handoff_entry(
		        post.verdict, post.dal_fw, gDalDmub.hasArena, post.ring_map,
		        post.ring_addr, gDalDmub.mailboxMc, post.inbox1_size) ==
		        rdna4dmub::DmubHandoffEntryMode::ReattachRunningDal) {
			gDalDmub.dev = dev;
			if (dcn41_dmub_ring_attach(&gDalDmub.ring, &gDcn.d, &post, cw4_mread, cw4_mwrite, &gDalDmub) == DCN41_OK) {
				dcn41_dmub_cmd query {};
				dcn41_dmub_build_query_feature_caps(&query);
				const uint32_t replyHeader = query.header & ~DCN41_DMUB_HDR_RET_STATUS_MASK;
				gDcn.tag = "dmubcap";
				if (dcn41_dmub_ring_submit(&gDalDmub.ring, &query) == DCN41_OK &&
				    dcn41_dmub_ring_wait_idle(&gDalDmub.ring, 1000000u) == DCN41_OK) {
					amdgpu::amdgpu_hdp_flush(*dev);
					if (dcn41_dmub_ring_return_data(&gDalDmub.ring, &query) == DCN41_OK &&
					    query.header == replyHeader &&
					    query.payload[offsetof(dcn41_dmub_feature_caps, fw_assisted_mclk_switch_ver)] == rdna4dmub::kFams2Version21) {
						for (uint32_t i = 0u; i < sizeof(caps); ++i) {
							reinterpret_cast<uint8_t *>(&caps)[i] = query.payload[i];
						}
						fams2Ver = caps.fw_assisted_mclk_switch_ver;
						gDalDmub.caps = caps;
						__atomic_store_n(&gDalDmub.fams2Ver, fams2Ver, __ATOMIC_RELEASE);
						__atomic_store_n(&gDalDmub.active, 1u, __ATOMIC_RELEASE);
						reattached = true;
					}
				}
			}
		}
		if (!reattached) {
			zero_ring_locked();
			gDalDmub.dev = nullptr;
		}
		const uint32_t fwVer = gDalDmub.fwVersion ? gDalDmub.fwVersion : savedFwVersion;
		const uint64_t cw4Mc = gDalDmub.mailboxMc;
		IOLockUnlock(lock);
		if (reattached) {
			owner->setProperty("Garnet,DalDmub", "active");
			owner->setProperty("Garnet,DalDmubFwVersion", fwVer, 32);
			owner->setProperty("Garnet,DalDmubFams2Ver", fams2Ver, 32);
			RDNA4LOG("dmcub-fw: REATTACHED DAL DMUB fw=%#010x fams2=%#04x cw4_mc=%#llx",
			         fwVer, static_cast<unsigned>(fams2Ver), static_cast<unsigned long long>(cw4Mc));
		} else {
			owner->setProperty("Garnet,DalDmub", "vbios:reattach-failed");
			RDNA4LOG("dmcub-fw: DAL DMUB CW4 reattach failed");
		}
		return;
	}

	amdgpu::VRAMAllocation arena {};
	uint64_t arenaVramOff = 0ull;
	bool reusedArena = false;
	if (savedHasArena && savedArena.size >= arenaNeed &&
	    bar0_mc_to_off(*dev, savedArena.gpu_va, arenaNeed, &arenaVramOff)) {
		arena = savedArena;
		reusedArena = true;
	} else {
		if (!bringup->gmc.vram_alloc.alloc(arenaNeed, 4096u, &arena)) {
			RDNA4LOG("dmcub-fw: preflight refused: visible BAR0 VRAM allocation (%u B) failed (zero writes)", arenaNeed);
			owner->setProperty("Garnet,DalDmub", "vbios:vram-oom");
			return;
		}
		if (arena.size < arenaNeed || !bar0_mc_to_off(*dev, arena.gpu_va, arenaNeed, &arenaVramOff)) {
			bringup->gmc.vram_alloc.free(arena);
			RDNA4LOG("dmcub-fw: preflight refused: allocated arena %#llx (%llu B) outside BAR0 (zero writes)",
			         static_cast<unsigned long long>(arena.gpu_va), static_cast<unsigned long long>(arena.size));
			owner->setProperty("Garnet,DalDmub", "vbios:arena-outside-bar0");
			return;
		}
	}

	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		if (!reusedArena) bringup->gmc.vram_alloc.free(arena);
		RDNA4LOG("dmcub-fw: preflight refused: display transaction lease unavailable (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:lease-unavailable");
		return;
	}

	IOLockLock(lock);
	if (__atomic_load_n(&gDalDmub.shutdown, __ATOMIC_ACQUIRE) != 0u ||
	    __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) != 0u) {
		IOLockUnlock(lock);
		if (!reusedArena) bringup->gmc.vram_alloc.free(arena);
		RDNA4LOG("dmcub-fw: preflight aborted: system sleep/shutdown already in progress (zero writes)");
		owner->setProperty("Garnet,DalDmub", "vbios:suspended");
		return;
	}
	LiveHandoffOps ops { dev, bringup, vfctRom, vfctRomSize, entryMode };
	const rdna4dmub::HandoffResult res = rdna4dmub::execute_handoff(
	    ops, present, optIn, dmubEntry->src, dmubEntry->size, 0u,
	    arena.gpu_va, arena.size, bringup->psp.sosFwVersion,
	    1000000u, 1000000u, vfctRomSize);

	if (res.usingDalFw) {
		gDalDmub.arena = arena;
		gDalDmub.hasArena = true;
		gDalDmub.arenaVramOff = arenaVramOff;
		gDalDmub.arenaBytes = res.layout.totalBytes;
		gDalDmub.fwVersion = res.fwVersion;
		gDalDmub.caps = res.caps;
		__atomic_store_n(&gDalDmub.fams2Ver, res.fams2Version, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.faulted, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.active, 1u, __ATOMIC_RELEASE);
		IOLockUnlock(lock);
		owner->setProperty("Garnet,DalDmub", "active");
		owner->setProperty("Garnet,DalDmubFwVersion", res.fwVersion, 32);
		owner->setProperty("Garnet,DalDmubFams2Ver", res.fams2Version, 32);
		RDNA4LOG("dmcub-fw: ACTIVE DAL DMUB fw=%#010x fams2=%#04x cw4_mc=%#llx arena=vram+%#llx (%u B, vfct=%u B, mode=%u, reused=%u)",
		         res.fwVersion, static_cast<unsigned>(res.fams2Version),
		         static_cast<unsigned long long>(res.layout.mailboxGpuAddr),
		         static_cast<unsigned long long>(arenaVramOff), res.layout.totalBytes, vfctRomSize,
		         static_cast<unsigned>(entryMode), reusedArena ? 1u : 0u);
		return;
	}

	if (res.fallbackVbios && !res.faulted) {
		zero_ring_locked();
		IOLockUnlock(lock);
		if (!reusedArena) bringup->gmc.vram_alloc.free(arena);
		owner->setProperty("Garnet,DalDmub", rdna4dmub::handoff_stage_name(res.stage));
		RDNA4LOG("dmcub-fw: aborted pre-STOP (%s); VBIOS DMUB untouched", rdna4dmub::handoff_stage_name(res.stage));
		return;
	}

	// Post-STOP fault: keep arena pinned (never free VRAM that DMCUB windows may reference).
	gDalDmub.arena = arena;
	gDalDmub.hasArena = true;
	IOLockUnlock(lock);
	owner->setProperty("Garnet,DalDmub", rdna4dmub::handoff_stage_name(res.stage));
	RDNA4LOG("dmcub-fw: handoff failed post-STOP (%s); latched fail-closed (FAMS2/MALL/INBOX1 blocked, scanout untouched)",
	         rdna4dmub::handoff_stage_name(res.stage));
}

namespace {

void dmub_handoff_deactivate(uint32_t leaseKind, bool permanentShutdown) {
	// Reversible on S3 suspend (cleared by dmubHandoffPrepareS3Resume); permanent on S5/stop.
	//   1. If FAMS2 is armed, pin UCLK outside rdna4_display_txn and gDalDmub.lock.
	//   2. Acquire rdna4_display_txn(leaseKind) BEFORE gDalDmub.lock so dcn_wreg()
	//      never drops DMCUB_INBOX0/INBOX1 writes, bracket FAMS2 disable with INBOX0 HW lock,
	//      then zero the ring.
	auto dmubInbox0HwLock = [](bool lock) -> bool {
		if (!gDcn.armed) return false;
		const uint32_t scratch17 = gDcn.seg[2] + rdna4fams2::kSeg2DmubScratch17;
		const uint32_t inbox0Wptr = gDcn.seg[2] + rdna4fams2::kSeg2DmubInbox0Wptr;
		gDcn.tag = lock ? "dmublck" : "dmubulck";
		dcn_wreg(&gDcn, scratch17, 0u);
		dcn_wreg(&gDcn, inbox0Wptr, rdna4fams2::encode_inbox0_hw_lock(lock));
		for (uint32_t i = 0u; i < 3000u; ++i) {
			const uint32_t ack = dcn_rreg(&gDcn, scratch17);
			if (ack == UINT32_MAX) return false;
			if (ack != 0u) return true;
			dcn_udelay(&gDcn, 10u);
		}
		return false;
	};
	dcn_dal_clear_clock_snapshot();
	IOLock *lock = __atomic_load_n(&gDalDmub.lock, __ATOMIC_ACQUIRE);
	if (!lock) {
		__atomic_store_n(&gFams2FlipRoute, 0u, __ATOMIC_RELEASE);
		if (permanentShutdown) __atomic_store_n(&gDalDmub.shutdown, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.suspended, 1u, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.active, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.fams2Ver, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&gDalDmub.fams2Armed, 0u, __ATOMIC_RELEASE);
		return;
	}
	amdgpu::DeviceContext *pinDev = nullptr;
	IOLockLock(lock);
	if (__atomic_load_n(&gDalDmub.active, __ATOMIC_ACQUIRE) != 0u &&
	    __atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&gDalDmub.fams2Armed, __ATOMIC_ACQUIRE) != 0u &&
	    gDalDmub.dev && gDalDmub.dev->smuOnline) {
		pinDev = gDalDmub.dev;
	}
	IOLockUnlock(lock);
	if (pinDev) {
		amdgpu::SmuSeq smu;
		if (smu.held && pinDev->smuOnline && !pinDev->graphicsPowerQuarantined()) {
			(void)amdgpu::smu_pin_uclk_top(*pinDev);
		}
	}

	// Lock order: rdna4_display_txn before gDalDmub.lock (matching handoffDalDmub/submit_batch).
	rdna4_display_txn txn(leaseKind);
	IOLockLock(lock);
	if (txn.ok &&
	    __atomic_load_n(&gDalDmub.active, __ATOMIC_ACQUIRE) != 0u &&
	    __atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&gDalDmub.fams2Armed, __ATOMIC_ACQUIRE) != 0u &&
	    gDalDmub.dev && gDalDmub.dev->bar0 && gDalDmub.dev->rmmio) {
		if (dmubInbox0HwLock(true)) {
			const struct dcn41_dmub_cmd disable = rdna4fams2::build_disable_config();
			gDcn.tag = "dmubdis";
			if (dcn41_dmub_ring_submit_batch(&gDalDmub.ring, &disable, 1u) == DCN41_OK) {
				(void)dcn41_dmub_ring_wait_idle(&gDalDmub.ring, 50000u);
			}
			(void)dmubInbox0HwLock(false);
		}
	}
	__atomic_store_n(&gFams2FlipRoute, 0u, __ATOMIC_RELEASE);
	if (permanentShutdown) __atomic_store_n(&gDalDmub.shutdown, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.suspended, 1u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.active, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.fams2Ver, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gDalDmub.fams2Armed, 0u, __ATOMIC_RELEASE);
	zero_ring_locked();
	gDalDmub.dev = nullptr;
	IOLockUnlock(lock);
}

} // namespace

void dmubHandoffSuspend() {
	dmub_handoff_deactivate(rdna4peer::kLeaseLocalDisplay, /*permanentShutdown=*/false);
}

void dmubHandoffPrepareS3Resume() {
	IOLock *lock = __atomic_load_n(&gDalDmub.lock, __ATOMIC_ACQUIRE);
	if (lock) {
		IOLockLock(lock);
		if (__atomic_load_n(&gDalDmub.shutdown, __ATOMIC_ACQUIRE) == 0u) {
			__atomic_store_n(&gDalDmub.suspended, 0u, __ATOMIC_RELEASE);
		}
		IOLockUnlock(lock);
		return;
	}
	if (__atomic_load_n(&gDalDmub.shutdown, __ATOMIC_ACQUIRE) == 0u) {
		__atomic_store_n(&gDalDmub.suspended, 0u, __ATOMIC_RELEASE);
	}
}

void dmubHandoffShutdown() {
	dmub_handoff_deactivate(rdna4peer::kLeaseDisplayStop, /*permanentShutdown=*/true);
}

void dcn_dal_dmub_note_fams2_armed(bool armed) {
	__atomic_store_n(&gDalDmub.fams2Armed, armed ? 1u : 0u, __ATOMIC_RELEASE);
}

void dcn_fams2_set_flip_route(bool active, uint32_t mainPipe, uint32_t phantomPipe) {
	uint32_t word = 0u;
	if (active && mainPipe < rdna4fams2::kPipeCount) {
		const uint32_t ph = (phantomPipe < rdna4fams2::kPipeCount) ? phantomPipe : 0xffu;
		word = 0x80000000u | ((ph & 0xffu) << 16) | ((mainPipe & 0xffu) << 8) | (1u << mainPipe);
	}
	__atomic_store_n(&gFams2FlipRoute, word, __ATOMIC_RELEASE);
}

uint32_t dcn_fams2_flip_route() {
	return __atomic_load_n(&gFams2FlipRoute, __ATOMIC_ACQUIRE);
}

bool dcn_dal_dmub_active() {
	return __atomic_load_n(&gDalDmub.active, __ATOMIC_ACQUIRE) != 0u &&
	       __atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) == 0u &&
	       __atomic_load_n(&gDalDmub.suspended, __ATOMIC_ACQUIRE) == 0u;
}

bool dcn_dal_dmub_faulted() {
	return __atomic_load_n(&gDalDmub.faulted, __ATOMIC_ACQUIRE) != 0u;
}

uint8_t dcn_dal_dmub_fams2_ver() {
	return dcn_dal_dmub_active()
	           ? static_cast<uint8_t>(__atomic_load_n(&gDalDmub.fams2Ver, __ATOMIC_ACQUIRE))
	           : 0u;
}

int dcn_dal_dmub_submit_batch(const struct dcn41_dmub_cmd *cmds, uint32_t count,
                              uint32_t timeout_us, struct dcn41_dmub_cmd *reply_out) {
	if (!cmds || count == 0u || timeout_us == 0u) return DCN41_E_ARG;
	if (!dcn_dal_dmub_active()) return DCN41_E_STATE;
	IOLock *lock = __atomic_load_n(&gDalDmub.lock, __ATOMIC_ACQUIRE);
	if (!lock) return DCN41_E_STATE;

	// Lock order: display lease before gDalDmub.lock. Ride any already-held
	// exclusive or fast lease on this thread; acquire exclusive when unleased.
	rdna4_display_txn txn(rdna4displaytxn::held() ? rdna4peer::kLeaseLocalFast :
	                                                rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return DCN41_E_STATE;

	IOLockLock(lock);
	if (!dcn_dal_dmub_active() || !gDalDmub.dev || !gDalDmub.dev->bar0 || !gDalDmub.dev->rmmio) {
		IOLockUnlock(lock);
		return DCN41_E_STATE;
	}
	gDcn.tag = "dmubcw4";
	int rc = dcn41_dmub_ring_submit_batch(&gDalDmub.ring, cmds, count);
	if (rc == DCN41_OK) rc = dcn41_dmub_ring_wait_idle(&gDalDmub.ring, timeout_us);
	if (rc == DCN41_OK && reply_out) {
		amdgpu::amdgpu_hdp_flush(*gDalDmub.dev);
		rc = dcn41_dmub_ring_return_data(&gDalDmub.ring, reply_out);
	}
	if (rc == DCN41_E_TIMEOUT || rc == DCN41_E_HW || rc == DCN41_E_RACE || rc == DCN41_E_READBACK) {
		latch_fault_locked("cw4-submit-fault");
	}
	IOLockUnlock(lock);
	return rc;
}

} // namespace rdna4dcn
