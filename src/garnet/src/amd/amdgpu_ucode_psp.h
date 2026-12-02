// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Copyright (c) 2026 Geramy Loveless (upstream lemonade-sdk/mac-amdgpu,
//     dext/amdgpu/amdgpu_ucode_psp.h @ 99f17badeb85d1596ed0487993d09d05fa812fa5).
// Copyright (c) Advanced Micro Devices, Inc. (Linux amdgpu_ucode.h / amdgpu_psp.h).
//
// Packed AMD firmware binary header structures and PSP bootloader command codes.

#pragma once

#include <stdint.h>

namespace amdgpu {

struct common_firmware_header {
    uint32_t size_bytes;
    uint32_t header_size_bytes;
    uint16_t header_version_major;
    uint16_t header_version_minor;
    uint16_t ip_version_major;
    uint16_t ip_version_minor;
    uint32_t ucode_version;
    uint32_t ucode_size_bytes;
    uint32_t ucode_array_offset_bytes;
    uint32_t crc32;
} __attribute__((packed));
static_assert(sizeof(common_firmware_header) == 32,
              "common_firmware_header must be 32 bytes");

struct psp_fw_legacy_bin_desc {
    uint32_t fw_version;
    uint32_t offset_bytes;
    uint32_t size_bytes;
} __attribute__((packed));
static_assert(sizeof(psp_fw_legacy_bin_desc) == 12,
              "psp_fw_legacy_bin_desc must be 12 bytes");

struct psp_firmware_header_v1_0 {
    common_firmware_header header;
    psp_fw_legacy_bin_desc sos;
} __attribute__((packed));

struct psp_firmware_header_v1_1 {
    psp_firmware_header_v1_0 v1_0;
    psp_fw_legacy_bin_desc   toc;
    psp_fw_legacy_bin_desc   kdb;
} __attribute__((packed));

struct psp_firmware_header_v1_2 {
    psp_firmware_header_v1_0 v1_0;
    psp_fw_legacy_bin_desc   res;
    psp_fw_legacy_bin_desc   kdb;
} __attribute__((packed));

struct psp_firmware_header_v1_3 {
    psp_firmware_header_v1_1 v1_1;
    psp_fw_legacy_bin_desc   spl;
    psp_fw_legacy_bin_desc   rl;
    psp_fw_legacy_bin_desc   sys_drv_aux;
    psp_fw_legacy_bin_desc   sos_aux;
} __attribute__((packed));

struct psp_fw_bin_desc {
    uint32_t fw_type;
    uint32_t fw_version;
    uint32_t offset_bytes;
    uint32_t size_bytes;
} __attribute__((packed));
static_assert(sizeof(psp_fw_bin_desc) == 16,
              "psp_fw_bin_desc must be 16 bytes");

enum psp_fw_type {
    PSP_FW_TYPE_UNKOWN           = 0,
    PSP_FW_TYPE_PSP_SOS          = 1,
    PSP_FW_TYPE_PSP_SYS_DRV      = 2,
    PSP_FW_TYPE_PSP_KDB          = 3,
    PSP_FW_TYPE_PSP_TOC          = 4,
    PSP_FW_TYPE_PSP_SPL          = 5,
    PSP_FW_TYPE_PSP_RL           = 6,
    PSP_FW_TYPE_PSP_SOC_DRV      = 7,
    PSP_FW_TYPE_PSP_INTF_DRV     = 8,
    PSP_FW_TYPE_PSP_DBG_DRV      = 9,
    PSP_FW_TYPE_PSP_RAS_DRV      = 10,
    PSP_FW_TYPE_PSP_IPKEYMGR_DRV = 11,
    PSP_FW_TYPE_PSP_SPDM_DRV     = 12,
    PSP_FW_TYPE_MAX_INDEX,
};

struct psp_firmware_header_v2_0 {
    common_firmware_header header;
    uint32_t               psp_fw_bin_count;
    psp_fw_bin_desc        psp_fw_bin[];
} __attribute__((packed));

struct psp_firmware_header_v2_1 {
    common_firmware_header header;
    uint32_t               psp_fw_bin_count;
    uint32_t               psp_aux_fw_bin_index;
    psp_fw_bin_desc        psp_fw_bin[];
} __attribute__((packed));

enum ta_fw_type {
    TA_FW_TYPE_UNKOWN            = 0,
    TA_FW_TYPE_PSP_ASD           = 1,
    TA_FW_TYPE_PSP_XGMI          = 2,
    TA_FW_TYPE_PSP_RAS           = 3,
    TA_FW_TYPE_PSP_HDCP          = 4,
    TA_FW_TYPE_PSP_DTM           = 5,
    TA_FW_TYPE_PSP_RAP           = 6,
    TA_FW_TYPE_PSP_SECUREDISPLAY = 7,
    TA_FW_TYPE_PSP_XGMI_AUX      = 8,
    TA_FW_TYPE_MAX_INDEX,
};

struct ta_firmware_header_v2_0 {
    common_firmware_header header;
    uint32_t               ta_fw_bin_count;
    psp_fw_bin_desc        ta_fw_bin[];
} __attribute__((packed));

struct gfx_firmware_header_v1_0 {
    common_firmware_header header;
    uint32_t ucode_feature_version;
    uint32_t jt_offset;
    uint32_t jt_size;
} __attribute__((packed));
static_assert(sizeof(gfx_firmware_header_v1_0) == 44,
              "gfx_firmware_header_v1_0 must be 44 bytes");

struct gfx_firmware_header_v2_0 {
    common_firmware_header header;
    uint32_t ucode_feature_version;
    uint32_t ucode_size_bytes;
    uint32_t ucode_offset_bytes;
    uint32_t data_size_bytes;
    uint32_t data_offset_bytes;
    uint32_t ucode_start_addr_lo;
    uint32_t ucode_start_addr_hi;
} __attribute__((packed));
static_assert(sizeof(gfx_firmware_header_v2_0) == 60,
              "gfx_firmware_header_v2_0 must be 60 bytes");

struct mes_firmware_header_v1_0 {
    common_firmware_header header;
    uint32_t mes_ucode_version;
    uint32_t mes_ucode_size_bytes;
    uint32_t mes_ucode_offset_bytes;
    uint32_t mes_ucode_data_version;
    uint32_t mes_ucode_data_size_bytes;
    uint32_t mes_ucode_data_offset_bytes;
    uint32_t mes_uc_start_addr_lo;
    uint32_t mes_uc_start_addr_hi;
    uint32_t mes_data_start_addr_lo;
    uint32_t mes_data_start_addr_hi;
} __attribute__((packed));
static_assert(sizeof(mes_firmware_header_v1_0) == 72,
              "mes_firmware_header_v1_0 must be 72 bytes");

struct rlc_firmware_header_v2_0 {
    common_firmware_header header;
    uint32_t ucode_feature_version;
    uint32_t jt_offset;
    uint32_t jt_size;
    uint32_t save_and_restore_offset;
    uint32_t clear_state_descriptor_offset;
    uint32_t avail_scratch_ram_locations;
    uint32_t reg_restore_list_size;
    uint32_t reg_list_format_start;
    uint32_t reg_list_format_separate_start;
    uint32_t starting_offsets_start;
    uint32_t reg_list_format_size_bytes;
    uint32_t reg_list_format_array_offset_bytes;
    uint32_t reg_list_size_bytes;
    uint32_t reg_list_array_offset_bytes;
    uint32_t reg_list_format_separate_size_bytes;
    uint32_t reg_list_format_separate_array_offset_bytes;
    uint32_t reg_list_separate_size_bytes;
    uint32_t reg_list_separate_array_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(rlc_firmware_header_v2_0) == 104,
              "rlc_firmware_header_v2_0 must be 104 bytes");

struct rlc_firmware_header_v2_1 {
    rlc_firmware_header_v2_0 v2_0;
    uint32_t reg_list_format_direct_reg_list_length;
    uint32_t save_restore_list_cntl_ucode_ver;
    uint32_t save_restore_list_cntl_feature_ver;
    uint32_t save_restore_list_cntl_size_bytes;
    uint32_t save_restore_list_cntl_offset_bytes;
    uint32_t save_restore_list_gpm_ucode_ver;
    uint32_t save_restore_list_gpm_feature_ver;
    uint32_t save_restore_list_gpm_size_bytes;
    uint32_t save_restore_list_gpm_offset_bytes;
    uint32_t save_restore_list_srm_ucode_ver;
    uint32_t save_restore_list_srm_feature_ver;
    uint32_t save_restore_list_srm_size_bytes;
    uint32_t save_restore_list_srm_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(rlc_firmware_header_v2_1) ==
                  sizeof(rlc_firmware_header_v2_0) + 52,
              "rlc_firmware_header_v2_1 must be v2_0 + 52 bytes");

struct rlc_firmware_header_v2_2 {
    rlc_firmware_header_v2_1 v2_1;
    uint32_t rlc_iram_ucode_size_bytes;
    uint32_t rlc_iram_ucode_offset_bytes;
    uint32_t rlc_dram_ucode_size_bytes;
    uint32_t rlc_dram_ucode_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(rlc_firmware_header_v2_2) ==
                  sizeof(rlc_firmware_header_v2_1) + 16,
              "rlc_firmware_header_v2_2 must be v2_1 + 16 bytes");

struct rlc_firmware_header_v2_3 {
    rlc_firmware_header_v2_2 v2_2;
    uint32_t rlcp_ucode_version;
    uint32_t rlcp_ucode_feature_version;
    uint32_t rlcp_ucode_size_bytes;
    uint32_t rlcp_ucode_offset_bytes;
    uint32_t rlcv_ucode_version;
    uint32_t rlcv_ucode_feature_version;
    uint32_t rlcv_ucode_size_bytes;
    uint32_t rlcv_ucode_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(rlc_firmware_header_v2_3) ==
                  sizeof(rlc_firmware_header_v2_2) + 32,
              "rlc_firmware_header_v2_3 must be v2_2 + 32 bytes");

struct rlc_firmware_header_v2_4 {
    rlc_firmware_header_v2_3 v2_3;
    uint32_t global_tap_delays_ucode_size_bytes;
    uint32_t global_tap_delays_ucode_offset_bytes;
    uint32_t se0_tap_delays_ucode_size_bytes;
    uint32_t se0_tap_delays_ucode_offset_bytes;
    uint32_t se1_tap_delays_ucode_size_bytes;
    uint32_t se1_tap_delays_ucode_offset_bytes;
    uint32_t se2_tap_delays_ucode_size_bytes;
    uint32_t se2_tap_delays_ucode_offset_bytes;
    uint32_t se3_tap_delays_ucode_size_bytes;
    uint32_t se3_tap_delays_ucode_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(rlc_firmware_header_v2_4) ==
                  sizeof(rlc_firmware_header_v2_3) + 40,
              "rlc_firmware_header_v2_4 must be v2_3 + 40 bytes");

struct sdma_firmware_header_v3_0 {
    common_firmware_header header;
    uint32_t ucode_feature_version;
    uint32_t ucode_offset_bytes;
    uint32_t ucode_size_bytes;
} __attribute__((packed));
static_assert(sizeof(sdma_firmware_header_v3_0) == 44,
              "sdma_firmware_header_v3_0 must be 44 bytes");

struct imu_firmware_header_v1_0 {
    common_firmware_header header;
    uint32_t imu_iram_ucode_size_bytes;
    uint32_t imu_iram_ucode_offset_bytes;
    uint32_t imu_dram_ucode_size_bytes;
    uint32_t imu_dram_ucode_offset_bytes;
} __attribute__((packed));
static_assert(sizeof(imu_firmware_header_v1_0) == 48,
              "imu_firmware_header_v1_0 must be 48 bytes");

struct dmcub_firmware_header_v1_0 {
    common_firmware_header header;
    uint32_t inst_const_bytes;
    uint32_t bss_data_bytes;
} __attribute__((packed));
static_assert(sizeof(dmcub_firmware_header_v1_0) == 40,
              "dmcub_firmware_header_v1_0 must be 40 bytes");

enum psp_bootloader_cmd_e {
    PSP_BL__LOAD_SYSDRV        = 0x10000,
    PSP_BL__LOAD_SOSDRV        = 0x20000,
    PSP_BL__LOAD_KEY_DATABASE  = 0x80000,
    PSP_BL__LOAD_SOCDRV        = 0xB0000,
    PSP_BL__LOAD_DBGDRV        = 0xC0000,
    PSP_BL__LOAD_HADDRV        = 0xC0000,
    PSP_BL__LOAD_INTFDRV       = 0xD0000,
    PSP_BL__LOAD_RASDRV        = 0xE0000,
    PSP_BL__LOAD_IPKEYMGRDRV   = 0xF0000,
    PSP_BL__DRAM_LONG_TRAIN    = 0x100000,
    PSP_BL__DRAM_SHORT_TRAIN   = 0x200000,
    PSP_BL__LOAD_TOS_SPL_TABLE = 0x10000000,
    PSP_BL__LOAD_SPDMDRV       = 0x20000000,
};

} // namespace amdgpu
