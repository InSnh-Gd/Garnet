#pragma once

#include <stdint.h>

constexpr uint32_t kDisplayLeasePollMs = 2u;
constexpr uint32_t kDisplayLeaseWaitMs = 160u;
constexpr uint32_t kDisplayLeaseWaitIters = kDisplayLeaseWaitMs / kDisplayLeasePollMs;

// Bounded exclusive display-lease acquisition that advertises writer preference
// via xWaiters so shared fast-path holders drain within the 120 ms TX deadline.
struct GarnetExclusiveDisplayTxn {
	uint64_t token { 0u };
	bool     ok { false };

	explicit GarnetExclusiveDisplayTxn(uint32_t kind);
	void release();
	~GarnetExclusiveDisplayTxn();

	GarnetExclusiveDisplayTxn(const GarnetExclusiveDisplayTxn &) = delete;
	GarnetExclusiveDisplayTxn &operator=(const GarnetExclusiveDisplayTxn &) = delete;
};
