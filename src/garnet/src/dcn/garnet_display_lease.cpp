#include "dcn/garnet_display_lease.h"
#include "amd/native_disp.h"
#include <IOKit/IOLib.h>

GarnetExclusiveDisplayTxn::GarnetExclusiveDisplayTxn(uint32_t kind) {
	if (rdna4displaytxn::covers(kind, 0u)) {
		ok = true;
		return;
	}
	rdna4displaytxn::exclusive_wait(true);
	for (uint32_t attempt = 0u; attempt < 25u; ++attempt) {
		if (rdna4displaytxn::begin(kind, 0u, &token)) {
			ok = true;
			break;
		}
		IOSleep(2u);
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
