// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp.h: Kernel display latch, display transaction gate declarations,
// and WindowServer close-disarm / reload hooks.

#pragma once

#include <stdint.h>

class IOService;

namespace rdna4displaytxn {
bool begin(uint32_t kind, uint64_t expectedFbEntryID, uint64_t *token);
bool begin_fast(bool ackPriority, uint64_t *token, uint64_t expectedFbEntryID = 0u);
void end(uint64_t token);
bool held(void);
bool held_for(uint64_t expectedFbEntryID);
bool covers(uint32_t kind, uint64_t expectedFbEntryID);
void exclusive_wait(bool enter);
} // namespace rdna4displaytxn

// Display latch (default ON unless garnet-disp=0).
bool rdna4disp_latched_on(void);
void rdna4disp_latch_boot_args(void);

// Display hook entry point served through GarnetMetalOps::disp_hook.
int rdna4disp_hook(void *devCtx, uint32_t op, const uint64_t *args, uint32_t nargs, uint64_t *ret);

// WindowServer native-client close & GPU hang hooks.
void rdna4disp_on_ws_client_closed(bool closingIsWsSession);
void rdna4disp_on_hung_latched(void);
void rdna4disp_shutdown(void);

// Boot-sequencer helpers (replaces retired M6/AGDC/disp2 control verbs).
void rdna4disp_reload_open(void);
bool rdna4disp_arm(bool enable);
bool rdna4disp_is_armed(void);
