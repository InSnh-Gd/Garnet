// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_internal.hpp"
#include "GarnetPrimaryFramebuffer.hpp"

namespace rdna4dcn {

// Multi-monitor read-only telemetry instruments (DDC EDID, SCDC, DMUB ring, REGION4, register census).
namespace {

struct DdcCache {
	bool valid { false };
	uint32_t line { 0u };
	uint32_t block { 0u };
	uint32_t status { 0u };
	uint32_t arb { 0u };
	uint32_t arbAfter { 0u };
	uint32_t sw { 0u };
	uint32_t seq { 0u };
	bool released { false };
	uint8_t data[RDNA4DR_EDID_BLOCK] {};
};

struct R4Cache {
	bool valid { false };
	uint32_t status { 0u };
	uint32_t seq { 0u };
	uint32_t off { 0u };
	uint32_t dwords { 0u };
	uint64_t base { 0ULL };
	uint32_t words[RDNA4DR_R4_MAX_DWORDS] {};
};

DdcCache gDdcCache {};
volatile uint32_t gDdcBusy = 0u;
uint32_t gDdcSeqCounter = 0u;

R4Cache gR4 {};
volatile uint32_t gR4Busy = 0u;
uint32_t gR4SeqCounter = 0u;

struct DdcKextEnv {
	bool refusedFlag { false };

	uint32_t rd(uint32_t baseIdx, uint32_t off) {
		const uint32_t a = dcn41_abs_rd(&gDcn.d, off, baseIdx);
		return (a == DCN41_BAD_OFFSET) ? 0xFFFFFFFFu : dcn_rreg(&gDcn, a);
	}

	void wr2(uint32_t off, uint32_t v) {
		if (!dcn_display_txn_ok("ddcread register write")) {
			refusedFlag = true;
			return;
		}
		const uint32_t a = dcn41_abs(&gDcn.d, off, 2u);
		if (a == DCN41_BAD_OFFSET
			|| !dcn41_allow_write(&gDcn.allow, a, v, "ddcread")) {
			refusedFlag = true;
			RDNA4LOG("ddcread: allowlist rejected off=%#x val=%#010x abs=%#010x", off, v, a);
			return;
		}
		amdgpu::WREG32(*gDcn.dev, a, v);
	}

	bool refused() const { return refusedFlag; }
	void delay_us(uint32_t microsecs) { dcn_udelay(nullptr, microsecs); }
};

struct RoKextEnv {
	uint32_t rd(uint32_t baseIdx, uint32_t off) {
		const uint32_t a = dcn41_abs_rd(&gLr.d, off, baseIdx);
		return (a == DCN41_BAD_OFFSET) ? 0xFFFFFFFFu : gLr.d.rreg(gLr.d.cookie, a);
	}
};

struct Bar0Mem {
	amdgpu::DeviceContext *dev;
	uint32_t rd32(uint64_t off) { return amdgpu::RBAR0_32(*dev, off); }
};

struct R4Mem {
	bool rd(uint64_t vramOff, uint32_t *dst, uint32_t n) { return rdna4_vram_read_mm(vramOff, dst, n); }
};

void zero_reply13(uint64_t *reply) {
	for (unsigned idx = 0u; idx < 13u; ++idx) {
		reply[idx] = 0ULL;
	}
}

void format_hex_bytes(char *dst, const uint8_t *src, unsigned byteCount) {
	static const char kNib[] = "0123456789abcdef";
	unsigned pos = 0u;
	for (unsigned idx = 0u; idx < byteCount; ++idx) {
		if (idx > 0u) dst[pos++] = ' ';
		dst[pos++] = kNib[(src[idx] >> 4) & 0xFu];
		dst[pos++] = kNib[src[idx] & 0xFu];
	}
	dst[pos] = '\0';
}

void format_hex_u32s(char *dst, const uint32_t *src, unsigned wordCount) {
	static const char kNib[] = "0123456789abcdef";
	unsigned pos = 0u;
	for (unsigned idx = 0u; idx < wordCount; ++idx) {
		if (idx > 0u) dst[pos++] = ' ';
		for (int shift = 28; shift >= 0; shift -= 4) {
			dst[pos++] = kNib[(src[idx] >> shift) & 0xFu];
		}
	}
	dst[pos] = '\0';
}

uint32_t ddc_reply_error(uint64_t *reply, uint32_t status, uint32_t pageIdx) {
	rdna4dr_ddc_fill(reply, status, pageIdx, 0u, 0u, 0u, 0u, 0u, 0u, 0u, nullptr);
	return status;
}

void log_edid_dump(const uint8_t data[RDNA4DR_EDID_BLOCK]) {
	char lineBuf[64];
	for (unsigned row = 0u; row < 8u; ++row) {
		format_hex_bytes(lineBuf, data + row * 16u, 16u);
		RDNA4LOG("ddcread: %03x: %s", row * 16u, lineBuf);
	}
}

} // namespace

uint32_t dcn_ddc_edid_read_blocks(uint32_t lineIdx, uint8_t *edidOut, size_t maxBlocks,
                                  size_t *outLen, bool *outSegNack) {
	if (outLen) *outLen = 0u;
	if (outSegNack) *outSegNack = false;
	if (!edidOut || maxBlocks == 0u || !rdna4dr_eddc_line_ok(lineIdx)) {
		return RDNA4DR_BAD_ARG;
	}
	if (__atomic_exchange_n(&gDdcBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
		return RDNA4DR_BUSY;
	}
	DdcKextEnv env {};
	size_t gotBytes = 0u;
	bool wrapped = false;
	bool segNack = false;
	const uint32_t status = rdna4dr::ddc_read_edid_multiblock(
	    env, lineIdx, edidOut, maxBlocks, &gotBytes, &wrapped, &segNack);
	RDNA4LOG("fbpublish: ddc line=%u maxBlocks=%zu status=%u (%s) bytes=%zu wrapped=%u segNack=%u",
	         lineIdx, maxBlocks, status, rdna4dr_status_name(status),
	         gotBytes, wrapped ? 1u : 0u, segNack ? 1u : 0u);
	if (outLen) *outLen = gotBytes;
	if (outSegNack) *outSegNack = segNack;
	gDdcSeqCounter += 1u;
	__atomic_store_n(&gDdcBusy, 0u, __ATOMIC_RELEASE);
	return status;
}

uint32_t dcn_ddc_edid_read(uint32_t lineIdx, uint8_t edidOut[256]) {
	if (!edidOut || !rdna4dr_ddc_line_ok(lineIdx)) {
		return RDNA4DR_BAD_ARG;
	}
	size_t got = 0u;
	return dcn_ddc_edid_read_blocks(lineIdx, edidOut, GARNET_DISP_EDID_BLOCKS, &got, nullptr);
}

uint32_t ddcRead(uint64_t arg, uint64_t *out, unsigned outCount) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	zero_reply13(out);

	rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
	if (!lease.ok) return ddc_reply_error(out, RDNA4DR_BUSY, 0u);
	if (!rdna4dr_ddc_arg_ok(arg)) return ddc_reply_error(out, RDNA4DR_BAD_ARG, 0u);

	const uint32_t blockIdx = static_cast<uint32_t>(arg & 0xFFu);
	const uint32_t lineIdx = static_cast<uint32_t>((arg >> 8) & 0xFFu);
	const uint32_t pageIdx = static_cast<uint32_t>((arg >> 16) & 0xFFu);

	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) { rdna4dr_ddc_fill(out, RDNA4DR_NO_DEVICE, pageIdx, 0u, 0u, 0u, 0u, 0u, 0u, 0u, nullptr); return RDNA4DR_NO_DEVICE; }
	if (__atomic_exchange_n(&gDdcBusy, 1u, __ATOMIC_ACQ_REL) != 0u) { rdna4dr_ddc_fill(out, RDNA4DR_BUSY, pageIdx, 0u, 0u, 0u, 0u, 0u, 0u, 0u, nullptr); return RDNA4DR_BUSY; }

	uint32_t rc = RDNA4DR_NO_DATA;
	if (pageIdx == 1u) {
		if (!gDdcCache.valid || gDdcCache.line != lineIdx || gDdcCache.block != blockIdx) {
			(void)ddc_reply_error(out, rc, pageIdx);
		} else {
			rc = gDdcCache.status;
			const uint32_t csumOk = (rc == RDNA4DR_OK && rdna4dr_edid_sum(gDdcCache.data) == 0u) ? 1u : 0u;
			const uint32_t hdrOk = (blockIdx == 0u && rdna4dr_edid_header_ok(gDdcCache.data)) ? 1u : 0u;
			rdna4dr_ddc_fill(out, rc, pageIdx, csumOk, hdrOk, gDdcCache.released, gDdcCache.seq,
			                 gDdcCache.arbAfter, gDdcCache.arb, gDdcCache.sw, gDdcCache.data);
		}
	} else {
		DdcKextEnv env {};
		const rdna4dr::DdcResult res = rdna4dr::ddc_read(env, lineIdx, blockIdx);
		gDdcCache.valid = true;
		gDdcCache.line = lineIdx;
		gDdcCache.block = blockIdx;
		gDdcCache.status = res.status;
		gDdcCache.arb = res.arb;
		gDdcCache.arbAfter = res.arbAfter;
		gDdcCache.sw = res.swStatus;
		gDdcCache.released = res.released;
		gDdcCache.seq = ++gDdcSeqCounter;
		if (res.status == RDNA4DR_OK) {
			memcpy(gDdcCache.data, res.data, RDNA4DR_EDID_BLOCK);
		} else {
			memset(gDdcCache.data, 0, RDNA4DR_EDID_BLOCK);
		}

		rc = res.status;
		const bool csumOk = (rc == RDNA4DR_OK) && (rdna4dr_edid_sum(gDdcCache.data) == 0u);
		const bool hdrOk = (blockIdx == 0u) && (rc == RDNA4DR_OK) && rdna4dr_edid_header_ok(gDdcCache.data);
		rdna4dr_ddc_fill(out, rc, 0u, csumOk, hdrOk, res.released, gDdcCache.seq,
		                 res.arbAfter, res.arb, res.swStatus, (rc == RDNA4DR_OK) ? gDdcCache.data : nullptr);
		RDNA4LOG("ddcread: line=%u block=%u status=%u (%s) arb=%#010x->%#010x sw=%#010x polls=%u rel=%u csum=%s",
		         lineIdx, blockIdx, rc, rdna4dr_status_name(rc), res.arb, res.arbAfter, res.swStatus,
		         res.polls, res.released ? 1u : 0u, (rc != RDNA4DR_OK) ? "n/a" : (csumOk ? "OK" : "BAD"));
		if (rc == RDNA4DR_OK) {
			log_edid_dump(gDdcCache.data);
		}
	}

	__atomic_store_n(&gDdcBusy, 0u, __ATOMIC_RELEASE);
	return rc;
}

uint32_t scdcRead(uint64_t arg, uint64_t *out, unsigned outCount) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	zero_reply13(out);

	rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
	if (!lease.ok) {
		rdna4dr_scdc_fill(out, RDNA4DR_BUSY, 0u, 0u, 0u, 0u, 0u, 0u, nullptr);
		return RDNA4DR_BUSY;
	}
	if (!rdna4dr_scdc_arg_ok(arg)) {
		rdna4dr_scdc_fill(out, RDNA4DR_BAD_ARG, 0u, 0u, 0u, 0u, 0u, 0u, nullptr);
		return RDNA4DR_BAD_ARG;
	}

	const uint32_t line = static_cast<uint32_t>(arg & 0xFFu);
	const uint32_t off = static_cast<uint32_t>((arg >> 8) & 0xFFu);
	const uint32_t len = static_cast<uint32_t>((arg >> 16) & 0xFFu);

	const bool hwReady = __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && (gDcn.dev != nullptr);
	if (!hwReady) {
		rdna4dr_scdc_fill(out, RDNA4DR_NO_DEVICE, len, 0u, 0u, 0u, 0u, 0u, nullptr);
		return RDNA4DR_NO_DEVICE;
	}
	const uint32_t prevBusy = __atomic_exchange_n(&gDdcBusy, 1u, __ATOMIC_ACQ_REL);
	if (prevBusy != 0u) {
		rdna4dr_scdc_fill(out, RDNA4DR_BUSY, len, 0u, 0u, 0u, 0u, 0u, nullptr);
		return RDNA4DR_BUSY;
	}

	DdcKextEnv env;
	const rdna4dr::DdcResult res = rdna4dr::scdc_read(env, line, off, len);
	const uint32_t seqNum = ++gDdcSeqCounter;
	rdna4dr_scdc_fill(out, res.status, len, res.released, seqNum, res.arbAfter, res.arb, res.swStatus,
	                  (res.status == RDNA4DR_OK) ? res.data : nullptr);
	RDNA4LOG("scdcread: line=%u off=%#04x len=%u status=%u (%s) arb=%#010x->%#010x sw=%#010x polls=%u rel=%u",
	         line, off, len, res.status, rdna4dr_status_name(res.status),
	         res.arb, res.arbAfter, res.swStatus, res.polls, res.released ? 1u : 0u);
	if (res.status == RDNA4DR_OK) {
		uint8_t padded[16] {};
		for (uint32_t idx = 0u; idx < len && idx < 16u; ++idx) {
			padded[idx] = res.data[idx];
		}
		char hexBuf[64];
		format_hex_bytes(hexBuf, padded, 16u);
		RDNA4LOG("scdcread: %#04x: %s", off, hexBuf);
	}

	__atomic_store_n(&gDdcBusy, 0u, __ATOMIC_RELEASE);
	return res.status;
}

uint32_t dmubRing(uint64_t arg, uint64_t *out, unsigned outCount) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	zero_reply13(out);

	if (!rdna4dr_dmub_arg_ok(arg)) {
		out[0] = RDNA4DR_BAD_ARG;
		return RDNA4DR_BAD_ARG;
	}
	if (gLr.state != RDNA4LR_READY) {
		out[0] = RDNA4DR_NO_DEVICE;
		return RDNA4DR_NO_DEVICE;
	}

	RoKextEnv ro {};
	if (arg == RDNA4DR_DMUB_PAGE_SCRATCH) {
		uint32_t scratchVals[RDNA4DR_DMUB_SCRATCH_COUNT] {};
		for (unsigned idx = 0u; idx < RDNA4DR_DMUB_SCRATCH_COUNT; ++idx) {
			scratchVals[idx] = ro.rd(2u, RDNA4DR_DMUB_SCRATCH_FIRST + idx);
		}
		out[0] = static_cast<uint64_t>(RDNA4DR_OK) | (static_cast<uint64_t>(RDNA4DR_DMUB_SCRATCH_COUNT) << 8);
		rdna4dr_pack_regs(out, 1u, scratchVals, RDNA4DR_DMUB_SCRATCH_COUNT);
		return RDNA4DR_OK;
	}

	struct dcn41_dmub_state st {};
	if (dcn41_dmub_probe(&gLr.d, &st) != DCN41_OK) {
		out[0] = RDNA4DR_NO_DEVICE;
		return RDNA4DR_NO_DEVICE;
	}

	auto *dev = static_cast<amdgpu::DeviceContext *>(gLr.d.cookie);
	const uint64_t bar0Bound = dev ? amdgpu::bar0_cpu_bound(*dev) : 0ULL;
	const bool mapKnown = (st.ring_map != DCN41_DMUB_MAP_UNKNOWN) && (st.ring_addr != 0ULL);
	const uint64_t ringVramOff = (mapKnown && st.ring_addr >= st.fb_base_mc)
	                                 ? (st.ring_addr - st.fb_base_mc)
	                                 : ~0ULL;
	uint32_t ringSane = 0u;
	const uint32_t cmdCount = rdna4dr_ring_count(st.inbox1_size, st.inbox1_wptr, &ringSane);

	if (arg == 0ULL) {
		struct rdna4dr_dmub_summary sum {};
		const uint32_t pageVerdict = rdna4dr::ring_page_verdict(1u, mapKnown && ringVramOff != ~0ULL,
		                                                        st.inbox1_size, st.inbox1_wptr,
		                                                        ringVramOff, bar0Bound);
		sum.status = (pageVerdict == RDNA4DR_PAGE_RANGE) ? static_cast<uint32_t>(RDNA4DR_OK) : pageVerdict;
		sum.verdict = st.verdict;
		sum.ring_map = st.ring_map;
		sum.enabled = st.enabled;
		sum.soft_reset = st.soft_reset;
		sum.dal_fw = st.dal_fw;
		sum.mailbox_rdy = st.mailbox_rdy;
		const uint64_t probeBytes = (cmdCount != 0u)
		                                ? (static_cast<uint64_t>(cmdCount) * RDNA4DR_DMUB_CMD_SIZE)
		                                : static_cast<uint64_t>(RDNA4DR_DMUB_CMD_SIZE);
		sum.reachable = (mapKnown && ringVramOff != ~0ULL &&
		                 rdna4dr_ring_in_bar0(ringVramOff, probeBytes, bar0Bound)) ? 1u : 0u;
		sum.ring_sane = ringSane;
		sum.ncmd = cmdCount;
		sum.cntl = st.cntl;
		sum.cntl2 = st.cntl2;
		sum.sec_cntl = st.sec_cntl;
		sum.scratch0 = st.scratch0;
		sum.scratch7 = st.scratch7;
		sum.scratch14 = st.scratch14;
		sum.scratch15 = st.scratch15;
		sum.fault_addr = st.fault_addr;
		sum.inbox_base = st.inbox1_base;
		sum.inbox_size = st.inbox1_size;
		sum.inbox_wptr = st.inbox1_wptr;
		sum.inbox_rptr = st.inbox1_rptr;
		sum.region4_off = st.region4_offset;
		sum.region4_off_hi = st.region4_offset_high;
		sum.ring_addr = st.ring_addr;
		sum.fb_base_mc = st.fb_base_mc;
		sum.ring_vram_off = ringVramOff;
		sum.bar0_size = bar0Bound;
		rdna4dr_dmub_summary_pack(&sum, out);

		RDNA4LOG("dmubring: status=%u (%s) verdict=%u map=%u en=%u rst=%u dal=%u mbx=%u scr0=%#010x cntl=%#010x "
		         "inbox=[base=%#010x size=%#x wptr=%#x rptr=%#x] gpu=%#llx vram=%#llx bar0=%#llx ncmd=%u reach=%u",
		         sum.status, rdna4dr_status_name(sum.status), sum.verdict, sum.ring_map,
		         sum.enabled, sum.soft_reset, sum.dal_fw, sum.mailbox_rdy, sum.scratch0, sum.cntl,
		         sum.inbox_base, sum.inbox_size, sum.inbox_wptr, sum.inbox_rptr,
		         static_cast<unsigned long long>(sum.ring_addr),
		         static_cast<unsigned long long>(sum.ring_vram_off),
		         static_cast<unsigned long long>(sum.bar0_size), sum.ncmd, sum.reachable);
		return sum.status;
	}

	const uint32_t pageNum = static_cast<uint32_t>(arg);
	const uint32_t verdict = rdna4dr::ring_page_verdict(pageNum, mapKnown && ringVramOff != ~0ULL,
	                                                    st.inbox1_size, st.inbox1_wptr,
	                                                    ringVramOff, bar0Bound);
	if (verdict != RDNA4DR_OK) {
		rdna4dr_dmub_cmd_pack(out, verdict, pageNum - 1u, 0u, cmdCount, nullptr);
		return verdict;
	}

	Bar0Mem barReader { dev };
	uint32_t cmdHeader = 0u;
	uint32_t cmdPayload[8] {};
	rdna4dr::ring_read_cmd(barReader, ringVramOff, pageNum - 1u, &cmdHeader, cmdPayload);
	rdna4dr_dmub_cmd_pack(out, RDNA4DR_OK, pageNum - 1u, cmdHeader, cmdCount, cmdPayload);

	const struct rdna4dr_dmub_hdr dec = rdna4dr_dmub_decode(cmdHeader);
	char payloadHex[80];
	format_hex_u32s(payloadHex, cmdPayload, 8u);
	RDNA4LOG("dmubring: cmd[%u] hdr=%#010x type=%u(%s) sub=%u(%s) bytes=%u ret=%u multi=%u reg=%u pl=%s",
	         pageNum - 1u, cmdHeader, dec.type, rdna4dr_dmub_type_name(dec.type),
	         dec.sub_type, rdna4dr_dmub_subtype_name(dec.type, dec.sub_type),
	         dec.payload_bytes, dec.ret_status, dec.multi_cmd_pending, dec.is_reg_based, payloadHex);
	return RDNA4DR_OK;
}

uint32_t region4Read(uint64_t arg, uint64_t *out, unsigned outCount) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	zero_reply13(out);

	if (!rdna4dr_r4_arg_ok(arg)) {
		out[0] = RDNA4DR_BAD_ARG;
		return RDNA4DR_BAD_ARG;
	}
	const uint32_t off = static_cast<uint32_t>(arg & 0xFFFFFFFFULL);
	const uint32_t dwords = static_cast<uint32_t>((arg >> 32) & 0xFFu);
	const uint32_t page = static_cast<uint32_t>((arg >> 40) & 0xFFu);

	if (gLr.state != RDNA4LR_READY) {
		out[0] = RDNA4DR_NO_DEVICE;
		return RDNA4DR_NO_DEVICE;
	}
	if (__atomic_exchange_n(&gR4Busy, 1u, __ATOMIC_ACQ_REL) != 0u) {
		rdna4dr_r4_fill(out, RDNA4DR_BUSY, page, 0u, off, dwords, ~0ULL, nullptr);
		return RDNA4DR_BUSY;
	}

	uint32_t status = RDNA4DR_NO_DATA;
	if (page != 0u) {
		if (!gR4.valid || gR4.off != off || gR4.dwords != dwords) {
			rdna4dr_r4_fill(out, status, page, 0u, off, dwords, ~0ULL, nullptr);
		} else {
			status = gR4.status;
			rdna4dr_r4_fill(out, status, page, gR4.seq, off, dwords, gR4.base,
			                (status == RDNA4DR_OK) ? gR4.words : nullptr);
		}
	} else {
		struct dcn41_dmub_state st {};
		if (dcn41_dmub_probe(&gLr.d, &st) != DCN41_OK) {
			status = RDNA4DR_NO_DEVICE;
			rdna4dr_r4_fill(out, status, 0u, 0u, off, dwords, ~0ULL, nullptr);
		} else {
			auto *dev = static_cast<amdgpu::DeviceContext *>(gLr.d.cookie);
			const uint64_t vramSize = dev ? dev->vramSizeBytes : 0ULL;
			const uint32_t enabled = (st.region4_top & DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK) != 0u ? 1u : 0u;
			R4Mem mem {};
			uint64_t base = ~0ULL;
			uint32_t d[RDNA4DR_R4_MAX_DWORDS] {};
			status = rdna4dr::region4_read(mem, st.region4_offset, st.region4_offset_high, enabled, st.fb_base_mc, vramSize, off, dwords, &base, d);

			gR4.valid = true;
			gR4.status = status;
			gR4.seq = ++gR4SeqCounter;
			gR4.off = off;
			gR4.dwords = dwords;
			gR4.base = base;
			memset(gR4.words, 0, sizeof(gR4.words));
			if (status == RDNA4DR_OK) {
				memcpy(gR4.words, d, dwords * sizeof(uint32_t));
			}

			const uint64_t reportedBase = (status == RDNA4DR_REGION4_BAD)
			                                  ? ((static_cast<uint64_t>(st.region4_offset_high) << 32) | st.region4_offset)
			                                  : base;
			rdna4dr_r4_fill(out, status, 0u, gR4.seq, off, dwords, reportedBase,
			                (status == RDNA4DR_OK) ? gR4.words : nullptr);
			if (status == RDNA4DR_REGION4_BAD) {
				out[2] = st.fb_base_mc;
				out[3] = vramSize;
				out[4] = enabled;
			}
			RDNA4LOG("region4read: off=%#x dw=%u status=%u (%s) r4=%#010x/%#010x en=%u fb=%#llx base=%#llx vram=%#llx",
			         off, dwords, status, rdna4dr_status_name(status),
			         st.region4_offset, st.region4_offset_high, enabled,
			         static_cast<unsigned long long>(st.fb_base_mc),
			         static_cast<unsigned long long>(base),
			         static_cast<unsigned long long>(vramSize));
			if (status == RDNA4DR_OK) {
				for (uint32_t row = 0u; row < dwords; row += 8u) {
					char lineBuf[96];
					unsigned pos = 0u;
					lineBuf[0] = '\0';
					for (uint32_t col = 0u; col < 8u && (row + col) < dwords && (pos + 10u) < sizeof(lineBuf); ++col) {
						pos += static_cast<unsigned>(snprintf(lineBuf + pos, sizeof(lineBuf) - pos, " %08x", d[row + col]));
					}
					RDNA4LOG("region4read: %05x:%s", off + row * 4u, lineBuf);
				}
			}
		}
	}

	__atomic_store_n(&gR4Busy, 0u, __ATOMIC_RELEASE);
	return status;
}

uint32_t dispCensus(uint64_t arg, uint64_t *out, unsigned outCount) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	zero_reply13(out);

	if (!rdna4dr_census_arg_ok(arg)) {
		out[0] = RDNA4DR_BAD_ARG;
		return RDNA4DR_BAD_ARG;
	}
	if (gLr.state != RDNA4LR_READY) {
		out[0] = RDNA4DR_NO_DEVICE;
		return RDNA4DR_NO_DEVICE;
	}

	RoKextEnv ro {};
	const uint32_t pageIdx = static_cast<uint32_t>(arg);
	const uint32_t rc = rdna4dr::census_page(ro, pageIdx, out);
	if (rc == RDNA4DR_OK) {
		const uint32_t count = rdna4dr_census_in_page(pageIdx);
		for (uint32_t idx = 0u; idx < count; ++idx) {
			const uint64_t packed = out[1u + (idx >> 1)];
			const uint32_t regVal = static_cast<uint32_t>((idx & 1u) ? (packed >> 32) : (packed & 0xFFFFFFFFULL));
			const struct rdna4dr_reg *desc = rdna4dr_census_reg(pageIdx, idx);
			RDNA4LOG("dispcensus: %-38s abs %#07x = %#010x",
			         desc->name, dcn41_abs_rd(&gLr.d, desc->off, desc->base_idx), regVal);
		}
	}
	return rc;
}

// DMUB display firmware command interface (verbs 95..97, opt-in via garnet-dmubcmd=1).
namespace {

volatile uint32_t gDmBusy = 0u;
rdna4dm_mode_state gDmMode {};

struct DmKextEnv {
	bool probe(rdna4dm::Probe *p) {
		struct dcn41_dmub_state st {};
		if (gLr.state != RDNA4LR_READY || dcn41_dmub_probe(&gLr.d, &st) != DCN41_OK) {
			return false;
		}
		auto *dev = static_cast<amdgpu::DeviceContext *>(gLr.d.cookie);
		p->vramSize = dev ? dev->vramSizeBytes : 0ULL;
		p->r4Enabled = (st.region4_top & DCN41_DMCUB_REGION4_TOP_ADDRESS__DMCUB_REGION4_ENABLE_MASK) != 0u ? 1u : 0u;
		p->r4Lo = st.region4_offset;
		p->r4Hi = st.region4_offset_high;
		p->fbBaseMc = st.fb_base_mc;
		p->pre.enabled = st.enabled;
		p->pre.soft_reset = st.soft_reset;
		p->pre.ring_region4 = st.ring_map == DCN41_DMUB_MAP_REGION4 ? 1u : 0u;
		p->pre.ring_at_base = (st.ring_addr != 0ULL &&
		                       st.ring_addr == (((uint64_t)st.region4_offset_high << 32) | st.region4_offset)) ? 1u : 0u;
		p->pre.size = st.inbox1_size;
		p->pre.wptr = st.inbox1_wptr;
		p->pre.rptr = st.inbox1_rptr;
		return true;
	}

	bool rd(uint64_t off, uint32_t *dst, uint32_t n) { return rdna4_vram_read_mm(off, dst, n); }
	bool wr(uint64_t off, const uint32_t *src, uint32_t n) { return rdna4_vram_write_mm(off, src, n); }

	uint32_t reg(uint32_t seg2Off) {
		const uint32_t absDword = dcn41_abs(&gLr.d, seg2Off, RDNA4DM_REG_BASE_IDX);
		return (absDword == DCN41_BAD_OFFSET) ? 0xFFFFFFFFu : gLr.d.rreg(gLr.d.cookie, absDword);
	}

	uint32_t rptr() { return reg(RDNA4DM_REG_INBOX1_RPTR); }
	uint32_t wptr() { return reg(RDNA4DM_REG_INBOX1_WPTR); }

	uint32_t frames() {
		const uint32_t activePipe = garnet_primary_fb_active_otg();
		const uint32_t pipeIdx = (activePipe < DCN41_NUM_PIPES) ? activePipe : 0u;
		return reg(RDNA4DM_REG_OTG0_FRAMECOUNT + pipeIdx * 0x80u);
	}

	bool wrWptr(uint32_t v) {
		if (!dcn_display_txn_ok("dmubsend register write")) {
			return false;
		}
		const uint32_t a = dcn41_abs(&gDcn.d, RDNA4DM_REG_INBOX1_WPTR, RDNA4DM_REG_BASE_IDX);
		if (a == DCN41_BAD_OFFSET || !dcn41_allow_write(&gDcn.allow, a, v, "dmubsend")) {
			RDNA4LOG("dmubsend: allowlist rejected wptr off=%#x val=%#010x abs=%#010x",
			         RDNA4DM_REG_INBOX1_WPTR, v, a);
			return false;
		}
		amdgpu::WREG32(*gDcn.dev, a, v);
		return true;
	}

	void delay_us(uint32_t us) { dcn_udelay(nullptr, us); }
	uint64_t now_us() { return now_ns() / 1000ULL; }
};

uint32_t dm_enter(uint64_t *out, unsigned outCount, bool needBound) {
	if (!out || outCount < 13u) {
		return RDNA4DR_BAD_ARG;
	}
	for (unsigned i = 0u; i < 13u; ++i) {
		out[i] = 0u;
	}
	if (!dm_latched_on()) { out[0] = RDNA4DR_CMD_OFF; return RDNA4DR_CMD_OFF; }
	const bool dcnDown = (gLr.state != RDNA4LR_READY) ||
	                     (needBound && (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev));
	if (dcnDown) {
		out[0] = RDNA4DR_NO_DEVICE;
		return RDNA4DR_NO_DEVICE;
	}
	if (__atomic_exchange_n(&gDmBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
		out[0] = RDNA4DR_BUSY;
		return RDNA4DR_BUSY;
	}
	return 0u;
}

void fill_lease_busy(uint64_t *out, unsigned outCount) {
	if (!out || outCount == 0u) {
		return;
	}
	const unsigned limit = (outCount < 13u) ? outCount : 13u;
	for (unsigned idx = 0u; idx < limit; ++idx) {
		out[idx] = 0ULL;
	}
	out[0] = RDNA4DR_BUSY;
}

} // namespace

bool dmubCmdLatchedOn() { return dm_latched_on(); }

uint32_t dmubSend(uint64_t arg, uint64_t *out, unsigned outCount) {
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		fill_lease_busy(out, outCount);
		return RDNA4DR_BUSY;
	}
	const uint32_t early = dm_enter(out, outCount, true);
	if (early != 0u) {
		return early;
	}

	uint32_t hdrWord = 0u;
	uint32_t d1Word = 0u;
	uint32_t d2Word = 0u;
	uint32_t replaySrc = RDNA4DM_NO_REPLAY;
	rdna4dm_send_out res {};
	DmKextEnv env {};

	if (rdna4dm_is_replay_arg(arg)) {
		if (rdna4dm_replay_unarg(arg, &replaySrc) != 0u) {
			res.status = RDNA4DR_REPLAY_REFUSED;
			res.base = ~0ULL;
		} else {
			res = rdna4dm::send(env, 0u, 0u, 0u, replaySrc);
		}
	} else if (rdna4dm_is_tpl_arg(arg)) {
		uint32_t tplId = RDNA4DM_TPL_NONE;
		if (rdna4dm_tpl_unarg(arg, &tplId) != 0u) {
			res.status = RDNA4DR_PAYLOAD_REFUSED;
			res.base = ~0ULL;
		} else {
			res = rdna4dm::send(env, 0u, 0u, 0u, RDNA4DM_NO_REPLAY, tplId);
		}
		const struct rdna4dm_tpl *tpl = rdna4dm_tpl_get(tplId);
		if (tpl) {
			RDNA4LOG("dmubsend: tpl=%s dw=%08x %08x %08x %08x %08x",
			         tpl->name, tpl->dw[0], tpl->dw[1], tpl->dw[2], tpl->dw[3], tpl->dw[4]);
		}
	} else {
		rdna4dm_send_unarg(arg, &hdrWord, &d1Word, &d2Word);
		res = rdna4dm::send(env, hdrWord, d1Word, d2Word);
	}

	rdna4dm_send_pack(out, &res);
	RDNA4LOG("dmubsend%s: hdr=%#010x d1=%#x d2=%#x status=%u(%s) sent=%u wptr=%#x->%#x rptr=%#x->%#x "
	         "polls=%u us=%u frames=%u->%u vars=%u base=%#llx replay=%#x",
	         (replaySrc != RDNA4DM_NO_REPLAY) ? " replay" : "",
	         res.hdr, res.d1, res.d2, res.status, rdna4dr_status_name(res.status), res.sent,
	         res.old_wptr, res.new_wptr, res.rptr_start, res.rptr_end, res.polls, res.elapsed_us,
	         res.frames0, res.frames1, res.vars, static_cast<unsigned long long>(res.base), replaySrc);

	__atomic_store_n(&gDmBusy, 0u, __ATOMIC_RELEASE);
	return res.status;
}

uint32_t dmubMode(uint64_t arg, uint64_t *out, unsigned outCount) {
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		fill_lease_busy(out, outCount);
		return RDNA4DR_BUSY;
	}
	const uint32_t early = dm_enter(out, outCount, false);
	if (early != 0u) {
		return early;
	}

	DmKextEnv env {};
	const rdna4dm::ModeResult res = rdna4dm::mode(env, arg, gDmMode);
	out[0] = static_cast<uint64_t>(res.status & 0xFFu) |
	         ((arg & 0xFFFu) << 8) |
	         (static_cast<uint64_t>(res.saved & 1u) << 24) |
	         (static_cast<uint64_t>(res.dirty & 1u) << 25);
	out[1] = res.base;
	rdna4dm_dwords_pack(out, 2u, res.block, RDNA4DM_MODE_DWORDS);
	rdna4dm_dwords_pack(out, 6u, res.before, RDNA4DM_MODE_DWORDS);

	RDNA4LOG("dmubmode: op=%#llx status=%u(%s) saved=%u dirty=%u base=%#llx blk=%08x %08x %08x %08x %08x %08x %08x %08x",
	         static_cast<unsigned long long>(arg), res.status, rdna4dr_status_name(res.status),
	         res.saved, res.dirty, static_cast<unsigned long long>(res.base),
	         res.block[0], res.block[1], res.block[2], res.block[3],
	         res.block[4], res.block[5], res.block[6], res.block[7]);

	__atomic_store_n(&gDmBusy, 0u, __ATOMIC_RELEASE);
	return res.status;
}

uint32_t dmubCtx(uint64_t arg, uint64_t *out, unsigned outCount) {
	rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) {
		fill_lease_busy(out, outCount);
		return RDNA4DR_BUSY;
	}
	const uint32_t early = dm_enter(out, outCount, false);
	if (early != 0u) {
		return early;
	}

	DmKextEnv env {};
	const rdna4dm::CtxResult res = rdna4dm::ctx(env, arg);
	out[0] = res.status & 0xFFu;
	out[1] = res.base;
	out[2] = static_cast<uint64_t>(res.ctx) | (static_cast<uint64_t>(res.value) << 32);
	out[3] = static_cast<uint64_t>(res.before) | (static_cast<uint64_t>(res.after) << 32);

	RDNA4LOG("dmubctx: ctx=%#x val=%#010x status=%u(%s) before=%#010x after=%#010x base=%#llx",
	         res.ctx, res.value, res.status, rdna4dr_status_name(res.status),
	         res.before, res.after, static_cast<unsigned long long>(res.base));

	__atomic_store_n(&gDmBusy, 0u, __ATOMIC_RELEASE);
	return res.status;
}

} // namespace rdna4dcn
