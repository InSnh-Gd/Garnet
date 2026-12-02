//
//  GarnetPrimaryFramebuffer.cpp — Built-in IOFramebuffer primary display personality for Garnet/RDNA4.
//
#include "GarnetPrimaryFramebuffer.hpp"

#include "GarnetDisplayNub.hpp"
#include "GarnetDriver.hpp"
#include "GarnetDriverInternal.hpp"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_smu.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/garnet_s3_driver_pure.h"
#include "amd/garnet_s3_pm_pure.h"
#include "amd/native_disp.h"
#include "amd/rdna4_log.h"
#include "amd/smu_dal_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dispread_flow.h"
#include "dcn/garnet_display_lease.h"
#include "dcn41_allow_ranges.h"
#include "dcn41_dmub.h"
#include "dcn41_regs.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kauth.h>

static_assert(sizeof(IOFramebuffer) == 464,
              "IOFramebuffer size must match macOS 26.x SDK layout (464)");
static_assert(sizeof(rdna4fbprimary::kPixelFmt32) == sizeof(IO32BitDirectPixels),
              "kPixelFmt32 length must match IO32BitDirectPixels");
static_assert(sizeof(rdna4fbprimary::kPixelFmt30) == sizeof(kIO30BitDirectPixels),
              "kPixelFmt30 length must match kIO30BitDirectPixels");
static_assert(kIOPixelEncodingRGB444 == 0x0001u && kIOBitsPerColorComponent8 == 0x0002u &&
                  kIOBitsPerColorComponent10 == 0x0004u && kIOBitsPerColorComponent12 == 0x0008u &&
                  kIOColorimetrysRGB == 0x0002u && kIOColorimetryBT2020 == 0x0100u &&
                  kIODynamicRangeSDR == 0x0001u && kIODynamicRangeHDR10 == 0x0002u &&
                  kIORangePixelEncodingRGB444 == 0x0001u && kIORangeBitsPerColorComponent8 == 0x0002u &&
                  kIORangeBitsPerColorComponent10 == 0x0004u && kIORangeBitsPerColorComponent12 == 0x0008u &&
                  kIORangeColorimetrysRGB == 0x0002u && kIORangeColorimetryBT2020 == 0x0100u &&
                  kIORangeDynamicRangeSDR == 0x0001u && kIORangeDynamicRangeHDR10 == 0x0002u &&
                  sizeof(IOFBHDRMetaDataV1) == 64u,
              "timing/HDR bitmasks and IOFBHDRMetaDataV1 layout must match IOGraphicsTypes.h");

OSDefineMetaClassAndStructors(AMDGarnetPrimaryFramebuffer, IOFramebuffer)

namespace {

IOLock *gPrimaryFbLock = nullptr;
AMDGarnetPrimaryFramebuffer *gPrimaryFbInstance = nullptr;
volatile uint32_t gPrimaryActiveOtg = 4u;
volatile uint32_t gPrimaryHdrActive = 0u;
volatile uint32_t gPrimaryHdrRefWhiteNits = 0u;
bool gSystemDisplayTransitionsBlocked = false;
bool gSystemDisplayShutdown = false;

bool system_display_transitions_blocked() {
	return __atomic_load_n(&gSystemDisplayTransitionsBlocked, __ATOMIC_SEQ_CST);
}

IOLock *primary_fb_lock() {
	IOLock *lk = __atomic_load_n(&gPrimaryFbLock, __ATOMIC_ACQUIRE);
	if (lk) return lk;
	IOLock *fresh = IOLockAlloc();
	if (!fresh) return nullptr;
	if (!OSCompareAndSwapPtr(nullptr, fresh, &gPrimaryFbLock)) {
		IOLockFree(fresh);
	}
	return __atomic_load_n(&gPrimaryFbLock, __ATOMIC_ACQUIRE);
}

AMDGarnetPrimaryFramebuffer *retain_primary_fb() {
	IOLock *lk = primary_fb_lock();
	if (!lk) return nullptr;
	IOLockLock(lk);
	AMDGarnetPrimaryFramebuffer *fb = gPrimaryFbInstance;
	if (fb) fb->retain();
	IOLockUnlock(lk);
	return fb;
}

GarnetDriver *retain_driver() {
	IOService *svc = garnet_driver_service_retained();
	if (!svc) return nullptr;
	GarnetDriver *b = OSDynamicCast(GarnetDriver, svc);
	if (!b) svc->release();
	return b;
}

bool read_console_and_bar0(IOPCIDevice *pci,
                           uint64_t *outBar0Phys,
                           uint64_t *outBar0Size,
                           uint64_t *outConsolePhys,
                           uint64_t *outConsoleLen,
                           PE_Video *outVideo) {
	if (!pci) return false;
	IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
	if (!bar0) return false;
	const uint64_t bar0Phys = static_cast<uint64_t>(bar0->getPhysicalAddress());
	const uint64_t bar0Size = static_cast<uint64_t>(bar0->getLength());
	const uint32_t bar0Lo = pci->configRead32(kIOPCIConfigBaseAddress0);
	const uint32_t bar0Hi = ((bar0Lo & 0x6u) == 0x4u) ? pci->configRead32(kIOPCIConfigBaseAddress1) : 0u;
	const uint64_t cfgBar0Phys = rdna4rebar::cfg_bar_addr(bar0Lo, bar0Hi);
	if (!rdna4rebar::bar_addr_agree(bar0Phys, cfgBar0Phys)) {
		RDNA4LOG("primaryfb: refusing BAR0 — IOPCIFamily phys %#llx != config space %#llx",
		         static_cast<unsigned long long>(bar0Phys),
		         static_cast<unsigned long long>(cfgBar0Phys));
		return false;
	}

	PE_Video video {};
	IOPlatformExpert *pe = IOService::getPlatform();
	if (!pe || pe->getConsoleInfo(&video) != kIOReturnSuccess) return false;

	const uint64_t consolePhys = rdna4fbprimary::consolePhysicalAddress(video.v_baseAddr);
	const uint64_t height = static_cast<uint64_t>(video.v_height);
	const uint64_t rowBytes = static_cast<uint64_t>(video.v_rowBytes);
	if (height == 0u || rowBytes == 0u || height > (0xffffffffffffffffull / rowBytes)) return false;
	const uint64_t consoleLen = height * rowBytes;

	if (!rdna4fbprimary::validateApertureRange(bar0Phys, bar0Size, consolePhys, consoleLen)) {
		return false;
	}
	if (outBar0Phys) *outBar0Phys = bar0Phys;
	if (outBar0Size) *outBar0Size = bar0Size;
	if (outConsolePhys) *outConsolePhys = consolePhys;
	if (outConsoleLen) *outConsoleLen = consoleLen;
	if (outVideo) *outVideo = video;
	return true;
}

}  // namespace

void garnet_primary_fb_notify_driver_ready(GarnetDriver *driver) {
	if (!driver) return;
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->onDriverReady(driver);
	fb->release();
}

void garnet_primary_fb_notify_sleep(GarnetDriver *driver, bool sleeping) {
	(void)driver;
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->onSystemSleep(sleeping);
	fb->release();
}

void garnet_primary_fb_notify_wake(GarnetDriver *driver) {
	if (!driver) return;
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->onSystemWake(driver);
	fb->release();
}

void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *driver) {
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->disarmFams2ForSleep(driver);
	fb->release();
}

void garnet_primary_fb_disarm_fams2_for_fault() {
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->disarmFams2ForFault();
	fb->release();
}

void garnet_primary_fb_block_system_transitions(bool shutdown) {
	if (shutdown) gSystemDisplayShutdown = true;
	__atomic_store_n(&gSystemDisplayTransitionsBlocked, true, __ATOMIC_SEQ_CST);
}

void garnet_primary_fb_resume_system_transitions() {
	if (!gSystemDisplayShutdown) __atomic_store_n(&gSystemDisplayTransitionsBlocked, false, __ATOMIC_SEQ_CST);
}

bool garnet_primary_fb_transitions_blocked() {
	return system_display_transitions_blocked();
}

uint32_t garnet_primary_fb_active_otg() {
	return __atomic_load_n(&gPrimaryActiveOtg, __ATOMIC_ACQUIRE);
}

bool garnet_primary_fb_hdr_state(uint32_t *refWhiteNitsOut) {
	const bool active = __atomic_load_n(&gPrimaryHdrActive, __ATOMIC_ACQUIRE) != 0u;
	if (refWhiteNitsOut) {
		*refWhiteNitsOut = active ? __atomic_load_n(&gPrimaryHdrRefWhiteNits, __ATOMIC_ACQUIRE) : 0u;
	}
	return active;
}

void garnet_primary_fb_drain_system_transitions() {
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (fb) {
		fb->drainSystemTransitions();
		fb->release();
	}
	GarnetDisplayNub::drainSystemTransitions();
}

void garnet_primary_fb_notify_vbl(uint32_t otg) {
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->onHardwareVbl(otg);
	fb->release();
}

void garnet_primary_fb_notify_hpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
	AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
	if (!fb) return;
	fb->onHardwareHpd(hpd, isShortPulse, senseHigh);
	fb->release();
}

IOMemoryDescriptor *rdna4_scanout_descriptor(bool viaFramebuffer) {
	if (viaFramebuffer) {
		AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb();
		if (!fb) return nullptr;
		IODeviceMemory *mem = fb->getVRAMRange();
		fb->release();
		return mem;
	}
	GarnetDriver *driver = retain_driver();
	if (!driver) return nullptr;
	rdna4peer::Snapshot snap {};
	const bool ok = driver->snapshotDisplayState(&snap);
	driver->release();
	if (!ok || snap.consolePhysBase == 0u || snap.console.length == 0u) return nullptr;
	return IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(snap.consolePhysBase),
	                                 static_cast<IOPhysicalLength>(snap.console.length));
}

bool AMDGarnetPrimaryFramebuffer::captureConsoleAndBar0(IOPCIDevice *pci) {
	PE_Video video {};
	uint64_t bar0Phys = 0u, bar0Size = 0u, consolePhys = 0u, consoleLen = 0u;
	if (!read_console_and_bar0(pci, &bar0Phys, &bar0Size, &consolePhys, &consoleLen, &video)) {
		return false;
	}
	fBar0Phys = bar0Phys;
	fBar0Size = bar0Size;
	fConsolePhys = consolePhys;
	fConsoleLen = consoleLen;

	const uint32_t w = static_cast<uint32_t>(video.v_width);
	const uint32_t h = static_cast<uint32_t>(video.v_height);
	const uint32_t rb = static_cast<uint32_t>(video.v_rowBytes);
	rebuildModeTable(w, h, rb);
	fCurrentMode = static_cast<IODisplayModeID>(fModeTable.activeModeId);
	fCurrentDepth = 0;
	return true;
}

namespace {

struct MmioAccess {
	volatile uint32_t *rmmio;
	size_t rmmioDwords;
	uint32_t seg1Base;
	uint32_t seg2Base;
	uint32_t seg3Base;
	uint32_t mp1Seg1Base;
	IOMemoryMap *tempMap;
};

bool acquire_mmio(IOPCIDevice *pci, GarnetDriver *driver, MmioAccess *out) {
	if (!out) return false;
	*out = MmioAccess {};
	out->seg1Base = 0x00c0u;
	out->seg2Base = rdna4aux::kDefaultDmuSeg2Base;
	out->seg3Base = 0x9000u;
	out->mp1Seg1Base = 0u;
	if (driver && pci && driver->getProvider() == pci) {
		const amdgpu::DeviceContext *dc = driver->deviceContext();
		if (dc && dc->rmmio && dc->rmmioSize >= 0x40000u) {
			out->rmmio = dc->rmmio;
			out->rmmioDwords = dc->rmmioSize / 4u;
			if (dc->ip.isResolved(amdgpu::IPBlock::MP1, 1)) {
				out->mp1Seg1Base = dc->ip.getBase(amdgpu::IPBlock::MP1, 1);
			}
		}
		IpDiscovery::IpEntry e {};
		if (driver->ipDisc().isValid() && driver->ipDisc().findIp(IpDiscovery::HwDmu, 0, e) && e.numBases >= 3u) {
			out->seg1Base = e.bases[1];
			out->seg2Base = e.bases[2];
			if (e.numBases >= 4u) out->seg3Base = e.bases[3];
		}
		IpDiscovery::IpEntry mp1 {};
		if (out->mp1Seg1Base == 0u && driver->ipDisc().isValid() &&
		    driver->ipDisc().findIp(IpDiscovery::HwMp1, 0, mp1) && mp1.numBases >= 2u) {
			out->mp1Seg1Base = mp1.bases[1];
		}
	}
	if (!out->rmmio && pci) {
		IODeviceMemory *bar5 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
		if (!bar5) return false;
		IOMemoryMap *m = bar5->map();
		if (!m) return false;
		out->tempMap = m;
		out->rmmio = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
		out->rmmioDwords = m->getLength() / 4u;
	}
	return out->rmmio != nullptr && out->rmmioDwords >= 0x10000u;
}

void release_mmio(MmioAccess &m) {
	if (m.tempMap) {
		m.tempMap->release();
		m.tempMap = nullptr;
	}
	m.rmmio = nullptr;
	m.rmmioDwords = 0u;
}

bool dcn41_abs_allowed(uint32_t absDw) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

uint32_t aux_mmio_read(void *cookie, uint32_t seg2Off) {
	const auto *c = static_cast<const MmioAccess *>(cookie);
	if (!c || !c->rmmio || rdna4modeset::is_read_hazard_seg(2u, seg2Off)) return 0xffffffffu;
	const uint64_t dw = static_cast<uint64_t>(c->seg2Base) + seg2Off;
	if (dw >= c->rmmioDwords) return 0xffffffffu;
	return c->rmmio[dw];
}

bool aux_mmio_write(void *cookie, uint32_t seg2Off, uint32_t value) {
	const auto *c = static_cast<const MmioAccess *>(cookie);
	if (!c || !c->rmmio) return false;
	// Strictly allow writes ONLY inside the DCN41 DP_AUX0..3 register window (seg2 + 0x16b2..0x1716).
	if (seg2Off < rdna4aux::kAuxBase0 || seg2Off > (rdna4aux::kAuxBase0 + 4u * rdna4aux::kAuxStride - 1u))
		return false;
	const uint64_t dw = static_cast<uint64_t>(c->seg2Base) + seg2Off;
	if (dw >= c->rmmioDwords) return false;
	// Never read back AUX_SW_DATA after writing: it is an auto-incrementing FIFO port.
	c->rmmio[dw] = value;
	return true;
}

uint64_t aux_now_us(void *) {
	uint64_t t = 0u, ns = 0u;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return ns / 1000ULL;
}

void aux_delay_us(void *, uint32_t us) {
	if (us >= 1000u) IOSleep(us / 1000u);
	else IODelay(us);
}

void ddcpad_sleep_ms(void *, uint32_t ms) {
	if (ms) IOSleep(ms);
}

// HDMI DDC I2C fallback environment for rdna4dr::ddc_read (dispread_flow.h).
struct HdmiDdcEnv {
	const MmioAccess *m;
	bool ref;
	uint32_t rd(uint32_t baseIdx, uint32_t off) const {
		if (!m || !m->rmmio || rdna4modeset::is_read_hazard_seg(baseIdx, off)) return 0xffffffffu;
		const uint64_t base = (baseIdx == 1u) ? m->seg1Base : m->seg2Base;
		const uint64_t dw = base + off;
		return (dw < m->rmmioDwords) ? m->rmmio[dw] : 0xffffffffu;
	}
	void wr2(uint32_t off, uint32_t value) {
		if (!m || !m->rmmio) { ref = true; return; }
		const uint32_t absDw = m->seg2Base + off;
		if (absDw >= m->rmmioDwords || !dcn41_abs_allowed(absDw)) { ref = true; return; }
		m->rmmio[absDw] = value;
	}
	bool refused() const { return ref; }
	void delay_us(uint32_t us) const { aux_delay_us(nullptr, us); }
};

__attribute__((noinline))
bool read_hdmi_edid_i2c(const MmioAccess &m, const rdna4ddcpad::DdcPadHw &padHw,
                        uint32_t hpdHint, uint32_t linkHint, uint8_t *outBuf, size_t *outLen,
                        int32_t exactLine = -1) {
	if (!outBuf || !outLen) return false;
	*outLen = 0u;
	uint32_t lines[rdna4ddcpad::kMaxDdcLines] {};
	const uint32_t lineCount = rdna4ddcpad::build_ddc_probe_order(hpdHint, linkHint, exactLine, lines);
	for (uint32_t li = 0u; li < lineCount; ++li) {
		const uint32_t line = lines[li];
		bool wasAux = false;
		const bool havePad = rdna4ddcpad::is_ddc_pad_aux(padHw, static_cast<uint8_t>(line), &wasAux);
		if (havePad) (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(line), true);
		HdmiDdcEnv env { &m, false };
		const rdna4dr::DdcResult b0 = rdna4dr::ddc_read(env, line, 0u);
		if (b0.status != RDNA4DR_OK || !rdna4edidmodes::baseBlockValid(b0.data)) {
			if (havePad && wasAux) (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(line), false);
			continue;
		}
		memcpy(outBuf, b0.data, rdna4edidmodes::BlockSize);
		size_t totalBlocks = 1u;
		size_t declared = outBuf[126];
		if (declared > rdna4edidmodes::MaxBlocks - 1u) declared = rdna4edidmodes::MaxBlocks - 1u;
		for (size_t b = 1u; b <= declared; ++b) {
			const rdna4dr::DdcResult bx = rdna4dr::ddc_read(env, line, static_cast<uint32_t>(b));
			if (bx.status != RDNA4DR_OK || !rdna4edidmodes::blockChecksumOk(bx.data)) break;
			if (b >= 2u && rdna4edidmodes::baseBlockValid(bx.data) &&
			    memcmp(bx.data, outBuf, rdna4edidmodes::BlockSize) == 0) break;
			memcpy(outBuf + b * rdna4edidmodes::BlockSize, bx.data, rdna4edidmodes::BlockSize);
			totalBlocks = b + 1u;
		}
		*outLen = totalBlocks * rdna4edidmodes::BlockSize;
		return true;
	}
	return false;
}

// ---- SMU DAL mailbox helpers (disjoint from PPSMC; serialized via shared SmuSeq lock) ----
bool dal_send_msg(const MmioAccess &m, uint32_t msg, uint32_t param, uint32_t *outArg) {
	const uint32_t regMsg = rdna4dal::resolve_reg(m.mp1Seg1Base, rdna4dal::kMp1DalMsgOff, rdna4dal::kRegMsg);
	const uint32_t regArg = rdna4dal::resolve_reg(m.mp1Seg1Base, rdna4dal::kMp1DalArgOff, rdna4dal::kRegArg);
	const uint32_t regResp = rdna4dal::resolve_reg(m.mp1Seg1Base, rdna4dal::kMp1DalRespOff, rdna4dal::kRegResp);
	if (!m.rmmio || regMsg >= m.rmmioDwords || regArg >= m.rmmioDwords || regResp >= m.rmmioDwords)
		return false;
	amdgpu::SmuSeq seq;
	if (!seq.held) return false;
	const uint32_t pre = m.rmmio[regResp];
	if (pre == 0u || pre == 0xffffffffu) return false;
	m.rmmio[regResp] = 0u;
	m.rmmio[regArg] = param;
	m.rmmio[regMsg] = msg;
	(void)m.rmmio[regMsg];
	for (uint32_t i = 0u; i < 500u; ++i) {
		const uint32_t resp = m.rmmio[regResp];
		if (resp != 0u) {
			if (outArg) *outArg = m.rmmio[regArg];
			return resp == rdna4dal::kRespOk;
		}
		IOSleep(1u);
	}
	return false;
}

uint32_t dal_query_clk_max_khz(const MmioAccess &m, uint32_t clkId) {
	uint32_t arg = 0u;
	if (!dal_send_msg(m, rdna4dal::kMsgGetDpmFreqByIndex, (clkId << 16) | rdna4dal::kIndexAll, &arg))
		return 0u;
	const uint32_t count = rdna4dal::level_count(arg);
	if (count == 0u || count > rdna4dal::kDpmMaxLevels) return 0u;
	uint32_t maxMhz = 0u;
	for (uint32_t idx = 0u; idx < count; ++idx) {
		uint32_t val = 0u;
		if (dal_send_msg(m, rdna4dal::kMsgGetDpmFreqByIndex, (clkId << 16) | idx, &val)) {
			const uint32_t mhz = rdna4dal::level_mhz(val);
			if (mhz > maxMhz) maxMhz = mhz;
		}
	}
	return maxMhz * 1000u;
}

bool dal_raise_clocks(const MmioAccess &m, uint32_t dispClkKhz, uint32_t dppClkKhz,
                      uint32_t maxDispKhz, uint32_t maxDppKhz) {
	const uint32_t dispMhz = (dispClkKhz + 999u) / 1000u;
	const uint32_t dppMhz = (dppClkKhz + 999u) / 1000u;
	if (maxDispKhz > 0u && dispMhz * 1000u > maxDispKhz) return false;
	if (maxDppKhz > 0u && dppMhz * 1000u > maxDppKhz) return false;

	// Raise DISPCLK first, then DPPCLK (Linux dcn401_clk_mgr order).
	if (!dal_send_msg(m, rdna4dal::kMsgSetHardMinByFreq,
	                  rdna4dal::param_hardmin(rdna4dal::kClkDispclk, dispMhz), nullptr))
		return false;
	if (!dal_send_msg(m, rdna4dal::kMsgSetHardMinByFreq,
	                  rdna4dal::param_hardmin(rdna4dal::kClkDppclk, dppMhz), nullptr))
		return false;
	const uint32_t wantMask = (1u << rdna4dal::kClkDispclk) | (1u << rdna4dal::kClkDppclk);
	for (uint32_t i = 0u; i < 100u; ++i) {
		uint32_t st = 0u;
		if (dal_send_msg(m, rdna4dal::kMsgReturnHardMinStatus, 0u, &st) &&
		    (st & wantMask) == wantMask)
			break;
		IOSleep(2u);
	}
	if (m.rmmio && rdna4dal::kRegDfs1 < m.rmmioDwords) {
		const uint32_t pll = m.rmmio[rdna4dal::kRegPllReq];
		const uint32_t d0 = m.rmmio[rdna4dal::kRegDfs0];
		const uint32_t d1 = m.rmmio[rdna4dal::kRegDfs1];
		const uint32_t regDentist = rdna4dal::resolve_reg(m.seg1Base, rdna4dal::kDmuDentistOff, rdna4dal::kRegDentist);
		const uint32_t dent = regDentist < m.rmmioDwords ? m.rmmio[regDentist] : 0xffffffffu;
		const uint32_t vco = rdna4dal::vco_khz(pll);
		const uint32_t curDisp = rdna4dal::dfs_did_ok(d0) ? rdna4dal::did_khz(vco, d0) : 0u;
		const uint32_t curDpp  = rdna4dal::dfs_did_ok(d1) ? rdna4dal::did_khz(vco, d1) : 0u;
		RDNA4LOG("primaryfb: SMU clocks req DISP=%uMHz DPP=%uMHz -> live DISP=%ukHz DPP=%ukHz (dent=0x%08x d0=0x%x d1=0x%x)",
		         dispMhz, dppMhz, curDisp, curDpp, dent, d0, d1);
	}
	return true;
}

// ---- DMUB inbox1 command submission for DP PHY transmitter control ----
bool dmub_submit_one(const MmioAccess &m, const struct dcn41_dmub_cmd &cmd) {
	if (rdna4dcn::dcn_dal_dmub_faulted()) return false;
	if (rdna4dcn::dcn_dal_dmub_active())
		return rdna4dcn::dcn_dal_dmub_submit_batch(&cmd, 1u, 500000u) == DCN41_OK;
	if (!m.rmmio) return false;
	// Exact DCN 4.1 DMCUB offsets from dcn41_regs.h (matches dcn41_dmub.c::dcn41_dmub_probe).
	const uint32_t rCntl   = m.seg2Base + DCN41_DMCUB_CNTL;
	const uint32_t rCntl2  = m.seg2Base + DCN41_DMCUB_CNTL2;
	const uint32_t rScr0   = m.seg2Base + DCN41_DMCUB_SCRATCH0;
	const uint32_t rIbBase = m.seg2Base + DCN41_DMCUB_INBOX1_BASE_ADDRESS;
	const uint32_t rIbSize = m.seg2Base + DCN41_DMCUB_INBOX1_SIZE;
	const uint32_t rIbWptr = m.seg2Base + DCN41_DMCUB_INBOX1_WPTR;
	const uint32_t rIbRptr = m.seg2Base + DCN41_DMCUB_INBOX1_RPTR;
	const uint32_t rCw4Off = m.seg2Base + DCN41_DMCUB_REGION3_CW4_OFFSET;
	const uint32_t rCw4Hi  = m.seg2Base + DCN41_DMCUB_REGION3_CW4_OFFSET_HIGH;
	const uint32_t rCw4Bas = m.seg2Base + DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS;
	const uint32_t rCw4Top = m.seg2Base + DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS;
	const uint32_t rR4Off  = m.seg2Base + DCN41_DMCUB_REGION4_OFFSET;
	const uint32_t rR4Hi   = m.seg2Base + DCN41_DMCUB_REGION4_OFFSET_HIGH;
	const uint32_t rR4Top  = m.seg2Base + DCN41_DMCUB_REGION4_TOP_ADDRESS;
	const uint32_t rFbBase = m.seg2Base + DCN41_DCN_VM_FB_LOCATION_BASE;
	if (rFbBase >= m.rmmioDwords) return false;

	const uint32_t cntl  = m.rmmio[rCntl];
	const uint32_t cntl2 = m.rmmio[rCntl2];
	const uint32_t scr0  = m.rmmio[rScr0];
	const uint32_t ibBase = m.rmmio[rIbBase];
	const uint32_t ibSize = m.rmmio[rIbSize];
	const uint32_t wptr   = m.rmmio[rIbWptr];
	const uint32_t rptr   = m.rmmio[rIbRptr];

	if ((cntl & DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK) == 0u) return false;
	if ((cntl2 & DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK) != 0u) return false;
	if ((scr0 & DCN41_DMUB_BOOT_MAILBOX_RDY) == 0u) return false;
	if (ibSize < DCN41_DMUB_CMD_SIZE || (ibSize % DCN41_DMUB_CMD_SIZE) != 0u || ibSize > 0x10000u) return false;
	if (rptr != wptr || wptr >= ibSize || (wptr % DCN41_DMUB_CMD_SIZE) != 0u) return false;

	// Locate inbox1 ring in VRAM via CW4 (cached window) or REGION4 (uncached window), matching dcn41_dmub.c.
	uint64_t ringMc = 0ULL;
	const uint32_t cw4Top = m.rmmio[rCw4Top];
	const uint32_t cw4Base = m.rmmio[rCw4Bas] & DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS__DMCUB_REGION3_CW4_BASE_ADDRESS_MASK;
	const uint32_t cw4TopAddr = cw4Top & DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_TOP_ADDRESS_MASK;
	const uint32_t inboxM = ibBase & DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS__DMCUB_REGION3_CW4_BASE_ADDRESS_MASK;
	const uint32_t r4Top = m.rmmio[rR4Top];
	const uint32_t r4TopAddr = r4Top & DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_TOP_ADDRESS_MASK;

	if ((cw4Top & DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_ENABLE_MASK) != 0u &&
	    ibBase != DCN41_DMUB_REGION4_INBOX1_BASE && inboxM >= cw4Base &&
	    static_cast<uint64_t>(inboxM) + ibSize - 1ULL <= cw4TopAddr) {
		const uint64_t cw4Mc = (static_cast<uint64_t>(m.rmmio[rCw4Hi] & 0xffffu) << 32) | m.rmmio[rCw4Off];
		ringMc = cw4Mc + (inboxM - cw4Base);
	} else if (ibBase == DCN41_DMUB_REGION4_INBOX1_BASE &&
	           (r4Top & DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK) != 0u &&
	           (ibSize - 1u) <= r4TopAddr) {
		ringMc = (static_cast<uint64_t>(m.rmmio[rR4Hi] & 0xffffu) << 32) | m.rmmio[rR4Off];
	} else {
		return false;
	}

	const uint64_t fbMc = static_cast<uint64_t>(m.rmmio[rFbBase] & DCN41_DCN_VM_FB_LOCATION_BASE__FB_BASE_MASK) << 24;
	if (ringMc < fbMc) return false;
	const uint64_t slotVramOff = (ringMc - fbMc) + wptr;

	uint32_t dwords[16] {};
	memcpy(dwords, &cmd, sizeof(dwords));
	if (!rdna4_vram_write_mm(slotVramOff, dwords, 16u)) return false;

	const uint32_t nextWptr = (wptr + DCN41_DMUB_CMD_SIZE) % ibSize;
	if (!dcn41_abs_allowed(rIbWptr)) return false;
	m.rmmio[rIbWptr] = nextWptr;
	(void)m.rmmio[rIbWptr];

	for (uint32_t i = 0u; i < 50000u; ++i) {
		if (m.rmmio[rIbRptr] == nextWptr) return true;
		IODelay(10u);
	}
	return false;
}

uint32_t mmio_rd_seg(const MmioAccess *m, uint32_t segIdx, uint32_t off) {
	if (!m || !m->rmmio || rdna4modeset::is_read_hazard_seg(segIdx, off)) return 0xffffffffu;
	const uint32_t base = (segIdx == 1u) ? m->seg1Base : (segIdx == 3u) ? m->seg3Base : m->seg2Base;
	const uint64_t dw = static_cast<uint64_t>(base) + off;
	return (dw < m->rmmioDwords) ? m->rmmio[dw] : 0xffffffffu;
}

bool mmio_wr_seg(const MmioAccess *m, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!m || !m->rmmio) return false;
	const uint32_t base = (segIdx == 1u) ? m->seg1Base : (segIdx == 3u) ? m->seg3Base : m->seg2Base;
	const uint64_t dw = static_cast<uint64_t>(base) + off;
	if (dw >= m->rmmioDwords || dw > UINT32_MAX || !dcn41_abs_allowed(static_cast<uint32_t>(dw))) return false;
	// Never read back FIFO data ports (e.g. VPG_GENERIC_PACKET_DATA) after writing.
	m->rmmio[dw] = val;
	return true;
}

struct ModesetCtx {
	MmioAccess mmio;
	rdna4aux::ActiveOutput out;
	uint32_t maxDispClkKhz;
	uint32_t maxDppClkKhz;
	uint32_t pixelClockKhz;
};

bool modeset_dmub_submit(void *cookie, const uint32_t cmdDwords[16]) {
	const auto *c = static_cast<const ModesetCtx *>(cookie);
	if (!c || !cmdDwords) return false;
	struct dcn41_dmub_cmd cmd {};
	memcpy(&cmd, cmdDwords, sizeof(cmd));
	return dmub_submit_one(c->mmio, cmd);
}

uint32_t modeset_rd_seg(void *cookie, uint32_t segIdx, uint32_t off) {
	const auto *c = static_cast<const ModesetCtx *>(cookie);
	return c ? mmio_rd_seg(&c->mmio, segIdx, off) : 0xffffffffu;
}

bool modeset_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
	const auto *c = static_cast<const ModesetCtx *>(cookie);
	return c ? mmio_wr_seg(&c->mmio, segIdx, off, val) : false;
}

uint32_t cursor_rd_seg2(void *cookie, uint32_t seg2Off) {
	return mmio_rd_seg(static_cast<const MmioAccess *>(cookie), 2u, seg2Off);
}

bool cursor_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
	return mmio_wr_seg(static_cast<const MmioAccess *>(cookie), 2u, seg2Off, val);
}

bool azalia_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
	const auto *m = static_cast<const MmioAccess *>(cookie);
	if (!m || !m->rmmio || !rdna4audio::isAzaliaEndpointSeg2(seg2Off)) return false;
	const uint64_t dw = static_cast<uint64_t>(m->seg2Base) + seg2Off;
	if (dw >= m->rmmioDwords || dw > UINT32_MAX) return false;
	const uint32_t absDw = static_cast<uint32_t>(dw);
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	}
	m->rmmio[absDw] = val;
	return true;
}

uint32_t det_mmio_read_seg1(void *cookie, uint32_t seg1Off) {
	return mmio_rd_seg(static_cast<const MmioAccess *>(cookie), 1u, seg1Off);
}

bool det_mmio_write_seg1(void *cookie, uint32_t seg1Off, uint32_t val) {
	return mmio_wr_seg(static_cast<const MmioAccess *>(cookie), 1u, seg1Off, val);
}

uint32_t det_mmio_read_seg3(void *cookie, uint32_t seg3Off) {
	return mmio_rd_seg(static_cast<const MmioAccess *>(cookie), 3u, seg3Off);
}

bool det_mmio_write_seg3(void *cookie, uint32_t seg3Off, uint32_t val) {
	return mmio_wr_seg(static_cast<const MmioAccess *>(cookie), 3u, seg3Off, val);
}

bool modeset_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
	const auto *c = static_cast<const ModesetCtx *>(cookie);
	if (!c) return false;
	return dal_raise_clocks(c->mmio, dispClkKhz, dppClkKhz, c->maxDispClkKhz, c->maxDppClkKhz);
}

bool modeset_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                         uint8_t swing, uint8_t preEmph) {
	const auto *c = static_cast<const ModesetCtx *>(cookie);
	if (!c) return false;
	rdna4dpms::DmubCmd pkt {};
	if (!rdna4dpms::build_phy_control_cmd(&pkt, c->out, action, rateCode, lanes,
	                                      swing, preEmph, c->pixelClockKhz)) {
		return false;
	}
	struct dcn41_dmub_cmd cmd {};
	memcpy(&cmd, pkt.dw, sizeof(cmd));
	const bool ok = dmub_submit_one(c->mmio, cmd);
	if (ok && action == 1u && c->out.hpd < rdna4hpd::kMaxHpdPins) {
		// Reclaim HPD/HPD_RX routing if VBIOS DMCUB's DIG1_TRANSMITTER_CONTROL re-claimed it.
		const rdna4hpd::Seg2Hw seg2Hw { const_cast<MmioAccess *>(&c->mmio), cursor_rd_seg2, cursor_wr_seg2, nullptr };
		const rdna4hpd::HpdDestResult rt = rdna4hpd::route_hpd_to_host(seg2Hw, c->out.hpd);
		if (rt.changed || !rt.hostRouted) {
			RDNA4LOG("primaryfb: post-PHY HPD%u interrupt dest 0x%08x -> 0x%08x (host=%u)",
			         c->out.hpd, rt.before, rt.after, rt.hostRouted ? 1u : 0u);
		}
	}
	return ok;
}

__attribute__((noinline))
void log_edid_and_dpcd(const rdna4aux::ActiveOutput &out,
                       const uint8_t *edid, size_t edidLen, bool extWrapped,
                       const rdna4aux::DpcdCaps &dpcd) {
	char monName[14] {};
	rdna4aux::extractMonitorName(edid, edidLen, monName);
	const uint16_t mfg = (edidLen >= 10u) ? static_cast<uint16_t>((edid[8] << 8) | edid[9]) : 0u;
	const uint16_t prod = (edidLen >= 12u) ? static_cast<uint16_t>(edid[10] | (edid[11] << 8)) : 0u;
	const uint8_t declaredExt = (edidLen >= 128u) ? edid[126] : 0u;
	RDNA4LOG("primaryfb: live EDID ok: '%s' mfg=0x%04x prod=0x%04x len=%zuB (declaredExt=%u wrapped=%u) via OTG%u->DIG%u(mode=%u)->AUX%u/HPD%u",
	         monName[0] ? monName : "unknown", mfg, prod, edidLen, declaredExt, extWrapped ? 1u : 0u,
	         out.otg, out.dig, out.digMode, out.aux, out.hpd);

	// Log all parsed EDID/CTA/DisplayID timings (uncapped) so we see every native/high-refresh mode.
	// Heap-allocated to keep kernel stack frames well under the 4 KiB __chkstk_darwin threshold.
	auto *allModes = static_cast<rdna4edidmodes::ModeList *>(IOMalloc(sizeof(rdna4edidmodes::ModeList)));
	if (allModes) {
		bzero(allModes, sizeof(*allModes));
		const size_t nAll = rdna4edidmodes::build(edid, edidLen, 7680u, 4320u, 7680u * 4u, *allModes);
		RDNA4LOG("primaryfb: EDID limits valid=%u refresh=%u..%u mHz maxH=%u Hz maxPclk=%llu Hz totalModes=%zu",
		         allModes->limits.valid ? 1u : 0u, allModes->limits.minRefreshMilliHz,
		         allModes->limits.maxRefreshMilliHz, allModes->limits.maxHHz,
		         static_cast<unsigned long long>(allModes->limits.maxPixelClockHz), nAll);
		for (size_t i = 0u; i < nAll && i < 16u; ++i) {
			const auto &t = allModes->modes[i].timing;
			RDNA4LOG("primaryfb: EDID mode[%zu] src=%u %ux%u@%u.%03uHz pclk=%lluHz htot=%llu vtot=%llu",
			         i, t.source, t.width, t.height, t.refreshMilliHz() / 1000u, t.refreshMilliHz() % 1000u,
			         static_cast<unsigned long long>(t.pixelClockHz),
			         static_cast<unsigned long long>(t.hTotal()), static_cast<unsigned long long>(t.vTotal()));
		}
		IOFree(allModes, sizeof(rdna4edidmodes::ModeList));
	}
	for (size_t blk = 2u; blk * 128u < edidLen; ++blk) {
		const uint8_t *b = edid + blk * 128u;
		RDNA4LOG("primaryfb: EDID block %zu tag=0x%02x ver=0x%02x len=%u: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
		         blk, b[0], b[1], b[2],
		         b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
		         b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
	}
	if (dpcd.valid) {
		RDNA4LOG("primaryfb: DPCD rev=0x%02x maxRate=0x%02x maxLanes=%u tps3=%u tps4=%u fecCap=0x%02x | curRate=0x%02x curLanes=%u curDsc=%u lanes=%02x%02x%02x",
		         dpcd.dpcdRev, dpcd.maxLinkRate, dpcd.maxLaneCount,
		         dpcd.tps3Supported ? 1u : 0u, dpcd.tps4Supported ? 1u : 0u, dpcd.fecCap,
		         dpcd.curLinkBwSet, dpcd.curLaneCountSet, dpcd.curDscEnable,
		         dpcd.laneStatus[0], dpcd.laneStatus[1], dpcd.laneStatus[2]);
		RDNA4LOG("primaryfb: DPCD DSC=%u rev=0x%02x rcBlk=0x%02x rcSz=0x%02x slice1=0x%02x slice2=0x%02x lineDepth=0x%02x blkPred=0x%02x fmt=0x%02x bpc=0x%02x peak0=0x%02x maxW=0x%02x bppInc=0x%02x | extMaxRate=0x%02x extMaxLanes=%u dprxFeat=0x%02x UHBR valid=%u rates=0x%02x | edidMaxBpc=%u",
		         dpcd.dscSupported ? 1u : 0u, dpcd.dscRev, dpcd.dscRcBufBlkSize, dpcd.dscRcBufSize,
		         dpcd.dscSliceCap1, dpcd.dscSliceCap2, dpcd.dscLineBufDepth, dpcd.dscBlockPred,
		         dpcd.dscColorFormatCap, dpcd.dscColorDepthCap, dpcd.dscPeakThroughput0,
		         dpcd.dscMaxSliceWidth, dpcd.dscMinBppInc, dpcd.extMaxLinkRate, dpcd.extMaxLaneCount,
		         dpcd.dprxFeature, dpcd.uhbrValid ? 1u : 0u, dpcd.uhbrRates,
		         rdna4edidmodes::edidMaxBpc(edid, edidLen));
	}
}

}  // namespace

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::queryClockCaps(IOPCIDevice *pci, GarnetDriver *driver) {
	if (!pci || !driver || driver->getProvider() != pci) return;
	MmioAccess m {};
	if (!acquire_mmio(pci, driver, &m)) return;
	const uint32_t dispMax = dal_query_clk_max_khz(m, rdna4dal::kClkDispclk);
	const uint32_t dppMax = dal_query_clk_max_khz(m, rdna4dal::kClkDppclk);
	release_mmio(m);
	if (dispMax > 0u) fMaxDispClkKhz = dispMax;
	if (dppMax > 0u) fMaxDppClkKhz = dppMax;
	if (fMaxDispClkKhz || fMaxDppClkKhz) {
		RDNA4LOG("primaryfb: SMU DAL clock caps DISPCLK=%u kHz DPPCLK=%u kHz",
		         fMaxDispClkKhz, fMaxDppClkKhz);
	}
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::rebuildModeTable(uint32_t w, uint32_t h, uint32_t rb) {
	const bool canDpSwitch = fActiveOutput.found && fActiveOutput.isDp &&
	                         fActiveOutput.auxValid && fDpcdCaps.valid;
	uint32_t synthArg = 1u;
	const bool synthPresent = PE_parse_boot_argn("garnet-synth-modes", &synthArg, sizeof(synthArg));
	const bool synthModes = canDpSwitch && rdna4fbprimary::synth_modes_enabled(synthPresent, synthArg);
	uint64_t maxPixClkHz = 600000000ULL;
	if (canDpSwitch) {
		maxPixClkHz = rdna4modeset::maxSupportedPixelClockHz(
		    fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz, /*allowRetrain=*/true, /*allowDsc=*/true);
	}
	rdna4edidmodes::parseCtaColorCaps(fEdidLen ? fEdid : nullptr, fEdidLen, &fCtaCaps);
	// Keep hardware modes at native console geometry so GarnetMetal accelerated scanout stays 1:1
	// while macOS CoreDisplay/WindowServer automatically generates all HiDPI scaled resolution tiers
	// across every exposed refresh rate.
	rdna4fbprimary::buildModeTable(fEdidLen ? fEdid : nullptr, fEdidLen, w, h, rb, &fModeTable,
	                               maxPixClkHz, /*sameSizeOnly=*/true,
	                               /*synthesizeRefreshSteps=*/synthModes);
	publishTimingRangeProperty();
	refreshAudioAndVrrCapsLocked();
	RDNA4LOG("primaryfb: mode table built: %zu modes (maxPixClk=%llu Hz, canDpSwitch=%u, synth=%u, activeId=%u)",
	         fModeTable.list.count, static_cast<unsigned long long>(maxPixClkHz),
	         canDpSwitch ? 1u : 0u, synthModes ? 1u : 0u, fModeTable.activeModeId);
	for (size_t i = 0u; i < fModeTable.list.count && i < 16u; ++i) {
		const auto &m = fModeTable.list.modes[i];
		RDNA4LOG("primaryfb:   modeId=%u %ux%u@%u.%03uHz pclk=%lluHz src=%u",
		         m.modeId, m.timing.width, m.timing.height,
		         m.timing.refreshMilliHz() / 1000u, m.timing.refreshMilliHz() % 1000u,
		         static_cast<unsigned long long>(m.timing.pixelClockHz), m.timing.source);
	}
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::publishTimingRangeProperty() {
	if (!fHdrAdvGate) return;
	const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
	const bool canDpSwitch = fActiveOutput.found && fActiveOutput.isDp &&
	                         fActiveOutput.auxValid && fDpcdCaps.valid;
	const uint64_t maxPclk = canDpSwitch
	                             ? rdna4modeset::maxSupportedPixelClockHz(
	                                   fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz, true, true)
	                             : 600000000ULL;
	uint64_t maxBwBps = 17280000000ULL; // HBR2 4-lane default
	if (fDpcdCaps.valid) {
		const uint8_t r = (fDpcdCaps.extMaxLinkRate > fDpcdCaps.maxLinkRate)
		                      ? fDpcdCaps.extMaxLinkRate : fDpcdCaps.maxLinkRate;
		const uint8_t l = (fDpcdCaps.extMaxLaneCount > fDpcdCaps.maxLaneCount)
		                      ? fDpcdCaps.extMaxLaneCount : fDpcdCaps.maxLaneCount;
		const uint64_t kbps = rdna4aux::payloadKbps8b10b(r, l);
		if (kbps > 0ULL) maxBwBps = kbps * 1000ULL;
	}
	const rdna4fbprimary::TimingRangeCaps caps =
	    rdna4fbprimary::buildTimingRangeCaps(sinkBpc, fLinkBpcCap, fCtaCaps, maxPclk, maxBwBps);

	IODisplayTimingRangeV2 tr {};
	tr.version = kIOTimingRangeV2;
	tr.minPixelClock = 25000000ULL;
	tr.maxPixelClock = caps.maxPixelClockHz;
	tr.supportedSyncFlags = kIORangeSupportsSeparateSyncs;
	tr.supportedSignalLevels = kIORangeSupportsSignal_0700_0300;
	tr.minFrameRate = (fModeTable.list.limits.valid && fModeTable.list.limits.minRefreshMilliHz >= 1000u)
	                      ? (fModeTable.list.limits.minRefreshMilliHz / 1000u) : 24u;
	tr.maxFrameRate = (fModeTable.list.limits.valid && fModeTable.list.limits.maxRefreshMilliHz >= 1000u)
	                      ? (fModeTable.list.limits.maxRefreshMilliHz / 1000u) : 240u;
	tr.maxHorizontalTotal = 16384u;
	tr.maxVerticalTotal = 8192u;
	tr.minHorizontalActiveClocks = 640u;
	tr.maxHorizontalActiveClocks = 7680u;
	tr.minHorizontalBlankingClocks = 40u;
	tr.maxHorizontalBlankingClocks = 4096u;
	tr.minVerticalActiveClocks = 480u;
	tr.maxVerticalActiveClocks = 4320u;
	tr.minVerticalBlankingClocks = 16u;
	tr.maxVerticalBlankingClocks = 2048u;
	tr.supportedPixelEncoding = caps.supportedPixelEncoding;
	tr.supportedBitsPerColorComponent = caps.supportedBitsPerColorComponent;
	tr.supportedColorimetryModes = caps.supportedColorimetryModes;
	tr.supportedDynamicRangeModes = caps.supportedDynamicRangeModes;
	tr.maxBandwidth = caps.maxBandwidthBps;
	if (fDpcdCaps.valid && fDpcdCaps.dscSupported) {
		const uint8_t effBpc = (sinkBpc < fLinkBpcCap) ? sinkBpc : fLinkBpcCap;
		tr.dscMinSliceHeight = 8u;
		tr.dscMaxSliceHeight = 120u;
		tr.dscMinSliceWidth = 320u;
		tr.dscMaxSliceWidth = rdna4aux::dscMaxSliceWidthPx(fDpcdCaps.dscMaxSliceWidth);
		tr.dscMinSlicePerLine = 1u;
		tr.dscMaxSlicePerLine = 4u;
		tr.dscMinBPC = 8u;
		tr.dscMaxBPC = effBpc;
		tr.dscMinBPP = 8u;
		tr.dscMaxBPP = 15u;
		tr.dscVBR = 0u;
		tr.dscBlockPredEnable = (fDpcdCaps.dscBlockPred & 1u);
	}
	if (OSData *data = OSData::withBytes(&tr, static_cast<unsigned int>(sizeof(tr)))) {
		setProperty(kIOFBTimingRangeKey, data);
		data->release();
	}
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::publishAttrTelemetry() {
	if (!fTelemetryLock || !fTelemetry) return;
	char buf[768];
	IOLockLock(fTelemetryLock);
	rdna4fbprimary::formatFbAttrSeen(*fTelemetry, buf, sizeof(buf));
	IOLockUnlock(fTelemetryLock);
	setProperty("Garnet,FbAttrSeen", buf);
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::recordAttrTelemetry(uint8_t op, IOSelect attribute,
                                                      uintptr_t value) {
	if (!fTelemetryLock || !fTelemetry) return;
	IOLockLock(fTelemetryLock);
	rdna4fbprimary::fbTelemetryRecordAttr(*fTelemetry, op, static_cast<uint32_t>(attribute),
	                                      static_cast<uint64_t>(value));
	if (attribute == kIOFBHDRMetaDataAttribute) {
		rdna4fbprimary::fbTelemetryRecordHdrm(*fTelemetry, /*validatedV1=*/false);
	}
	IOLockUnlock(fTelemetryLock);
	publishAttrTelemetry();
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::recordGammaTelemetry(UInt32 channelCount, UInt32 dataCount,
                                                       UInt32 dataWidth, void *data, bool syncToVBL) {
	if (!fTelemetryLock || !fTelemetry) return;
	uint32_t firstSample = 0u, lastSample = 0u;
	if (data && dataCount > 0u && channelCount > 0u) {
		if (dataWidth == 8u) {
			const auto *p = static_cast<const uint8_t *>(data);
			firstSample = p[0];
			lastSample = p[dataCount - 1u];
		} else if (dataWidth == 16u) {
			const auto *p = static_cast<const uint16_t *>(data);
			firstSample = p[0];
			lastSample = p[dataCount - 1u];
		}
	}
	IOLockLock(fTelemetryLock);
	rdna4fbprimary::fbTelemetryRecordGamma(*fTelemetry, channelCount, dataCount, dataWidth,
	                                       syncToVBL, firstSample, lastSample);
	IOLockUnlock(fTelemetryLock);
	publishAttrTelemetry();
}

void AMDGarnetPrimaryFramebuffer::publishHdrAtomicStateLocked(bool active, uint32_t refWhiteNits) {
	__atomic_store_n(&gPrimaryHdrRefWhiteNits, active ? refWhiteNits : 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPrimaryHdrActive, active ? 1u : 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(GarnetDriver *knownDriver,
                                                           IOIndex effectiveDepth,
                                                           const void *existingModesetHw) {
	const bool dpmsOff = __atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE);
	const bool wantHdr = !fStopping && !dpmsOff && fActiveOutput.found && fActiveOutput.isDp &&
	                     fActiveOutput.dig < 4u &&
	                     rdna4fbprimary::hdr10_preconditions_met(
	                         fHdr10Gate, fCtaCaps, fActiveLinkBpc,
	                         static_cast<int32_t>(effectiveDepth), fHdrRequested);
	if (!wantHdr && !fHdr10Active) return;

	auto applyWithHw = [&](const rdna4modeset::Hw &hw) {
		if (wantHdr) {
			rdna4modeset::HdrMeta meta {};
			uint32_t refWhite = rdna4modeset::kDefaultHdrRefWhiteNits;
			if (fHdrMetaValid) {
				rdna4modeset::hdrMetaFromAppleV1(fHdrMetaV1Raw, &meta, &refWhite);
			} else {
				meta = rdna4modeset::defaultBt2020HdrMeta();
			}
			bool usedVsc = false;
			if (rdna4modeset::enterHdr10Signaling(hw, fActiveOutput, fDpcdCaps,
			                                      fActiveLinkBpc, meta, &usedVsc)) {
				fHdr10Active = true;
				fHdrRefWhiteNits = refWhite;
				publishHdrAtomicStateLocked(true, refWhite);
				RDNA4LOG("primaryfb: HDR10 signaling ON (DIG%u bpc=%u vsc=%u%s maxL=%u cll=%u fall=%u refWhite=%u)",
				         fActiveOutput.dig, fActiveLinkBpc, usedVsc ? 1u : 0u,
				         usedVsc ? "" : " [no DPCD 0x2210 bit3: VSC colorimetry omitted]",
				         meta.maxLuminance, meta.maxCll, meta.maxFall, refWhite);
			}
		} else {
			publishHdrAtomicStateLocked(false, 0u);
			(void)rdna4modeset::exitHdr10Signaling(hw, fActiveOutput);
			fHdr10Active = false;
			fHdrRefWhiteNits = 0u;
			RDNA4LOG("primaryfb: HDR10 signaling OFF (DIG%u)", fActiveOutput.dig);
		}
	};

	if (existingModesetHw) {
		applyWithHw(*static_cast<const rdna4modeset::Hw *>(existingModesetHw));
		return;
	}
	if (!fPci) {
		if (!wantHdr) {
			publishHdrAtomicStateLocked(false, 0u);
			fHdr10Active = false;
			fHdrRefWhiteNits = 0u;
		}
		return;
	}
	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
	if (ctx) {
		bzero(ctx, sizeof(*ctx));
		if (acquire_mmio(fPci, driver, &ctx->mmio)) {
			ctx->out = fActiveOutput;
			rdna4modeset::Hw hw {};
			hw.cookie = ctx;
			hw.rdSeg = modeset_rd_seg;
			hw.wrSeg = modeset_wr_seg;
			hw.nowUs = aux_now_us;
			hw.delayUs = aux_delay_us;
			applyWithHw(hw);
			release_mmio(ctx->mmio);
		} else if (!wantHdr) {
			publishHdrAtomicStateLocked(false, 0u);
			fHdr10Active = false;
			fHdrRefWhiteNits = 0u;
		}
		IOFree(ctx, sizeof(ModesetCtx));
	}
	if (ownDriver) driver->release();
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::refreshAudioAndVrrCapsLocked() {
	rdna4edidmodes::DetailedTiming curTiming {};
	const bool haveTiming = rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &curTiming);
	rdna4dcn::audioRefreshCapabilities(this, fAudioState,
	                                   fEdidLen ? fEdid : nullptr, fEdidLen, fActiveOutput);
	rdna4dcn::vrrRefreshCapabilities(this, fVrrState,
	                                 fEdidLen ? fEdid : nullptr, fEdidLen, fDpcdCaps,
	                                 haveTiming ? &curTiming : nullptr);
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::syncAudioAndVrrLocked(
    GarnetDriver *knownDriver,
    const rdna4edidmodes::DetailedTiming *overrideTiming,
    const void *existingModesetHw) {
	if (!fAudioState.gateEnabled && !fVrrState.gateEnabled) return;
	if (fStopping || __atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE) ||
	    system_display_transitions_blocked() || !fActiveOutput.found) {
		return;
	}
	rdna4edidmodes::DetailedTiming timing {};
	bool haveTiming = false;
	if (overrideTiming) {
		timing = *overrideTiming;
		haveTiming = true;
	} else {
		haveTiming = rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &timing);
	}
	const uint64_t pclkHz = haveTiming ? timing.pixelClockHz : 0ULL;
	const uint8_t dpRate = fActiveLinkRate ? fActiveLinkRate
	                                       : (fDpcdCaps.valid ? fDpcdCaps.curLinkBwSet : 0x1eu);

	auto runWithHw = [&](const rdna4modeset::Hw &hw, MmioAccess *mmio) {
		if (fAudioState.gateEnabled && mmio) {
			const rdna4audio::AudioHw audHw { mmio, cursor_rd_seg2, cursor_wr_seg2, azalia_wr_seg2 };
			(void)rdna4dcn::audioApply(this, fAudioState, audHw, fActiveOutput, pclkHz, dpRate);
		}
		if (fVrrState.gateEnabled && haveTiming) {
			(void)rdna4dcn::vrrApply(this, fVrrState, hw, fActiveOutput, timing);
		}
	};

	if (existingModesetHw) {
		const auto &hw = *static_cast<const rdna4modeset::Hw *>(existingModesetHw);
		auto *ctx = static_cast<ModesetCtx *>(hw.cookie);
		runWithHw(hw, ctx ? &ctx->mmio : nullptr);
		return;
	}
	if (!fPci) return;
	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
	if (ctx) {
		bzero(ctx, sizeof(*ctx));
		if (acquire_mmio(fPci, driver, &ctx->mmio)) {
			ctx->out = fActiveOutput;
			rdna4modeset::Hw hw {};
			hw.cookie = ctx;
			hw.rdSeg = modeset_rd_seg;
			hw.wrSeg = modeset_wr_seg;
			hw.nowUs = aux_now_us;
			hw.delayUs = aux_delay_us;
			runWithHw(hw, &ctx->mmio);
			release_mmio(ctx->mmio);
		}
		IOFree(ctx, sizeof(ModesetCtx));
	}
	if (ownDriver) driver->release();
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::teardownAudioAndVrrLocked(
    GarnetDriver *knownDriver, const char *reason, const void *existingModesetHw) {
	if (!fAudioState.active && !fVrrState.active) return;
	rdna4edidmodes::DetailedTiming timing {};
	const uint32_t nominalVTotal = rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &timing)
	                                   ? static_cast<uint32_t>(timing.vTotal()) : 0u;

	auto runWithHw = [&](const rdna4modeset::Hw &hw, MmioAccess *mmio) {
		if (fVrrState.active) {
			rdna4dcn::vrrTeardown(this, fVrrState, hw, fActiveOutput, nominalVTotal, reason);
		}
		if (fAudioState.active && mmio) {
			const rdna4audio::AudioHw audHw { mmio, cursor_rd_seg2, cursor_wr_seg2, azalia_wr_seg2 };
			rdna4dcn::audioTeardown(this, fAudioState, audHw, fActiveOutput, reason);
		}
	};

	if (existingModesetHw) {
		const auto &hw = *static_cast<const rdna4modeset::Hw *>(existingModesetHw);
		auto *ctx = static_cast<ModesetCtx *>(hw.cookie);
		runWithHw(hw, ctx ? &ctx->mmio : nullptr);
		return;
	}
	if (!fPci) {
		fVrrState.active = false;
		fAudioState.active = false;
		return;
	}
	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
	if (ctx) {
		bzero(ctx, sizeof(*ctx));
		if (acquire_mmio(fPci, driver, &ctx->mmio)) {
			ctx->out = fActiveOutput;
			rdna4modeset::Hw hw {};
			hw.cookie = ctx;
			hw.rdSeg = modeset_rd_seg;
			hw.wrSeg = modeset_wr_seg;
			hw.nowUs = aux_now_us;
			hw.delayUs = aux_delay_us;
			runWithHw(hw, &ctx->mmio);
			release_mmio(ctx->mmio);
		} else {
			fVrrState.active = false;
			fAudioState.active = false;
		}
		IOFree(ctx, sizeof(ModesetCtx));
	}
	if (ownDriver) driver->release();
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::readLiveHardwareEdid(IOPCIDevice *pci, GarnetDriver *driver) {
	if (!pci) return false;
	MmioAccess m {};
	if (!acquire_mmio(pci, driver, &m)) return false;

	const rdna4aux::Io io { &m, aux_mmio_read, aux_mmio_write, aux_now_us, aux_delay_us };
	const rdna4ddcpad::DdcPadHw padHw { &m, cursor_rd_seg2, cursor_wr_seg2, ddcpad_sleep_ms };
	uint64_t consoleVramOff = rdna4aux::kNoConsoleVramOff;
	if (fConsolePhys != 0u && fBar0Phys != 0u && fConsolePhys >= fBar0Phys) {
		consoleVramOff = fConsolePhys - fBar0Phys;
	} else {
		uint64_t bar0Phys = 0u, consolePhys = 0u;
		if (read_console_and_bar0(pci, &bar0Phys, nullptr, &consolePhys, nullptr, nullptr) &&
		    consolePhys >= bar0Phys) {
			consoleVramOff = consolePhys - bar0Phys;
		}
	}
	const rdna4aux::ActiveOutput out = rdna4aux::detectActiveOutput(io, consoleVramOff);
	fActiveOutput = out;
	__atomic_store_n(&gPrimaryActiveOtg, out.found ? out.otg : 4u, __ATOMIC_RELEASE);
	if (out.found && out.isDp && out.dig < 4u && out.otg < 4u) {
		const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t fb = out.otg * rdna4modeset::kSeg2FmtStride;
		const uint32_t pfmt = aux_mmio_read(&m, rdna4modeset::kSeg2Dp0PixelFormat + db);
		const uint32_t msaCol = aux_mmio_read(&m, rdna4modeset::kSeg2Dp0MsaColorim + db);
		const uint32_t fmtBd = aux_mmio_read(&m, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb);
		const uint32_t fmtCtl = aux_mmio_read(&m, rdna4modeset::kSeg2Fmt0Control + fb);
		if (pfmt != 0xffffffffu) {
			fActiveLinkBpc = rdna4modeset::decodeDpPixelFormatBpc(pfmt);
		}
		RDNA4LOG("primaryfb: GOP DP color OTG%u/DIG%u bpc=%u pfmt=0x%08x msaCol=0x%08x fmtBd=0x%08x fmtCtl=0x%08x",
		         out.otg, out.dig, fActiveLinkBpc, pfmt, msaCol, fmtBd, fmtCtl);
	}
	bool gotEdid = false;
	auto *tmpEdid = static_cast<uint8_t *>(IOMalloc(rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks));
	if (tmpEdid) {
		bzero(tmpEdid, rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks);
		if (out.found && out.isDp && out.auxValid) {
			size_t tmpLen = 0u;
			bool extWrapped = false;
			rdna4aux::AuxDiag diag {};
			uint32_t rc = rdna4aux::kIoError;
			for (uint32_t tryIdx = 0u; tryIdx < 3u; ++tryIdx) {
				rc = rdna4aux::readEdidOverAux(io, out.aux, out.hpd, tmpEdid,
				                               rdna4edidmodes::MaxBlocks, &tmpLen, &extWrapped, &diag);
				if (rc == rdna4aux::kOk && tmpLen >= rdna4edidmodes::BlockSize) break;
				IOSleep(5u);
			}
			if ((rc != rdna4aux::kOk || tmpLen < rdna4edidmodes::BlockSize) &&
			    out.aux < rdna4ddcpad::kMaxDdcLines &&
			    rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(out.aux), false)) {
				rc = rdna4aux::readEdidOverAux(io, out.aux, out.hpd, tmpEdid,
				                               rdna4edidmodes::MaxBlocks, &tmpLen, &extWrapped, &diag);
			}
			rdna4aux::DpcdCaps dpcd {};
			(void)rdna4aux::readDpcdCaps(io, out.aux, out.hpd, &dpcd);
			fDpcdCaps = dpcd;
			if (dpcd.valid) {
				fActiveLinkRate = dpcd.curLinkBwSet;
				fActiveDscOn = (dpcd.curDscEnable & 1u) != 0u;
			}
			if (rc == rdna4aux::kOk && tmpLen >= rdna4edidmodes::BlockSize) {
				memcpy(fEdid, tmpEdid, tmpLen);
				fEdidLen = tmpLen;
				gotEdid = true;
				log_edid_and_dpcd(out, fEdid, fEdidLen, extWrapped, fDpcdCaps);
			} else if (out.aux < rdna4ddcpad::kMaxDdcLines &&
			           read_hdmi_edid_i2c(m, padHw, out.hpd, out.link, tmpEdid, &tmpLen, static_cast<int32_t>(out.aux)) &&
			           tmpLen >= rdna4edidmodes::BlockSize) {
				memcpy(fEdid, tmpEdid, tmpLen);
				fEdidLen = tmpLen;
				gotEdid = true;
				RDNA4LOG("primaryfb: passive DP++ I2C EDID succeeded on DDC%u (%zu B)", out.aux, tmpLen);
			} else {
				if (out.aux < rdna4ddcpad::kMaxDdcLines) {
					(void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(out.aux), false);
				}
				RDNA4LOG("primaryfb: live DP AUX%u/HPD%u EDID failed rc=%u (ctl=0x%08x arb=0x%08x sw=0x%08x sts=0x%08x hpd=0x%08x OTG%u DIG%u seg2=0x%x)",
				         out.aux, out.hpd, rc, diag.ctl, diag.arb, diag.sw, diag.sts, diag.hpd,
				         out.otg, out.dig, m.seg2Base);
			}
		} else if (out.found && !out.isDp) {
			size_t tmpLen = 0u;
			if (read_hdmi_edid_i2c(m, padHw, out.hpd, out.link, tmpEdid, &tmpLen) &&
			    tmpLen >= rdna4edidmodes::BlockSize) {
				memcpy(fEdid, tmpEdid, tmpLen);
				fEdidLen = tmpLen;
				gotEdid = true;
				log_edid_and_dpcd(out, fEdid, fEdidLen, false, fDpcdCaps);
			} else {
				RDNA4LOG("primaryfb: live HDMI DDC EDID read failed (OTG%u DIG%u mode=%u HPD%u)",
				         out.otg, out.dig, out.digMode, out.hpd);
			}
		} else {
			RDNA4LOG("primaryfb: active output detect found=%u isDp=%u auxValid=%u (OTG%u DIG%u mode=%u HPD%u seg2=0x%x)",
			         out.found ? 1u : 0u, out.isDp ? 1u : 0u, out.auxValid ? 1u : 0u,
			         out.otg, out.dig, out.digMode, out.hpd, m.seg2Base);
		}
		IOFree(tmpEdid, rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks);
	}
	release_mmio(m);
	return gotEdid;
}

bool AMDGarnetPrimaryFramebuffer::allow30Bit() const {
	const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
	const bool canUpgradeDp = fActiveOutput.found && fActiveOutput.isDp;
	const uint8_t effLinkBpc = rdna4fbprimary::effective30BitLinkBpc(canUpgradeDp, fActiveLinkBpc, fLinkBpcCap);
	return rdna4fbprimary::fb30_allowed(fFb30Gate, sinkBpc, effLinkBpc);
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::clearConsoleVram(uint32_t bytes) {
	if (!fConsolePhys || !fConsoleLen || bytes == 0u) return;
	const uint64_t len = (static_cast<uint64_t>(bytes) < fConsoleLen) ? static_cast<uint64_t>(bytes) : fConsoleLen;
	IODeviceMemory *mem = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
	                                                static_cast<IOPhysicalLength>(len));
	if (!mem) return;
	IOMemoryMap *map = mem->map(kIOMapWriteCombineCache);
	if (!map) map = mem->map();
	if (map && map->getVirtualAddress() && map->getLength() >= len) {
		bzero(reinterpret_cast<void *>(map->getVirtualAddress()), static_cast<size_t>(len));
	}
	if (map) map->release();
	mem->release();
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::applyPlaneDepthOnlyLocked(IOIndex depth, GarnetDriver *driver) {
	if (!fPci || !fActiveOutput.found || fActiveOutput.otg >= 4u) return false;
	ModesetCtx ctx {};
	if (!acquire_mmio(fPci, driver, &ctx.mmio)) return false;
	ctx.out = fActiveOutput;
	rdna4modeset::Hw hw {};
	hw.cookie = &ctx;
	hw.rdSeg = modeset_rd_seg;
	hw.wrSeg = modeset_wr_seg;
	hw.nowUs = aux_now_us;
	hw.delayUs = aux_delay_us;
	if (depth == 0 && fHdr10Active) {
		syncHdr10SignalingLocked(driver, depth, &hw);
	}
	const bool ok = rdna4modeset::programPlaneFormat(hw, fActiveOutput.otg, static_cast<int32_t>(depth));
	if (ok) {
		syncHdr10SignalingLocked(driver, depth, &hw);
	}
	const uint32_t hb = fActiveOutput.otg * rdna4modeset::kSeg2HubpStride;
	const uint32_t cb = fActiveOutput.otg * rdna4modeset::kSeg2CnvcStride;
	RDNA4LOG("primaryfb: plane depth switch %d -> %d %s (OTG%u hubpCfg=0x%08x cnvcFmt=0x%08x cnvcCtl=0x%08x)",
	         static_cast<int>(fCurrentDepth), static_cast<int>(depth), ok ? "OK" : "FAILED",
	         fActiveOutput.otg,
	         modeset_rd_seg(&ctx, 2u, rdna4modeset::kSeg2Hubp0SurfConfig + hb),
	         modeset_rd_seg(&ctx, 2u, rdna4modeset::kSeg2Cnvc0PixFmt + cb),
	         modeset_rd_seg(&ctx, 2u, rdna4modeset::kSeg2Cnvc0FmtCntl + cb));
	release_mmio(ctx.mmio);
	return ok;
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::applyHardwareModeLocked(const rdna4edidmodes::DetailedTiming &target,
                                                          bool forceRetrain,
                                                          GarnetDriver *knownDriver,
                                                          bool deferPostModePolicy,
                                                          int32_t targetDepth) {
	if (!fPci || !fActiveOutput.found || !fActiveOutput.isDp || !fActiveOutput.auxValid || !fDpcdCaps.valid)
		return false;
	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	if (!driver) {
		RDNA4LOG("primaryfb: setDisplayMode deferred/refused: GarnetDriver not ready yet");
		return false;
	}
	if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
		queryClockCaps(fPci, driver);
	}
	if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
		RDNA4LOG("primaryfb: setDisplayMode refused: SMU DAL clock caps unavailable");
		if (ownDriver) driver->release();
		return false;
	}
	const uint8_t sinkMaxBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
	const rdna4modeset::ModePlan prePlan = rdna4modeset::planMode(
	    target, fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz, /*allowRetrain=*/true, /*allowDsc=*/true,
	    sinkMaxBpc, fLinkBpcCap);
	if (prePlan.tier == rdna4modeset::LinkTier::Unsupported) {
		RDNA4LOG("primaryfb: setDisplayMode refused before teardown: unsupported %ux%u@%u.%03uHz pclk=%lluHz (sinkBpc=%u capBpc=%u dsc=%u rev=0x%02x fmt=0x%02x bpc=0x%02x peak0=0x%02x slice1=0x%02x maxW=0x%02x)",
		         target.width, target.height,
		         target.refreshMilliHz() / 1000u, target.refreshMilliHz() % 1000u,
		         static_cast<unsigned long long>(target.pixelClockHz),
		         sinkMaxBpc, fLinkBpcCap,
		         fDpcdCaps.dscSupported ? 1u : 0u, fDpcdCaps.dscRev, fDpcdCaps.dscColorFormatCap,
		         fDpcdCaps.dscColorDepthCap, fDpcdCaps.dscPeakThroughput0,
		         fDpcdCaps.dscSliceCap1, fDpcdCaps.dscMaxSliceWidth);
		if (ownDriver) driver->release();
		return false;
	}
	auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
	if (!ctx) {
		if (ownDriver) driver->release();
		return false;
	}
	bzero(ctx, sizeof(*ctx));
	if (!acquire_mmio(fPci, driver, &ctx->mmio)) {
		if (ownDriver) driver->release();
		IOFree(ctx, sizeof(ModesetCtx));
		return false;
	}
	ctx->out = fActiveOutput;
	ctx->maxDispClkKhz = fMaxDispClkKhz;
	ctx->maxDppClkKhz = fMaxDppClkKhz;

	rdna4modeset::Hw hw {};
	hw.cookie = ctx;
	hw.rdSeg = modeset_rd_seg;
	hw.wrSeg = modeset_wr_seg;
	hw.raiseClocks = modeset_raise_clocks;
	hw.phyControl = modeset_phy_control;
	hw.nowUs = aux_now_us;
	hw.delayUs = aux_delay_us;
	hw.auxIo = rdna4aux::Io { &ctx->mmio, aux_mmio_read, aux_mmio_write, aux_now_us, aux_delay_us };

	++fUclkWatchGeneration;
	fUclkWatchNeedsArm = false;
	const rdna4det::Hw detHw { &ctx->mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us,
	                           det_mmio_read_seg1, det_mmio_write_seg1,
	                           det_mmio_read_seg3, det_mmio_write_seg3 };
	if (fFams2State.fams2Armed || fFams2State.subvpArmed || fFams2State.mallTouched || fFams2State.dalsmcArmed) {
		const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(driver);
		disarmFams2Locked(driver, &detHw, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/!pinned);
	}
	teardownAudioAndVrrLocked(driver, "modeset", &hw);

	const rdna4modeset::ApplyResult r = rdna4modeset::applyMode(
	    hw, fActiveOutput, fDpcdCaps, target, fMaxDispClkKhz, fMaxDppClkKhz,
	    /*allowRetrain=*/true, /*allowDsc=*/true, forceRetrain,
	    sinkMaxBpc, fLinkBpcCap, targetDepth);

	if (r.status == rdna4modeset::kOk) {
		(void)rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &fDpcdCaps);
		fActiveLinkRate = fDpcdCaps.curLinkBwSet;
		fActiveDscOn = ((fDpcdCaps.curDscEnable & 1u) != 0u) ||
		               (r.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12);
		fActiveLinkBpc = r.bpcUsed ? r.bpcUsed : 8u;
		fActiveDscBppX16 = fActiveDscOn ? r.dscBppX16 : 0u;
		const IOIndex effDepth = (targetDepth >= 0) ? static_cast<IOIndex>(targetDepth) : fCurrentDepth;
		syncHdr10SignalingLocked(driver, effDepth, &hw);
		syncAudioAndVrrLocked(driver, &target, &hw);
		if (!deferPostModePolicy) {
			configureDmlFams2AndDetLocked(driver, detHw, &target, fActiveDscOn);
			updateUclkPolicyLocked(driver, detHw,
			                       target.width, static_cast<uint32_t>(target.hTotal()),
			                       target.height, static_cast<uint32_t>(target.vTotal()),
			                       target.pixelClockHz, fActiveDscOn);
		}
		const uint32_t db = fActiveOutput.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t link = (fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig;
		const uint32_t be = link * rdna4modeset::kSeg2DigStride;
		const uint32_t fb = fActiveOutput.otg * rdna4modeset::kSeg2FmtStride;
		const uint32_t cb = fActiveOutput.otg * rdna4modeset::kSeg2CnvcStride;
		RDNA4LOG("primaryfb: setDisplayMode HW OK: %ux%u@%u.%03uHz (measured=%u.%03uHz, tier=%u, rate=0x%02x, bpc=%u, dsc=%u, link=%u, lanes=%02x%02x%02x, blank_idle_us=%u)",
		         target.width, target.height, target.refreshMilliHz() / 1000u, target.refreshMilliHz() % 1000u,
		         r.measuredMilliHz / 1000u, r.measuredMilliHz % 1000u, static_cast<unsigned>(r.tierUsed),
		         fActiveLinkRate, fActiveLinkBpc, fActiveDscOn ? 1u : 0u, link,
		         fDpcdCaps.laneStatus[0], fDpcdCaps.laneStatus[1], fDpcdCaps.laneStatus[2], r.blankIdleUs);
		RDNA4LOG("primaryfb:   regs stream=0x%08x vidM=0x%06x vidN=0x%06x dphy=0x%08x pfmt=0x%08x msaCol=0x%08x fmtBd=0x%08x vbid=0x%08x gsp11=0x%08x",
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0VidM + db) & 0xffffffu,
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0VidN + db) & 0xffffffu,
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0DphyCntl + be),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0PixelFormat + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0MsaColorim + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0MsaVbidMisc + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0Gsp11Cntl + db));
		const uint32_t dscBase = fActiveOutput.otg * rdna4modeset::kSeg2DscStride;
		const uint32_t odmB = fActiveOutput.otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t hb = fActiveOutput.otg * rdna4modeset::kSeg2HubpStride;
		RDNA4LOG("primaryfb:   dsc pg=0x%08x vpgPwr=0x%08x cfg0=0x%08x st=0x%08x optcFmt=0x%08x hubpB0=0x%08x hubpCfg=0x%08x cnvcFmt=0x%08x fifo=0x%08x vtim=0x%08x",
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Domain16PgStat + fActiveOutput.otg * 2u),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Vpg0MemPwr + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dscc0Cfg0 + dscBase),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dscc0Status + dscBase),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2OptcDataFmt + odmB),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2HubpReq0Blank0 + hb),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Hubp0SurfConfig + hb),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Cnvc0PixFmt + cb),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db),
		         modeset_rd_seg(ctx, 2u, rdna4modeset::kSeg2Dp0VidTiming + db));
	} else {
		RDNA4LOG("primaryfb: setDisplayMode HW FAILED status=%u (target=%ux%u@%u.%03uHz, measured=%u.%03uHz, tier=%u, rolledBack=%u)",
		         r.status, target.width, target.height,
		         target.refreshMilliHz() / 1000u, target.refreshMilliHz() % 1000u,
		         r.measuredMilliHz / 1000u, r.measuredMilliHz % 1000u,
		         static_cast<unsigned>(r.tierUsed), r.rolledBack ? 1u : 0u);
	}

	release_mmio(ctx->mmio);
	if (ownDriver) driver->release();
	IOFree(ctx, sizeof(ModesetCtx));
	return r.status == rdna4modeset::kOk;
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::applyDpmsLocked(bool wantOn, GarnetDriver *knownDriver, bool systemWake) {
	if (!fDpmsAllowed || fStopping || system_display_transitions_blocked() || !fPci ||
	    !fActiveOutput.found) {
		return false;
	}
	const bool curOff = __atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE);
	if (wantOn && !curOff) return true;
	if (!wantOn && curOff) return true;

	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	struct DriverGuard {
		GarnetDriver *d;
		bool owned;
		~DriverGuard() { if (owned && d) d->release(); }
	} driverGuard { driver, ownDriver };

	const uint32_t pclkKhz = currentPixelClockKhz();
	const uint32_t wakePclkKhz = (!fActiveOutput.isDp && fHdmiDpmsSaved.valid)
	                                 ? fHdmiDpmsSaved.pixelClockKhz
	                                 : pclkKhz;
	// Read live OTG_CONTROL BEFORE pausing HPD/VBL/cursor so even <= 600 MHz HPO
	// HDMI 2.1 FRL outputs fail closed with strictly zero register writes.
	uint32_t liveOtgCtrl = 0u;
	if (!fActiveOutput.isDp && fActiveOutput.otg < 4u) {
		MmioAccess probeMmio {};
		if (!acquire_mmio(fPci, driver, &probeMmio)) return false;
		liveOtgCtrl = mmio_rd_seg(&probeMmio, 2u,
		                          rdna4modeset::kSeg2Otg0Control +
		                              fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
		release_mmio(probeMmio);
		if (liveOtgCtrl == 0xffffffffu) return false;
	}
	const rdna4dpms::OutputKind kind =
	    rdna4dpms::classify_output(fActiveOutput, liveOtgCtrl, wantOn ? wakePclkKhz : pclkKhz);
	if (kind == rdna4dpms::OutputKind::HdmiFrl) {
		RDNA4LOG("primaryfb: DPMS %s refused — HDMI FRL/HPO lacks proven caps (otgCtrl=0x%08x pclk=%ukHz, software blanking)",
		         wantOn ? "ON" : "OFF", liveOtgCtrl, wantOn ? wakePclkKhz : pclkKhz);
		return false;
	}
	if (!rdna4dpms::can_hw_dpms_kind(kind)) {
		return false;
	}
	if (kind == rdna4dpms::OutputKind::HdmiTmds &&
	    ((!wantOn && pclkKhz == 0u) || (wantOn && !fHdmiDpmsSaved.valid))) {
		return false;
	}

	auto restoreCursorAfterDpms = [&]() {
		if (!fCursorLock) return;
		IOLockLock(fCursorLock);
		fCursorDpmsSuspended = false;
		if (fCursorHwAvailable) {
			fCursorNeedsProgram = true;
			if (fDpmsSavedCursorVisible && fCursorW > 0u && fCursorH > 0u) {
				MmioAccess mmio {};
				if (acquire_mmio(fPci, driver, &mmio)) {
					const rdna4cursor::CursorHw hw { &mmio, cursor_rd_seg2, cursor_wr_seg2 };
					const rdna4cursor::CursorPlaneConfig cfg {
						fCursorPipe, fCursorMcAddr, fCursorW, fCursorH,
						fCursorX, fCursorY, fCursorHotX, fCursorHotY,
						currentPixelClockKhz(), true,
					};
					if (rdna4cursor::program_cursor_plane(hw, cfg)) {
						fCursorVisible = true;
						fCursorNeedsProgram = false;
					}
					release_mmio(mmio);
				}
			}
		}
		IOLockUnlock(fCursorLock);
	};

	auto restoreVblAfterDpms = [&]() {
		if (!__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE)) {
			syncHardwareVbl(true);
		}
		bool vblWanted = false;
		if (fVblLock) {
			IOLockLock(fVblLock);
			vblWanted = fVblEnabled && !fStopping;
			IOLockUnlock(fVblLock);
		}
		if (vblWanted && fVblTimer) {
			fVblTimer->enable();
			fVblTimer->setTimeoutUS(vblInitialTimeoutUs());
		}
	};

	if (!wantOn) {
		// Suppress HPD auto-recovery before blanking PHY so DPMS-off never triggers link recovery.
		if (fHpdLock) {
			IOLockLock(fHpdLock);
			(void)fHpdState.setDpmsOff(true, hpdNowMs());
			IOLockUnlock(fHpdLock);
		}
		// Pause hardware VBL IRQ + timer and drain any in-flight VBL callback while display sleeps.
		syncHardwareVbl(false);
		vblDispatchDrain();
		if (fVblTimer) {
			fVblTimer->disable();
			fVblTimer->cancelTimeout();
		}
		if (fCursorLock) {
			IOLockLock(fCursorLock);
			fDpmsSavedCursorVisible = fCursorVisible;
			fCursorDpmsSuspended = true;
			if (fCursorHwAvailable) {
				disableCursorLocked(driver);
				fCursorNeedsProgram = true;
			}
			IOLockUnlock(fCursorLock);
		}

		if (fFams2State.fams2Armed || fFams2State.subvpArmed || fFams2State.mallTouched || fFams2State.dalsmcArmed) {
			++fUclkWatchGeneration;
			fUclkWatchNeedsArm = false;
			const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
			                    (driver && pinUclkForModesetLocked(driver));
			disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::DpmsOff, /*pinUclk=*/!pinned);
		}

		bool ok = false;
		auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
		if (ctx) {
			bzero(ctx, sizeof(*ctx));
			if (acquire_mmio(fPci, driver, &ctx->mmio)) {
				ctx->out = fActiveOutput;
				ctx->pixelClockKhz = pclkKhz;
				rdna4modeset::Hw hw {};
				hw.cookie = ctx;
				hw.rdSeg = modeset_rd_seg;
				hw.wrSeg = modeset_wr_seg;
				hw.phyControl = modeset_phy_control;
				hw.dmubSubmit = modeset_dmub_submit;
				hw.nowUs = aux_now_us;
				hw.delayUs = aux_delay_us;
				hw.auxIo = rdna4aux::Io { &ctx->mmio, aux_mmio_read, aux_mmio_write,
				                          aux_now_us, aux_delay_us };
				teardownAudioAndVrrLocked(driver, "dpms-off", &hw);
				if (kind == rdna4dpms::OutputKind::Dp) {
					if (fHdr10Active) {
						publishHdrAtomicStateLocked(false, 0u);
						(void)rdna4modeset::exitHdr10Signaling(hw, fActiveOutput);
						fHdr10Active = false;
						fHdrRefWhiteNits = 0u;
					}
					const rdna4dpms::OffResult off = rdna4dpms::dpStreamOff(hw, fActiveOutput);
					ok = off.streamBlanked || off.phyDisabled;
					RDNA4LOG("primaryfb: DPMS OFF (blank=%u d3=%u phyOff=%u, OTG%u DIG%u AUX%u)",
					         off.streamBlanked ? 1u : 0u, off.sinkD3Written ? 1u : 0u,
					         off.phyDisabled ? 1u : 0u,
					         fActiveOutput.otg, fActiveOutput.dig, fActiveOutput.aux);
				} else {
					const rdna4dpms::OffResult off =
					    rdna4dpms::hdmiTmdsOff(hw, fActiveOutput, pclkKhz, &fHdmiDpmsSaved);
					if (off.refusedFrl) {
						RDNA4LOG("primaryfb: HDMI DPMS OFF refused — live HPO/FRL mux active (OTG%u DIG%u)",
						         fActiveOutput.otg, fActiveOutput.dig);
					} else {
						ok = off.streamBlanked || off.phyDisabled;
						RDNA4LOG("primaryfb: HDMI TMDS DPMS OFF (blank=%u phyOff=%u pclk=%ukHz OTG%u DIG%u HPD%u)",
						         off.streamBlanked ? 1u : 0u, off.phyDisabled ? 1u : 0u,
						         pclkKhz, fActiveOutput.otg, fActiveOutput.dig, fActiveOutput.hpd);
					}
				}
				release_mmio(ctx->mmio);
			}
			IOFree(ctx, sizeof(ModesetCtx));
		}
		if (ok) {
			__atomic_store_n(&fDpmsOff, true, __ATOMIC_RELEASE);
			const bool secActive = rdna4dcn::autoSecondaryIsActive();
			if (driver) {
				if (garnets3::dpms_may_unpin_uclk(/*primaryBlanked=*/true, secActive)) {
					if (driver->dpmsReleaseUclkPin(true) == kIOReturnSuccess &&
					    fUclkFloor == UclkFloor::Pinned) {
						fUclkFloor = UclkFloor::MayBeLowered;
					}
				}
				driver->noteDisplayActiveCount(
				    garnets3::gpu_active_display_count(/*primaryActive=*/false, secActive));
			}
		} else {
			if (fHpdLock) {
				IOLockLock(fHpdLock);
				(void)fHpdState.setDpmsOff(false, hpdNowMs());
				IOLockUnlock(fHpdLock);
			}
			// Failed DPMS-off must restore cursor + VBL so WindowServer never freezes.
			restoreCursorAfterDpms();
			restoreVblAfterDpms();
		}
		return ok;
	}

	// DPMS ON: wake GPU from runtime PM before MMIO -> re-pin UCLK before retrain -> restore link, cursor & VBL.
	const bool secActiveWake = rdna4dcn::autoSecondaryIsActive();
	if (driver) {
		driver->noteDisplayActiveCount(
		    garnets3::gpu_active_display_count(/*primaryActive=*/true, secActiveWake));
	}
	if (!pinUclkForModesetLocked(driver, systemWake)) {
		if (driver) {
			driver->noteDisplayActiveCount(
			    garnets3::gpu_active_display_count(/*primaryActive=*/false, secActiveWake));
		}
		return false;
	}
	if (fUclkFloor == UclkFloor::Unmanaged && !fUclkForcePin && driver) {
		(void)driver->dpmsReleaseUclkPin(false);
	}
	bool woke = false;
	if (kind == rdna4dpms::OutputKind::Dp) {
		auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
		if (ctx) {
			bzero(ctx, sizeof(*ctx));
			if (acquire_mmio(fPci, driver, &ctx->mmio)) {
				ctx->out = fActiveOutput;
				rdna4modeset::Hw hw {};
				hw.cookie = ctx;
				hw.rdSeg = modeset_rd_seg;
				hw.wrSeg = modeset_wr_seg;
				hw.nowUs = aux_now_us;
				hw.delayUs = aux_delay_us;
				hw.auxIo = rdna4aux::Io { &ctx->mmio, aux_mmio_read, aux_mmio_write,
				                          aux_now_us, aux_delay_us };
				const rdna4ddcpad::DdcPadHw padHw { &ctx->mmio, cursor_rd_seg2, cursor_wr_seg2, ddcpad_sleep_ms };
				const rdna4dpms::WakePrepResult prep = rdna4dpms::dpmsWakePrepare(hw, fActiveOutput, &padHw);
				RDNA4LOG("primaryfb: DPMS ON wake prep (auxPad=%u d0=%u)",
				         prep.auxPadRestored ? 1u : 0u, prep.sinkD0Written ? 1u : 0u);
				release_mmio(ctx->mmio);
			}
			IOFree(ctx, sizeof(ModesetCtx));
		}

		rdna4edidmodes::DetailedTiming curTiming {};
		if (rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &curTiming)) {
			const int32_t wakeDepth = (fCurrentDepth != 0) ? static_cast<int32_t>(fCurrentDepth) : -1;
			woke = applyHardwareModeLocked(curTiming, /*forceRetrain=*/true, driver,
			                               /*deferPostModePolicy=*/false, wakeDepth);
		}
		if (woke) {
			RDNA4LOG("primaryfb: DPMS ON retrain OK (%ux%u@%u.%03uHz, rate=0x%02x, dsc=%u)",
			         curTiming.width, curTiming.height,
			         curTiming.refreshMilliHz() / 1000u, curTiming.refreshMilliHz() % 1000u,
			         fActiveLinkRate, fActiveDscOn ? 1u : 0u);
		}
	} else {
		auto *ctx = static_cast<ModesetCtx *>(IOMalloc(sizeof(ModesetCtx)));
		if (ctx) {
			bzero(ctx, sizeof(*ctx));
			if (acquire_mmio(fPci, driver, &ctx->mmio)) {
				ctx->out = fActiveOutput;
				ctx->pixelClockKhz = fHdmiDpmsSaved.pixelClockKhz;
				rdna4modeset::Hw hw {};
				hw.cookie = ctx;
				hw.rdSeg = modeset_rd_seg;
				hw.wrSeg = modeset_wr_seg;
				hw.phyControl = modeset_phy_control;
				hw.dmubSubmit = modeset_dmub_submit;
				hw.nowUs = aux_now_us;
				hw.delayUs = aux_delay_us;
				const rdna4dpms::HdmiWakeResult wake =
				    rdna4dpms::hdmiTmdsWake(hw, fActiveOutput, fHdmiDpmsSaved);
				woke = wake.ok;
				if (woke && fActiveOutput.hpd < rdna4hpd::kMaxHpdPins) {
					const rdna4hpd::Seg2Hw seg2Hw { &ctx->mmio, cursor_rd_seg2, cursor_wr_seg2, nullptr };
					(void)rdna4hpd::route_hpd_to_host(seg2Hw, fActiveOutput.hpd);
				}
				if (woke) {
					syncAudioAndVrrLocked(driver, nullptr, &hw);
				}
				RDNA4LOG("primaryfb: HDMI TMDS DPMS ON (ok=%u pclk=%u enc=%u phy=%u stream=%u ufFree=%u pclkKhz=%u OTG%u DIG%u)",
				         wake.ok ? 1u : 0u, wake.pixelClockSet ? 1u : 0u,
				         wake.encoderSetup ? 1u : 0u, wake.phyEnabled ? 1u : 0u,
				         wake.streamUnblanked ? 1u : 0u, wake.underflowFree ? 1u : 0u,
				         fHdmiDpmsSaved.pixelClockKhz, fActiveOutput.otg, fActiveOutput.dig);
				release_mmio(ctx->mmio);
			}
			IOFree(ctx, sizeof(ModesetCtx));
		}
	}

	if (woke) {
		__atomic_store_n(&fDpmsOff, false, __ATOMIC_RELEASE);
		if (fHpdLock) {
			IOLockLock(fHpdLock);
			(void)fHpdState.setDpmsOff(false, hpdNowMs());
			IOLockUnlock(fHpdLock);
		}
		if (fActiveOutput.found && fActiveOutput.hpd < rdna4hpd::kMaxHpdPins) {
			rdna4dcn::primaryHpdRecoverAck(fActiveOutput.hpd);
		}
		restoreCursorAfterDpms();
		// Re-evaluate DET0 & UCLK unpin after runtime HDMI TMDS wake (systemWake calls it right after).
		if (kind == rdna4dpms::OutputKind::HdmiTmds && !systemWake) {
			optimizeDet0AndUclkLocked(driver);
		}
	} else {
		// Keep fDpmsOff == true so subsequent wake/power retries can recover; still resume timer VBL below.
		if (driver) {
			driver->noteDisplayActiveCount(
			    garnets3::gpu_active_display_count(/*primaryActive=*/false, rdna4dcn::autoSecondaryIsActive()));
		}
		RDNA4LOG("primaryfb: DPMS ON failed (kind=%u modeId=%d; keeping DPMS off for retry)",
		         static_cast<unsigned>(kind), static_cast<int>(fCurrentMode));
	}
	restoreVblAfterDpms();

	return woke;
}

namespace {
struct UclkDisplayLease {
	GarnetDriver *driver;
	uint64_t token;
	~UclkDisplayLease() { if (token) driver->displayGateEnd(token); }
};

amdgpu::DeviceContext *awakeUclkDevice(GarnetDriver *driver, const amdgpu::SmuSeq &smu) {
	if (!smu.held || !driver) return nullptr;
	auto *dev = driver->deviceContext();
	const auto *bringup = driver->bringupContext();
	return dev && dev->smuOnline && bringup && bringup->dev == dev &&
	       bringup->gfxOffSleepObserved && !bringup->smu.sleepPending &&
	       !bringup->smu.wakeUnverified && !dev->graphicsPowerQuarantined() &&
	       !amdgpu::smu_display_wake_pin_allowed(bringup->smu) ? dev : nullptr;
}

constexpr uint32_t kUclkWatchdogPeriodMs = 50u;
constexpr uint8_t kUclkWatchLeaseMissLimit = 20u;
constexpr uint8_t kUclkRecoveryLimit = 3u;
}

uint64_t AMDGarnetPrimaryFramebuffer::acquireUclkWatchLeaseLocked(GarnetDriver *driver) {
	uint64_t token = 0u;
	const auto entry = getRegistryEntryID();
	if (!fPeerGeneration || !driver || !driver->displayGateBegin(rdna4peer::kLeaseLocalDisplay, entry, &token))
		return 0u;
	rdna4peer::PrimaryView primary {};
	if (driver->queryPrimaryFramebuffer(nullptr, &primary) && primary.fbEntryID == entry &&
	    primary.generation == fPeerGeneration) return token;
	driver->displayGateEnd(token);
	return 0u;
}

bool AMDGarnetPrimaryFramebuffer::pinUclkForModesetLocked(GarnetDriver *driver, bool systemWake) {
	if (fUclkFloor == UclkFloor::Unmanaged && !fUclkForcePin) return true;
	const UclkDisplayLease lease { driver, acquireUclkWatchLeaseLocked(driver) };
	if (!lease.token) return false;
	amdgpu::SmuSeq smu;
	auto *dev = driver->deviceContext();
	auto *bringup = driver->bringupContext();
	if (!smu.held || !dev || !dev->smuOnline || !bringup || bringup->dev != dev || !bringup->gfxOffSleepObserved)
		return false;
	if (amdgpu::smu_display_wake_pin_allowed(bringup->smu)) {
		if (!bringup->smuVersion || !driver->displayWakePciReady() ||
		    amdgpu::smu_repin_uclk_after_wake(*dev, bringup->smu, bringup->smuVersion) != kIOReturnSuccess)
			return false;
	} else {
		if (systemWake || !awakeUclkDevice(driver, smu)) return false;
		if (fUclkFloor != UclkFloor::Pinned && amdgpu::smu_pin_uclk_top(*dev) != kIOReturnSuccess) return false;
	}
	fUclkFloor = UclkFloor::Pinned;
	return true;
}

// Lock order (strictly acyclic):
//   fUclkTimerLock -> fUclkWorkLoop gate -> fDpmsLock -> { fCursorLock, displayGate -> SmuSeq }
// Never acquire fDpmsLock or fCursorLock while holding a displayGate lease, and
// never call IOTimerEventSource::setTimeoutMS()/cancelTimeout() while holding fDpmsLock.
bool AMDGarnetPrimaryFramebuffer::ensureUclkWatchdog() {
	if (!fUclkTimerLock) return false;
	IOLockLock(fUclkTimerLock);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(fUclkTimerLock);
		return false;
	}
	if (fUclkTimer && fUclkWorkLoop) {
		IOLockUnlock(fUclkTimerLock);
		return true;
	}
	IOLockUnlock(fUclkTimerLock);

	IOWorkLoop *wl = IOWorkLoop::workLoop();
	if (!wl) return false;
	IOTimerEventSource *timer =
	    IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::onUclkWatchdog);
	if (!timer) {
		wl->release();
		return false;
	}
	if (wl->addEventSource(timer) != kIOReturnSuccess) {
		timer->release();
		wl->release();
		return false;
	}
	timer->enable();

	bool published = false;
	IOLockLock(fUclkTimerLock);
	if (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) && !fUclkTimer && !fUclkWorkLoop) {
		fUclkWorkLoop = wl;
		fUclkTimer = timer;
		__atomic_store_n(&fUclkTimerReady, 1u, __ATOMIC_RELEASE);
		published = true;
	}
	IOLockUnlock(fUclkTimerLock);
	if (!published) {
		timer->disable();
		timer->cancelTimeout();
		wl->removeEventSource(timer);
		timer->release();
		wl->release();
		return __atomic_load_n(&fUclkTimerReady, __ATOMIC_ACQUIRE) != 0u &&
		       !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
	}
	return true;
}

void AMDGarnetPrimaryFramebuffer::scheduleUclkWatchdogLocked() {
	fUclkWatchArmedGeneration = fUclkWatchGeneration;
	fUclkWatchNeedsArm = true;
	fUclkWatchLeaseMisses = 0u;
	fUclkLeasePinPending = false;
}

void AMDGarnetPrimaryFramebuffer::syncUclkWatchdog() {
	if (!fDpmsLock || !fUclkTimerLock) return;
	bool wantArm = false;
	IOLockLock(fDpmsLock);
	wantArm = !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) &&
	          fUclkWatchNeedsArm &&
	          fUclkWatchArmedGeneration == fUclkWatchGeneration &&
	          fUclkFloor == UclkFloor::MayBeLowered &&
	          fUclkRecoveryAttempts < kUclkRecoveryLimit &&
	          !__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE);
	if (wantArm) fUclkWatchNeedsArm = false;
	IOLockUnlock(fDpmsLock);
	if (!wantArm) return;

	IOLockLock(fUclkTimerLock);
	if (fUclkTimer && !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
		(void)fUclkTimer->setTimeoutMS(kUclkWatchdogPeriodMs);
	}
	IOLockUnlock(fUclkTimerLock);
}

void AMDGarnetPrimaryFramebuffer::onUclkWatchdog(OSObject *owner, IOTimerEventSource *sender) {
	auto *self = OSDynamicCast(AMDGarnetPrimaryFramebuffer, owner);
	if (!self || !sender || !self->fDpmsLock) return;
	bool rearm = false;
	IOLockLock(self->fDpmsLock);
	if (!__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) &&
	    self->fUclkWatchArmedGeneration == self->fUclkWatchGeneration &&
	    self->fUclkFloor == UclkFloor::MayBeLowered && self->fUclkRecoveryAttempts < kUclkRecoveryLimit &&
	    !__atomic_load_n(&self->fDpmsOff, __ATOMIC_ACQUIRE)) {
		if (system_display_transitions_blocked()) {
			rearm = true;
		} else {
			GarnetDriver *driver = retain_driver();
			bool active = false;
			{
				const UclkDisplayLease lease { driver, self->acquireUclkWatchLeaseLocked(driver) };
				if (lease.token) {
					self->fUclkWatchLeaseMisses = 0u;
					bool needFams2Disarm = false;
					auto disarmReason = rdna4fams2rt::DisarmReason::Underflow;
					{
						amdgpu::SmuSeq smu;
						auto *dev = awakeUclkDevice(driver, smu);
						active = dev != nullptr;
						const auto *bringup = driver->bringupContext();
						if (smu.held && bringup && bringup->dev == driver->deviceContext() &&
						    bringup->smu.sleepPending && !bringup->smu.wakeUnverified) active = true;
						uint32_t optcReg = UINT32_MAX;
						const uint32_t activeOtg = self->fActiveOutput.found ? self->fActiveOutput.otg : rdna4det::kNumPipes;
						bool needPin = self->fUclkUnpinTripped || self->fUclkLeasePinPending;
						bool optcProbed = false;
						bool dalFaulted = false;
						bool mmioUnmapped = false;
						if (dev && !needPin) {
							if (self->fFams2State.fams2Armed && rdna4dcn::dcn_dal_dmub_faulted()) {
								self->fUclkUnpinTripped = true;
								dalFaulted = true;
								needPin = true;
							} else {
								MmioAccess mmio {};
								const bool mapped = acquire_mmio(self->fPci, driver, &mmio);
								if (mapped) {
									const rdna4det::Hw hw { &mmio, cursor_rd_seg2, nullptr, nullptr };
									const bool underflow = rdna4det::probe_optc_underflow(hw, activeOtg, 0u, &optcReg);
									release_mmio(mmio);
									optcProbed = true;
									if (underflow) {
										self->fUclkUnpinTripped = true;
										needPin = true;
									}
								} else {
									mmioUnmapped = true;
									needPin = true;
								}
							}
						}
						if (dev && needPin) {
							++self->fUclkRecoveryAttempts;
							if (amdgpu::smu_pin_uclk_top(*dev) == kIOReturnSuccess) {
								self->fUclkFloor = UclkFloor::Pinned;
								self->fUclkLeasePinPending = false;
							}
							needFams2Disarm = (self->fUclkFloor == UclkFloor::Pinned ||
							                   self->fUclkRecoveryAttempts >= kUclkRecoveryLimit);
							if (self->fUclkUnpinTripped) {
								disarmReason = rdna4fams2rt::DisarmReason::Underflow;
								if (optcProbed) {
									RDNA4LOG("primaryfb: UCLK watchdog tripped (OPTC%u=0x%08x, attempt=%u, floor confirmed=%u)",
									         activeOtg, optcReg, self->fUclkRecoveryAttempts,
									         self->fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
								} else if (dalFaulted) {
									RDNA4LOG("primaryfb: UCLK watchdog tripped (DAL DMUB fault, attempt=%u, floor confirmed=%u)",
									         self->fUclkRecoveryAttempts,
									         self->fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
								} else {
									RDNA4LOG("primaryfb: UCLK watchdog underflow retry (attempt=%u, floor confirmed=%u)",
									         self->fUclkRecoveryAttempts,
									         self->fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
								}
							} else {
								disarmReason = rdna4fams2rt::DisarmReason::LeaseContention;
								RDNA4LOG("primaryfb: UCLK watchdog %s (attempt=%u, floor confirmed=%u)",
								         mmioUnmapped ? "MMIO unmapped" : "lease busy",
								         self->fUclkRecoveryAttempts,
								         self->fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
							}
						}
					}
					if (needFams2Disarm) {
						self->disarmFams2Locked(driver, nullptr, disarmReason, /*pinUclk=*/false);
					}
				} else if (driver) {
					rdna4peer::Snapshot snapshot {};
					active = driver->snapshotDisplayState(&snapshot) && snapshot.generation == self->fPeerGeneration;
					if (active) {
						if (self->fUclkWatchLeaseMisses < kUclkWatchLeaseMissLimit) {
							++self->fUclkWatchLeaseMisses;
						}
						if (self->fUclkWatchLeaseMisses >= kUclkWatchLeaseMissLimit) {
							self->fUclkLeasePinPending = true;
							bool needFams2Disarm = false;
							{
								amdgpu::SmuSeq smu;
								auto *dev = awakeUclkDevice(driver, smu);
								if (dev) {
									++self->fUclkRecoveryAttempts;
									if (amdgpu::smu_pin_uclk_top(*dev) == kIOReturnSuccess) {
										self->fUclkFloor = UclkFloor::Pinned;
										self->fUclkLeasePinPending = false;
									}
									needFams2Disarm = (self->fUclkFloor == UclkFloor::Pinned ||
									                   self->fUclkRecoveryAttempts >= kUclkRecoveryLimit);
									RDNA4LOG("primaryfb: UCLK watchdog lease busy (misses=%u, attempt=%u, floor confirmed=%u)",
									         self->fUclkWatchLeaseMisses, self->fUclkRecoveryAttempts,
									         self->fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
								}
							}
							if (needFams2Disarm) {
								self->disarmFams2Locked(driver, nullptr,
								                         self->fUclkUnpinTripped
								                             ? rdna4fams2rt::DisarmReason::Underflow
								                             : rdna4fams2rt::DisarmReason::LeaseContention,
								                         /*pinUclk=*/false);
							}
						}
					}
				}
			}
			if (driver) driver->release();
			if (active && self->fUclkFloor == UclkFloor::MayBeLowered && self->fUclkRecoveryAttempts < kUclkRecoveryLimit)
				rearm = true;
		}
	}
	if (rearm) self->fUclkWatchNeedsArm = false;
	IOLockUnlock(self->fDpmsLock);
	if (rearm && !__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE)) {
		(void)sender->setTimeoutMS(kUclkWatchdogPeriodMs);
	}
}

void AMDGarnetPrimaryFramebuffer::teardownUclkWatchdog() {
	IOTimerEventSource *timer = nullptr;
	IOWorkLoop *wl = nullptr;
	if (fUclkTimerLock) IOLockLock(fUclkTimerLock);
	__atomic_store_n(&fUclkTimerReady, 0u, __ATOMIC_RELEASE);
	timer = fUclkTimer;
	wl = fUclkWorkLoop;
	fUclkTimer = nullptr;
	fUclkWorkLoop = nullptr;
	if (fUclkTimerLock) IOLockUnlock(fUclkTimerLock);

	if (timer) {
		timer->disable();
		timer->cancelTimeout();
		if (wl) wl->removeEventSource(timer);
		timer->release();
	}
	if (wl) wl->release();
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::updateUclkPolicyLocked(GarnetDriver *driver,
                                                         const rdna4det::Hw &detHw,
                                                         uint32_t hActive, uint32_t hTotal,
                                                         uint32_t vActive, uint32_t vTotal,
                                                         uint64_t pixelClockHz, bool dscEnabled) {
	if (!fDpmsLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	const UclkDisplayLease lease { driver, acquireUclkWatchLeaseLocked(driver) };
	if (!lease.token || system_display_transitions_blocked()) return;
	bool needFams2Disarm = false;
	{
		amdgpu::SmuSeq smu;
		auto *smuDev = awakeUclkDevice(driver, smu);
		if (!smuDev) return;

		const uint32_t detBytes = currentDet0BytesLocked();
		const uint32_t detBufUs =
		    rdna4pwr::det0_buffer_us(detBytes, hActive, hTotal, pixelClockHz);
		const uint32_t vbUs = rdna4pwr::vblank_us(vActive, vTotal, hTotal, pixelClockHz);
		const rdna4pwr::Fams2ModeProof fams2Proof = currentFams2ProofLocked();
		const uint32_t activeOtg = fActiveOutput.found ? fActiveOutput.otg : rdna4det::kNumPipes;
		const bool safe = !fUclkUnpinTripped && activeOtg < rdna4det::kNumPipes &&
		    rdna4pwr::uclk_unpin_safe_for_mode(fUclkForcePin, fDet0Expanded, dscEnabled,
		                                       detBufUs, vbUs, fams2Proof);
		if (fUclkFloor != UclkFloor::Pinned) {
			if (amdgpu::smu_pin_uclk_top(*smuDev) != kIOReturnSuccess) {
				fUclkUnpinTripped = true;
				needFams2Disarm = true;
				RDNA4LOG("primaryfb: UCLK floor not confirmed; dynamic UCLK disabled");
			} else {
				fUclkFloor = UclkFloor::Pinned;
			}
		}
		if (!needFams2Disarm) {
			++fUclkWatchGeneration;
			fUclkWatchNeedsArm = false;
			fUclkWatchLeaseMisses = 0u;
			fUclkLeasePinPending = false;
			if (safe) {
				if (!__atomic_load_n(&fUclkTimerReady, __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
				fUclkRecoveryAttempts = 0u;
				uint32_t optcReg = UINT32_MAX;
				if (rdna4det::clear_optc_underflow_before_unpin(detHw, activeOtg)) {
					fUclkFloor = UclkFloor::MayBeLowered;
					const auto unpin = amdgpu::smu_set_uclk_hard_min(*smuDev, 0u);
					const bool underflow = rdna4det::probe_optc_underflow(
					    detHw, activeOtg, unpin == kIOReturnSuccess ? 250000u : 0u, &optcReg);
					if (unpin == kIOReturnSuccess && !underflow) {
						scheduleUclkWatchdogLocked();
						RDNA4LOG("primaryfb: UCLK unpinned cleanly with %u KiB DET%u (%ux%u, dsc=%u, fams2=%u, detBuf=%u us, vblank=%u us, 0 OPTC%u underflows over 250 ms)",
						         detBytes / 1024u, activeOtg, hActive, vActive, dscEnabled ? 1u : 0u,
						         rdna4pwr::fams2_proof_valid(fams2Proof) ? 1u : 0u, detBufUs, vbUs, activeOtg);
						return;
					}
					++fUclkRecoveryAttempts;
					if (amdgpu::smu_pin_uclk_top(*smuDev) == kIOReturnSuccess) fUclkFloor = UclkFloor::Pinned;
				}
				fUclkUnpinTripped = true;
				if (fUclkFloor == UclkFloor::MayBeLowered) scheduleUclkWatchdogLocked();
				else needFams2Disarm = true;
				RDNA4LOG("primaryfb: UCLK guard tripped (OPTC%u=0x%08x, floor confirmed=%u); dynamic UCLK disabled",
				         activeOtg, optcReg, fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
			}
		}
	}
	if (needFams2Disarm) {
		disarmFams2Locked(driver, &detHw, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/false);
	}
}

void AMDGarnetPrimaryFramebuffer::syncFams2AtomicsLocked() {
	const uint32_t live = (fFams2State.fams2Armed || fFams2State.subvpArmed ||
	                       fFams2State.mallTouched || fFams2State.dalsmcArmed) ? 1u : 0u;
	// Sequentially consistent publish pairs with sleep/scanout/cursor fast-path loads
	// to form a strict Dekker barrier without extra lock contention on idle boots.
	__atomic_store_n(&fFams2Live, live, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fSubvpActive, fFams2State.subvpArmed ? 1u : 0u, __ATOMIC_SEQ_CST);
}

void AMDGarnetPrimaryFramebuffer::publishSubvpStatusLocked(GarnetDriver *driver, const char *status) {
	if (!status) status = "off";
	GarnetDriver *d = driver ? driver : retain_driver();
	if (!d) return;
	d->setProperty("Garnet,SubVP", status);
	if (!driver) d->release();
}

rdna4pwr::Fams2ModeProof AMDGarnetPrimaryFramebuffer::currentFams2ProofLocked() const {
	return rdna4fams2rt::kernel_build_proof(fFams2State, fFams2Allowed, fModeGeneration, fUclkUnpinTripped);
}

uint32_t AMDGarnetPrimaryFramebuffer::currentDet0BytesLocked() const {
	if (fFams2State.a3Applied && fFams2State.mainDetSegs > 0u) {
		return fFams2State.mainDetSegs * 65536u;
	}
	return (fActiveOutput.found && fActiveOutput.otg == 0u) ? rdna4pwr::kDet0ExpandedBytes : 0u;
}

void AMDGarnetPrimaryFramebuffer::resetFams2AfterWakeLocked() {
	const bool tripped = fFams2State.underflowLatched;
	fFams2State = {};
	fFams2State.underflowLatched = tripped;
	syncFams2AtomicsLocked();
	publishSubvpStatusLocked(nullptr, fSubvpStage == rdna4pwr::SubvpStage::kOff
	                                      ? "off"
	                                      : (tripped ? "fallback:underflow" : "fallback:wake"));
}

void AMDGarnetPrimaryFramebuffer::disarmFams2Locked(GarnetDriver *driver,
                                                    const rdna4det::Hw *existingHw,
                                                    rdna4fams2rt::DisarmReason reason,
                                                    bool pinUclk) {
	if (!fFams2State.fams2Armed && !fFams2State.subvpArmed &&
	    !fFams2State.mallTouched && !fFams2State.dalsmcArmed) {
		if (reason == rdna4fams2rt::DisarmReason::Underflow) fFams2State.underflowLatched = true;
		return;
	}
	GarnetDriver *d = driver ? driver : retain_driver();
	const bool ownDriver = (driver == nullptr && d != nullptr);
	const uint64_t ownerId = getRegistryEntryID();
	rdna4fams2rt::DisarmResult dr {};
	if (existingHw) {
		dr = rdna4fams2rt::kernel_disarm(fFams2State, d, ownerId, *existingHw, reason, pinUclk);
	} else {
		MmioAccess mmio {};
		const bool mapped = (fPci && d) && acquire_mmio(fPci, d, &mmio);
		const rdna4det::Hw hw = mapped
			? rdna4det::Hw { &mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us,
			                 det_mmio_read_seg1, det_mmio_write_seg1,
			                 det_mmio_read_seg3, det_mmio_write_seg3 }
			: rdna4det::Hw {};
		dr = rdna4fams2rt::kernel_disarm(fFams2State, d, ownerId, hw, reason, pinUclk);
		if (mapped) release_mmio(mmio);
	}
	if (pinUclk) {
		if (dr.uclkPinned) fUclkFloor = UclkFloor::Pinned;
		else if (fUclkFloor == UclkFloor::MayBeLowered) fUclkUnpinTripped = true;
	}
	syncFams2AtomicsLocked();
	publishSubvpStatusLocked(d, rdna4fams2rt::subvp_disarm_status_string(fSubvpStage, reason));
	if (ownDriver) d->release();
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForSleep(GarnetDriver *driver) {
	if (__atomic_load_n(&fFams2Live, __ATOMIC_SEQ_CST) == 0u) return;
	if (!fDpmsLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fDpmsLock);
	if (!fStopping && (fFams2State.fams2Armed || fFams2State.subvpArmed ||
	                   fFams2State.mallTouched || fFams2State.dalsmcArmed)) {
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
		                    (driver && pinUclkForModesetLocked(driver));
		disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::SleepOrShutdown, /*pinUclk=*/!pinned);
	}
	IOLockUnlock(fDpmsLock);
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForFault() {
	if (!fDpmsLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fDpmsLock);
	if (!fStopping) {
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		fUclkUnpinTripped = true;
		GarnetDriver *driver = retain_driver();
		const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
		                    (driver && pinUclkForModesetLocked(driver));
		disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/!pinned);
		if (driver) driver->release();
	}
	IOLockUnlock(fDpmsLock);
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForSystemTransitionLocked() {
	if (system_display_transitions_blocked()) {
		teardownAudioAndVrrLocked(nullptr, "sleep");
	}
	if (system_display_transitions_blocked() &&
	    (fFams2State.fams2Armed || fFams2State.subvpArmed ||
	     fFams2State.mallTouched || fFams2State.dalsmcArmed)) {
		disarmFams2Locked(nullptr, nullptr, rdna4fams2rt::DisarmReason::SleepOrShutdown, /*pinUclk=*/false);
	}
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::configureDmlFams2AndDetLocked(GarnetDriver *driver,
                                                                const rdna4det::Hw &detHw,
                                                                const rdna4edidmodes::DetailedTiming *overrideTiming,
                                                                bool dscEnabled) {
	if (!driver || !fPci || fStopping) return;
	if (fUclkFloor == UclkFloor::MayBeLowered && !pinUclkForModesetLocked(driver)) return;
	if (fFams2State.fams2Armed || fFams2State.subvpArmed ||
	    fFams2State.mallTouched || fFams2State.dalsmcArmed) {
		disarmFams2Locked(driver, &detHw, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/false);
	}
	rdna4edidmodes::DetailedTiming timing {};
	if (overrideTiming) {
		timing = *overrideTiming;
	} else if (!rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &timing)) {
		timing = {};
	}
	rdna4fams2rt::KernelCursorSnapshot cursorSnap {};
	if (fCursorLock) {
		IOLockLock(fCursorLock);
		cursorSnap.visible = fCursorVisible && !fCursorDpmsSuspended && fCursorHwAvailable;
		cursorSnap.width = fCursorW;
		cursorSnap.height = fCursorH;
		IOLockUnlock(fCursorLock);
	}
	++fModeGeneration;
	if (fModeGeneration == 0u) fModeGeneration = 1u;

	uint32_t pitchPixels = 0u;
	if (fActiveOutput.found && fActiveOutput.otg < rdna4det::kNumPipes && detHw.rdSeg2) {
		const uint32_t rawPitch = detHw.rdSeg2(
		    detHw.cookie,
		    rdna4fams2rt::kSeg2HubpReq0SurfPitch + fActiveOutput.otg * rdna4det::kSeg2HubpStride);
		if (rawPitch != 0u && rawPitch != UINT32_MAX) {
			const uint32_t hwPitch = (rawPitch & 0x3fffu) + 1u;
			if (hwPitch >= timing.width && (hwPitch % 32u) == 0u) pitchPixels = hwPitch;
		}
	}
	if (pitchPixels == 0u) {
		rdna4fbprimary::PixelSpec px {};
		if (!overrideTiming &&
		    rdna4fbprimary::pixelSpecForMode(fModeTable, fCurrentMode, fCurrentDepth, true, &px, allow30Bit()) &&
		    px.bytesPerRow >= timing.width * 4u) {
			pitchPixels = px.bytesPerRow / 4u;
		} else if (timing.width > 0u) {
			pitchPixels = ((timing.width * 4u + 255u) & ~255u) / 4u;
		}
	}

	rdna4fams2rt::KernelArmParams params {};
	params.driver = driver;
	params.hw = detHw;
	params.ownerId = getRegistryEntryID();
	params.modeGeneration = fModeGeneration;
	params.output = fActiveOutput;
	params.dpcd = fDpcdCaps;
	params.timing = timing;
	params.pitchPixels = pitchPixels;
	params.activeLinkRate = fActiveLinkRate;
	params.bpc = fActiveLinkBpc;
	params.dscBppX16 = dscEnabled ? fActiveDscBppX16 : 0u;
	params.dscEnabled = dscEnabled;
	params.det0Allowed = fDet0Allowed;
	params.fams2Allowed = fFams2Allowed;
	params.mallAllowed = fMallAllowed;
	params.subvpStage = fSubvpStage;
	params.cursor = cursorSnap;

	// Dekker publish: announce in-progress arm before checking sleep admission so
	// disarmFams2ForSleep() / disarmFams2ForFault() cannot skip fDpmsLock while we arm.
	__atomic_store_n(&fFams2Live, 1u, __ATOMIC_SEQ_CST);
	if (system_display_transitions_blocked()) {
		syncFams2AtomicsLocked();
		return;
	}

	const rdna4fams2rt::ArmResult arm = rdna4fams2rt::kernel_configure_mode(fFams2State, params);
	syncFams2AtomicsLocked();
	publishSubvpStatusLocked(driver, rdna4fams2rt::subvp_status_string(
	                                     fSubvpStage, arm.outcome,
	                                     fFams2State.underflowLatched || fUclkUnpinTripped));
	if (fFams2State.subvpArmed && fCursorLock) {
		IOLockLock(fCursorLock);
		const bool curVis = fCursorVisible && !fCursorDpmsSuspended && fCursorHwAvailable;
		const uint32_t curW = fCursorW;
		const uint32_t curH = fCursorH;
		IOLockUnlock(fCursorLock);
		if (!rdna4cursor::mall_cursor_subvp_eligible(curVis, curW, curH)) {
			disarmFams2Locked(driver, &detHw, rdna4fams2rt::DisarmReason::CursorIneligible, /*pinUclk=*/false);
			RDNA4LOG("primaryfb: SubVP disarmed after concurrent cursor update (%ux%u)", curW, curH);
		}
	}
	if (arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only ||
	    arm.outcome == rdna4fams2rt::ArmOutcome::kFams2Armed ||
	    arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed ||
	    arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage1Mmio ||
	    arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage2Dmub ||
	    arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage3Dalsmc) {
		fDet0Expanded = (fFams2State.mainDetSegs >= rdna4det::kTargetDet0Segs);
		return;
	}
	if (arm.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
	    fDet0Allowed && !fDet0Expanded && !rdna4dcn::disp2LatchedOn()) {
		const rdna4det::ExpandResult er = rdna4det::expand_single_pipe_det(detHw, fActiveOtg);
		if (er.status == rdna4det::kOk || er.status == rdna4det::kAlreadyExpanded) {
			fDet0Expanded = true;
			RDNA4LOG("primaryfb: DCN41 DET%u CRB %s: %u -> %u segs (%u KiB, compbuf=%u segs)",
			         fActiveOtg,
			         er.status == rdna4det::kOk ? "expanded" : "already expanded",
			         er.det0Before, er.det0After, er.det0After * 64u, er.compbufCur);
		} else {
			RDNA4LOG("primaryfb: DCN41 DET%u expansion skipped/deferred (status=%u, det=%u, compbuf=%u)",
			         fActiveOtg, static_cast<unsigned>(er.status), er.det0Before, er.compbufCur);
		}
	}
}

void AMDGarnetPrimaryFramebuffer::checkSubvpCursorEligibility(GarnetDriver *driver,
                                                              bool visible,
                                                              uint32_t w, uint32_t h) {
	if (__atomic_load_n(&fSubvpActive, __ATOMIC_SEQ_CST) == 0u) return;
	if (rdna4cursor::mall_cursor_subvp_eligible(visible, w, h)) return;
	if (!fDpmsLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) return;
	IOLockLock(fDpmsLock);
	if (!fStopping && fFams2State.subvpArmed) {
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
		                    (driver && pinUclkForModesetLocked(driver));
		disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::CursorIneligible,
		                  /*pinUclk=*/!pinned);
		RDNA4LOG("primaryfb: SubVP disarmed — cursor %ux%u ineligible for MALL/SubVP", w, h);
	}
	IOLockUnlock(fDpmsLock);
}

__attribute__((noinline))
void AMDGarnetPrimaryFramebuffer::optimizeDet0AndUclkLocked(GarnetDriver *driver) {
	if (!driver || !fPci || fStopping || system_display_transitions_blocked()) return;
	MmioAccess mmio {};
	if (!acquire_mmio(fPci, driver, &mmio)) return;
	const rdna4det::Hw detHw { &mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us,
	                           det_mmio_read_seg1, det_mmio_write_seg1,
	                           det_mmio_read_seg3, det_mmio_write_seg3 };

	rdna4fbprimary::TimingSpec ts {};
	const bool haveTs = rdna4fbprimary::timingSpecForMode(fModeTable, fCurrentMode, &ts);
	const bool dscEnabled = fActiveDscOn || ((fDpcdCaps.curDscEnable & 1u) != 0u);
	configureDmlFams2AndDetLocked(driver, detHw, nullptr, dscEnabled);
	updateUclkPolicyLocked(driver, detHw,
	                       haveTs ? ts.hActive : 0u,
	                       haveTs ? (ts.hActive + ts.hBlank) : 0u,
	                       haveTs ? ts.vActive : 0u,
	                       haveTs ? (ts.vActive + ts.vBlank) : 0u,
	                       haveTs ? ts.pixelClockHz : 0ull,
	                       dscEnabled);
	release_mmio(mmio);
	syncAudioAndVrrLocked(driver);
}

void AMDGarnetPrimaryFramebuffer::readProviderEdid(IOService *provider) {
	fEdidLen = 0u;
	bzero(fEdid, sizeof(fEdid));
	if (!provider) return;

	static const char *const kEdidKeys[] = { "DDC,EDID", "ATY,EDID" };
	for (const char *key : kEdidKeys) {
		OSObject *obj = provider->copyProperty(key);
		if (!obj) continue;
		OSData *data = OSDynamicCast(OSData, obj);
		if (data && data->getBytesNoCopy() && data->getLength() >= rdna4edidmodes::BlockSize) {
			size_t copyLen = data->getLength();
			if (copyLen > sizeof(fEdid)) copyLen = sizeof(fEdid);
			copyLen -= (copyLen % rdna4edidmodes::BlockSize);
			if (copyLen >= rdna4edidmodes::BlockSize) {
				memcpy(fEdid, data->getBytesNoCopy(), copyLen);
				fEdidLen = copyLen;
				obj->release();
				return;
			}
		}
		obj->release();
	}
}

void AMDGarnetPrimaryFramebuffer::free() {
	teardownUclkWatchdog();
	teardownHpdTimer();
	teardownVblTimer();
	teardownCursorSlot();
	if (fHpdLock) {
		IOLockFree(fHpdLock);
		fHpdLock = nullptr;
	}
	if (fVblLock) {
		IOLockFree(fVblLock);
		fVblLock = nullptr;
	}
	if (fVblDispatchLock) {
		IOLockFree(fVblDispatchLock);
		fVblDispatchLock = nullptr;
	}
	if (fCursorLock) {
		IOLockFree(fCursorLock);
		fCursorLock = nullptr;
	}
	if (fUclkTimerLock) {
		IOLockFree(fUclkTimerLock);
		fUclkTimerLock = nullptr;
	}
	if (fDpmsLock) {
		IOLockFree(fDpmsLock);
		fDpmsLock = nullptr;
	}
	if (fTelemetryLock) {
		IOLockFree(fTelemetryLock);
		fTelemetryLock = nullptr;
	}
	if (fTelemetry) {
		IOFree(fTelemetry, sizeof(rdna4fbprimary::FbTelemetryState));
		fTelemetry = nullptr;
	}
	super::free();
}

IOService *AMDGarnetPrimaryFramebuffer::probe(IOService *provider, SInt32 *score) {
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci) return nullptr;
	if (!garnet_probe_admit_pci(pci, "primaryfb: probe")) {
		return nullptr;
	}
	if (!read_console_and_bar0(pci, nullptr, nullptr, nullptr, nullptr, nullptr)) {
		return nullptr;
	}
	if (score) *score = 200000;
	return this;
}

bool AMDGarnetPrimaryFramebuffer::start(IOService *provider) {
	IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
	if (!pci) return false;
	fPci = pci;
	fEdidLen = 0u;
	bzero(fEdid, sizeof(fEdid));
	{
		GarnetDriver *earlyDriver = retain_driver();
		const bool liveOk = readLiveHardwareEdid(pci, earlyDriver);
		if (earlyDriver) {
			queryClockCaps(pci, earlyDriver);
			earlyDriver->release();
		}
		if (!liveOk) readProviderEdid(provider);
	}
	if (fEdidLen >= rdna4edidmodes::BlockSize) {
		if (OSData *edidProp = OSData::withBytes(fEdid, static_cast<unsigned int>(fEdidLen))) {
			setProperty("DDC,EDID", edidProp);
			edidProp->release();
		}
	}
	if (!captureConsoleAndBar0(pci)) return false;

	fPowerState = 2u;
	fConnPower = 1u;
	fDpmsOff = false;
	fDpmsSavedCursorVisible = false;
	{
		uint32_t dpmsArg = 1u;
		const bool present = PE_parse_boot_argn("garnet-dpms", &dpmsArg, sizeof(dpmsArg));
		fDpmsAllowed = rdna4dpms::boot_arg_enabled(present, dpmsArg);
		if (!fDpmsAllowed) {
			RDNA4LOG("primaryfb: hardware DPMS disabled by boot-arg garnet-dpms=0");
		}
		uint32_t bpcArg = 10u;
		const bool bpcPresent = PE_parse_boot_argn("garnet-linkbpc", &bpcArg, sizeof(bpcArg));
		fLinkBpcCap = rdna4fbprimary::link_bpc_cap(bpcPresent, bpcArg);
		uint32_t fb30Arg = 0u;
		const bool fb30Present = PE_parse_boot_argn("garnet-fb30", &fb30Arg, sizeof(fb30Arg));
		fFb30Gate = rdna4fbprimary::fb30_enabled(fb30Present, fb30Arg);
		uint32_t hdrAdvArg = 0u;
		const bool hdrAdvPresent = PE_parse_boot_argn("garnet-hdradv", &hdrAdvArg, sizeof(hdrAdvArg));
		fHdrAdvGate = rdna4fbprimary::hdradv_enabled(hdrAdvPresent, hdrAdvArg);
		uint32_t hdr10Arg = 0u;
		const bool hdr10Present = PE_parse_boot_argn("garnet-hdr10", &hdr10Arg, sizeof(hdr10Arg));
		fHdr10Gate = rdna4fbprimary::hdr10_enabled(hdr10Present, hdr10Arg);
		fHdrRequested = false;
		fHdrMetaValid = false;
		fHdr10Active = false;
		fHdrRefWhiteNits = 0u;
		bzero(fHdrMetaV1Raw, sizeof(fHdrMetaV1Raw));
		fAudioState = {};
		fVrrState = {};
		uint32_t audioArg = 0u;
		const bool audioPresent = PE_parse_boot_argn("garnet-audio", &audioArg, sizeof(audioArg));
		fAudioState.gateEnabled = rdna4audio::boot_arg_enabled(audioPresent, audioArg);
		uint32_t vrrArg = 0u;
		const bool vrrPresent = PE_parse_boot_argn("garnet-vrr", &vrrArg, sizeof(vrrArg));
		fVrrState.gateEnabled = rdna4vrr::boot_arg_enabled(vrrPresent, vrrArg);
		rdna4edidmodes::parseCtaColorCaps(fEdidLen ? fEdid : nullptr, fEdidLen, &fCtaCaps);
		publishTimingRangeProperty();
		refreshAudioAndVrrCapsLocked();
		RDNA4LOG("primaryfb: audio/vrr gates audio=%u vrr=%u range=%s",
		         fAudioState.gateEnabled ? 1u : 0u, fVrrState.gateEnabled ? 1u : 0u,
		         fVrrState.rangeText);
		RDNA4LOG("primaryfb: color policy linkBpcCap=%u activeLinkBpc=%u edidMaxBpc=%u fb30Gate=%u allow30=%u hdrAdv=%u hdr10=%u cta(bt2020=%u eotf=0x%02x smd=0x%02x)",
		         fLinkBpcCap, fActiveLinkBpc, rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen),
		         fFb30Gate ? 1u : 0u, allow30Bit() ? 1u : 0u,
		         fHdrAdvGate ? 1u : 0u, fHdr10Gate ? 1u : 0u,
		         fCtaCaps.bt2020rgb ? 1u : 0u, fCtaCaps.eotfMask, fCtaCaps.smdMask);
	}
	fDet0Expanded = false;
	fModeGeneration = 0u;
	fFams2State = {};
	__atomic_store_n(&fFams2Live, 0u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fSubvpActive, 0u, __ATOMIC_SEQ_CST);
	fUclkFloor = UclkFloor::Unmanaged;
	fUclkUnpinTripped = false;
	fUclkWatchArmedGeneration = 0u;
	fUclkWatchNeedsArm = false;
	fUclkWatchLeaseMisses = 0u;
	fUclkLeasePinPending = false;
	{
		uint32_t detArg = 1u;
		const bool detPresent = PE_parse_boot_argn("garnet-det0", &detArg, sizeof(detArg));
		fDet0Allowed = rdna4pwr::det0_expand_enabled(detPresent, detArg);
		if (!fDet0Allowed) RDNA4LOG("primaryfb: DCN41 DET0 expansion disabled by garnet-det0=0");
		uint32_t pinArg = 0u;
		const bool pinPresent = PE_parse_boot_argn("garnet-uclk-pin", &pinArg, sizeof(pinArg));
		fUclkForcePin = rdna4pwr::uclk_force_pin(pinPresent, pinArg);
		if (fUclkForcePin) RDNA4LOG("primaryfb: UCLK pinning forced by garnet-uclk-pin=1");
		uint32_t fams2Arg = 1u;
		const bool fams2Present = PE_parse_boot_argn("garnet-fams2", &fams2Arg, sizeof(fams2Arg));
		fFams2Allowed = rdna4pwr::fams2_enabled(fams2Present, fams2Arg);
		if (!fFams2Allowed) RDNA4LOG("primaryfb: FAMS2 v2.1 disabled by garnet-fams2=0");
		uint32_t subvpArg = 0u;
		const bool subvpPresent = PE_parse_boot_argn("garnet-subvp", &subvpArg, sizeof(subvpArg));
		uint32_t subvpStageArg = 0u;
		const bool subvpStagePresent =
		    PE_parse_boot_argn("garnet-subvp-stage", &subvpStageArg, sizeof(subvpStageArg));
		uint32_t mallArg = 1u;
		const bool mallPresent = PE_parse_boot_argn("garnet-mall", &mallArg, sizeof(mallArg));
		fSubvpStage = rdna4pwr::subvp_stage(subvpPresent, subvpArg, subvpStagePresent, subvpStageArg,
		                                    mallPresent, mallArg);
		fMallAllowed = (fSubvpStage != rdna4pwr::SubvpStage::kOff);
		if (fMallAllowed) {
			RDNA4LOG("primaryfb: SubVP MALL enabled by garnet-subvp=1 garnet-subvp-stage=%u",
			         static_cast<unsigned>(fSubvpStage));
		} else if (rdna4pwr::subvp_opt_in(subvpPresent, subvpArg)) {
			if (!rdna4pwr::mall_enabled(mallPresent, mallArg)) {
				RDNA4LOG("primaryfb: SubVP MALL disabled by garnet-mall=0");
			} else {
				RDNA4LOG("primaryfb: SubVP MALL kept off (stage=%u; set garnet-subvp-stage=1..4 to opt in)",
				         subvpStagePresent ? subvpStageArg : 0u);
			}
		}
	}
	fPmRegistered = false;
	fPeerRegistered = false;
	fPeerGeneration = 0u;
	fStopping = false;
	{
		uint32_t vblArg = 1u;
		const bool present = PE_parse_boot_argn("garnet-vbl-irq", &vblArg, sizeof(vblArg));
		fVblIrqAllowed = rdna4vbl::boot_arg_enabled(present, vblArg);
		if (!fVblIrqAllowed) {
			RDNA4LOG("primaryfb: hardware VBLANK IRQ disabled by boot-arg garnet-vbl-irq=0 (using timer)");
		}
	}
	{
		uint32_t hpdArg = 1u;
		const bool present = PE_parse_boot_argn("garnet-hpd-recover", &hpdArg, sizeof(hpdArg));
		fHpdRecoverAllowed = rdna4hpd::boot_arg_enabled(present, hpdArg);
		if (!fHpdRecoverAllowed) {
			RDNA4LOG("primaryfb: DisplayPort HPD auto-recovery disabled by boot-arg garnet-hpd-recover=0");
		}
	}
	fHpdState.init(fHpdRecoverAllowed);
	fHpdHwArmed = false;
	fHpdDestWriteFailed = false;
	fSystemSleeping = false;
	fHpdPin = fActiveOutput.found ? fActiveOutput.hpd : 0u;
	fVblHwArmed = false;
	fVblOtg = fActiveOutput.found ? fActiveOutput.otg : 0u;
	fVblLastHwNs = 0u;
	fVblHwCount = 0u;
	fVblTimerCount = 0u;
	fCursorW = 0u;
	fCursorH = 0u;
	fCursorHotX = 0u;
	fCursorHotY = 0u;
	fCursorX = 0;
	fCursorY = 0;
	fCursorVisible = false;
	fCursorHwAvailable = false;
	fCursorNeedsProgram = false;
	fCursorDpmsSuspended = false;
	if (!fVblLock) {
		fVblLock = IOLockAlloc();
		if (!fVblLock) return false;
	}
	if (!fVblDispatchLock) {
		fVblDispatchLock = IOLockAlloc();
		if (!fVblDispatchLock) return false;
	}
	fVblDispatchOwner = nullptr;
	if (!fCursorLock) {
		fCursorLock = IOLockAlloc();
		if (!fCursorLock) return false;
	}
	if (!fDpmsLock) {
		fDpmsLock = IOLockAlloc();
		if (!fDpmsLock) return false;
	}
	if (!fUclkTimerLock) {
		fUclkTimerLock = IOLockAlloc();
		if (!fUclkTimerLock) return false;
	}
	if (!fHpdLock) {
		fHpdLock = IOLockAlloc();
		if (!fHpdLock) return false;
	}
	if (!fTelemetryLock) {
		fTelemetryLock = IOLockAlloc();
		if (!fTelemetryLock) return false;
	}
	if (!fTelemetry) {
		fTelemetry = static_cast<rdna4fbprimary::FbTelemetryState *>(
		    IOMalloc(sizeof(rdna4fbprimary::FbTelemetryState)));
		if (fTelemetry) bzero(fTelemetry, sizeof(*fTelemetry));
	}
	{
		GarnetDriver *cursorDriver = retain_driver();
		initCursorSlot(cursorDriver);
		if (cursorDriver) cursorDriver->release();
	}

	if (!super::start(provider)) return false;

	if (!fUclkForcePin) (void)ensureUclkWatchdog();

	IOLock *lk = primary_fb_lock();
	if (lk) {
		IOLockLock(lk);
		gPrimaryFbInstance = this;
		IOLockUnlock(lk);
	}

	GarnetDriver *driver = retain_driver();
	if (driver) {
		onDriverReady(driver);
		driver->release();
	}

	RDNA4LOG("primaryfb: started console %ux%u (rowBytes=%u, modes=%u, edid=%zuB, phys=%#llx)",
	         fModeTable.consoleWidth, fModeTable.consoleHeight, fModeTable.consoleRowBytes,
	         static_cast<unsigned>(fModeTable.list.count), fEdidLen,
	         static_cast<unsigned long long>(fConsolePhys));
	return true;
}

void AMDGarnetPrimaryFramebuffer::onDriverReady(GarnetDriver *driver) {
	if (!driver || !fDpmsLock) return;
	IOLockLock(fDpmsLock);
	if (!fStopping && !system_display_transitions_blocked()) {
		if (fEdidLen < rdna4edidmodes::BlockSize && fPci && readLiveHardwareEdid(fPci, driver)) {
			if (OSData *edidProp = OSData::withBytes(fEdid, static_cast<unsigned int>(fEdidLen))) {
				setProperty("DDC,EDID", edidProp);
				edidProp->release();
			}
			rebuildModeTable(fModeTable.consoleWidth, fModeTable.consoleHeight, fModeTable.consoleRowBytes);
			fCurrentMode = static_cast<IODisplayModeID>(fModeTable.activeModeId);
		}
		if ((fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) && fPci) {
			queryClockCaps(fPci, driver);
		}
		if (!fCursorHwAvailable) {
			initCursorSlot(driver);
		}
		if (fPeerRegistered) optimizeDet0AndUclkLocked(driver);
		else registerPeerLocked(driver);
		syncHardwareVbl(true);
		syncHardwareHpd(true, driver);
		if (fVblLock) {
			IOLockLock(fVblLock);
			const bool wantVbl = fVblEnabled && !fStopping;
			IOLockUnlock(fVblLock);
			if (wantVbl && fVblTimer) {
				fVblTimer->setTimeoutUS(vblInitialTimeoutUs());
			}
		}
	}
	if (fDpmsLock) IOLockUnlock(fDpmsLock);
	if (fStopping) return;
	syncUclkWatchdog();
	scheduleHpdWatchdogIfNeeded();
}

void AMDGarnetPrimaryFramebuffer::registerPeerLocked(GarnetDriver *driver) {
	// Never call IOFramebuffer::handleEvent(kIOFBNotifyDisplayModeDidChange, nullptr) from GarnetDriver's
	// thread: handleEvent() is only defined for power-state notifications under IOFramebuffer's own lock.
	if (fPeerRegistered) return;
	rdna4peer::Snapshot snap {};
	if (!driver->snapshotDisplayState(&snap)) return;
	if (!rdna4fbprimary::primaryMatchesSnapshot(fBar0Phys, fBar0Size, fConsolePhys, fConsoleLen, snap)) {
		RDNA4LOG("primaryfb: refusing peer registration — local BAR0/console [%#llx+%#llx, console %#llx+%#llx] disagrees with snapshot [%#llx+%#llx, limit %#llx, console %#llx+%#llx]",
		         static_cast<unsigned long long>(fBar0Phys), static_cast<unsigned long long>(fBar0Size),
		         static_cast<unsigned long long>(fConsolePhys), static_cast<unsigned long long>(fConsoleLen),
		         static_cast<unsigned long long>(snap.bar0Phys), static_cast<unsigned long long>(snap.bar0Size),
		         static_cast<unsigned long long>(snap.vramLimit),
		         static_cast<unsigned long long>(snap.consolePhysBase), static_cast<unsigned long long>(snap.console.length));
		return;
	}

	rdna4peer::PrimaryView candidate =
	    rdna4fbprimary::makePrimaryView(snap, getRegistryEntryID());

	rdna4peer::Snapshot outSnap {};
	rdna4peer::PrimaryView stored {};
	const uint32_t rc = driver->registerPrimaryFramebuffer(this, candidate, &outSnap, &stored);
	if (rc == rdna4peer::kOk) {
		fPeerRegistered = true;
		fPeerGeneration = stored.generation;
		optimizeDet0AndUclkLocked(driver);
		RDNA4LOG("primaryfb: registered canonical peer (gen=%llu, entry=%#llx)",
		         static_cast<unsigned long long>(stored.generation),
		         static_cast<unsigned long long>(candidate.fbEntryID));
	}
}

void AMDGarnetPrimaryFramebuffer::stop(IOService *provider) {
	if (fHpdLock) IOLockLock(fHpdLock);
	fStopping = true;
	__atomic_store_n(&fHpdHwArmed, false, __ATOMIC_RELEASE);
	if (fHpdLock) IOLockUnlock(fHpdLock);
	syncHardwareHpd(false);
	teardownHpdTimer();

	if (fVblLock) IOLockLock(fVblLock);
	__atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
	fVblEnabled = false;
	__atomic_store_n(&fVblHwArmed, false, __ATOMIC_RELEASE);
	fVblProc = nullptr;
	fVblTarget = nullptr;
	fVblRef = nullptr;
	if (fVblLock) IOLockUnlock(fVblLock);
	syncHardwareVbl(false);
	vblDispatchDrain();
	// Drain any in-flight DPMS / modeset / onDriverReady sequence and disarm FAMS2/SubVP before teardown.
	if (fDpmsLock) {
		IOLockLock(fDpmsLock);
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		if (fFams2State.fams2Armed || fFams2State.subvpArmed ||
		    fFams2State.mallTouched || fFams2State.dalsmcArmed) {
			disarmFams2Locked(nullptr, nullptr, rdna4fams2rt::DisarmReason::DriverStop,
			                  /*pinUclk=*/fUclkFloor == UclkFloor::MayBeLowered);
		}
		if (fHdr10Active) {
			syncHdr10SignalingLocked(nullptr, fCurrentDepth);
		} else {
			publishHdrAtomicStateLocked(false, 0u);
		}
		teardownAudioAndVrrLocked(nullptr, "stop");
		IOLockUnlock(fDpmsLock);
	}
	teardownUclkWatchdog();
	teardownVblTimer();

	{
		GarnetDriver *cursorDriver = retain_driver();
		if (fCursorLock) IOLockLock(fCursorLock);
		if (fCursorHwAvailable) {
			disableCursorLocked(cursorDriver);
		}
		fCursorVisible = false;
		fCursorHwAvailable = false;
		if (fCursorLock) IOLockUnlock(fCursorLock);
		if (cursorDriver) cursorDriver->release();
		teardownCursorSlot();
	}

	IOLock *lk = primary_fb_lock();
	if (lk) {
		IOLockLock(lk);
		if (gPrimaryFbInstance == this) {
			gPrimaryFbInstance = nullptr;
			__atomic_store_n(&gPrimaryActiveOtg, 4u, __ATOMIC_RELEASE);
		}
		IOLockUnlock(lk);
	}

	if (fPeerRegistered) {
		GarnetDriver *driver = retain_driver();
		if (driver) {
			driver->unregisterPrimaryFramebuffer(this, fPeerGeneration);
			driver->release();
		}
		fPeerRegistered = false;
		fPeerGeneration = 0u;
	}

	uint64_t assertionId = static_cast<uint64_t>(fIdleSleepAssertion);
	if (garnet_s3::release_idle_sleep_assertion(assertionId, [](uint64_t id) {
		    if (IOPMrootDomain *root = getPMRootDomain()) {
			    (void)root->releasePMAssertion(static_cast<IOPMDriverAssertionID>(id));
		    }
	    })) {
		fIdleSleepAssertion = 0;
	}

	fPci = nullptr;
	super::stop(provider);
}

uint32_t AMDGarnetPrimaryFramebuffer::vblPeriodUs() const {
	rdna4fbprimary::ModeInfoSummary summary {};
	if (rdna4fbprimary::modeInfoForId(fModeTable, fCurrentMode, &summary) &&
	    summary.refreshFixed16_16 > 0u) {
		const uint64_t us = (1000000ULL << 16) / static_cast<uint64_t>(summary.refreshFixed16_16);
		if (us < 2000ULL) return 2000u;
		if (us > 33333ULL) return 33333u;
		return static_cast<uint32_t>(us);
	}
	return 16667u;
}

uint64_t AMDGarnetPrimaryFramebuffer::vblNowNs() const {
	uint64_t t = 0u, ns = 0u;
	clock_get_uptime(&t);
	absolutetime_to_nanoseconds(t, &ns);
	return ns;
}

bool AMDGarnetPrimaryFramebuffer::vblHwActive() const {
	return fVblIrqAllowed &&
	       __atomic_load_n(&fVblHwArmed, __ATOMIC_ACQUIRE) &&
	       rdna4dcn::primaryVblIrqActive();
}

uint32_t AMDGarnetPrimaryFramebuffer::vblInitialTimeoutUs() const {
	const uint32_t periodUs = vblPeriodUs();
	const uint64_t lastHwNs = __atomic_load_n(&fVblLastHwNs, __ATOMIC_ACQUIRE);
	const bool hwFresh = rdna4vbl::should_suppress_timer(vblHwActive(), vblNowNs(), lastHwNs, periodUs);
	return rdna4vbl::initial_timer_us(periodUs, hwFresh);
}

void AMDGarnetPrimaryFramebuffer::vblDispatchEnter() {
	if (fVblDispatchLock) {
		IOLockLock(fVblDispatchLock);
		__atomic_store_n(&fVblDispatchOwner, current_thread(), __ATOMIC_RELEASE);
	}
}

void AMDGarnetPrimaryFramebuffer::vblDispatchExit() {
	if (fVblDispatchLock) {
		__atomic_store_n(&fVblDispatchOwner, static_cast<thread_t>(nullptr), __ATOMIC_RELEASE);
		IOLockUnlock(fVblDispatchLock);
	}
}

void AMDGarnetPrimaryFramebuffer::vblDispatchDrain() {
	if (fVblDispatchLock &&
	    __atomic_load_n(&fVblDispatchOwner, __ATOMIC_ACQUIRE) != current_thread()) {
		IOLockLock(fVblDispatchLock);
		IOLockUnlock(fVblDispatchLock);
	}
}

void AMDGarnetPrimaryFramebuffer::vblRetainTarget(OSObject *target) {
	if (target) target->retain();
}

void AMDGarnetPrimaryFramebuffer::vblReleaseTarget(OSObject *target) {
	if (target) target->release();
}

void AMDGarnetPrimaryFramebuffer::syncHardwareVbl(bool want) {
	if (!want || !fVblIrqAllowed || fStopping || __atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE)) {
		uint32_t otg = 0u;
		if (fVblLock) IOLockLock(fVblLock);
		otg = fVblOtg;
		__atomic_store_n(&fVblHwArmed, false, __ATOMIC_RELEASE);
		if (fVblLock) IOLockUnlock(fVblLock);
		(void)rdna4dcn::primaryVblIrqSet(nullptr, otg, false);
		return;
	}
	GarnetDriver *driver = retain_driver();
	const uint32_t otg = fActiveOutput.found ? fActiveOutput.otg : 0u;
	const bool armed = driver && rdna4dcn::primaryVblIrqSet(driver, otg, true);
	if (driver) driver->release();
	if (fVblLock) IOLockLock(fVblLock);
	const bool prev = __atomic_load_n(&fVblHwArmed, __ATOMIC_ACQUIRE);
	fVblOtg = otg;
	const bool nextArmed = armed && !fStopping && !__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE);
	__atomic_store_n(&fVblHwArmed, nextArmed, __ATOMIC_RELEASE);
	const bool disarmNow = armed && !nextArmed;
	if (fVblLock) IOLockUnlock(fVblLock);
	if (disarmNow) {
		(void)rdna4dcn::primaryVblIrqSet(nullptr, otg, false);
	} else if (nextArmed && !prev) {
		RDNA4LOG("primaryfb: hardware DCN41 VBLANK IRQ armed on OTG%u (VUPDATE_NO_LOCK, watchdog %u us)",
		         otg, rdna4vbl::initial_timer_us(vblPeriodUs(), true));
	}
}

void AMDGarnetPrimaryFramebuffer::recoverHardwareVblAckIfNeeded() {
	const uint32_t otg = fActiveOutput.found ? fActiveOutput.otg : 0u;
	rdna4dcn::primaryVblRecoverAckIfNeeded(otg);
}

void AMDGarnetPrimaryFramebuffer::onHardwareVbl(uint32_t otg) {
	vblDispatchEnter();
	IOFBInterruptProc proc = nullptr;
	OSObject *target = nullptr;
	void *ref = nullptr;
	bool deliver = false;
	uint64_t hwCount = 0u;
	uint64_t timerCount = 0u;

	if (fVblLock) IOLockLock(fVblLock);
	if (!fStopping &&
	    !__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&fVblHwArmed, __ATOMIC_ACQUIRE) &&
	    otg == fVblOtg) {
		__atomic_store_n(&fVblLastHwNs, vblNowNs(), __ATOMIC_RELEASE);
		if (fVblEnabled && fVblProc) {
			hwCount = ++fVblHwCount;
			timerCount = fVblTimerCount;
			proc = fVblProc;
			target = fVblTarget;
			ref = fVblRef;
			vblRetainTarget(target);
			deliver = true;
		}
	}
	if (fVblLock) IOLockUnlock(fVblLock);

	if (deliver && (hwCount == 1u || hwCount == 100u)) {
		RDNA4LOG("primaryfb: hardware DCN41 VBLANK delivered %llu callbacks on OTG%u (timer fallbacks %llu)",
		         static_cast<unsigned long long>(hwCount), otg,
		         static_cast<unsigned long long>(timerCount));
	}
	if (deliver && proc) {
		proc(target, ref);
	}
	if (deliver) {
		vblReleaseTarget(target);
	}
	vblDispatchExit();
}

void AMDGarnetPrimaryFramebuffer::onVblTimer(OSObject *owner, IOTimerEventSource *sender) {
	AMDGarnetPrimaryFramebuffer *self = OSDynamicCast(AMDGarnetPrimaryFramebuffer, owner);
	if (!self || !sender) return;

	self->vblDispatchEnter();
	IOFBInterruptProc proc = nullptr;
	OSObject *target = nullptr;
	void *ref = nullptr;
	bool enabled = false;
	bool suppressed = false;
	bool needAckRecover = false;
	const uint32_t periodUs = self->vblPeriodUs();

	if (self->fVblLock) IOLockLock(self->fVblLock);
	enabled = self->fVblEnabled && !self->fStopping;
	if (enabled) {
		const bool hwActive = self->vblHwActive();
		const uint64_t lastHwNs = __atomic_load_n(&self->fVblLastHwNs, __ATOMIC_ACQUIRE);
		suppressed = rdna4vbl::should_suppress_timer(hwActive, self->vblNowNs(),
		                                             lastHwNs, periodUs);
		if (!suppressed) {
			needAckRecover = hwActive;
			self->fVblTimerCount++;
			proc = self->fVblProc;
			target = self->fVblTarget;
			ref = self->fVblRef;
			self->vblRetainTarget(target);
		}
	}
	if (self->fVblLock) IOLockUnlock(self->fVblLock);

	if (needAckRecover) {
		self->recoverHardwareVblAckIfNeeded();
	}
	if (!enabled) {
		self->vblDispatchExit();
		return;
	}
	if (!suppressed && proc) {
		proc(target, ref);
	}
	if (!suppressed) {
		self->vblReleaseTarget(target);
	}

	if (self->fVblLock) IOLockLock(self->fVblLock);
	enabled = self->fVblEnabled && !self->fStopping;
	const bool hwStill = enabled && self->vblHwActive();
	if (self->fVblLock) IOLockUnlock(self->fVblLock);

	if (enabled) sender->setTimeoutUS(rdna4vbl::rearm_timer_us(self->vblPeriodUs(), hwStill, suppressed));
	self->vblDispatchExit();
}

bool AMDGarnetPrimaryFramebuffer::ensureVblTimer() {
	if (fVblTimer) return true;
	IOWorkLoop *wl = getWorkLoop();
	if (!wl) return false;
	IOTimerEventSource *timer =
	    IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::onVblTimer);
	if (!timer) return false;
	if (wl->addEventSource(timer) != kIOReturnSuccess) {
		timer->release();
		return false;
	}
	timer->disable();
	fVblWorkLoop = wl;
	fVblTimer = timer;
	return true;
}

void AMDGarnetPrimaryFramebuffer::teardownVblTimer() {
	if (fVblTimer) {
		fVblTimer->disable();
		fVblTimer->cancelTimeout();
		if (fVblWorkLoop) fVblWorkLoop->removeEventSource(fVblTimer);
		fVblTimer->release();
		fVblTimer = nullptr;
	}
	fVblWorkLoop = nullptr;
}

uint64_t AMDGarnetPrimaryFramebuffer::hpdNowMs() const {
	return vblNowNs() / 1000000ULL;
}

bool AMDGarnetPrimaryFramebuffer::ensureHpdTimer() {
	if (!fHpdLock) return false;
	IOLockLock(fHpdLock);
	if (fStopping) {
		IOLockUnlock(fHpdLock);
		return false;
	}
	if (fHpdTimer && fHpdWorkLoop) {
		IOLockUnlock(fHpdLock);
		return true;
	}
	IOLockUnlock(fHpdLock);

	IOWorkLoop *wl = IOWorkLoop::workLoop();
	if (!wl) return false;
	IOTimerEventSource *timer =
	    IOTimerEventSource::timerEventSource(this, &AMDGarnetPrimaryFramebuffer::onHpdTimer);
	if (!timer) {
		wl->release();
		return false;
	}
	if (wl->addEventSource(timer) != kIOReturnSuccess) {
		timer->release();
		wl->release();
		return false;
	}
	timer->enable();

	bool published = false;
	IOLockLock(fHpdLock);
	if (!fStopping && !fHpdTimer && !fHpdWorkLoop) {
		fHpdWorkLoop = wl;
		fHpdTimer = timer;
		published = true;
	}
	IOLockUnlock(fHpdLock);
	if (!published) {
		timer->disable();
		timer->cancelTimeout();
		wl->removeEventSource(timer);
		timer->release();
		wl->release();
		return fHpdTimer != nullptr && !fStopping;
	}
	return true;
}

void AMDGarnetPrimaryFramebuffer::teardownHpdTimer() {
	IOTimerEventSource *timer = nullptr;
	IOWorkLoop *wl = nullptr;
	if (fHpdLock) IOLockLock(fHpdLock);
	timer = fHpdTimer;
	wl = fHpdWorkLoop;
	fHpdTimer = nullptr;
	fHpdWorkLoop = nullptr;
	if (fHpdLock) IOLockUnlock(fHpdLock);

	if (timer) {
		timer->disable();
		timer->cancelTimeout();
		if (wl) wl->removeEventSource(timer);
		timer->release();
	}
	if (wl) wl->release();
}

void AMDGarnetPrimaryFramebuffer::applyHpdTimerAction(const rdna4hpd::Action &act,
                                                      IOTimerEventSource *retainedTimer) {
	if (!retainedTimer) return;
	if (act.cancelTimer) {
		retainedTimer->cancelTimeout();
	} else if (act.scheduleTimerMs > 0u) {
		retainedTimer->setTimeoutMS(act.scheduleTimerMs);
	}
	retainedTimer->release();
}

// Arm or cancel the 1 Hz HPD/link watchdog outside fDpmsLock (never call IOTimerEventSource under fDpmsLock).
void AMDGarnetPrimaryFramebuffer::scheduleHpdWatchdogIfNeeded() {
	if (!fHpdLock || fStopping) return;
	IOLockLock(fHpdLock);
	IOTimerEventSource *timer = fHpdTimer;
	const bool want = !fStopping &&
	                  __atomic_load_n(&fHpdHwArmed, __ATOMIC_ACQUIRE) &&
	                  fHpdState.shouldRunWatchdog();
	const bool suppressed = fStopping || fHpdState.suppressed();
	if (timer && (want || suppressed)) timer->retain();
	else timer = nullptr;
	IOLockUnlock(fHpdLock);

	if (!timer) return;
	if (want) {
		timer->setTimeoutMS(rdna4hpd::kDefaultWatchdogMs);
	} else {
		timer->cancelTimeout();
	}
	timer->release();
}

void AMDGarnetPrimaryFramebuffer::syncHardwareHpd(bool want, GarnetDriver *knownDriver) {
	if (!want || !fHpdRecoverAllowed || fStopping ||
	    !fActiveOutput.found || !fActiveOutput.isDp || !fActiveOutput.auxValid ||
	    fActiveOutput.hpd >= rdna4hpd::kMaxHpdPins) {
		uint32_t pin = 0u;
		if (fHpdLock) IOLockLock(fHpdLock);
		pin = fHpdPin;
		__atomic_store_n(&fHpdHwArmed, false, __ATOMIC_RELEASE);
		if (fHpdLock) IOLockUnlock(fHpdLock);
		(void)rdna4dcn::primaryHpdIrqSet(nullptr, pin, false);
		return;
	}
	if (!ensureHpdTimer()) return;

	GarnetDriver *driver = knownDriver ? knownDriver : retain_driver();
	const bool ownDriver = (knownDriver == nullptr && driver != nullptr);
	const uint32_t pin = fActiveOutput.hpd;
	const bool armed = driver && rdna4dcn::primaryHpdIrqSet(driver, pin, true);
	if (ownDriver) driver->release();

	if (fHpdLock) IOLockLock(fHpdLock);
	const bool prev = __atomic_load_n(&fHpdHwArmed, __ATOMIC_ACQUIRE);
	fHpdPin = pin;
	const bool nextArmed = armed && !fStopping && fHpdRecoverAllowed;
	__atomic_store_n(&fHpdHwArmed, nextArmed, __ATOMIC_RELEASE);
	const bool disarmNow = armed && !nextArmed;
	if (fHpdLock) IOLockUnlock(fHpdLock);

	if (disarmNow) {
		(void)rdna4dcn::primaryHpdIrqSet(nullptr, pin, false);
	} else if (nextArmed && !prev) {
		RDNA4LOG("primaryfb: hardware DCN41 HPD/HPD_RX IRQ armed on HPD%u (DIG%u OTG%u AUX%u, debounce %u ms, maxRetries %u)",
		         pin, fActiveOutput.dig, fActiveOutput.otg, fActiveOutput.aux,
		         fHpdState.cfg.debounceMs, fHpdState.cfg.maxRetries);
	}
}

void AMDGarnetPrimaryFramebuffer::onSystemSleep(bool sleeping) {
	__atomic_store_n(&fSystemSleeping, sleeping, __ATOMIC_RELEASE);
	if (!fHpdLock) return;
	IOLockLock(fHpdLock);
	const rdna4hpd::Action act = fHpdState.setSystemSleeping(sleeping, hpdNowMs());
	IOTimerEventSource *timer = (act.cancelTimer || act.scheduleTimerMs > 0u) ? fHpdTimer : nullptr;
	if (timer) timer->retain();
	IOLockUnlock(fHpdLock);
	applyHpdTimerAction(act, timer);
	if (!sleeping) scheduleHpdWatchdogIfNeeded();
}

void AMDGarnetPrimaryFramebuffer::onHardwareHpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
	if (!fHpdRecoverAllowed || !fHpdLock || fStopping) return;
	if (!__atomic_load_n(&fHpdHwArmed, __ATOMIC_ACQUIRE)) return;

	IOLockLock(fHpdLock);
	if (fStopping || hpd != fHpdPin) {
		IOLockUnlock(fHpdLock);
		return;
	}
	const uint64_t nowMs = hpdNowMs();
	const rdna4hpd::Action act = isShortPulse ? fHpdState.onHpdRxShortPulse(senseHigh, nowMs)
	                                          : fHpdState.onHpdIrq(senseHigh, nowMs);
	const bool wantWatchdog = !fStopping && act.cancelTimer && act.scheduleTimerMs == 0u &&
	                          fHpdState.shouldRunWatchdog();
	IOTimerEventSource *timer = (act.cancelTimer || act.scheduleTimerMs > 0u || wantWatchdog) ? fHpdTimer : nullptr;
	if (timer) timer->retain();
	IOLockUnlock(fHpdLock);

	RDNA4LOG("primaryfb: HPD%u %s sense=%u -> timer=%u ms cancel=%u",
	         hpd, isShortPulse ? "short-pulse(RX)" : "edge", senseHigh ? 1u : 0u,
	         act.scheduleTimerMs, act.cancelTimer ? 1u : 0u);
	rdna4hpd::Action timerAct = act;
	if (wantWatchdog) {
		timerAct.cancelTimer = false;
		timerAct.scheduleTimerMs = rdna4hpd::kDefaultWatchdogMs;
	}
	applyHpdTimerAction(timerAct, timer);
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::runHpdRecoveryLocked(rdna4hpd::Reason reason, bool *outSenseStillHigh) {
	if (outSenseStillHigh) *outSenseStillHigh = false;
	if (!fHpdRecoverAllowed || fStopping || !fPci ||
	    !fActiveOutput.found || !fActiveOutput.isDp || !fActiveOutput.auxValid ||
	    fActiveOutput.hpd >= rdna4hpd::kMaxHpdPins || fActiveOutput.dig >= rdna4hpd::kMaxDigInsts) {
		return false;
	}
	if (__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE)) {
		if (outSenseStillHigh) *outSenseStillHigh = true;
		return false;
	}

	GarnetDriver *driver = retain_driver();
	if (!driver) return false;

	rdna4edidmodes::DetailedTiming curTiming {};
	const bool haveTiming = rdna4fbprimary::modeForId(fModeTable, fCurrentMode, &curTiming);
	if (!haveTiming) {
		driver->release();
		return false;
	}

	// Step 1: Restore dcn-dp AUX routing and probe HPD sense + DIG_FIFO_CTRL0 + DPCD link status.
	MmioAccess mmio {};
	if (!acquire_mmio(fPci, driver, &mmio)) {
		driver->release();
		return false;
	}
	const uint32_t dtoMod = mmio_rd_seg(&mmio, 1u, rdna4modeset::kSeg1DpDto0Modulo + fActiveOutput.otg * 4u);
	const uint32_t expPixCode = (dtoMod != 0u && dtoMod != 0xffffffffu)
	                                ? rdna4hpd::dig_fifo_expected_pix_per_cycle(curTiming.pixelClockHz, dtoMod)
	                                : 4u;
	const rdna4hpd::Seg2Hw seg2Hw { &mmio, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us };
	const rdna4ddcpad::DdcPadHw padHw { &mmio, cursor_rd_seg2, cursor_wr_seg2, ddcpad_sleep_ms };
	const rdna4aux::Io auxIo { &mmio, aux_mmio_read, aux_mmio_write, aux_now_us, aux_delay_us };
	const uint8_t expLanes = (fDpcdCaps.valid && fDpcdCaps.curLaneCountSet) ? fDpcdCaps.curLaneCountSet : 4u;
	const rdna4hpd::ProbeResult probe = rdna4hpd::prepare_recovery_aux_and_probe(
	    seg2Hw, padHw, auxIo, fActiveOutput, expLanes, expPixCode, reason);
	release_mmio(mmio);

	if (outSenseStillHigh) *outSenseStillHigh = probe.hpdConnected;
	if (!probe.hpdConnected) {
		RDNA4LOG("primaryfb: HPD%u recovery skipped — sink disconnected (status=0x%08x)",
		         fActiveOutput.hpd, probe.hpdStatusReg);
		driver->release();
		return false;
	}
	if (!probe.needsRetrain) {
		RDNA4LOG("primaryfb: HPD%u short-pulse healthy (lanes=%02x%02x%02x fifo=0x%08x stream=0x%08x); no retrain needed",
		         fActiveOutput.hpd, probe.laneStatus[0], probe.laneStatus[1], probe.laneStatus[2],
		         probe.digFifoReg, probe.vidStreamReg);
		rdna4dcn::primaryHpdRecoverAck(fActiveOutput.hpd);
		driver->release();
		return true;
	}

	RDNA4LOG("primaryfb: HPD%u recovery starting (reason=%u auxPad=%u auxCtl=%u d0=%u dpcdOk=%u linkOk=%u fifo=0x%08x stream=0x%08x)",
	         fActiveOutput.hpd, static_cast<unsigned>(reason),
	         probe.auxPadRestored ? 1u : 0u, probe.auxCtlOk ? 1u : 0u,
	         probe.sinkD0Written ? 1u : 0u, probe.dpcdReadOk ? 1u : 0u, probe.dpcdLinkOk ? 1u : 0u,
	         probe.digFifoReg, probe.vidStreamReg);

	// Step 2: Pause hardware VBL IRQ cleanly before taking rdna4_display_txn so VUPDATE_NO_LOCK
	// never collides with recovery or latches a watchdog ACK storm.
	syncHardwareVbl(false);
	vblDispatchDrain();

	if (fCursorLock) {
		IOLockLock(fCursorLock);
		if (fCursorHwAvailable) fCursorNeedsProgram = true;
		IOLockUnlock(fCursorLock);
	}

	if (fFams2State.fams2Armed || fFams2State.subvpArmed || fFams2State.mallTouched) {
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(driver);
		disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/!pinned);
	}

	bool recovered = false;
	uint32_t fifoAfter = 0xffffffffu;
	{
		GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			RDNA4LOG("primaryfb: HPD%u recovery deferred — display transaction lease busy", fActiveOutput.hpd);
		} else {
			// Refresh DPCD capabilities if readable (keeping prior cached caps on transient read error).
			MmioAccess mDpcd {};
			if (acquire_mmio(fPci, driver, &mDpcd)) {
				const rdna4aux::Io ioDpcd { &mDpcd, aux_mmio_read, aux_mmio_write, aux_now_us, aux_delay_us };
				rdna4aux::DpcdCaps freshCaps {};
				if (rdna4aux::readDpcdCaps(ioDpcd, fActiveOutput.aux, fActiveOutput.hpd, &freshCaps) == rdna4aux::kOk &&
				    freshCaps.valid) {
					fDpcdCaps = freshCaps;
				}
				release_mmio(mDpcd);
			}

			// Defer DML2.1 solve + FAMS2/UCLK policy until GarnetExclusiveDisplayTxn releases.
			const int32_t hpdDepth = (fCurrentDepth != 0) ? static_cast<int32_t>(fCurrentDepth) : -1;
			recovered = applyHardwareModeLocked(curTiming, /*forceRetrain=*/true, driver,
			                                    /*deferPostModePolicy=*/true, hpdDepth);

			// Verify DIG_FIFO_CTRL0 error bit is clear and PIXEL_PER_CYCLE matches mode; explicitly reset if needed.
			MmioAccess mPost {};
			if (acquire_mmio(fPci, driver, &mPost)) {
				const uint32_t fifoOff = rdna4hpd::dig_fifo_ctrl0_reg(fActiveOutput.dig);
				fifoAfter = mmio_rd_seg(&mPost, 2u, fifoOff);
				const uint32_t postMod = mmio_rd_seg(&mPost, 1u, rdna4modeset::kSeg1DpDto0Modulo + fActiveOutput.otg * 4u);
				const uint32_t wantPix = (postMod != 0u && postMod != 0xffffffffu)
				                             ? rdna4hpd::dig_fifo_expected_pix_per_cycle(curTiming.pixelClockHz, postMod)
				                             : rdna4hpd::dig_fifo_pix_per_cycle(fifoAfter);
				if (recovered &&
				    (rdna4hpd::dig_fifo_has_error(fifoAfter) ||
				     rdna4hpd::dig_fifo_pix_per_cycle(fifoAfter) != wantPix)) {
					const rdna4hpd::Seg2Hw postHw { &mPost, cursor_rd_seg2, cursor_wr_seg2, aux_delay_us };
					const rdna4hpd::ClearFifoResult cf =
					    rdna4hpd::clear_dig_fifo_error(postHw, fActiveOutput.dig, wantPix);
					fifoAfter = cf.after;
					if (!cf.ok) recovered = false;
				}
				if (outSenseStillHigh) {
					const uint32_t hs = mmio_rd_seg(&mPost, 2u, rdna4hpd::hpd_status_reg(fActiveOutput.hpd));
					*outSenseStillHigh = rdna4hpd::hpd_sense_connected(hs);
				}
				release_mmio(mPost);
			}
		}
	}
	if (recovered) {
		optimizeDet0AndUclkLocked(driver);
	}

	// Step 3: Re-program HW cursor, re-arm hardware VBL IRQ, and clear any latched HPD ACK outside txn.
	if (recovered) {
		reprogramCursorAfterModesetLocked(driver);
	}

	if (!__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE) && !fStopping) {
		syncHardwareVbl(true);
		bool vblWanted = false;
		if (fVblLock) {
			IOLockLock(fVblLock);
			vblWanted = fVblEnabled && !fStopping;
			IOLockUnlock(fVblLock);
		}
		if (vblWanted && fVblTimer) {
			fVblTimer->setTimeoutUS(vblInitialTimeoutUs());
		}
	}
	rdna4dcn::primaryHpdRecoverAck(fActiveOutput.hpd);

	RDNA4LOG("primaryfb: HPD%u recovery %s (%ux%u@%u.%03uHz, rate=0x%02x, dsc=%u, fifo 0x%08x -> 0x%08x, sense=%u)",
	         fActiveOutput.hpd, recovered ? "OK" : "FAILED",
	         curTiming.width, curTiming.height,
	         curTiming.refreshMilliHz() / 1000u, curTiming.refreshMilliHz() % 1000u,
	         fActiveLinkRate, fActiveDscOn ? 1u : 0u, probe.digFifoReg, fifoAfter,
	         (outSenseStillHigh && *outSenseStillHigh) ? 1u : 0u);

	driver->release();
	return recovered;
}

void AMDGarnetPrimaryFramebuffer::onHpdTimer(OSObject *owner, IOTimerEventSource *sender) {
	AMDGarnetPrimaryFramebuffer *self = OSDynamicCast(AMDGarnetPrimaryFramebuffer, owner);
	if (!self || !sender || !self->fHpdLock) return;

	IOLockLock(self->fHpdLock);
	if (self->fStopping) {
		IOLockUnlock(self->fHpdLock);
		return;
	}
	const rdna4hpd::Action act = self->fHpdState.onTimer(self->hpdNowMs());
	const bool wantWatchdog = !act.runRecovery && act.scheduleTimerMs == 0u &&
	                          !self->fStopping &&
	                          __atomic_load_n(&self->fHpdHwArmed, __ATOMIC_ACQUIRE) &&
	                          self->fHpdState.shouldRunWatchdog();
	IOLockUnlock(self->fHpdLock);

	if (!act.runRecovery) {
		if (act.scheduleTimerMs > 0u) {
			sender->setTimeoutMS(act.scheduleTimerMs);
			return;
		}
		if (!wantWatchdog) return;

		// Lightweight 1 Hz belt-and-suspenders watchdog (MMIO-only, zero AUX traffic when healthy).
		if (!self->fDpmsLock || !IOLockTryLock(self->fDpmsLock)) {
			sender->setTimeoutMS(rdna4hpd::kDefaultWatchdogMs);
			return;
		}
		bool sampled = false;
		bool senseHigh = true;
		bool irqLatched = false;
		bool linkFault = false;
		uint32_t hpdStatus = 0u;
		uint32_t fifo = 0u;
		uint32_t vid = 0u;
		uint32_t expPixCode = 4u;
		uint32_t hpdPin = 0u;
		bool destReclaimed = false;
		bool destWriteFailedNow = false;
		uint32_t destBefore = 0u;
		uint32_t destAfter = 0u;

		if (!self->fStopping && self->fPci &&
		    !__atomic_load_n(&self->fDpmsOff, __ATOMIC_ACQUIRE) &&
		    !__atomic_load_n(&self->fSystemSleeping, __ATOMIC_ACQUIRE) &&
		    self->fActiveOutput.found && self->fActiveOutput.isDp &&
		    self->fActiveOutput.hpd < rdna4hpd::kMaxHpdPins &&
		    self->fActiveOutput.dig < rdna4hpd::kMaxDigInsts) {
			GarnetDriver *driver = retain_driver();
			MmioAccess mmio {};
			if (acquire_mmio(self->fPci, driver, &mmio)) {
				hpdPin = self->fActiveOutput.hpd;
				const uint32_t dig = self->fActiveOutput.dig;
				const uint32_t otg = self->fActiveOutput.otg;
				hpdStatus = mmio_rd_seg(&mmio, 2u, rdna4hpd::hpd_status_reg(hpdPin));
				fifo = mmio_rd_seg(&mmio, 2u, rdna4hpd::dig_fifo_ctrl0_reg(dig));
				vid = mmio_rd_seg(&mmio, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + dig * rdna4hpd::kSeg2DigStride);
				const uint32_t dtoMod = mmio_rd_seg(&mmio, 1u, rdna4modeset::kSeg1DpDto0Modulo + otg * 4u);
				rdna4edidmodes::DetailedTiming curTiming {};
				if (dtoMod != 0u && dtoMod != 0xffffffffu &&
				    rdna4fbprimary::modeForId(self->fModeTable, self->fCurrentMode, &curTiming)) {
					expPixCode = rdna4hpd::dig_fifo_expected_pix_per_cycle(curTiming.pixelClockHz, dtoMod);
				}
				const uint32_t destMask = rdna4hpd::hpd_interrupt_dest_mask(hpdPin);
				destBefore = mmio_rd_seg(&mmio, 2u, rdna4hpd::kSeg2HpdInterruptDest);
				if (!self->fHpdDestWriteFailed && destBefore != 0xffffffffu && (destBefore & destMask) != 0u) {
					const rdna4hpd::Seg2Hw seg2Hw { &mmio, cursor_rd_seg2, cursor_wr_seg2, nullptr };
					const rdna4hpd::HpdDestResult rt = rdna4hpd::route_hpd_to_host(seg2Hw, hpdPin);
					destAfter = rt.after;
					if (rt.hostRouted) {
						destReclaimed = true;
					} else {
						self->fHpdDestWriteFailed = true;
						destWriteFailedNow = true;
					}
				}
				release_mmio(mmio);

				if (hpdStatus != 0xffffffffu) {
					senseHigh = rdna4hpd::hpd_sense_connected(hpdStatus);
					irqLatched = (hpdStatus & rdna4hpd::kHpdAnyIrqStatusMask) != 0u;
					const bool fifoErr = rdna4hpd::dig_fifo_has_error(fifo);
					const bool pixMismatch = (fifo != 0xffffffffu) && (expPixCode <= 3u) &&
					                         (rdna4hpd::dig_fifo_pix_per_cycle(fifo) != expPixCode);
					const bool streamDead = (vid == 0xffffffffu) || ((vid & 0x00010001u) != 0x00010001u);
					linkFault = fifoErr || pixMismatch || streamDead;
					sampled = true;
				}
			}
			if (driver) driver->release();
		}
		IOLockUnlock(self->fDpmsLock);

		if (destReclaimed) {
			RDNA4LOG("primaryfb: watchdog reclaimed HPD%u interrupt dest 0x%08x -> 0x%08x",
			         hpdPin, destBefore, destAfter);
		} else if (destWriteFailedNow) {
			RDNA4LOG("primaryfb: watchdog could not clear HPD%u interrupt dest (0x%08x -> 0x%08x); relying on MMIO link watchdog",
			         hpdPin, destBefore, destAfter);
		}

		if (!sampled) {
			IOLockLock(self->fHpdLock);
			const bool keep = !self->fStopping && self->fHpdState.shouldRunWatchdog();
			IOLockUnlock(self->fHpdLock);
			if (keep) sender->setTimeoutMS(rdna4hpd::kDefaultWatchdogMs);
			return;
		}
		if (irqLatched) {
			rdna4dcn::primaryHpdRecoverAck(hpdPin);
		}

		IOLockLock(self->fHpdLock);
		const rdna4hpd::State prevState = self->fHpdState.state;
		const rdna4hpd::Action wdAct =
		    self->fHpdState.onWatchdogTick(senseHigh, irqLatched, linkFault, self->hpdNowMs());
		const bool stopping = self->fStopping;
		IOLockUnlock(self->fHpdLock);

		if (wdAct.reason != rdna4hpd::Reason::None) {
			RDNA4LOG("primaryfb: HPD%u watchdog detected event (reason=%u sense=%u irq=%u fault=%u fifo=0x%08x expPix=%u stream=0x%08x hpd=0x%08x)",
			         hpdPin, static_cast<unsigned>(wdAct.reason), senseHigh ? 1u : 0u,
			         irqLatched ? 1u : 0u, linkFault ? 1u : 0u, fifo, expPixCode, vid, hpdStatus);
		} else if (!senseHigh && prevState != rdna4hpd::State::Disconnected) {
			RDNA4LOG("primaryfb: HPD%u watchdog observed disconnect (hpd=0x%08x)", hpdPin, hpdStatus);
		}
		if (!stopping && wdAct.scheduleTimerMs > 0u) {
			sender->setTimeoutMS(wdAct.scheduleTimerMs);
		}
		return;
	}

	bool senseStillHigh = false;
	bool ok = false;
	if (self->fDpmsLock) IOLockLock(self->fDpmsLock);
	if (!self->fStopping) {
		ok = self->runHpdRecoveryLocked(act.reason, &senseStillHigh);
	}
	if (self->fDpmsLock) IOLockUnlock(self->fDpmsLock);
	self->syncUclkWatchdog();

	if (ok) rdna4disp_on_mode_change();

	IOLockLock(self->fHpdLock);
	const rdna4hpd::Action post = self->fHpdState.onRecoveryResult(ok, senseStillHigh, self->hpdNowMs());
	const bool stopping = self->fStopping;
	const uint32_t retries = self->fHpdState.retryCount;
	const bool inCooldown = (self->fHpdState.state == rdna4hpd::State::Cooldown);
	const bool wantNextWatchdog = !stopping && post.scheduleTimerMs == 0u &&
	                              __atomic_load_n(&self->fHpdHwArmed, __ATOMIC_ACQUIRE) &&
	                              self->fHpdState.shouldRunWatchdog();
	IOLockUnlock(self->fHpdLock);

	if (!ok && inCooldown) {
		RDNA4LOG("primaryfb: HPD recovery reached retry ceiling (%u); entering %u ms cooldown",
		         retries, self->fHpdState.cfg.cooldownMs);
	}
	if (!stopping) {
		if (post.scheduleTimerMs > 0u) {
			sender->setTimeoutMS(post.scheduleTimerMs);
		} else if (wantNextWatchdog) {
			sender->setTimeoutMS(rdna4hpd::kDefaultWatchdogMs);
		}
	}
}

void AMDGarnetPrimaryFramebuffer::initForPM() {
	if (fPmRegistered) return;
	fPmRegistered = true;
	static IOPMPowerState powerStates[3] = {
		{ 1, kIOPMPreventSystemSleep,                  0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMPreventSystemSleep,                  0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	static IOPMPowerState s3PowerStates[3] = {
		{ 1, 0,                  0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, 0,                  0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMDeviceUsable,  kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	GarnetDriver *drv = retain_driver();
	const bool allowS3 = drv && drv->s3OptInEnabled();
	if (allowS3) (void)drv->registerFramebufferPowerChild(this);
	registerPowerDriver(this, allowS3 ? s3PowerStates : powerStates, 3);
	if (drv) drv->release();
	uint64_t assertionId = static_cast<uint64_t>(fIdleSleepAssertion);
	if (garnet_s3::acquire_idle_sleep_assertion(allowS3, assertionId, [this]() -> uint64_t {
		    IOPMrootDomain *root = getPMRootDomain();
		    if (!root) return 0ull;
		    return static_cast<uint64_t>(root->createPMAssertion(
		        kIOPMDriverAssertionPreventSystemIdleSleepBit,
		        kIOPMDriverAssertionLevelOn,
		        this,
		        "Garnet: prevent idle sleep while garnet-s3 is off"));
	    })) {
		fIdleSleepAssertion = static_cast<IOPMDriverAssertionID>(assertionId);
	}
	if (garnet_s3::prevent_system_idle_sleep(allowS3)) {
		RDNA4LOG("primaryfb: idle sleep assertion %s",
		         fIdleSleepAssertion ? "held (garnet-s3=0)" : "unavailable");
	}
	temporaryPowerClampOn();
	// Mirror IONDRVFramebuffer: hold at Doze (1) so AppleDisplay sleep/wake drives state 2 <-> 1
	// (DPMS off/on) without dropping to system-sleep state 0; garnet-dpms=0 clamps at state 2.
	changePowerStateTo(fDpmsAllowed ? 1 : 2);
	IOService *p = getProvider();
	if (p) p->setProperty("IOPMIsPowerManaged", true);
}

IOReturn AMDGarnetPrimaryFramebuffer::enableController() {
	initForPM();
	ensureVblTimer();
	return kIOReturnSuccess;
}

bool AMDGarnetPrimaryFramebuffer::isConsoleDevice() {
	return fConsolePhys != 0u && fConsoleLen != 0u;
}

IODeviceMemory *AMDGarnetPrimaryFramebuffer::getApertureRange(IOPixelAperture aperture) {
	if (aperture != kIOFBSystemAperture || !fConsolePhys || !fConsoleLen) return nullptr;
	return IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
	                                 static_cast<IOPhysicalLength>(fConsoleLen));
}

IODeviceMemory *AMDGarnetPrimaryFramebuffer::getVRAMRange() {
	if (!fConsolePhys || !fConsoleLen) return nullptr;
	return IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
	                                 static_cast<IOPhysicalLength>(fConsoleLen));
}

const char *AMDGarnetPrimaryFramebuffer::getPixelFormats() {
	return rdna4fbprimary::pixelFormatsList(allow30Bit());
}

IOItemCount AMDGarnetPrimaryFramebuffer::getDisplayModeCount() {
	return static_cast<IOItemCount>(fModeTable.list.count);
}

IOReturn AMDGarnetPrimaryFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes) {
	if (!allDisplayModes) return kIOReturnBadArgument;
	for (size_t i = 0u; i < fModeTable.list.count; ++i) {
		allDisplayModes[i] = static_cast<IODisplayModeID>(fModeTable.list.modes[i].modeId);
	}
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                               IODisplayModeInformation *info) {
	if (!info) return kIOReturnBadArgument;
	rdna4fbprimary::ModeInfoSummary summary {};
	if (!rdna4fbprimary::modeInfoForId(fModeTable, displayMode, &summary, allow30Bit())) {
		return kIOReturnBadArgument;
	}
	bzero(info, sizeof(*info));
	info->nominalWidth = summary.nominalWidth;
	info->nominalHeight = summary.nominalHeight;
	info->refreshRate = summary.refreshFixed16_16;
	info->maxDepthIndex = static_cast<IOIndex>(summary.maxDepthIndex);
	info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
	              kDisplayModeValidForHiResFlag | kDisplayModeAcceleratorBackedFlag;
	if ((summary.flags & 0x4u) != 0u) {
		info->flags |= kDisplayModeDefaultFlag;
	}
	if ((summary.flags & kDisplayModeNativeFlag) != 0u) {
		info->flags |= kDisplayModeNativeFlag;
	}
	return kIOReturnSuccess;
}

UInt64 AMDGarnetPrimaryFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
	return 0;
}

IOReturn AMDGarnetPrimaryFramebuffer::getPixelInformation(IODisplayModeID displayMode,
                                                      IOIndex depth,
                                                      IOPixelAperture aperture,
                                                      IOPixelInformation *pixelInfo) {
	if (!pixelInfo || depth < 0) return kIOReturnBadArgument;
	rdna4fbprimary::PixelSpec px {};
	if (!rdna4fbprimary::pixelSpecForMode(fModeTable, displayMode, depth,
	                                      aperture == kIOFBSystemAperture, &px, allow30Bit())) {
		return kIOReturnBadArgument;
	}
	bzero(pixelInfo, sizeof(*pixelInfo));
	pixelInfo->bytesPerRow = px.bytesPerRow;
	pixelInfo->bytesPerPlane = px.bytesPerPlane;
	pixelInfo->bitsPerPixel = px.bitsPerPixel;
	pixelInfo->pixelType = kIORGBDirectPixels;
	pixelInfo->componentCount = px.componentCount;
	pixelInfo->bitsPerComponent = px.bitsPerComponent;
	for (size_t i = 0u; i < 3u; ++i) pixelInfo->componentMasks[i] = px.componentMasks[i];
	memcpy(pixelInfo->pixelFormat, px.pixelFormat, sizeof(px.pixelFormat));
	pixelInfo->activeWidth = px.activeWidth;
	pixelInfo->activeHeight = px.activeHeight;
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode,
                                                        IOIndex *depth) {
	if (displayMode) *displayMode = fCurrentMode;
	if (depth) *depth = fCurrentDepth;
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
	const bool fb30 = allow30Bit();
	if (depth != 0 && !(depth == 1 && fb30)) return kIOReturnUnsupported;
	if (fDpmsLock) IOLockLock(fDpmsLock);
	if (fStopping) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnNotReady;
	}
	rdna4fbprimary::PixelSpec px {};
	if (!rdna4fbprimary::pixelSpecForMode(fModeTable, displayMode, depth, true, &px, fb30) ||
	    static_cast<uint64_t>(px.bytesPerPlane) > fConsoleLen) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnUnsupported;
	}
	if (displayMode == fCurrentMode && depth == fCurrentDepth) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnSuccess;
	}
	const bool needDpLinkUpgrade = (depth == 1 && fActiveOutput.found && fActiveOutput.isDp && fActiveLinkBpc < 10u);
	const bool depthOnly = (displayMode == fCurrentMode && depth != fCurrentDepth && !needDpLinkUpgrade);
	const bool depthChanged = (depth != fCurrentDepth);
	rdna4edidmodes::DetailedTiming target {};
	if (!rdna4fbprimary::modeForId(fModeTable, displayMode, &target)) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnUnsupported;
	}
	if (__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE)) {
		// While sleeping, record the requested mode without touching the powered-down PHY;
		// DPMS wake will train and apply fCurrentMode directly.
		fCurrentMode = displayMode;
		fCurrentDepth = depth;
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		rdna4disp_on_mode_change();
		return kIOReturnSuccess;
	}
	if (system_display_transitions_blocked()) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnNotReady;
	}
	RDNA4LOG("primaryfb: setDisplayMode request id=%d -> %d depth=%d -> %d (%ux%u@%u.%03uHz pclk=%lluHz)",
	         static_cast<int>(fCurrentMode), static_cast<int>(displayMode),
	         static_cast<int>(fCurrentDepth), static_cast<int>(depth),
	         target.width, target.height,
	         target.refreshMilliHz() / 1000u, target.refreshMilliHz() % 1000u,
	         static_cast<unsigned long long>(target.pixelClockHz));
	GarnetDriver *driver = retain_driver();
	if (!driver || !pinUclkForModesetLocked(driver)) {
		RDNA4LOG("primaryfb: modeset refused: UCLK floor not confirmed");
		if (driver) driver->release();
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnError;
	}
	syncHardwareVbl(false);
	vblDispatchDrain();
	if (fCursorLock) {
		IOLockLock(fCursorLock);
		if (fCursorHwAvailable) fCursorNeedsProgram = true;
		IOLockUnlock(fCursorLock);
	}
	if (fFams2State.fams2Armed || fFams2State.subvpArmed ||
	    fFams2State.mallTouched || fFams2State.dalsmcArmed) {
		++fUclkWatchGeneration;
		fUclkWatchNeedsArm = false;
		disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/false);
	}
	auto rearmVblAndTimer = [&]() {
		syncHardwareVbl(true);
		if (fVblTimer) {
			bool enabled = false;
			if (fVblLock) IOLockLock(fVblLock);
			enabled = fVblEnabled && !fStopping;
			if (fVblLock) IOLockUnlock(fVblLock);
			if (enabled) {
				fVblTimer->setTimeoutUS(vblInitialTimeoutUs());
			}
		}
	};
	bool txnOk = false;
	bool applied = false;
	{
		GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
		txnOk = txn.ok;
		if (txnOk) {
			if (rdna4dcn::scanActive()) {
				rdna4dcn::scanEscapeModeChange("display mode change");
			}
			if (depthOnly) {
				applied = applyPlaneDepthOnlyLocked(depth, driver);
			} else {
				const int32_t planeDepth = (depthChanged || depth != 0) ? static_cast<int32_t>(depth) : -1;
				applied = applyHardwareModeLocked(target, /*forceRetrain=*/false, driver,
				                                  /*deferPostModePolicy=*/true, planeDepth);
			}
		}
	}
	if (!txnOk) {
		RDNA4LOG("primaryfb: setDisplayMode deferred — display transaction lease busy");
		driver->release();
		rearmVblAndTimer();
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnBusy;
	}
	if (!applied) {
		driver->release();
		rearmVblAndTimer();
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnError;
	}
	const IOIndex appliedDepth = (depth == 1 && fActiveLinkBpc < 10u) ? 0 : depth;
	if (appliedDepth != depth) {
		// Modeset fell back to 8 bpc; keep plane format and fCurrentDepth consistent.
		(void)applyPlaneDepthOnlyLocked(appliedDepth, driver);
	}
	fCurrentMode = displayMode;
	fCurrentDepth = appliedDepth;
	if (depthChanged) {
		clearConsoleVram(px.bytesPerPlane);
	}
	optimizeDet0AndUclkLocked(driver);
	reprogramCursorAfterModesetLocked(driver);
	rearmVblAndTimer();
	if (fActiveOutput.found && fActiveOutput.otg < rdna4det::kNumPipes) {
		MmioAccess mUf {};
		if (acquire_mmio(fPci, driver, &mUf)) {
			uint32_t optcReg = UINT32_MAX;
			const rdna4det::Hw ufHw { &mUf, cursor_rd_seg2, nullptr, nullptr };
			const bool underflow = rdna4det::probe_optc_underflow(ufHw, fActiveOutput.otg, 0u, &optcReg);
			release_mmio(mUf);
			if (underflow) {
				fUclkUnpinTripped = true;
				const bool pinned = pinUclkForModesetLocked(driver);
				RDNA4LOG("primaryfb: post-modeset OPTC%u underflow (0x%08x, uclkPinned=%u)",
				         fActiveOutput.otg, optcReg, pinned ? 1u : 0u);
				if (fFams2State.fams2Armed || fFams2State.subvpArmed ||
				    fFams2State.mallTouched || fFams2State.dalsmcArmed) {
					disarmFams2Locked(driver, nullptr, rdna4fams2rt::DisarmReason::Underflow,
					                  /*pinUclk=*/!pinned);
				}
			}
		}
	}
	driver->release();
	if (fDpmsLock) IOLockUnlock(fDpmsLock);
	syncUclkWatchdog();
	rdna4disp_on_mode_change();
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode,
                                                        IOIndex *depth) {
	if (displayMode) *displayMode = static_cast<IODisplayModeID>(fModeTable.activeModeId);
	if (depth) *depth = 0;
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
	if (attribute == kIOPowerAttribute) {
		const uint32_t next = static_cast<uint32_t>(value);
		uint32_t prev = 2u;
		if (fDpmsLock) IOLockLock(fDpmsLock);
		prev = fPowerState;
		if (fDpmsLock) IOLockUnlock(fDpmsLock);

		const bool goingOff = (next < 2u && prev >= 2u);
		const bool goingOn  = (next >= 2u && prev < 2u);
		if (goingOff) handleEvent(kIOFBNotifyWillPowerOff, nullptr);

		if (fDpmsLock) IOLockLock(fDpmsLock);
		fPowerState = next;
		const bool wantOn = rdna4dpms::should_be_on(fPowerState, fConnPower);
		(void)applyDpmsLocked(wantOn);
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		syncUclkWatchdog();
		scheduleHpdWatchdogIfNeeded();

		if (goingOn) handleEvent(kIOFBNotifyDidPowerOn, nullptr);
		return kIOReturnSuccess;
	}
	if (attribute == kIOFBHDRMetaDataAttribute) {
		recordAttrTelemetry('S', attribute, value);
		if (!fHdrAdvGate) return super::setAttribute(attribute, value);
		// Never dereference a scalar uintptr_t from setAttribute; use setProperties("Garnet,HdrMetaV1") OSData.
		if (value != 0u) return kIOReturnUnsupported;
		if (fDpmsLock) IOLockLock(fDpmsLock);
		fHdrMetaValid = false;
		fHdrRequested = false;
		bzero(fHdrMetaV1Raw, sizeof(fHdrMetaV1Raw));
		syncHdr10SignalingLocked(nullptr, fCurrentDepth);
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnSuccess;
	}
	recordAttrTelemetry('S', attribute, value);
	return super::setAttribute(attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::setProperties(OSObject *properties) {
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	OSObject *hdrObj = dict ? dict->getObject("Garnet,HdrMetaV1") : nullptr;
	if (!hdrObj) return super::setProperties(properties);

	const bool isAdmin = (kauth_cred_getuid(kauth_cred_get()) == 0u) &&
	                     (IOUserClient::clientHasPrivilege(current_task(),
	                                                       kIOClientPrivilegeAdministrator) ==
	                      kIOReturnSuccess);
	if (!isAdmin) return kIOReturnNotPrivileged;
	if (!fHdrAdvGate) return kIOReturnUnsupported;

	OSData *hdrData = OSDynamicCast(OSData, hdrObj);
	OSBoolean *hdrBool = OSDynamicCast(OSBoolean, hdrObj);
	const auto action = rdna4fbprimary::classifyHdrMetaPayload(
	    hdrData != nullptr,
	    hdrData ? static_cast<size_t>(hdrData->getLength()) : 0u,
	    hdrBool == kOSBooleanFalse);
	if (action == rdna4fbprimary::HdrMetaPayloadAction::Invalid) {
		return kIOReturnBadArgument;
	}

	if (fDpmsLock) IOLockLock(fDpmsLock);
	if (fStopping) {
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnNotReady;
	}
	if (action == rdna4fbprimary::HdrMetaPayloadAction::Clear) {
		fHdrMetaValid = false;
		fHdrRequested = false;
		bzero(fHdrMetaV1Raw, sizeof(fHdrMetaV1Raw));
	} else {
		const void *bytes = hdrData->getBytesNoCopy();
		if (!bytes) {
			if (fDpmsLock) IOLockUnlock(fDpmsLock);
			return kIOReturnBadArgument;
		}
		memcpy(fHdrMetaV1Raw, bytes, sizeof(fHdrMetaV1Raw));
		fHdrMetaValid = true;
		fHdrRequested = true;
	}
	syncHdr10SignalingLocked(nullptr, fCurrentDepth);
	if (fDpmsLock) IOLockUnlock(fDpmsLock);

	if (fTelemetryLock && fTelemetry) {
		IOLockLock(fTelemetryLock);
		rdna4fbprimary::fbTelemetryRecordHdrm(*fTelemetry,
		                                      action == rdna4fbprimary::HdrMetaPayloadAction::Apply);
		IOLockUnlock(fTelemetryLock);
		publishAttrTelemetry();
	}
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
	if (attribute == kIOPowerAttribute) {
		if (value) *value = fPowerState;
		return kIOReturnSuccess;
	}
	if (attribute == kIOHardwareCursorAttribute) {
		if (value) *value = fCursorHwAvailable ? 1u : 0u;
		return kIOReturnSuccess;
	}
	recordAttrTelemetry('G', attribute, 0u);
	return super::getAttribute(attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                              IOTimingInformation *info) {
	if (!info) return kIOReturnBadArgument;
	rdna4fbprimary::TimingSpec ts {};
	if (!rdna4fbprimary::timingSpecForMode(fModeTable, displayMode, &ts)) {
		return kIOReturnBadArgument;
	}
	bzero(info, sizeof(*info));
	info->appleTimingID = kIOTimingIDInvalid;
	info->flags = kIODetailedTimingValid;
	info->detailedInfo.v2.pixelClock = ts.pixelClockHz;
	info->detailedInfo.v2.minPixelClock = ts.pixelClockHz;
	info->detailedInfo.v2.maxPixelClock = ts.pixelClockHz;
	info->detailedInfo.v2.horizontalActive = ts.hActive;
	info->detailedInfo.v2.horizontalBlanking = ts.hBlank;
	info->detailedInfo.v2.horizontalSyncOffset = ts.hSyncOffset;
	info->detailedInfo.v2.horizontalSyncPulseWidth = ts.hSyncWidth;
	info->detailedInfo.v2.verticalActive = ts.vActive;
	info->detailedInfo.v2.verticalBlanking = ts.vBlank;
	info->detailedInfo.v2.verticalSyncOffset = ts.vSyncOffset;
	info->detailedInfo.v2.verticalSyncPulseWidth = ts.vSyncWidth;
	info->detailedInfo.v2.horizontalSyncConfig = ts.hPositive ? kIOSyncPositivePolarity : 0u;
	info->detailedInfo.v2.verticalSyncConfig = ts.vPositive ? kIOSyncPositivePolarity : 0u;
	const uint8_t effBpc = (fActiveLinkBpc < fLinkBpcCap) ? fActiveLinkBpc : fLinkBpcCap;
	const rdna4fbprimary::TimingColorInfo color =
	    rdna4fbprimary::timingColorInfoForBpc(effBpc, fHdrAdvGate && fHdr10Active);
	info->detailedInfo.v2.pixelEncoding = color.pixelEncoding;
	info->detailedInfo.v2.bitsPerColorComponent = color.bitsPerColorComponent;
	info->detailedInfo.v2.colorimetry = color.colorimetry;
	info->detailedInfo.v2.dynamicRange = color.dynamicRange;
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::validateDetailedTiming(void *description,
                                                             IOByteCount descripSize) {
	if (description && descripSize >= sizeof(IODetailedTimingInformationV2) &&
	    fTelemetryLock && fTelemetry) {
		const auto *t = static_cast<const IODetailedTimingInformationV2 *>(description);
		IOLockLock(fTelemetryLock);
		rdna4fbprimary::fbTelemetryRecordTiming(
		    *fTelemetry, 'V', t->horizontalActive, t->verticalActive,
		    static_cast<uint32_t>(t->pixelClock / 1000ULL),
		    t->pixelEncoding, t->bitsPerColorComponent, t->colorimetry, t->dynamicRange);
		IOLockUnlock(fTelemetryLock);
		publishAttrTelemetry();
	}
	return super::validateDetailedTiming(description, descripSize);
}

IOReturn AMDGarnetPrimaryFramebuffer::setDetailedTimings(OSArray *array) {
	bool sawAny = false;
	bool sawHdr10 = false;
	if (array) {
		const unsigned int n = array->getCount();
		for (unsigned int i = 0u; i < n && i < 32u; ++i) {
			OSData *d = OSDynamicCast(OSData, array->getObject(i));
			if (!d || !d->getBytesNoCopy() || d->getLength() < sizeof(IODetailedTimingInformationV2)) {
				continue;
			}
			const auto *t = static_cast<const IODetailedTimingInformationV2 *>(d->getBytesNoCopy());
			sawAny = true;
			if ((t->dynamicRange & kIODynamicRangeHDR10) != 0u) sawHdr10 = true;
			if (fTelemetryLock && fTelemetry) {
				IOLockLock(fTelemetryLock);
				rdna4fbprimary::fbTelemetryRecordTiming(
				    *fTelemetry, 'D', t->horizontalActive, t->verticalActive,
				    static_cast<uint32_t>(t->pixelClock / 1000ULL),
				    t->pixelEncoding, t->bitsPerColorComponent, t->colorimetry, t->dynamicRange);
				IOLockUnlock(fTelemetryLock);
			}
		}
		if (sawAny) publishAttrTelemetry();
	}
	if (fHdrAdvGate && sawAny) {
		if (fDpmsLock) IOLockLock(fDpmsLock);
		if (sawHdr10) {
			fHdrRequested = true;
		} else if (!fHdrMetaValid) {
			fHdrRequested = false;
		}
		syncHdr10SignalingLocked(nullptr, fCurrentDepth);
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
	}
	return super::setDetailedTimings(array);
}

IOReturn AMDGarnetPrimaryFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                                    UInt32 dataWidth, void *data) {
	recordGammaTelemetry(channelCount, dataCount, dataWidth, data, /*syncToVBL=*/false);
	return super::setGammaTable(channelCount, dataCount, dataWidth, data);
}

IOReturn AMDGarnetPrimaryFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                                    UInt32 dataWidth, void *data, bool syncToVBL) {
	recordGammaTelemetry(channelCount, dataCount, dataWidth, data, syncToVBL);
	return super::setGammaTable(channelCount, dataCount, dataWidth, data, syncToVBL);
}

IOItemCount AMDGarnetPrimaryFramebuffer::getConnectionCount() {
	return 1;
}

IOReturn AMDGarnetPrimaryFramebuffer::setAttributeForConnection(IOIndex connectIndex,
                                                            IOSelect attribute,
                                                            uintptr_t value) {
	if (connectIndex != 0) return kIOReturnBadArgument;
	if (attribute == kConnectionPower) {
		if (fDpmsLock) IOLockLock(fDpmsLock);
		fConnPower = static_cast<uint32_t>(value);
		const bool wantOn = rdna4dpms::should_be_on(fPowerState, fConnPower);
		(void)applyDpmsLocked(wantOn);
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		syncUclkWatchdog();
		scheduleHpdWatchdogIfNeeded();
		return kIOReturnSuccess;
	}
	if (attribute == kIOFBHDRMetaDataAttribute) {
		recordAttrTelemetry('s', attribute, value);
		if (!fHdrAdvGate) return super::setAttributeForConnection(connectIndex, attribute, value);
		if (value != 0u) return kIOReturnUnsupported;
		if (fDpmsLock) IOLockLock(fDpmsLock);
		fHdrMetaValid = false;
		fHdrRequested = false;
		bzero(fHdrMetaV1Raw, sizeof(fHdrMetaV1Raw));
		syncHdr10SignalingLocked(nullptr, fCurrentDepth);
		if (fDpmsLock) IOLockUnlock(fDpmsLock);
		return kIOReturnSuccess;
	}
	recordAttrTelemetry('s', attribute, value);
	return super::setAttributeForConnection(connectIndex, attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::getAttributeForConnection(IOIndex connectIndex,
                                                            IOSelect attribute,
                                                            uintptr_t *value) {
	if (connectIndex != 0) return kIOReturnBadArgument;
	switch (attribute) {
		case kConnectionFlags:
			// External desktop monitor (leave kIOConnectionBuiltIn clear).
			if (value) *value = 0;
			return kIOReturnSuccess;
		case kConnectionCheckEnable:
			if (value) *value = 1;
			return kIOReturnSuccess;
		case kConnectionEnable:
			if (value) *value = 1;
			return kIOReturnSuccess;
		case kConnectionSyncEnable:
			if (value) *value = 0xff;
			return kIOReturnSuccess;
		case kConnectionPower:
			if (value) *value = fConnPower;
			return kIOReturnSuccess;
		case kConnectionSupportsHLDDCSense:
			return hasDDCConnect(connectIndex) ? kIOReturnSuccess : kIOReturnUnsupported;
		case kConnectionSupportsAppleSense:
		case kConnectionSupportsLLDDCSense:
			return kIOReturnUnsupported;
		default:
			recordAttrTelemetry('g', attribute, 0u);
			return super::getAttributeForConnection(connectIndex, attribute, value);
	}
}

bool AMDGarnetPrimaryFramebuffer::hasDDCConnect(IOIndex connectIndex) {
	if (connectIndex != 0) return false;
	if (fEdidLen < rdna4edidmodes::BlockSize && fPci) {
		GarnetDriver *driver = retain_driver();
		if (readLiveHardwareEdid(fPci, driver)) {
			if (OSData *edidProp = OSData::withBytes(fEdid, static_cast<unsigned int>(fEdidLen))) {
				setProperty("DDC,EDID", edidProp);
				edidProp->release();
			}
			if (driver && (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u)) {
				queryClockCaps(fPci, driver);
			}
			if (fModeTable.consoleWidth > 0u && fModeTable.consoleHeight > 0u) {
				rebuildModeTable(fModeTable.consoleWidth, fModeTable.consoleHeight, fModeTable.consoleRowBytes);
				fCurrentMode = static_cast<IODisplayModeID>(fModeTable.activeModeId);
			}
		}
		if (driver) driver->release();
	}
	return fEdidLen >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(fEdid);
}

IOReturn AMDGarnetPrimaryFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                              IOSelect blockType, IOOptionBits,
                                              UInt8 *data, IOByteCount *length) {
	if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID) return kIOReturnUnsupported;
	if (!data || !length || *length < rdna4edidmodes::BlockSize) return kIOReturnBadArgument;
	uint8_t block[rdna4edidmodes::BlockSize] {};
	if (!rdna4fbprimary::sliceDdcBlock(fEdid, fEdidLen, blockNumber, block)) {
		return kIOReturnNotFound;
	}
	memcpy(data, block, sizeof(block));
	*length = sizeof(block);
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::registerForInterruptType(IOSelect interruptType,
                                                            IOFBInterruptProc proc,
                                                            OSObject *target,
                                                            void *ref,
                                                            void **interruptRef) {
	if (interruptType != kIOFBVBLInterruptType) return kIOReturnUnsupported;
	if (!proc || !interruptRef) return kIOReturnBadArgument;
	if (!ensureVblTimer()) return kIOReturnNoMemory;

	if (fVblLock) IOLockLock(fVblLock);
	fVblEnabled = false;
	fVblProc = proc;
	fVblTarget = target;
	fVblRef = ref;
	if (fVblLock) IOLockUnlock(fVblLock);

	*interruptRef = &fVblProc;
	return setInterruptState(*interruptRef, kEnabledInterruptState);
}

IOReturn AMDGarnetPrimaryFramebuffer::unregisterInterrupt(void *interruptRef) {
	if (interruptRef != &fVblProc) return kIOReturnBadArgument;

	if (fVblLock) IOLockLock(fVblLock);
	fVblEnabled = false;
	__atomic_store_n(&fVblHwArmed, false, __ATOMIC_RELEASE);
	fVblProc = nullptr;
	fVblTarget = nullptr;
	fVblRef = nullptr;
	if (fVblLock) IOLockUnlock(fVblLock);

	syncHardwareVbl(false);
	vblDispatchDrain();
	if (fVblTimer) {
		fVblTimer->disable();
		fVblTimer->cancelTimeout();
	}
	return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setInterruptState(void *interruptRef, UInt32 state) {
	if (interruptRef != &fVblProc) return kIOReturnBadArgument;
	const bool want = (state != 0u);

	if (fVblLock) IOLockLock(fVblLock);
	const bool registered = (fVblProc != nullptr) && !fStopping;
	if (registered) fVblEnabled = want;
	if (fVblLock) IOLockUnlock(fVblLock);

	if (!registered) return want ? kIOReturnNotReady : kIOReturnSuccess;

	if (want) {
		if (!ensureVblTimer()) return kIOReturnNoMemory;
		// Keep hardware VUPDATE_NO_LOCK armed across WindowServer's frequent setInterruptState(1/0)
		// toggles so we never churn DCN MMIO or contend with ihEntry() on rdna4_display_txn.
		if (!vblHwActive()) syncHardwareVbl(true);
		fVblTimer->enable();
		fVblTimer->setTimeoutUS(vblInitialTimeoutUs());
	} else {
		if (fVblTimer) {
			fVblTimer->disable();
			fVblTimer->cancelTimeout();
		}
	}
	return kIOReturnSuccess;
}

void AMDGarnetPrimaryFramebuffer::disableCursorLocked(GarnetDriver *driver) {
	const bool wasVisible = fCursorVisible;
	fCursorVisible = false;
	if (wasVisible && fPci) {
		MmioAccess mmio {};
		if (acquire_mmio(fPci, driver, &mmio)) {
			const rdna4cursor::CursorHw hw { &mmio, cursor_rd_seg2, cursor_wr_seg2 };
			(void)rdna4cursor::disable_cursor_plane(hw, fCursorPipe);
			release_mmio(mmio);
		}
	}
}

void AMDGarnetPrimaryFramebuffer::reprogramCursorAfterModesetLocked(GarnetDriver *driver) {
	if (!fCursorLock) return;
	IOLockLock(fCursorLock);
	if (fCursorHwAvailable && !fCursorDpmsSuspended && fCursorVisible && fCursorW > 0u && fCursorH > 0u) {
		MmioAccess mCur {};
		if (acquire_mmio(fPci, driver, &mCur)) {
			const rdna4cursor::CursorHw chw { &mCur, cursor_rd_seg2, cursor_wr_seg2 };
			const rdna4cursor::CursorPlaneConfig cfg {
				fCursorPipe, fCursorMcAddr, fCursorW, fCursorH,
				fCursorX, fCursorY, fCursorHotX, fCursorHotY,
				currentPixelClockKhz(), true,
			};
			if (rdna4cursor::program_cursor_plane(chw, cfg)) {
				fCursorNeedsProgram = false;
			}
			release_mmio(mCur);
		}
	}
	IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::teardownCursorSlot() {
	IOMemoryMap *map = nullptr;
	IODeviceMemory *mem = nullptr;
	uint32_t *staging = nullptr;
	if (fCursorLock) IOLockLock(fCursorLock);
	map = fCursorMap;
	mem = fCursorMem;
	staging = fCursorStaging;
	fCursorMap = nullptr;
	fCursorMem = nullptr;
	fCursorStaging = nullptr;
	fCursorVram = nullptr;
	fCursorMcAddr = 0u;
	fCursorHwAvailable = false;
	fCursorVisible = false;
	if (fCursorLock) IOLockUnlock(fCursorLock);
	if (map) map->release();
	if (mem) mem->release();
	if (staging) IOFree(staging, rdna4cursor::kCursorSlotBytes);
}

void AMDGarnetPrimaryFramebuffer::initCursorSlot(GarnetDriver *driver) {
	if (fCursorHwAvailable || fStopping || !fPci || !fCursorLock) return;
	uint32_t hwCursorArg = 1u;
	if (PE_parse_boot_argn("garnet-hwcursor", &hwCursorArg, sizeof(hwCursorArg)) && hwCursorArg == 0u) {
		RDNA4LOG("primaryfb: hwcursor disabled by boot-arg garnet-hwcursor=0");
		return;
	}

	const uint32_t pipe = fActiveOutput.found ? fActiveOutput.otg : 0u;
	if (pipe >= rdna4cursor::kCursorMaxPipes) return;

	MmioAccess mmio {};
	if (!acquire_mmio(fPci, driver, &mmio)) return;
	const uint32_t lo =
	    mmio_rd_seg(&mmio, 2u, rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpPrimaryAddr));
	const uint32_t hi =
	    mmio_rd_seg(&mmio, 2u, rdna4cursor::hubp_reg(pipe, rdna4cursor::kSeg2HubpPrimaryAddrHigh));
	release_mmio(mmio);

	if (lo == 0xffffffffu || hi == 0xffffffffu) return;
	const uint64_t primaryMc = (static_cast<uint64_t>(hi & 0xffffu) << 32) | lo;
	if (!primaryMc) return;

	uint64_t cursorApertureLimit = fBar0Size;
	if (driver) {
		rdna4peer::Snapshot snap {};
		if (driver->snapshotDisplayState(&snap) && snap.state == rdna4peer::kStateReady) {
			if (snap.bar0Phys != fBar0Phys) return;
			if (snap.vramLimit != 0u && snap.vramLimit < cursorApertureLimit) {
				cursorApertureLimit = snap.vramLimit;
			}
		}
	}

	rdna4cursor::CursorSlotPlan plan {};
	if (!rdna4cursor::plan_cursor_slot(fBar0Phys, cursorApertureLimit, fConsolePhys, fConsoleLen,
	                                    primaryMc, &plan)) {
		return;
	}

	uint32_t *staging = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
	if (!staging) return;
	bzero(staging, rdna4cursor::kCursorSlotBytes);

	IODeviceMemory *mem = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(plan.physAddr),
	                                                rdna4cursor::kCursorSlotBytes);
	if (!mem) {
		IOFree(staging, rdna4cursor::kCursorSlotBytes);
		return;
	}
	IOMemoryMap *map = mem->map();
	if (!map || !map->getVirtualAddress() || map->getLength() < rdna4cursor::kCursorSlotBytes) {
		if (map) map->release();
		mem->release();
		IOFree(staging, rdna4cursor::kCursorSlotBytes);
		return;
	}

	uint32_t *vram = reinterpret_cast<uint32_t *>(map->getVirtualAddress());
	bzero(vram, rdna4cursor::kCursorSlotBytes);

	bool published = false;
	IOLockLock(fCursorLock);
	if (!fCursorHwAvailable && !fStopping) {
		fCursorStaging = staging;
		fCursorMem = mem;
		fCursorMap = map;
		fCursorVram = vram;
		fCursorMcAddr = plan.mcAddr;
		fCursorPipe = pipe;
		fCursorHwAvailable = true;
		published = true;
	}
	IOLockUnlock(fCursorLock);
	if (!published) {
		map->release();
		mem->release();
		IOFree(staging, rdna4cursor::kCursorSlotBytes);
		return;
	}

	RDNA4LOG("primaryfb: hwcursor slot pipe=%u phys=%#llx mc=%#llx size=%u",
	         pipe, static_cast<unsigned long long>(plan.physAddr),
	         static_cast<unsigned long long>(plan.mcAddr), plan.sizeBytes);
}

uint32_t AMDGarnetPrimaryFramebuffer::currentPixelClockKhz() const {
	rdna4fbprimary::TimingSpec ts {};
	if (rdna4fbprimary::timingSpecForMode(fModeTable, fCurrentMode, &ts) &&
	    ts.pixelClockHz >= 1000ull) {
		return static_cast<uint32_t>(ts.pixelClockHz / 1000ull);
	}
	return 0u;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorImage(void *cursorImage) {
	if (!fCursorHwAvailable || fStopping || !fCursorLock) return kIOReturnUnsupported;
	GarnetDriver *driver = retain_driver();
	IOLockLock(fCursorLock);
	if (!fCursorHwAvailable || fStopping || !fCursorVram || !fCursorStaging) {
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnUnsupported;
	}

	if (!cursorImage) {
		disableCursorLocked(driver);
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnUnsupported;
	}

	bzero(fCursorStaging, rdna4cursor::kCursorSlotBytes);
	IOHardwareCursorDescriptor desc {};
	desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
	desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
	desc.height = rdna4cursor::kCursorMaxDim;
	desc.width = rdna4cursor::kCursorMaxDim;
	desc.bitDepth = kIO32ARGBPixelFormat;

	IOHardwareCursorInfo info {};
	info.majorVersion = kHardwareCursorInfoMajorVersion;
	info.minorVersion = kHardwareCursorInfoMinorVersion;
	info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStaging);

	const bool converted = convertCursorImage(cursorImage, &desc, &info);
	if (!converted || info.cursorWidth == 0u || info.cursorHeight == 0u ||
	    info.cursorWidth > rdna4cursor::kCursorMaxDim ||
	    info.cursorHeight > rdna4cursor::kCursorMaxDim) {
		disableCursorLocked(driver);
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnUnsupported;
	}

	rdna4cursor::pack_cursor_surface(fCursorStaging, info.cursorWidth, info.cursorHeight,
	                                 fCursorVram);
	__sync_synchronize();

	fCursorW = info.cursorWidth;
	fCursorH = info.cursorHeight;
	fCursorHotX = info.cursorHotSpotX;
	fCursorHotY = info.cursorHotSpotY;
	fCursorNeedsProgram = true;

	bool ok = true;
	if (fCursorVisible && !fCursorDpmsSuspended && fPci) {
		MmioAccess mmio {};
		ok = acquire_mmio(fPci, driver, &mmio);
		if (ok) {
			const rdna4cursor::CursorHw hw { &mmio, cursor_rd_seg2, cursor_wr_seg2 };
			const rdna4cursor::CursorPlaneConfig cfg {
				fCursorPipe,
				fCursorMcAddr,
				fCursorW,
				fCursorH,
				fCursorX,
				fCursorY,
				fCursorHotX,
				fCursorHotY,
				currentPixelClockKhz(),
				true,
			};
			ok = rdna4cursor::program_cursor_plane(hw, cfg);
			if (ok) fCursorNeedsProgram = false;
			release_mmio(mmio);
		}
	}

	const bool curVis = fCursorVisible && !fCursorDpmsSuspended;
	const uint32_t curW = fCursorW;
	const uint32_t curH = fCursorH;
	IOLockUnlock(fCursorLock);
	checkSubvpCursorEligibility(driver, curVis, curW, curH);
	if (driver) driver->release();
	return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
	if (!fCursorHwAvailable || fStopping || !fCursorLock) return kIOReturnUnsupported;
	GarnetDriver *driver = retain_driver();
	IOLockLock(fCursorLock);
	if (!fCursorHwAvailable || fStopping) {
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnUnsupported;
	}

	const bool visibilityChanged = (visible != fCursorVisible);
	fCursorX = x;
	fCursorY = y;
	if (fCursorDpmsSuspended) {
		fDpmsSavedCursorVisible = visible;
		fCursorNeedsProgram = true;
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnSuccess;
	}
	fCursorVisible = visible;

	if (fCursorW == 0u || fCursorH == 0u) {
		IOLockUnlock(fCursorLock);
		if (driver) driver->release();
		return kIOReturnSuccess;
	}

	MmioAccess mmio {};
	bool ok = fPci && acquire_mmio(fPci, driver, &mmio);
	if (ok) {
		const rdna4cursor::CursorHw hw { &mmio, cursor_rd_seg2, cursor_wr_seg2 };
		const rdna4cursor::CursorPlaneConfig cfg {
			fCursorPipe,
			fCursorMcAddr,
			fCursorW,
			fCursorH,
			fCursorX,
			fCursorY,
			fCursorHotX,
			fCursorHotY,
			currentPixelClockKhz(),
			fCursorVisible,
		};
		if (fCursorNeedsProgram) {
			ok = rdna4cursor::program_cursor_plane(hw, cfg);
			if (ok) fCursorNeedsProgram = false;
		} else {
			ok = rdna4cursor::move_cursor_plane(hw, cfg, visibilityChanged);
		}
		release_mmio(mmio);
	}

	const bool curVis = fCursorVisible && !fCursorDpmsSuspended;
	const uint32_t curW = fCursorW;
	const uint32_t curH = fCursorH;
	IOLockUnlock(fCursorLock);
	checkSubvpCursorEligibility(driver, curVis, curW, curH);
	if (driver) driver->release();
	return ok ? kIOReturnSuccess : kIOReturnError;
}

void AMDGarnetPrimaryFramebuffer::drainSystemTransitions() {
	if (!fDpmsLock) return;
	IOLockLock(fDpmsLock);
	disarmFams2ForSystemTransitionLocked();
	IOLockUnlock(fDpmsLock);
}

void AMDGarnetPrimaryFramebuffer::onSystemWake(GarnetDriver *driver) {
	if (!fDpmsLock) return;
	IOLockLock(fDpmsLock);
	if (fStopping || system_display_transitions_blocked()) {
		IOLockUnlock(fDpmsLock);
		return;
	}
	__atomic_store_n(&fSystemSleeping, false, __ATOMIC_RELEASE);
	if (fHpdLock) {
		IOLockLock(fHpdLock);
		(void)fHpdState.setSystemSleeping(false, hpdNowMs());
		IOLockUnlock(fHpdLock);
	}
	bool wakeNeedsLinkRecover = false;
	// S3 resume may reset DCHUBBUB_DET0_CTRL back to UEFI's 192 KiB default; re-verify DET0 & UCLK.
	fDet0Expanded = false;
	resetFams2AfterWakeLocked();
	++fUclkWatchGeneration;
	fUclkWatchNeedsArm = false;
	if (fUclkFloor == UclkFloor::Pinned) fUclkFloor = UclkFloor::MayBeLowered;
	if (__atomic_load_n(&fDpmsOff, __ATOMIC_ACQUIRE) &&
	    rdna4dpms::should_be_on(fPowerState, fConnPower)) {
		if (!applyDpmsLocked(true, driver, /*systemWake=*/true)) {
			if (fDpmsLock) IOLockUnlock(fDpmsLock);
			return;
		}
	} else {
		if (!pinUclkForModesetLocked(driver, /*systemWake=*/true)) {
			if (fDpmsLock) IOLockUnlock(fDpmsLock);
			return;
		}
		if (fPci && fActiveOutput.found && fActiveOutput.isDp && fActiveOutput.auxValid &&
		    fActiveOutput.aux < rdna4ddcpad::kMaxDdcLines) {
			MmioAccess mmio {};
			if (acquire_mmio(fPci, driver, &mmio)) {
				const rdna4ddcpad::DdcPadHw padHw { &mmio, cursor_rd_seg2, cursor_wr_seg2, ddcpad_sleep_ms };
				if (rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(fActiveOutput.aux), false)) {
					RDNA4LOG("primaryfb: wake restored DP AUX%u pads to AUX mode", fActiveOutput.aux);
				}
				if (fHpdRecoverAllowed && fActiveOutput.hpd < rdna4hpd::kMaxHpdPins &&
				    fActiveOutput.dig < rdna4hpd::kMaxDigInsts) {
					const uint32_t hs = mmio_rd_seg(&mmio, 2u, rdna4hpd::hpd_status_reg(fActiveOutput.hpd));
					const uint32_t fifo = mmio_rd_seg(&mmio, 2u, rdna4hpd::dig_fifo_ctrl0_reg(fActiveOutput.dig));
					const uint32_t vid = mmio_rd_seg(&mmio, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + fActiveOutput.dig * rdna4hpd::kSeg2DigStride);
					if (rdna4hpd::hpd_sense_connected(hs) &&
					    (rdna4hpd::dig_fifo_has_error(fifo) || vid == 0xffffffffu || (vid & 0x00010001u) != 0x00010001u)) {
						wakeNeedsLinkRecover = true;
					}
				}
				release_mmio(mmio);
			}
		}
		if (fCursorLock) {
			IOLockLock(fCursorLock);
			if (fCursorHwAvailable) fCursorNeedsProgram = true;
			IOLockUnlock(fCursorLock);
		}
	}
	optimizeDet0AndUclkLocked(driver);
	syncHardwareHpd(true, driver);
	if (fDpmsLock) IOLockUnlock(fDpmsLock);
	syncUclkWatchdog();

	if (wakeNeedsLinkRecover && fHpdLock && !fStopping) {
		IOLockLock(fHpdLock);
		const rdna4hpd::Action act = fHpdState.onLinkFaultDetected(true, hpdNowMs());
		IOTimerEventSource *timer = (act.cancelTimer || act.scheduleTimerMs > 0u) ? fHpdTimer : nullptr;
		if (timer) timer->retain();
		IOLockUnlock(fHpdLock);
		applyHpdTimerAction(act, timer);
	}
	scheduleHpdWatchdogIfNeeded();
}
