// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#pragma once

#include <stdint.h>

#include "agdc_types.h"

uint32_t rdna4_agdc_native_control(uint64_t arg, uint64_t *out, unsigned count);

namespace rdna4dcn {
void agdcPublishVrrProperties(const char *rangeText, const char *stateText,
                              uint32_t minHz, uint32_t maxHz, bool active);
void agdcUpdatePrimaryDisplayState(const rdna4_agdc_port_state &state);
} // namespace rdna4dcn
