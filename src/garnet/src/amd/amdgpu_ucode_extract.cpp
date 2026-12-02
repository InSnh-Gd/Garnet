// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) 2026 Geramy Loveless (upstream lemonade-sdk/mac-amdgpu,
//     dext/amdgpu/amdgpu_ucode_extract.cpp @ 99f17badeb85d1596ed0487993d09d05fa812fa5).
//
// Per-IP firmware container extractor for RDNA4 / GFX12 (SDMA v3.0, RLC v2.x,
// IMU v1.0, RS64 CP v2.0, Uni-MES v1.0, DCN 4.01 DMCUB v1.0, and VCN 5.0.0).

#include "amdgpu_ucode_extract.h"
#include "amdgpu_ucode_psp.h"
#include "amdgpu_psp.h"

#include <stdint.h>
#include <string.h>

namespace amdgpu {

namespace {

inline bool within(uint64_t off, uint64_t sz, uint64_t file_size) {
    if (sz == 0) return false;
    if (off >= file_size) return false;
    if (sz > file_size - off) return false;
    return true;
}

inline uint32_t push(UcodePayload out[], uint32_t count,
                     uint32_t fw_type,
                     uint64_t offset, uint64_t size,
                     uint64_t file_size) {
    if (count >= kMaxUcodePayloadsPerFile) return count;
    if (!within(offset, size, file_size)) return count;
    out[count].fw_type      = fw_type;
    out[count].offset_bytes = static_cast<uint32_t>(offset);
    out[count].size_bytes   = static_cast<uint32_t>(size);
    return count + 1u;
}

uint32_t extract_sdma(const uint8_t *bin, uint64_t size, UcodePayload out[]) {
    if (size < sizeof(sdma_firmware_header_v3_0)) return 0;
    sdma_firmware_header_v3_0 hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    if (hdr.header.header_version_major != 3u) return 0;
    return push(out, 0, PSPGfxFwType::SDMA_UCODE_TH0,
                hdr.header.ucode_array_offset_bytes,
                hdr.ucode_size_bytes, size);
}

uint32_t extract_rlc(const uint8_t *bin, uint64_t size, UcodePayload out[]) {
    if (size < sizeof(rlc_firmware_header_v2_0)) return 0;
    rlc_firmware_header_v2_0 hv2_0 {};
    memcpy(&hv2_0, bin, sizeof(hv2_0));
    const uint16_t maj = hv2_0.header.header_version_major;
    const uint16_t mnr = hv2_0.header.header_version_minor;
    if (maj != 2u) return 0;

    uint32_t n = 0;

    if (mnr == 4u && size >= sizeof(rlc_firmware_header_v2_4)) {
        rlc_firmware_header_v2_4 hv2_4 {};
        memcpy(&hv2_4, bin, sizeof(hv2_4));
        n = push(out, n, PSPGfxFwType::GLOBAL_TAP_DELAYS,
                 hv2_4.global_tap_delays_ucode_offset_bytes,
                 hv2_4.global_tap_delays_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::SE0_TAP_DELAYS,
                 hv2_4.se0_tap_delays_ucode_offset_bytes,
                 hv2_4.se0_tap_delays_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::SE1_TAP_DELAYS,
                 hv2_4.se1_tap_delays_ucode_offset_bytes,
                 hv2_4.se1_tap_delays_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::SE2_TAP_DELAYS,
                 hv2_4.se2_tap_delays_ucode_offset_bytes,
                 hv2_4.se2_tap_delays_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::SE3_TAP_DELAYS,
                 hv2_4.se3_tap_delays_ucode_offset_bytes,
                 hv2_4.se3_tap_delays_ucode_size_bytes, size);
    }

    if (mnr >= 1u && size >= sizeof(rlc_firmware_header_v2_1)) {
        rlc_firmware_header_v2_1 hv2_1 {};
        memcpy(&hv2_1, bin, sizeof(hv2_1));
        n = push(out, n, PSPGfxFwType::RLC_RESTORE_LIST_SRM_CNTL,
                 hv2_1.save_restore_list_cntl_offset_bytes,
                 hv2_1.save_restore_list_cntl_size_bytes, size);
        n = push(out, n, PSPGfxFwType::RLC_RESTORE_LIST_GPM_MEM,
                 hv2_1.save_restore_list_gpm_offset_bytes,
                 hv2_1.save_restore_list_gpm_size_bytes, size);
        n = push(out, n, PSPGfxFwType::RLC_RESTORE_LIST_SRM_MEM,
                 hv2_1.save_restore_list_srm_offset_bytes,
                 hv2_1.save_restore_list_srm_size_bytes, size);
    }

    if (mnr >= 2u && size >= sizeof(rlc_firmware_header_v2_2)) {
        rlc_firmware_header_v2_2 hv2_2 {};
        memcpy(&hv2_2, bin, sizeof(hv2_2));
        n = push(out, n, PSPGfxFwType::RLC_IRAM,
                 hv2_2.rlc_iram_ucode_offset_bytes,
                 hv2_2.rlc_iram_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::RLC_DRAM_BOOT,
                 hv2_2.rlc_dram_ucode_offset_bytes,
                 hv2_2.rlc_dram_ucode_size_bytes, size);
    }

    if (mnr == 3u && size >= sizeof(rlc_firmware_header_v2_3)) {
        rlc_firmware_header_v2_3 hv2_3 {};
        memcpy(&hv2_3, bin, sizeof(hv2_3));
        n = push(out, n, PSPGfxFwType::RLC_P,
                 hv2_3.rlcp_ucode_offset_bytes,
                 hv2_3.rlcp_ucode_size_bytes, size);
        n = push(out, n, PSPGfxFwType::RLC_V,
                 hv2_3.rlcv_ucode_offset_bytes,
                 hv2_3.rlcv_ucode_size_bytes, size);
    }

    // RLC_G MUST be emitted last because psp_load_non_psp_fw kicks
    // psp_rlc_autoload_start immediately after RLC_G loads.
    n = push(out, n, PSPGfxFwType::RLC_G,
             hv2_0.header.ucode_array_offset_bytes,
             hv2_0.header.ucode_size_bytes, size);

    return n;
}

uint32_t extract_imu(const uint8_t *bin, uint64_t size, UcodePayload out[]) {
    if (size < sizeof(imu_firmware_header_v1_0)) return 0;
    imu_firmware_header_v1_0 hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    if (hdr.header.header_version_major != 1u) return 0;
    uint32_t n = 0;
    n = push(out, n, PSPGfxFwType::IMU_I,
             hdr.header.ucode_array_offset_bytes,
             hdr.imu_iram_ucode_size_bytes, size);
    n = push(out, n, PSPGfxFwType::IMU_D,
             static_cast<uint64_t>(hdr.header.ucode_array_offset_bytes) +
                 hdr.imu_iram_ucode_size_bytes,
             hdr.imu_dram_ucode_size_bytes, size);
    return n;
}

enum class RS64Family { PFP, ME, MEC };

uint32_t extract_cp_rs64(const uint8_t *bin, uint64_t size,
                         RS64Family family, UcodePayload out[]) {
    if (size < sizeof(gfx_firmware_header_v2_0)) return 0;
    gfx_firmware_header_v2_0 hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    if (hdr.header.header_version_major != 2u) return 0;

    uint32_t ucode_fw_type = 0;
    uint32_t stack_fw_types[4] = { 0, 0, 0, 0 };
    uint32_t num_stacks = 0;

    switch (family) {
    case RS64Family::PFP:
        ucode_fw_type     = PSPGfxFwType::RS64_PFP;
        stack_fw_types[0] = PSPGfxFwType::RS64_PFP_P0;
        num_stacks        = 1u;
        break;
    case RS64Family::ME:
        ucode_fw_type     = PSPGfxFwType::RS64_ME;
        stack_fw_types[0] = PSPGfxFwType::RS64_ME_P0;
        num_stacks        = 1u;
        break;
    case RS64Family::MEC:
        ucode_fw_type     = PSPGfxFwType::RS64_MEC;
        stack_fw_types[0] = PSPGfxFwType::RS64_MEC_P0;
        stack_fw_types[1] = PSPGfxFwType::RS64_MEC_P1;
        num_stacks        = 2u;
        break;
    }

    uint32_t n = 0;
    n = push(out, n, ucode_fw_type,
             hdr.header.ucode_array_offset_bytes,
             hdr.ucode_size_bytes, size);
    for (uint32_t i = 0; i < num_stacks; ++i) {
        n = push(out, n, stack_fw_types[i],
                 hdr.data_offset_bytes,
                 hdr.data_size_bytes, size);
    }
    return n;
}

uint32_t extract_mes(const uint8_t *bin, uint64_t size, UcodePayload out[]) {
    if (size < sizeof(mes_firmware_header_v1_0)) return 0;
    mes_firmware_header_v1_0 hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    if (hdr.header.header_version_major != 1u) return 0;
    uint32_t n = 0;
    n = push(out, n, PSPGfxFwType::CP_MES,
             hdr.mes_ucode_offset_bytes,
             hdr.mes_ucode_size_bytes, size);
    n = push(out, n, PSPGfxFwType::CP_MES_DATA,
             hdr.mes_ucode_data_offset_bytes,
             hdr.mes_ucode_data_size_bytes, size);
    n = push(out, n, PSPGfxFwType::CP_MES_KIQ,
             hdr.mes_ucode_offset_bytes,
             hdr.mes_ucode_size_bytes, size);
    n = push(out, n, PSPGfxFwType::MES_KIQ_STACK,
             hdr.mes_ucode_data_offset_bytes,
             hdr.mes_ucode_data_size_bytes, size);
    return n;
}

uint32_t extract_dmub(const uint8_t *bin, uint64_t size, UcodePayload out[]) {
    if (size < sizeof(dmcub_firmware_header_v1_0)) return 0;
    dmcub_firmware_header_v1_0 hdr {};
    memcpy(&hdr, bin, sizeof(hdr));

    if (hdr.header.header_version_major != 1u || hdr.header.header_version_minor != 0u) return 0;
    if (hdr.header.ip_version_major != 4u) return 0;
    if (hdr.header.header_size_bytes < sizeof(dmcub_firmware_header_v1_0)) return 0;
    if (hdr.header.ucode_array_offset_bytes < hdr.header.header_size_bytes) return 0;
    if (hdr.header.size_bytes != size) return 0;
    if (hdr.bss_data_bytes != 0u) return 0;
    // Signed PSP DMUB images carry a 256-byte PSP header + code + >= 256-byte
    // signature footer; reject truncated payloads <= 512 bytes.
    if (hdr.inst_const_bytes <= 512u) return 0;
    if (hdr.header.ucode_size_bytes != hdr.inst_const_bytes) return 0;
    const uint64_t off = hdr.header.ucode_array_offset_bytes;
    const uint64_t len = hdr.inst_const_bytes;
    if (off > size || len > size - off || off + len != size) return 0;

    return push(out, 0, PSPGfxFwType::DMUB, off, len, size);
}

uint32_t extract_common_header(uint32_t psp_fw_type,
                               const uint8_t *bin, uint64_t size,
                               UcodePayload out[]) {
    if (size < sizeof(common_firmware_header)) return 0;
    common_firmware_header hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    return push(out, 0, psp_fw_type,
                hdr.ucode_array_offset_bytes,
                hdr.ucode_size_bytes, size);
}

} // anonymous namespace

uint32_t amdgpu_ucode_extract(uint64_t hostFwType,
                              const uint8_t *bin, uint64_t size_bytes,
                              UcodePayload out[kMaxUcodePayloadsPerFile]) {
    if (bin == nullptr || size_bytes == 0 || out == nullptr) return 0;
    memset(out, 0, sizeof(UcodePayload) * kMaxUcodePayloadsPerFile);

    switch (hostFwType) {
    case kHostFwFile_SDMA:     return extract_sdma(bin, size_bytes, out);
    case kHostFwFile_RLC:      return extract_rlc(bin, size_bytes, out);
    case kHostFwFile_IMU:      return extract_imu(bin, size_bytes, out);
    case kHostFwFile_MES_UNI:  return extract_mes(bin, size_bytes, out);
    case kHostFwFile_CP_PFP:   return extract_cp_rs64(bin, size_bytes, RS64Family::PFP, out);
    case kHostFwFile_CP_ME:    return extract_cp_rs64(bin, size_bytes, RS64Family::ME, out);
    case kHostFwFile_CP_MEC:   return extract_cp_rs64(bin, size_bytes, RS64Family::MEC, out);
    case kHostFwFile_DCN_DMUB: return extract_dmub(bin, size_bytes, out);
    default:
        break;
    }

    if (hostFwType >= 0x100u && hostFwType < 0x200u) {
        const uint32_t psp_fw_type = static_cast<uint32_t>(hostFwType - 0x100u);

        if (psp_fw_type == PSPGfxFwType::SDMA_UCODE_TH0) {
            return extract_sdma(bin, size_bytes, out);
        }

        if (psp_fw_type == PSPGfxFwType::CP_MES ||
            psp_fw_type == PSPGfxFwType::CP_MES_DATA) {
            UcodePayload all[kMaxUcodePayloadsPerFile] = {};
            const uint32_t total = extract_mes(bin, size_bytes, all);
            uint32_t n = 0;
            for (uint32_t i = 0; i < total; ++i) {
                if (all[i].fw_type == psp_fw_type) out[n++] = all[i];
            }
            return n;
        }

        if (psp_fw_type >= PSPGfxFwType::RS64_PFP &&
            psp_fw_type <= PSPGfxFwType::RS64_MEC_P3) {
            RS64Family fam = RS64Family::MEC;
            if (psp_fw_type == PSPGfxFwType::RS64_PFP ||
                psp_fw_type == PSPGfxFwType::RS64_PFP_P0 ||
                psp_fw_type == PSPGfxFwType::RS64_PFP_P1) {
                fam = RS64Family::PFP;
            } else if (psp_fw_type == PSPGfxFwType::RS64_ME ||
                       psp_fw_type == PSPGfxFwType::RS64_ME_P0 ||
                       psp_fw_type == PSPGfxFwType::RS64_ME_P1) {
                fam = RS64Family::ME;
            }
            UcodePayload all[kMaxUcodePayloadsPerFile] = {};
            const uint32_t total = extract_cp_rs64(bin, size_bytes, fam, all);
            uint32_t n = 0;
            for (uint32_t i = 0; i < total; ++i) {
                if (all[i].fw_type == psp_fw_type) out[n++] = all[i];
            }
            return n;
        }

        if (psp_fw_type == PSPGfxFwType::IMU_I ||
            psp_fw_type == PSPGfxFwType::IMU_D) {
            UcodePayload all[kMaxUcodePayloadsPerFile] = {};
            const uint32_t total = extract_imu(bin, size_bytes, all);
            uint32_t n = 0;
            for (uint32_t i = 0; i < total; ++i) {
                if (all[i].fw_type == psp_fw_type) out[n++] = all[i];
            }
            return n;
        }

        return extract_common_header(psp_fw_type, bin, size_bytes, out);
    }

    return 0;
}

bool vcn_firmware_parse(const uint8_t *bin, uint64_t size_bytes, VcnFirmware &out) {
    out = {};
    if (bin == nullptr || size_bytes < sizeof(common_firmware_header)) return false;

    common_firmware_header hdr {};
    memcpy(&hdr, bin, sizeof(hdr));
    if (hdr.header_version_major != 1u) return false;
    if (hdr.ip_version_major != 5u) return false;
    if (hdr.ucode_size_bytes == 0u) return false;
    if (hdr.ucode_array_offset_bytes < sizeof(common_firmware_header)) return false;
    if (hdr.ucode_array_offset_bytes > size_bytes) return false;
    if (hdr.ucode_size_bytes > size_bytes - hdr.ucode_array_offset_bytes) return false;

    out.version = hdr.ucode_version;
    out.payload = bin + hdr.ucode_array_offset_bytes;
    out.size    = hdr.ucode_size_bytes;
    return true;
}

} // namespace amdgpu
