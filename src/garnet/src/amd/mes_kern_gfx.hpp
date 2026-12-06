// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// mes_kern_gfx.hpp: Kernel wrapper for per-session MES hardware graphics queues.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>

namespace amdgpu {

struct BringupContext;

void     mes_kern_gfx_init(BringupContext &ctx, uint64_t parkRootPa);
void     mes_kern_gfx_set_park_root(uint64_t parkRootPa);
void     mes_kern_gfx_shutdown(BringupContext &ctx);
bool     mes_kern_gfx_any_in_flight();
bool     mes_kern_gfx_unmap_idle_for_gfxoff(BringupContext &ctx);
uint32_t mes_kern_gfx_s3_quiesce(BringupContext &ctx);
void     mes_kern_gfx_s3_resume(BringupContext &ctx);

} // namespace amdgpu
