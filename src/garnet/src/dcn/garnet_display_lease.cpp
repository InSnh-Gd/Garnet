#include "dcn/garnet_display_lease.h"
#include "dcn41_ddc_ci_pure.h"
#include "amd/native_disp.h"
#include <IOKit/IOLib.h>

static_assert(kDisplayLeaseWaitMs > rdna4ddc::kTxHardDeadlineMs,
              "exclusive display lease must outlast a DDC/AUX transaction");

GarnetExclusiveDisplayTxn::GarnetExclusiveDisplayTxn(uint32_t kind) {
	if (rdna4displaytxn::covers(kind, 0u)) {
		ok = true;
		return;
	}
	rdna4displaytxn::exclusive_wait(true);
	for (uint32_t attempt = 0u; attempt < kDisplayLeaseWaitIters; ++attempt) {
		if (rdna4displaytxn::begin(kind, 0u, &token)) {
			ok = true;
			break;
		}
		IOSleep(kDisplayLeasePollMs);
	}
	rdna4displaytxn::exclusive_wait(false);
}

void GarnetExclusiveDisplayTxn::release() {
	if (token != 0u) {
		rdna4displaytxn::end(token);
		token = 0u;
	}
}

GarnetExclusiveDisplayTxn::~GarnetExclusiveDisplayTxn() {
	release();
}
