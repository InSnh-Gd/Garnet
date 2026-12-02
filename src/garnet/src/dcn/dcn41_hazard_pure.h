// dcn41_hazard_pure.h: Shared DCN 4.01 ODM_MEM_PWR_CTRL2 bus-freeze hazard definition.
// Accessing DMU seg2 + 0x1e2f (absolute dword 0x52ef) freezes the bus on Navi 44.
#pragma once

#include <stdint.h>

namespace rdna4dcn_hazard {

constexpr uint32_t kSeg2OdmMemPwrCtrl2 = 0x1e2fu;
constexpr uint32_t kAbsOdmMemPwrCtrl2  = 0x52efu;

constexpr bool is_odm_mem_pwr_ctrl2_seg(uint32_t segIdx, uint32_t off) {
	return segIdx == 2u && off == kSeg2OdmMemPwrCtrl2;
}

} // namespace rdna4dcn_hazard
