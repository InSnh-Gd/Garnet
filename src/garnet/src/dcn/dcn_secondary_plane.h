// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_secondary_plane.h: Kernel runtime for secondary display scanout plane
// VRAM A/B buffer allocation, bringup, DPMS blanking, BAR0 writes, and
// fail-closed rollback with HUBP_NO_OUTSTANDING_REQ drain.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dcn_secondary_plane_pure.h"
#include "edid_modes_pure.h"

class GarnetDriver;

namespace rdna4dcn {

struct SecondaryPlaneInfo {
	bool     active { false };
	bool     blanked { false };
	uint32_t displayIndex { 0u };
	uint32_t pipe { 0u };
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
};

rdna4secplane::Status bringupSecondaryPlane(GarnetDriver *owner,
                                            uint32_t displayIndex,
                                            uint32_t pipe,
                                            uint32_t otg,
                                            uint32_t primaryPipe,
                                            const rdna4edidmodes::DetailedTiming &timing,
                                            uint32_t plannedDetSegs,
                                            SecondaryPlaneInfo *outInfo);

bool teardownSecondaryPlane(GarnetDriver *owner, uint32_t displayIndex);
void teardownAllSecondaryPlanes(GarnetDriver *owner);
bool setSecondaryPlanePower(GarnetDriver *owner, uint32_t displayIndex, bool on);
bool querySecondaryPlane(uint32_t displayIndex, SecondaryPlaneInfo *outInfo);
bool writeSecondaryPlaneRegion(uint32_t displayIndex, uint64_t offset, const void *src, size_t len);

} // namespace rdna4dcn
