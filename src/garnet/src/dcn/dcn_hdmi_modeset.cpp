// dcn_hdmi_modeset.cpp: Kernel glue for DCN 4.01 HDMI 2.0 TMDS & HDMI 2.1 FRL
// runtime refresh-rate switching, DC_I2C SCDC read/write, DMUB clock/PHY setup,
// VPG CTA-861 AVI/HDR10 InfoFrame updates, and atomic rollback.
#include "dcn_hdmi_modeset.h"
#include "dcn_internal.hpp"

namespace rdna4dcn {
namespace {

volatile uint32_t gHdmiFrlLatch = rdna4hdmi::kLatchUnset;

struct HdmiKernelCookie {
	const char *tag;
};

uint32_t hdmi_rd_seg(void *, uint32_t segIdx, uint32_t off) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev || segIdx >= DCN41_NUM_SEGS) {
		return 0xFFFFFFFFu;
	}
	if (segIdx == 2u && off == rdna4hdmi::kSeg2OdmMemPwrCtrl2Hazard) {
		return 0xFFFFFFFFu;
	}
	const uint32_t absAddr = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absAddr == DCN41_BAD_OFFSET) return 0xFFFFFFFFu;
	return dcn_rreg(&gDcn, absAddr);
}

bool hdmi_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
	const auto *c = static_cast<const HdmiKernelCookie *>(cookie);
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev || segIdx >= DCN41_NUM_SEGS) {
		return false;
	}
	if (segIdx == 2u && off == rdna4hdmi::kSeg2OdmMemPwrCtrl2Hazard) {
		return false;
	}
	if (!dcn_display_txn_ok("hdmi modeset register write")) return false;
	const uint32_t absAddr = dcn41_abs(&gDcn.d, off, segIdx);
	if (absAddr == DCN41_BAD_OFFSET) return false;
	const char *tag = (c && c->tag) ? c->tag : "hdmi-modeset";
	if (!dcn41_allow_write(&gDcn.allow, absAddr, val, tag)) {
		RDNA4LOG("hdmi-modeset: REFUSED write seg%u+%#x (abs %#010x) = %#010x", segIdx, off, absAddr, val);
		return false;
	}
	amdgpu::WREG32(*gDcn.dev, absAddr, val);
	return true;
}

uint64_t hdmi_now_us(void *) {
	return now_ns() / 1000ULL;
}

void hdmi_delay_us(void *, uint32_t us) {
	dcn_udelay(nullptr, us);
}

bool hdmi_dmub_submit(void *, const uint32_t cmdDwords[16]) {
	return dmubSubmitRaw(nullptr, cmdDwords);
}

struct HdmiI2cEnv {
	bool refusedFlag { false };
	uint32_t rd(uint32_t baseIdx, uint32_t off) {
		const uint32_t a = dcn41_abs_rd(&gDcn.d, off, baseIdx);
		return a == DCN41_BAD_OFFSET ? 0xFFFFFFFFu : dcn_rreg(&gDcn, a);
	}
	void wr2(uint32_t off, uint32_t v) {
		if (!dcn_display_txn_ok("hdmi scdc i2c write")) { refusedFlag = true; return; }
		const uint32_t a = dcn41_abs(&gDcn.d, off, 2u);
		if (a == DCN41_BAD_OFFSET || !dcn41_allow_write(&gDcn.allow, a, v, "hdmi-scdc")) {
			refusedFlag = true;
			return;
		}
		amdgpu::WREG32(*gDcn.dev, a, v);
	}
	bool refused() const { return refusedFlag; }
	void delay_us(uint32_t us) { dcn_udelay(nullptr, us); }
};

bool hdmi_scdc_read(void *, uint32_t ddcLine, uint8_t regOff, uint8_t *dst, uint32_t len) {
	if (!dst || len == 0u || len > RDNA4DR_SCDC_LEN_MAX) return false;
	HdmiI2cEnv env {};
	const rdna4dr::DdcResult r = rdna4dr::scdc_read(env, ddcLine, regOff, len);
	if (r.status != RDNA4DR_OK) return false;
	for (uint32_t i = 0u; i < len; ++i) dst[i] = r.data[i];
	return true;
}

// Single-transaction DC_I2C write to SCDC slave 0x54 (1-byte offset + up to 4 payload bytes),
// following the exact dispread_flow.h arbitration, wake, speed, poll, and release sequence.
bool hdmi_scdc_write(void *, uint32_t ddcLine, uint8_t regOff, const uint8_t *src, uint32_t len) {
	if (!src || len == 0u || len > 4u || !rdna4dr_ddc_line_ok(ddcLine)) return false;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) return false;

	HdmiI2cEnv env {};
	const uint32_t rSetup = RDNA4DR_I2C_DDC1_SETUP + 2u * ddcLine;
	const uint32_t rSpeed = RDNA4DR_I2C_DDC1_SPEED + 2u * ddcLine;

	uint32_t arb = env.rd(2u, RDNA4DR_I2C_ARBITRATION);
	if (rdna4dr_arb_entry(arb) != 0u) return false;

	// Wake engine & DIO I2C SRAM before acquiring (matches dispread_flow.h).
	env.wr2(RDNA4DR_I2C_CONTROL, 0u);
	const uint32_t memPwr = env.rd(2u, RDNA4DR_DIO_MEM_PWR_CTRL);
	if (memPwr != 0xFFFFFFFFu && (memPwr & 1u) != 0u) {
		env.wr2(RDNA4DR_DIO_MEM_PWR_CTRL, memPwr & ~1u);
		for (int i = 0; i < 10 && (env.rd(2u, RDNA4DR_DIO_MEM_PWR_STATUS) & 1u) != 0u; ++i) {
			env.delay_us(1u);
		}
	}
	env.wr2(rSetup, env.rd(2u, rSetup) | RDNA4DR_SETUP_CLK_EN);
	if (env.refused()) return false;

	arb = env.rd(2u, RDNA4DR_I2C_ARBITRATION);
	if (rdna4dr_arb_entry(arb) != 0u) return false;
	env.wr2(RDNA4DR_I2C_ARBITRATION, arb | RDNA4DR_ARB_SW_USE_REQ);
	arb = env.rd(2u, RDNA4DR_I2C_ARBITRATION);
	if (!rdna4dr_arb_granted(arb)) {
		env.wr2(RDNA4DR_I2C_ARBITRATION, env.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
		return false;
	}

	bool ok = false;
	do {
		env.wr2(rSetup, RDNA4DR_SETUP_VALUE);
		env.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SW_STATUS_RESET | (ddcLine << RDNA4DR_CTL_DDC_SELECT_SHIFT));
		env.wr2(RDNA4DR_I2C_ARBITRATION,
		        (env.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_USE_REQ) & ~RDNA4DR_ARB_NO_QUEUED_SW_GO);

		const uint32_t mtb = env.rd(1u, RDNA4DR_MICROSECOND_TIME_BASE_DIV);
		const uint32_t refBase = mtb & 0x7Fu;
		uint32_t xtalDiv = (mtb >> 8) & 0x7Fu;
		if (mtb != 0xFFFFFFFFu && refBase != 0u) {
			if (xtalDiv == 0u) xtalDiv = 2u;
			const uint32_t prescale = (refBase * 1000u / xtalDiv) / 100u;
			env.wr2(rSpeed, (prescale << 16) | (2u << 8) | 2u);
		}

		// Transaction 0: write SCDC slave 0x54 (0xA8), regOff, and payload bytes.
		const uint32_t writeCount = 1u + len;
		const uint32_t tx0 = RDNA4DR_TXN_STOP_ON_NACK | RDNA4DR_TXN_START | RDNA4DR_TXN_STOP |
		                     ((writeCount & 0xFFu) << RDNA4DR_TXN_COUNT_SHIFT);
		env.wr2(RDNA4DR_I2C_TRANSACTION0, tx0);
		env.wr2(RDNA4DR_I2C_DATA, RDNA4DR_DATA_INDEX_WRITE | (0xA8u << RDNA4DR_DATA_SHIFT));
		env.wr2(RDNA4DR_I2C_DATA, (static_cast<uint32_t>(regOff) << RDNA4DR_DATA_SHIFT));
		for (uint32_t i = 0u; i < len; ++i) {
			env.wr2(RDNA4DR_I2C_DATA, (static_cast<uint32_t>(src[i]) << RDNA4DR_DATA_SHIFT));
		}
		if (env.refused()) break;

		const uint32_t ctl = (ddcLine << RDNA4DR_CTL_DDC_SELECT_SHIFT);
		env.wr2(RDNA4DR_I2C_CONTROL, ctl);
		env.wr2(RDNA4DR_I2C_CONTROL, ctl | RDNA4DR_CTL_GO);
		if (env.refused()) break;

		for (uint32_t poll = 0u; poll < RDNA4DR_DDC_POLL_PER_TXN; ++poll) {
			const uint32_t sw = env.rd(2u, RDNA4DR_I2C_SW_STATUS);
			const int vd = rdna4dr_sw_status_verdict(sw);
			if (vd == 0) {
				ok = true;
				break;
			}
			if (vd > 0) break;
			env.delay_us(RDNA4DR_DDC_POLL_STEP_US);
		}
	} while (false);

	env.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SOFT_RESET | RDNA4DR_CTL_SW_STATUS_RESET);
	env.wr2(rSetup, 0u);
	env.wr2(RDNA4DR_I2C_ARBITRATION, env.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
	return ok && !env.refused();
}

} // namespace

bool hdmiFrlLatchedOn() {
	uint32_t l = __atomic_load_n(&gHdmiFrlLatch, __ATOMIC_ACQUIRE);
	if (l == rdna4hdmi::kLatchUnset) {
		uint32_t v = 0u;
		const bool present = PE_parse_boot_argn("garnet-hdmi-frl", &v, sizeof(v));
		uint32_t unset = rdna4hdmi::kLatchUnset;
		__atomic_compare_exchange_n(&gHdmiFrlLatch, &unset,
		                            rdna4hdmi::hdmi_frl_latch_value(present, v),
		                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		l = __atomic_load_n(&gHdmiFrlLatch, __ATOMIC_ACQUIRE);
		if (rdna4hdmi::hdmi_frl_latch_is_on(l)) {
			RDNA4LOG("hdmi-modeset: boot-arg garnet-hdmi-frl=1: HDMI 2.1 FRL modeset is ENABLED for this boot");
		}
	}
	return rdna4hdmi::hdmi_frl_latch_is_on(l);
}

rdna4hdmi::HdmiModePlan planHdmiRuntimeMode(const rdna4edidmodes::DetailedTiming &target,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            const rdna4hdmiauto::ScdcProbe &scdc,
                                            uint8_t bpc,
                                            bool hdr10,
                                            uint16_t dscBppX16) {
	return rdna4hdmi::plan_hdmi_mode(target, caps, scdc, bpc, hdr10, hdmiFrlLatchedOn(), dscBppX16);
}

rdna4hdmi::HdmiSwitchResult switchHdmiRefreshRate(GarnetDriver *owner,
                                                  const rdna4hdmi::HdmiRoute &route,
                                                  const rdna4edidmodes::DetailedTiming &target,
                                                  const rdna4hdmi::HdmiModePlan &plan,
                                                  const rdna4hdmi::HdmiPriorLink &prior,
                                                  const rdna4hdmi::AviInfoParams &avi,
                                                  const rdna4modeset::HdrMeta *hdrMeta) {
	rdna4hdmi::HdmiSwitchResult res {};
	if (!owner || plan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
		res.status = rdna4hdmi::HdmiSwitchStatus::InvalidArgs;
		return res;
	}
	if (plan.transport == rdna4hdmi::HdmiTransport::HdmiFrl && !hdmiFrlLatchedOn()) {
		RDNA4LOG("hdmi-modeset: refused HDMI 2.1 FRL switch on OTG%u DIG%u (garnet-hdmi-frl != 1)",
		         route.otg, route.dig);
		res.status = rdna4hdmi::HdmiSwitchStatus::FrlTrainFailed;
		return res;
	}
	if (bind(owner) != 0u) {
		res.status = rdna4hdmi::HdmiSwitchStatus::SnapshotFailed;
		return res;
	}

	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		res.status = rdna4hdmi::HdmiSwitchStatus::SnapshotFailed;
		return res;
	}

	HdmiKernelCookie cookie { "hdmi-modeset" };
	rdna4hdmi::HdmiHw hw {};
	hw.cookie = &cookie;
	hw.rdSeg = hdmi_rd_seg;
	hw.wrSeg = hdmi_wr_seg;
	hw.nowUs = hdmi_now_us;
	hw.delayUs = hdmi_delay_us;
	hw.dmubSubmit = hdmi_dmub_submit;
	hw.scdcRead = hdmi_scdc_read;
	hw.scdcWrite = hdmi_scdc_write;
	// HPO FRL PHY programming stays null until live hardware FRL PHY validation;
	// train_hdmi_frl_link fails closed and rolls back cleanly if invoked without a PHY backend.
	hw.frlPhyOp = nullptr;

	res = rdna4hdmi::switch_hdmi_mode(hw, route, target, plan, prior, avi, hdrMeta, true);
	RDNA4LOG("hdmi-modeset: OTG%u DIG%u %ux%u@%ukHz %ubpc %s -> status=%u rolledBack=%u measured=%umHz",
	         route.otg, route.dig, target.width, target.height, plan.pixelClockKhz, plan.bpc,
	         (plan.transport == rdna4hdmi::HdmiTransport::HdmiFrl) ? rdna4hdmi::frl_rate_name(plan.frlRate) : "TMDS",
	         static_cast<uint32_t>(res.status), res.rolledBack ? 1u : 0u, res.measuredMilliHz);
	return res;
}

uint32_t readSeg(uint32_t segIdx, uint32_t off) {
	return hdmi_rd_seg(nullptr, segIdx, off);
}

bool writeSegAllowlisted(uint32_t segIdx, uint32_t off, uint32_t val, const char *tag) {
	HdmiKernelCookie cookie { tag ? tag : "primaryfb" };
	return hdmi_wr_seg(&cookie, segIdx, off, val);
}

bool writeAzaliaSeg2(uint32_t seg2Off, uint32_t val) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) return false;
	if (seg2Off < 0x0386u) return false;
	const uint32_t rel = seg2Off - 0x0386u;
	if ((rel / 6u) >= 6u || (rel % 6u) >= 2u) return false;
	if (!dcn_display_txn_ok("azalia endpoint write")) return false;
	const uint32_t absAddr = dcn41_abs(&gDcn.d, seg2Off, 2u);
	if (absAddr == DCN41_BAD_OFFSET) return false;
	amdgpu::WREG32(*gDcn.dev, absAddr, val);
	return true;
}

bool dmubSubmitRaw(GarnetDriver *owner, const uint32_t cmdDwords[16]) {
	static volatile uint32_t gRawDmubBusy = 0u;
	if (!cmdDwords) return false;
	if (owner && !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		if (bind(owner) != 0u) return false;
	}
	if (dcn_dal_dmub_active()) {
		struct dcn41_dmub_cmd cmd {};
		cmd.header = cmdDwords[0];
		memcpy(cmd.payload, &cmdDwords[1], 60u);
		return dcn_dal_dmub_submit_batch(&cmd, 1u, 200000u) == DCN41_OK;
	}
	// Fallback to live VBIOS DMCUB inbox1 ring in REGION4 VRAM when DAL DMUB is not active.
	if (gLr.state != RDNA4LR_READY || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
		return false;
	}
	if (__atomic_exchange_n(&gRawDmubBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return false;

	bool ok = false;
	struct dcn41_dmub_state st {};
	if (dcn41_dmub_probe(&gLr.d, &st) == DCN41_OK &&
	    st.enabled && !st.soft_reset && st.inbox1_size >= 64u && (st.inbox1_size % 64u) == 0u &&
	    st.ring_addr >= st.fb_base_mc) {
		const uint64_t ringOff = st.ring_addr - st.fb_base_mc;
		const uint32_t wptr = st.inbox1_wptr % st.inbox1_size;
		const uint32_t newWptr = (wptr + 64u) % st.inbox1_size;
		const uint64_t slotOff = ringOff + static_cast<uint64_t>(wptr);
		if (gDcn.dev->vramSizeBytes >= 64ull && slotOff <= gDcn.dev->vramSizeBytes - 64ull &&
		    rdna4_vram_write_mm(slotOff, cmdDwords, 16u)) {
			const uint32_t wptrReg = dcn41_abs(&gDcn.d, RDNA4DM_REG_INBOX1_WPTR, RDNA4DM_REG_BASE_IDX);
			const uint32_t rptrReg = dcn41_abs_rd(&gLr.d, RDNA4DM_REG_INBOX1_RPTR, RDNA4DM_REG_BASE_IDX);
			if (wptrReg != DCN41_BAD_OFFSET && rptrReg != DCN41_BAD_OFFSET &&
			    dcn_display_txn_ok("dmub raw submit") &&
			    dcn41_allow_write(&gDcn.allow, wptrReg, newWptr, "dmubraw")) {
				amdgpu::WREG32(*gDcn.dev, wptrReg, newWptr);
				for (uint32_t poll = 0u; poll < 2000u; ++poll) {
					const uint32_t curRptr = dcn_rreg(&gDcn, rptrReg);
					if (curRptr == newWptr) {
						ok = true;
						break;
					}
					dcn_udelay(nullptr, 100u);
				}
			}
		}
	}
	__atomic_store_n(&gRawDmubBusy, 0u, __ATOMIC_RELEASE);
	return ok;
}

bool ddcEdidRead(GarnetDriver *owner, uint32_t ddcLine, uint8_t out[256]) {
	if (!owner || !out || !rdna4dr_ddc_line_ok(ddcLine)) return false;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return false;
	return dcn_ddc_edid_read(ddcLine, out) == RDNA4DR_OK;
}

bool scdcProbeLine(GarnetDriver *owner, uint32_t ddcLine, uint8_t *sinkVersionOut) {
	if (!owner || !sinkVersionOut || !rdna4dr_ddc_line_ok(ddcLine)) return false;
	*sinkVersionOut = 0u;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return false;
	return hdmi_scdc_read(nullptr, ddcLine, 0x01u, sinkVersionOut, 1u);
}

} // namespace rdna4dcn
