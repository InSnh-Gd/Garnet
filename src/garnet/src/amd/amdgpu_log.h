// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Logging macro bridge for AMD IP bring-up modules, forwarding to Garnet's
// circular kernel log ring (rdna4_log.h).

#pragma once

#include "rdna4_log.h"

#ifndef AMDGPU_LOG
#define AMDGPU_LOG(tag, fmt, ...) \
    ::amdgpu::rdna4_logf("Garnet: " tag ": " fmt, ##__VA_ARGS__)
#endif

#ifndef DISC_LOG
#define DISC_LOG(fmt, ...)     AMDGPU_LOG("disc", fmt, ##__VA_ARGS__)
#endif
#ifndef DOORBELL_LOG
#define DOORBELL_LOG(fmt, ...) AMDGPU_LOG("doorbell", fmt, ##__VA_ARGS__)
#endif
#ifndef SYSMEM_LOG
#define SYSMEM_LOG(fmt, ...)   AMDGPU_LOG("sysmem", fmt, ##__VA_ARGS__)
#endif
#ifndef GART_LOG
#define GART_LOG(fmt, ...)     AMDGPU_LOG("gart", fmt, ##__VA_ARGS__)
#endif
#ifndef GMC_LOG
#define GMC_LOG(fmt, ...)      AMDGPU_LOG("gmc", fmt, ##__VA_ARGS__)
#endif
#ifndef UCODE_LOG
#define UCODE_LOG(fmt, ...)    AMDGPU_LOG("ucode", fmt, ##__VA_ARGS__)
#endif
#ifndef PSP_LOG
#define PSP_LOG(fmt, ...)      AMDGPU_LOG("psp", fmt, ##__VA_ARGS__)
#endif
#ifndef SMU_LOG
#define SMU_LOG(fmt, ...)      AMDGPU_LOG("smu", fmt, ##__VA_ARGS__)
#endif
#ifndef IMU_LOG
#define IMU_LOG(fmt, ...)      AMDGPU_LOG("imu", fmt, ##__VA_ARGS__)
#endif
#ifndef IH_LOG
#define IH_LOG(fmt, ...)       AMDGPU_LOG("ih", fmt, ##__VA_ARGS__)
#endif
#ifndef RLC_LOG
#define RLC_LOG(fmt, ...)      AMDGPU_LOG("rlc", fmt, ##__VA_ARGS__)
#endif
#ifndef GFX_LOG
#define GFX_LOG(fmt, ...)      AMDGPU_LOG("gfx", fmt, ##__VA_ARGS__)
#endif
#ifndef MES_LOG
#define MES_LOG(fmt, ...)      AMDGPU_LOG("mes", fmt, ##__VA_ARGS__)
#endif
#ifndef CP_LOG
#define CP_LOG(fmt, ...)       AMDGPU_LOG("cp", fmt, ##__VA_ARGS__)
#endif
#ifndef SDMA_LOG
#define SDMA_LOG(fmt, ...)     AMDGPU_LOG("sdma", fmt, ##__VA_ARGS__)
#endif
#ifndef NBIF_LOG
#define NBIF_LOG(fmt, ...)     AMDGPU_LOG("nbif", fmt, ##__VA_ARGS__)
#endif
#ifndef INIT_LOG
#define INIT_LOG(fmt, ...)     AMDGPU_LOG("init", fmt, ##__VA_ARGS__)
#endif
#ifndef COMPUTE_LOG
#define COMPUTE_LOG(fmt, ...)  AMDGPU_LOG("compute", fmt, ##__VA_ARGS__)
#endif
