// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_trace_ring.hpp: On-demand kernel GPU timeline trace ring controller.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include "../GarnetNativeABI.h"

namespace amdgpu {

struct BringupContext;

void trace_ring_init(BringupContext *ctx);
void trace_ring_teardown();
void trace_ring_on_client_close(const void *ownerTag);
bool trace_ring_enabled();

// Fast-path inline check: returns immediately when tracing is disabled (zero alloc).
void trace_ring_emit(uint32_t eventType, uint32_t engineId,
                     uint32_t sessionId, uint32_t pid,
                     uint64_t seqno, uint64_t arg0, uint64_t arg1,
                     uint32_t flags = 0u);

IOReturn n1c_trace_ctrl(bool isAdmin, const void *ownerTag,
                        const rdna4n_trace_ctrl_in *in, rdna4n_trace_ctrl_out *out);
IOReturn n1c_trace_read(bool isAdmin, const void *ownerTag,
                        rdna4n_trace_read_out *out);

} // namespace amdgpu
