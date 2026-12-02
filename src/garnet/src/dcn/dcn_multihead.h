// dcn_multihead.h: Kernel orchestration interface for DCN 4.01 dynamic 4-head
// SST pipe allocation, opt-in 2:1 ODM combine (garnet-odm=1), and opt-in DP
// 1.4/2.1 MST VCPI payload planning (garnet-mst=1).
#pragma once

#include <stdint.h>

#include "dcn_odm_mst_pure.h"

class GarnetDriver;

namespace rdna4dcn {

// Opt-in boot-arg latches (both default OFF until live hardware sign-off).
bool odmCombineLatchedOn();
bool dpMstLatchedOn();

// Query dynamic MALL/CRB profile from active ASIC (Navi 44 16-ch/32 MiB or Navi 48 32-ch/64 MiB).
rdna4multi::MallProfile activeMallProfile(GarnetDriver *owner);

// Plan dynamic 1..4-head pipe allocation across DCN 4.01 pipes (OTG/HUBP/DPP/MPCC/OPP/DIG),
// honoring garnet-odm=1 and garnet-mst=1 latches and dynamic MALL/CRB budgets.
rdna4multi::MultiHeadPlan planMultiHeadTopology(GarnetDriver *owner,
                                                const rdna4multi::DisplayRequest requests[rdna4multi::kMaxDisplays],
                                                uint32_t requestCount,
                                                uint32_t maxDispClkKhz,
                                                uint32_t maxDppClkKhz,
                                                uint32_t compbufSegs = rdna4multi::kDefaultCompbufSegs);

// Program 2:1 ODM combine (or 1:1 bypass) on bound DCN 4.01 hardware under a display transaction.
// Refuses 2:1 combine when garnet-odm != 1.
bool applyOdmCombine(GarnetDriver *owner, const rdna4multi::OdmCombineRegs &regs);

// Program multi-pipe CRB/DET distribution from a validated MultiHeadPlan.
rdna4det::Status applyMultiHeadCrbPlan(GarnetDriver *owner, const rdna4multi::MultiHeadPlan &plan);

} // namespace rdna4dcn
