// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_secondary_plane.h: Kernel runtime for secondary display scanout plane
// VRAM A/B buffer allocation, bringup, DPMS blanking, BAR0 writes, and
// fail-closed rollback with HUBP_NO_OUTSTANDING_REQ drain.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dcn41_dml21_bridge.h"
#include "dcn_secondary_plane_pure.h"
#include "edid_modes_pure.h"

class GarnetDriver;

namespace rdna4dcn {

struct SecondaryPlaneDmlInput {
	const rdna4dml::PipeHubpRegs *dmlHubp { nullptr };
	const rdna4det::HubpTtuTiming *dmlTtu { nullptr };
	const rdna4dml::PipeHubpRegs *dmlHubpPartner { nullptr };
	const rdna4det::HubpTtuTiming *dmlTtuPartner { nullptr };
	uint32_t partnerPipe { rdna4secplane::kNoPrimaryPipe };
	uint32_t plannedDetSegsPartner { 0u };
	uint32_t dchubRefClkKhz { 0u };
	int32_t  planeDepth { 0 }; // 0 = ARGB8888 (fmt 8), 1 = ARGB2101010 (fmt 10)
	// Optional stream metadata used for dynamic DML 2.1 solve when pre-solved
	// dmlHubp/dmlTtu are not provided by the caller.
	bool     isDp { false };
	bool     isHdmiFrl { false };
	uint8_t  linkBpc { 8u };
	uint8_t  dpLanes { 0u };
	uint8_t  dpLinkRate { 0u }; // DPCD LINK_BW_SET encoding (0x06/0x0a/0x14/0x1e/0x01/0x04/0x02)
	uint8_t  dscSlices { 0u };
	uint16_t dscBppX16 { 0u };
	bool     outputYCbCr420 { false };
};

struct SecondaryPlaneInfo {
	bool     active { false };
	bool     blanked { false };
	uint32_t displayIndex { 0u };
	uint32_t pipe { 0u };
	uint32_t partnerPipe { rdna4secplane::kNoPrimaryPipe };
	uint32_t otg { 0u };
	uint32_t width { 0u };
	uint32_t height { 0u };
	uint32_t pitchBytes { 0u };
	uint32_t hTotal { 0u };
	uint32_t vTotal { 0u };
	uint64_t pixHz { 0ULL };
	uint64_t frameBytes { 0ULL };
	uint64_t vramOffA { 0ULL };
	uint64_t vramOffB { 0ULL };
	uint64_t mcA { 0ULL };
	uint64_t mcB { 0ULL };
	uint64_t aperPhysA { 0ULL };
	uint32_t plannedDetSegs { 0u };
	uint32_t plannedDetSegsPartner { 0u };
	int32_t  planeDepth { 0 };
};

rdna4secplane::Status bringupSecondaryPlane(GarnetDriver *owner,
                                            uint32_t displayIndex,
                                            uint32_t pipe,
                                            uint32_t otg,
                                            uint32_t primaryPipe,
                                            const rdna4edidmodes::DetailedTiming &timing,
                                            uint32_t plannedDetSegs,
                                            SecondaryPlaneInfo *outInfo,
                                            const SecondaryPlaneDmlInput *dmlOpt = nullptr);

bool teardownSecondaryPlane(GarnetDriver *owner, uint32_t displayIndex);
void teardownAllSecondaryPlanes(GarnetDriver *owner);
bool setSecondaryPlanePower(GarnetDriver *owner, uint32_t displayIndex, bool on);
bool querySecondaryPlane(uint32_t displayIndex, SecondaryPlaneInfo *outInfo);
bool writeSecondaryPlaneRegion(uint32_t displayIndex, uint64_t offset, const void *src, size_t len);

} // namespace rdna4dcn
