//
//  garnet_telemetry.hpp - demand-triggered async SMU/THM telemetry v2 controller
//  and lockless atomic VRAM/sysmem snapshot publisher for Garnet.kext.
//
#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include "../GarnetMetalOps.h"

namespace amdgpu {

struct DeviceContext;
struct SMUContext;
struct BringupContext;

void telemetry_v2_init(DeviceContext &dev, SMUContext &smu,
                       uint32_t thmBaseDword, uint64_t rmmioSize);
void telemetry_v2_arm(bool ready);
void telemetry_v2_quiesce();
void telemetry_v2_teardown();

void telemetry_v2_update_vram(uint64_t realVramBytes, uint64_t poolFreeBytes, uint64_t poolUsedBytes);
void telemetry_v2_update_vram_largest_free(uint64_t largestFreeBytes, uint64_t slabFreeBytes = 0ull);
void telemetry_v2_sync_vram(const BringupContext *ctx);
void telemetry_v2_add_sys(uint64_t bytes);
void telemetry_v2_sub_sys(uint64_t bytes);

// Strictly lockless (<100 ns): seqlock read + atomic memory counters + non-blocking
// async refresh kickoff when snapshot age >= 1 s.
int32_t telemetry_v2_read(GarnetTelemetryV2 *out);
int32_t telemetry_v3_read(GarnetTelemetryV3 *out);

} // namespace amdgpu
