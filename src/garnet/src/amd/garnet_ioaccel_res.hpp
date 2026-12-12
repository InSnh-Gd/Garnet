// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel IOAccelResource2 / GarnetVidMemory shared VRAM registry, runtime
// offset prober wiring, GART-staged SDMA pageon/pageoff, and 'GRNT' ABI 2.2
// selectors 59 (IOACCEL_RES_IMPORT) and 60 (IOACCEL_RES_SYNC_STATE).

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>
#include <mach/mach_types.h>

#include "../GarnetNativeABI.h"
#include "amdgpu_sdma.h"
#include "native_s1c.h"

namespace amdgpu {
namespace ioaccel_res {

using S3PushRangeFn = bool (*)(void *ctx, uint64_t mc, uint64_t size, bool hi);

// True when default-ON (unless garnet-ioaccel-res=0), GPU not hung, and offset prober is kValid.
bool is_enabled();

// True when RDNA4N_CAP_IOACCEL_RES should be advertised in GET_INFO (kUnprobed/kProbing/kValid,
// false when garnet-ioaccel-res=0, GPU hung, or prober failed closed).
bool is_cap_advertised();

// True once GarnetOffsetProber has latched kValid across all core pointer checks.
bool is_prober_valid();
bool note_display_source(void *res, void *surface, bool primary, void *md);

void shutdown();

// vhook dispatch for GARNET_VC_RESOURCE (18, 40, 46, 47, 55, 57, 62) and
// GARNET_VC_VIDMEMORY (18, 43, 61, 62). Returns 1 if handled, 0 for legacy fallback.
int handle_vhook(uint32_t cls, uint32_t slot, void *self,
                 const uint64_t *args, uint32_t nargs, uint64_t *ret);

// mm_hook dispatch for GARNET_MM_{COMMIT,RELEASE,UPDATE,FREE} (0..3).
int handle_mm_hook(uint32_t op, void *obj);

// 'GRNT' ABI 2.2 selectors 59 and 60.
IOReturn handle_import(const N1cRef &ref, task_t callerTask,
                       const rdna4n_ioaccel_res_import_in *in,
                       rdna4n_ioaccel_res_import_out *out);

IOReturn handle_sync_state(const N1cRef &ref, task_t callerTask,
                           const rdna4n_ioaccel_res_sync_in *in,
                           rdna4n_ioaccel_res_sync_out *out);

// Called by bo_release_locked() when a Session BO aliasing a GarnetSharedVramBo is freed.
void release_shared_bo(void *sharedBoPtr, bool leak);

// Called by n1c_s3_evict_vram() to register each unique live GarnetSharedVramBo once.
bool s3_collect_vram_ranges(S3PushRangeFn fn, void *ctx);

// Same-task retired VRAM recycle pool lifecycle hooks (VRAM pressure, session close, shutdown).
// flush_recycle_pool_pressure_locked() MUST be called with gVramPoolLock held.
void flush_recycle_pool_pressure_locked(uint64_t *outWaitGfx, uint64_t *outWaitKcq);
void flush_recycle_pool_pid(int32_t pid);
void flush_recycle_pool_all();

} // namespace ioaccel_res
} // namespace amdgpu
