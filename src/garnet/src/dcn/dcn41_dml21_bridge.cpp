#include "dcn41_dml21_bridge.h"
#include "dml21_adapter/dcn41_dml21_adapter.h"

#if defined(KERNEL)
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/OSAtomic.h>
#include <machine/machine_routines.h>
#include <string.h>
#else
#include <cstdlib>
#include <memory>
#endif

namespace rdna4dml {
namespace {

constexpr uint32_t kMaxTimingTotal = (1u << 15) - 1;
constexpr uint32_t kDcn401NominalVblankUs = 668;

bool validTiming(uint32_t active, uint32_t total, uint32_t front, uint32_t sync) {
	return active != 0 && active < total && total <= kMaxTimingTotal &&
	       front != 0 && front < total - active && sync != 0 && sync <= total - active - front;
}

bool validStream(const Stream &stream) {
	if (!validTiming(stream.hActive, stream.hTotal, stream.hFront, stream.hSync) ||
	    !validTiming(stream.vActive, stream.vTotal, stream.vFront, stream.vSync) ||
	    stream.pixelKHz < 25000 || stream.pixelKHz > 2500000 ||
	    stream.hTotal * 1000u >= stream.pixelKHz * uint64_t{kDcn401NominalVblankUs} ||
	    stream.pitchPixels < stream.hActive || stream.pitchPixels > kMaxTimingTotal + 1 ||
	    (stream.pitchPixels % 32) != 0 || stream.cursorWidth > 256 ||
	    (stream.bpc != 8 && stream.bpc != 10 && stream.bpc != 12) ||
	    (stream.srcBytesPerPixel != 0 && stream.srcBytesPerPixel != 4 && stream.srcBytesPerPixel != 8) ||
	    (stream.swizzleMode != 0u && stream.swizzleMode != 3u) ||
	    (stream.dccEnable && stream.swizzleMode != 3u))
		return false;
	if (stream.link == Link::HdmiTmds) {
		const uint64_t maxProd = stream.outputYCbCr420 ? (600000ULL * 16ULL) : (600000ULL * 8ULL);
		return !stream.lanes && !stream.dscBppX16 && !stream.dscSlices &&
		       static_cast<uint64_t>(stream.pixelKHz) * static_cast<uint64_t>(stream.bpc) <= maxProd;
	}
	if (stream.link == Link::HdmiFrl) {
		if (stream.lanes != 0u) return false;
		const uint32_t bitsPerPixelX16 = stream.dscBppX16 ? stream.dscBppX16 : stream.bpc * 48u;
		constexpr uint64_t kMaxFrlPayloadKbps = (48000000ULL * 16ULL * 97ULL) / 1800ULL;
		if (uint64_t{stream.pixelKHz} * bitsPerPixelX16 > kMaxFrlPayloadKbps * 16ULL) return false;
		if (!stream.dscBppX16) return stream.dscSlices == 0u;
		return stream.dscBppX16 >= 128u && stream.dscBppX16 <= 256u &&
		       (stream.dscSlices == 1u || stream.dscSlices == 2u || stream.dscSlices == 4u || stream.dscSlices == 8u) &&
		       stream.hActive >= stream.dscSlices * 2u && stream.hActive % stream.dscSlices == 0u;
	}
	constexpr uint32_t laneKbps[] = {0, 2700000u, 5400000u, 8100000u, 10000000u, 13500000u, 20000000u, 1620000u};
	static_assert(sizeof(laneKbps) / sizeof(laneKbps[0]) == static_cast<unsigned>(Link::DpRbr) + 1u);
	const unsigned link = static_cast<unsigned>(stream.link);
	if (link > static_cast<unsigned>(Link::DpRbr) ||
	    (stream.lanes != 1 && stream.lanes != 2 && stream.lanes != 4))
		return false;
	const uint64_t rawKbps = uint64_t{laneKbps[link]} * stream.lanes;
	const bool isUhbr = stream.link == Link::DpUhbr10 || stream.link == Link::DpUhbr13_5 ||
	                    stream.link == Link::DpUhbr20;
	const uint64_t payloadKbps = isUhbr ? rawKbps * 128u / 132u : rawKbps * 8u / 10u;
	const uint32_t bitsPerPixelX16 = stream.dscBppX16 ? stream.dscBppX16 : stream.bpc * 48u;
	if (uint64_t{stream.pixelKHz} * bitsPerPixelX16 > payloadKbps * 16u) return false;
	if (!stream.dscBppX16) return stream.dscSlices == 0;
	return stream.dscBppX16 >= 128 && stream.dscBppX16 <= 256 &&
	       (stream.dscSlices == 1 || stream.dscSlices == 2 || stream.dscSlices == 4 || stream.dscSlices == 8) &&
	       stream.hActive >= stream.dscSlices * 2u && stream.hActive % stream.dscSlices == 0;
}

bool validClockTable(const ClockTable &table) {
	if (!table.count || table.count > kMaxClocks) return false;
	for (uint32_t index = 0; index < table.count; ++index)
		if (table.kHz[index] < 1000 || table.kHz[index] > 10000000 ||
		    (index != 0 && table.kHz[index] < table.kHz[index - 1])) return false;
	return true;
}

bool validSoc(const Soc &soc) {
	return soc.dramChannels >= 2 && soc.dramChannels <= 32 &&
	       soc.dramChannelWidthBytes == 2 && soc.dramTransactionsPerClock == 16 &&
	       soc.mallMiB <= soc.dramChannels * 4 && (soc.mallMiB & (soc.mallMiB - 1u)) == 0 &&
	       soc.uclkBlackoutNs && soc.stutterExitNs &&
	       soc.stutterEnterExitNs >= soc.stutterExitNs &&
	       validClockTable(soc.uclk) && validClockTable(soc.fclk) && validClockTable(soc.dcfclk) &&
	       validClockTable(soc.socclk) && validClockTable(soc.dispclk) &&
	       validClockTable(soc.dppclk) && validClockTable(soc.dtbclk);
}

#if defined(KERNEL)
// Dedicated non-IRQ lock serializing kernel soft-float DML2.1 solves so only
// one ~1.84 MiB heap workspace/instance pair is allocated at a time.
IOLock *gSolveLock = nullptr;

IOLock *lockSolver() {
	IOLock *lock = __atomic_load_n(&gSolveLock, __ATOMIC_ACQUIRE);
	if (!lock) {
		IOLock *fresh = IOLockAlloc();
		if (!fresh) return nullptr;
		if (!OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gSolveLock)))
			IOLockFree(fresh);
		lock = __atomic_load_n(&gSolveLock, __ATOMIC_ACQUIRE);
	}
	if (!lock) return nullptr;
	IOLockLock(lock);
	return lock;
}
#endif

} // namespace

bool solve(const Input &input, Result &result) {
	result = {};
#if defined(KERNEL)
	if (ml_at_interrupt_context()) return false;
#endif
	if (!input.count || input.count > kMaxStreams || !validSoc(input.soc) ||
	    (input.enableSubVp && (!input.enableFams2 || !input.soc.mallMiB))) return false;
	for (uint32_t index = 0; index < input.count; ++index)
		if (!validStream(input.streams[index])) return false;
#if defined(KERNEL)
	IOLock *const lock = lockSolver();
	if (!lock) return false;
	const size_t workspaceBytes = dml21WorkspaceBytes();
	const size_t instanceBytes = dml21InstanceBytes();
	void *const workspace = workspaceBytes ? IOMalloc(workspaceBytes) : nullptr;
	void *const instance = instanceBytes ? IOMalloc(instanceBytes) : nullptr;
	bool ok = false;
	if (workspace && instance) {
		memset(workspace, 0, workspaceBytes);
		memset(instance, 0, instanceBytes);
		ok = solveWithDml21(input, result, workspace, instance);
	}
	if (instance) IOFree(instance, instanceBytes);
	if (workspace) IOFree(workspace, workspaceBytes);
	IOLockUnlock(lock);
	if (ok) return true;
	result = {};
	return false;
#else
	using Allocation = std::unique_ptr<void, decltype(&std::free)>;
	const Allocation workspace(std::calloc(1, dml21WorkspaceBytes()), &std::free);
	const Allocation instance(std::calloc(1, dml21InstanceBytes()), &std::free);
	if (workspace && instance && solveWithDml21(input, result, workspace.get(), instance.get())) return true;
	result = {};
	return false;
#endif
}

} // namespace rdna4dml
