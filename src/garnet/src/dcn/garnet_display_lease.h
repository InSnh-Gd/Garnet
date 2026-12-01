#pragma once

#include <stdint.h>

// Bounded exclusive display-lease acquisition (25 x IOSleep(2)) that advertises
// writer preference via xWaiters so shared fast-path holders drain promptly.
struct GarnetExclusiveDisplayTxn {
	uint64_t token { 0u };
	bool     ok { false };

	explicit GarnetExclusiveDisplayTxn(uint32_t kind);
	void release();
	~GarnetExclusiveDisplayTxn();

	GarnetExclusiveDisplayTxn(const GarnetExclusiveDisplayTxn &) = delete;
	GarnetExclusiveDisplayTxn &operator=(const GarnetExclusiveDisplayTxn &) = delete;
};
