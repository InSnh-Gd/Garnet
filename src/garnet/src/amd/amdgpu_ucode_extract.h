// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) 2026 Geramy Loveless (upstream lemonade-sdk/mac-amdgpu,
//     dext/amdgpu/amdgpu_ucode_extract.h @ 99f17badeb85d1596ed0487993d09d05fa812fa5).
//
// Per-IP firmware container extractor mapping AMD .bin blobs to PSP LOAD_IP_FW
// payload slices, plus VCN 5.0.0 firmware parser.

#pragma once

#include <stdint.h>

namespace amdgpu {

constexpr uint32_t kMaxUcodePayloadsPerFile = 16u;

constexpr uint64_t kHostFwFile_SDMA     = 0x200u + 0u;
constexpr uint64_t kHostFwFile_RLC      = 0x200u + 1u;
constexpr uint64_t kHostFwFile_IMU      = 0x200u + 2u;
constexpr uint64_t kHostFwFile_MES_UNI  = 0x200u + 3u;
constexpr uint64_t kHostFwFile_CP_PFP   = 0x200u + 4u;
constexpr uint64_t kHostFwFile_CP_ME    = 0x200u + 5u;
constexpr uint64_t kHostFwFile_CP_MEC   = 0x200u + 6u;
constexpr uint64_t kHostFwFile_DCN_DMUB = 0x200u + 7u;

struct UcodePayload {
    uint32_t fw_type;
    uint32_t offset_bytes;
    uint32_t size_bytes;
};

struct VcnFirmware {
    uint32_t       version = 0;
    const uint8_t *payload = nullptr;
    uint32_t       size    = 0;
};

uint32_t amdgpu_ucode_extract(uint64_t hostFwType,
                              const uint8_t *bin,
                              uint64_t size_bytes,
                              UcodePayload out[kMaxUcodePayloadsPerFile]);

bool vcn_firmware_parse(const uint8_t *bin,
                        uint64_t size_bytes,
                        VcnFirmware &out);

} // namespace amdgpu
