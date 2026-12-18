/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_gfx12_defs.h - Exact AMD GFX12 (Navi 44 / GFX1200 and Navi 48 / GFX1201)
 * PM4 Type-3 packet opcodes, register byte offsets, bitfields, and status codes
 * for progressive-fallback native compute and WindowServer 2D command builders.
 *
 * Hardware encodings verified against src/garnet/src/amd/compute_test.cpp,
 * cp_pm4_gfx12.h, amdgpu_pm4.h, garnet_submit_pure.h, native_buffer_pure.h,
 * gfx12_formats.h, sdma_gcr.h, and MIT-licensed AMD GFX12 register definitions.
 */
#ifndef GARNET_METAL_PM4_GM_PM4_GFX12_DEFS_H
#define GARNET_METAL_PM4_GM_PM4_GFX12_DEFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Supported RDNA 4 GC IP versions (packed (major<<16)|(minor<<8)|rev) ---- */
#define GM_PM4_GC_12_0_0_NAVI44       0x0C0000u /* GFX1200: RX 9060 / 9060 XT */
#define GM_PM4_GC_12_0_1_NAVI48       0x0C0001u /* GFX1201: RX 9070 / 9070 XT / GRE / R9700 */

/* AMDGPU ELF e_flags EF_AMDGPU_MACH architecture identifiers (LLVM/AMD ABI). */
#define GM_PM4_EF_AMDGPU_MACH_MASK    0x000000FFu
#define GM_PM4_EF_AMDGPU_MACH_GFX1200 0x00000048u
#define GM_PM4_EF_AMDGPU_MACH_GFX1201 0x0000004Eu

static inline uint32_t gm_pm4_elf_mach_for_gc(uint32_t gc_version) {
    if (gc_version == GM_PM4_GC_12_0_0_NAVI44) return GM_PM4_EF_AMDGPU_MACH_GFX1200;
    if (gc_version == GM_PM4_GC_12_0_1_NAVI48) return GM_PM4_EF_AMDGPU_MACH_GFX1201;
    return 0u;
}

static inline bool gm_pm4_gc_is_gfx12(uint32_t gc_version) {
    return gc_version == GM_PM4_GC_12_0_0_NAVI44 ||
           gc_version == GM_PM4_GC_12_0_1_NAVI48;
}

/* ---- Status & progressive-fallback reason codes ---- */
typedef enum {
    GM_PM4_OK              = 0,
    GM_PM4_FALLBACK_RADV   = 1,
    GM_PM4_ERR_INVALID_ARG = -1,
    GM_PM4_ERR_OOM         = -2,
    GM_PM4_ERR_IB_OVERFLOW = -3,
    GM_PM4_ERR_CORRUPT     = -4,
    GM_PM4_ERR_IO          = -5
} gm_pm4_status_t;

typedef enum {
    GM_PM4_FB_NONE                        = 0,
    GM_PM4_FB_KILL_SWITCH                 = 1,
    GM_PM4_FB_UNSUPPORTED_GPU             = 2,
    GM_PM4_FB_UNCACHED_SHADER             = 3,
    GM_PM4_FB_INVALID_SHADER_META         = 4,
    GM_PM4_FB_INDIRECT_CMD_BUFFER         = 5,
    GM_PM4_FB_UNSUPPORTED_TEXTURE_SAMPLER = 6,
    GM_PM4_FB_UNSUPPORTED_BINDING_COUNT   = 7,
    GM_PM4_FB_SCRATCH_REQUIRED            = 8,
    GM_PM4_FB_THREADGROUP_MEM_OVERFLOW    = 9,
    GM_PM4_FB_WS2D_COMPLEX_FILTER         = 10,
    GM_PM4_FB_WS2D_3D_PERSPECTIVE         = 11,
    GM_PM4_FB_WS2D_UNSUPPORTED_BLEND      = 12,
    GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT     = 13,
    GM_PM4_FB_WS2D_DEPTH_STENCIL          = 14,
    GM_PM4_FB_WS2D_MSAA_OR_MRT            = 15,
    GM_PM4_FB_WS2D_UNSUPPORTED_OP         = 16,
    GM_PM4_FB_IB_CAPACITY_EXCEEDED        = 17,
    GM_PM4_FB_SHARED_QUEUE_FORBIDDEN      = 18,
    GM_PM4_FB_WS2D_OPT_IN_REQUIRED        = 19,
    GM_PM4_FB_VA_OUTSIDE_ADDR32_HI        = 20,
    GM_PM4_FB_UNSUPPORTED_USER_SGPR       = 21,
    GM_PM4_FB_ACO_EXPORT_FAILED           = 22,
    GM_PM4_FB_GFX3D_KILL_SWITCH           = 23,
    GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE     = 24,
    GM_PM4_FB_GFX3D_UNSUPPORTED_MRT       = 25,
    GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE       = 26,
    GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE = 27,
    GM_PM4_FB_GFX3D_QUERY_OR_XFB          = 28,
    GM_PM4_FB_GFX3D_FEEDBACK_LOOP         = 29,
    GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE = 30,
    GM_PM4_FB_GFX3D_UNSUPPORTED_STATE     = 31
} gm_pm4_fallback_reason_t;

/* ---- PM4 Type-3 packet header helpers ---- */
#define GM_PM4_TYPE3                 3u
#define GM_PM4_SHADER_TYPE_GFX       0u
#define GM_PM4_SHADER_TYPE_COMPUTE   (1u << 1)
#define GM_PM4_RESET_FILTER_CAM      (1u << 2)

#define GM_PM4_OP_NOP                0x10u
#define GM_PM4_OP_SET_BASE           0x11u
#define GM_PM4_OP_CLEAR_STATE        0x12u
#define GM_PM4_OP_INDEX_BUFFER_SIZE  0x13u
#define GM_PM4_OP_DISPATCH_DIRECT    0x15u
#define GM_PM4_OP_DISPATCH_INDIRECT  0x16u
#define GM_PM4_OP_DRAW_INDIRECT      0x24u
#define GM_PM4_OP_DRAW_INDEX_INDIRECT 0x25u
#define GM_PM4_OP_INDEX_BASE         0x26u
#define GM_PM4_OP_DRAW_INDEX_2       0x27u
#define GM_PM4_OP_CONTEXT_CONTROL    0x28u
#define GM_PM4_OP_INDEX_TYPE         0x2Au
#define GM_PM4_OP_DRAW_INDIRECT_MULTI 0x2Cu
#define GM_PM4_OP_DRAW_INDEX_AUTO    0x2Du
#define GM_PM4_OP_NUM_INSTANCES      0x2Fu
#define GM_PM4_OP_WRITE_DATA         0x37u
#define GM_PM4_OP_DRAW_INDEX_INDIRECT_MULTI 0x38u
#define GM_PM4_OP_WAIT_REG_MEM       0x3Cu
#define GM_PM4_OP_INDIRECT_BUFFER    0x3Fu
#define GM_PM4_OP_COPY_DATA          0x40u
#define GM_PM4_OP_PFP_SYNC_ME        0x42u
#define GM_PM4_OP_EVENT_WRITE        0x46u
#define GM_PM4_OP_RELEASE_MEM        0x49u
#define GM_PM4_OP_DMA_DATA           0x50u
#define GM_PM4_OP_ACQUIRE_MEM        0x58u
#define GM_PM4_OP_SET_CONTEXT_REG    0x69u
#define GM_PM4_OP_SET_SH_REG         0x76u
#define GM_PM4_OP_SET_UCONFIG_REG    0x79u
#define GM_PM4_OP_SET_UCONFIG_REG_INDEX 0x7Au
#define GM_PM4_OP_SET_CTX_REG_PAIRS  0xB8u
#define GM_PM4_OP_SET_SH_REG_PAIRS   0xBAu
#define GM_PM4_OP_SET_UCFG_REG_PAIRS 0xBEu

static inline uint32_t gm_pm4_pkt3(uint32_t opcode, uint32_t count_minus1) {
    return (GM_PM4_TYPE3 << 30) |
           ((count_minus1 & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8);
}

static inline uint32_t gm_pm4_pkt3_compute(uint32_t opcode, uint32_t count_minus1) {
    return gm_pm4_pkt3(opcode, count_minus1) | GM_PM4_SHADER_TYPE_COMPUTE;
}

/* Single-dword GFX12 Type-3 NOP pad (count = 0x3FFF encodes a 1-dword packet). */
#define GM_PM4_PKT3_NOP1 0xFFFF1000u

/* ---- GFX12 register aperture base byte addresses ---- */
#define GM_GFX12_SH_REG_BASE_BYTE      0x0000B000u
#define GM_GFX12_SH_REG_END_BYTE       0x0000C000u
#define GM_GFX12_CTX_REG_BASE_BYTE     0x00028000u
#define GM_GFX12_CTX_REG_END_BYTE      0x00030000u
#define GM_GFX12_UCFG_REG_BASE_BYTE    0x00030000u
#define GM_GFX12_UCFG_REG_END_BYTE     0x00040000u

/* Dword offset helpers for SET_SH_REG / SET_CONTEXT_REG / SET_UCONFIG_REG. */
static inline uint32_t gm_gfx12_sh_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_GFX12_SH_REG_BASE_BYTE) >> 2;
}

static inline uint32_t gm_gfx12_ctx_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_GFX12_CTX_REG_BASE_BYTE) >> 2;
}

static inline uint32_t gm_gfx12_ucfg_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_GFX12_UCFG_REG_BASE_BYTE) >> 2;
}

/* ---- Exact GFX1200/GFX1201 Compute SH register byte addresses ---- */
#define GM_R_00B800_COMPUTE_DISPATCH_INITIATOR      0x0000B800u
#define GM_R_00B810_COMPUTE_START_X                 0x0000B810u
#define GM_R_00B814_COMPUTE_START_Y                 0x0000B814u
#define GM_R_00B818_COMPUTE_START_Z                 0x0000B818u
#define GM_R_00B81C_COMPUTE_NUM_THREAD_X            0x0000B81Cu
#define GM_R_00B820_COMPUTE_NUM_THREAD_Y            0x0000B820u
#define GM_R_00B824_COMPUTE_NUM_THREAD_Z            0x0000B824u
#define GM_R_00B830_COMPUTE_PGM_LO                  0x0000B830u
#define GM_R_00B834_COMPUTE_PGM_HI                  0x0000B834u
#define GM_R_00B848_COMPUTE_PGM_RSRC1               0x0000B848u
#define GM_R_00B84C_COMPUTE_PGM_RSRC2               0x0000B84Cu
#define GM_R_00B854_COMPUTE_RESOURCE_LIMITS         0x0000B854u
#define GM_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0  0x0000B858u
#define GM_R_00B85C_COMPUTE_STATIC_THREAD_MGMT_SE1  0x0000B85Cu
#define GM_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2  0x0000B864u
#define GM_R_00B868_COMPUTE_STATIC_THREAD_MGMT_SE3  0x0000B868u
#define GM_R_00B8A0_COMPUTE_PGM_RSRC3               0x0000B8A0u
#define GM_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE     0x0000B8BCu
#define GM_R_00B900_COMPUTE_USER_DATA_0             0x0000B900u
#define GM_R_00B93C_COMPUTE_USER_DATA_15            0x0000B93Cu
#define GM_GFX12_COMPUTE_MAX_USER_SGPRS             16u
/* Matches Mesa RADV GFX12 compute preamble (radv_queue.c: S_00B8BC_INTERLEAVE_1D(64)). */
#define GM_GFX12_COMPUTE_DISPATCH_INTERLEAVE_DEFAULT 64u

/* COMPUTE_DISPATCH_INITIATOR bitfields (GFX12) */
#define GM_GFX12_DISP_COMPUTE_SHADER_EN             (1u << 0)
#define GM_GFX12_DISP_PARTIAL_TG_EN                 (1u << 1)
#define GM_GFX12_DISP_FORCE_START_AT_000            (1u << 2)
#define GM_GFX12_DISP_USE_THREAD_DIMENSIONS         (1u << 5)
#define GM_GFX12_DISP_ORDER_MODE                    (1u << 6)
#define GM_GFX12_DISP_CS_W32_EN                     (1u << 15)
/* Proven RX 9060 XT Wave32 initiator: 0x8045 = CS_W32_EN | ORDER_MODE | FORCE_START_AT_000 | COMPUTE_SHADER_EN */
#define GM_GFX12_DISP_INITIATOR_W32 \
    (GM_GFX12_DISP_COMPUTE_SHADER_EN | GM_GFX12_DISP_FORCE_START_AT_000 | \
     GM_GFX12_DISP_ORDER_MODE | GM_GFX12_DISP_CS_W32_EN)
#define GM_GFX12_DISP_INITIATOR_W64 \
    (GM_GFX12_DISP_COMPUTE_SHADER_EN | GM_GFX12_DISP_FORCE_START_AT_000 | \
     GM_GFX12_DISP_ORDER_MODE)

/* COMPUTE_PGM_RSRC1 / RSRC2 bitfields (GFX12) */
#define GM_GFX12_RSRC1_VGPRS_MASK                   0x0000003Fu
#define GM_GFX12_RSRC1_SGPRS_SHIFT                  6u
#define GM_GFX12_RSRC1_FLOAT_MODE_SHIFT             12u
#define GM_GFX12_RSRC1_WGP_MODE                     (1u << 29)
#define GM_GFX12_RSRC1_MEM_ORDERED                  (1u << 30)
#define GM_GFX12_RSRC1_FWD_PROGRESS                 (1u << 31)

#define GM_GFX12_RSRC2_SCRATCH_EN                   (1u << 0)
#define GM_GFX12_RSRC2_USER_SGPR_SHIFT              1u
#define GM_GFX12_RSRC2_USER_SGPR_MASK               (0x1Fu << 1)
#define GM_GFX12_RSRC2_TGID_X_EN                    (1u << 7)
#define GM_GFX12_RSRC2_TGID_Y_EN                    (1u << 8)
#define GM_GFX12_RSRC2_TGID_Z_EN                    (1u << 9)
#define GM_GFX12_RSRC2_TG_SIZE_EN                   (1u << 10)
#define GM_GFX12_RSRC2_TIDIG_COMP_CNT_SHIFT         11u
#define GM_GFX12_RSRC2_LDS_SIZE_SHIFT               15u
#define GM_GFX12_RSRC2_LDS_SIZE_MASK                (0x1FFu << 15)

/* ---- Exact GFX1200/GFX1201 Graphics / 2D / 3D SH, Context, and UConfig registers ---- */
#define GM_R_00B01C_SPI_SHADER_PGM_RSRC4_PS         0x0000B01Cu
#define GM_R_00B020_SPI_SHADER_PGM_LO_PS            0x0000B020u
#define GM_R_00B024_SPI_SHADER_PGM_HI_PS            0x0000B024u
#define GM_R_00B028_SPI_SHADER_PGM_RSRC1_PS         0x0000B028u
#define GM_R_00B02C_SPI_SHADER_PGM_RSRC2_PS         0x0000B02Cu
#define GM_R_00B030_SPI_SHADER_USER_DATA_PS_0       0x0000B030u
#define GM_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS     0x0000B0C4u
#define GM_R_00B210_SPI_SHADER_PGM_LO_GS            0x0000B210u
#define GM_R_00B214_SPI_SHADER_PGM_HI_GS            0x0000B214u
#define GM_R_00B218_SPI_SHADER_PGM_HI_ES            0x0000B218u
#define GM_R_00B220_SPI_SHADER_PGM_RSRC4_GS         0x0000B220u
#define GM_R_00B224_SPI_SHADER_PGM_LO_ES            0x0000B224u
#define GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS         0x0000B228u
#define GM_R_00B22C_SPI_SHADER_PGM_RSRC2_GS         0x0000B22Cu
#define GM_R_00B230_SPI_SHADER_USER_DATA_GS_0       0x0000B230u
#define GM_GFX12_GFX_MAX_USER_SGPRS                 32u

#define GM_R_028000_DB_RENDER_CONTROL               0x00028000u
#define GM_R_028004_DB_DEPTH_VIEW                   0x00028004u
#define GM_R_028008_DB_DEPTH_VIEW1                  0x00028008u
#define GM_R_02800C_DB_RENDER_OVERRIDE              0x0002800Cu
#define GM_R_028010_DB_RENDER_OVERRIDE2             0x00028010u
#define GM_R_028014_DB_DEPTH_SIZE_XY                0x00028014u
#define GM_R_028018_DB_Z_INFO                       0x00028018u
#define GM_R_02801C_DB_STENCIL_INFO                 0x0002801Cu
#define GM_R_028020_DB_Z_READ_BASE                  0x00028020u
#define GM_R_028024_DB_Z_READ_BASE_HI               0x00028024u
#define GM_R_028028_DB_Z_WRITE_BASE                 0x00028028u
#define GM_R_02802C_DB_Z_WRITE_BASE_HI              0x0002802Cu
#define GM_R_028030_DB_STENCIL_READ_BASE            0x00028030u
#define GM_R_028034_DB_STENCIL_READ_BASE_HI         0x00028034u
#define GM_R_028038_DB_STENCIL_WRITE_BASE           0x00028038u
#define GM_R_02803C_DB_STENCIL_WRITE_BASE_HI        0x0002803Cu
#define GM_R_028050_DB_DEPTH_BOUNDS_MIN             0x00028050u
#define GM_R_028054_DB_DEPTH_BOUNDS_MAX             0x00028054u
#define GM_R_028064_DB_VIEWPORT_CONTROL             0x00028064u
#define GM_R_02806C_DB_SHADER_CONTROL               0x0002806Cu
#define GM_R_028070_DB_DEPTH_CONTROL                0x00028070u
#define GM_R_028074_DB_STENCIL_CONTROL              0x00028074u
#define GM_R_028088_DB_STENCIL_REF                  0x00028088u
#define GM_R_028090_DB_STENCIL_READ_MASK            0x00028090u
#define GM_R_028094_DB_STENCIL_WRITE_MASK           0x00028094u
#define GM_R_028180_PA_SC_SCREEN_SCISSOR_TL         0x00028180u
#define GM_R_028184_PA_SC_SCREEN_SCISSOR_BR         0x00028184u
#define GM_R_028204_PA_SC_WINDOW_SCISSOR_TL         0x00028204u
#define GM_R_028208_PA_SC_WINDOW_SCISSOR_BR         0x00028208u
#define GM_R_02820C_PA_SC_CLIPRECT_RULE             0x0002820Cu
#define GM_R_028210_PA_SC_CLIPRECT_0_TL             0x00028210u
#define GM_R_028214_PA_SC_CLIPRECT_0_BR             0x00028214u
#define GM_R_028240_PA_SC_GENERIC_SCISSOR_TL        0x00028240u
#define GM_R_028244_PA_SC_GENERIC_SCISSOR_BR        0x00028244u
#define GM_R_028250_PA_SC_VPORT_SCISSOR_0_TL        0x00028250u
#define GM_R_028254_PA_SC_VPORT_SCISSOR_0_BR        0x00028254u
#define GM_R_028414_CB_BLEND_RED                    0x00028414u
#define GM_R_028418_CB_BLEND_GREEN                  0x00028418u
#define GM_R_02841C_CB_BLEND_BLUE                   0x0002841Cu
#define GM_R_028420_CB_BLEND_ALPHA                  0x00028420u
#define GM_R_02843C_PA_CL_VPORT_XSCALE              0x0002843Cu
#define GM_R_028440_PA_CL_VPORT_XOFFSET             0x00028440u
#define GM_R_028444_PA_CL_VPORT_YSCALE              0x00028444u
#define GM_R_028448_PA_CL_VPORT_YOFFSET             0x00028448u
#define GM_R_02844C_PA_CL_VPORT_ZSCALE              0x0002844Cu
#define GM_R_028450_PA_CL_VPORT_ZOFFSET             0x00028450u
#define GM_R_028454_PA_SC_VPORT_ZMIN_0              0x00028454u
#define GM_R_028458_PA_SC_VPORT_ZMAX_0              0x00028458u
#define GM_R_028640_SPI_PS_IN_CONTROL               0x00028640u
#define GM_R_028648_SPI_SHADER_IDX_FORMAT           0x00028648u
#define GM_R_02864C_SPI_SHADER_POS_FORMAT           0x0002864Cu
#define GM_R_028650_SPI_SHADER_Z_FORMAT             0x00028650u
#define GM_R_028654_SPI_SHADER_COL_FORMAT           0x00028654u
#define GM_R_028658_SPI_BARYC_CNTL                  0x00028658u
#define GM_R_02865C_SPI_PS_INPUT_ENA                0x0002865Cu
#define GM_R_028660_SPI_PS_INPUT_ADDR               0x00028660u
#define GM_R_028664_SPI_PS_INPUT_CNTL_0             0x00028664u
#define GM_R_028760_SX_MRT0_BLEND_OPT               0x00028760u
#define GM_R_028780_CB_BLEND0_CONTROL               0x00028780u
#define GM_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP      0x000287FCu
#define GM_R_028810_PA_CL_CLIP_CNTL                 0x00028810u
#define GM_R_028814_PA_CL_VTE_CNTL                  0x00028814u
#define GM_R_028818_PA_CL_VS_OUT_CNTL               0x00028818u
#define GM_R_02881C_PA_SU_SC_MODE_CNTL              0x0002881Cu
#define GM_R_028850_CB_TARGET_MASK                  0x00028850u
#define GM_R_028854_CB_SHADER_MASK                  0x00028854u
#define GM_R_028858_CB_COLOR_CONTROL                0x00028858u
#define GM_R_028A48_PA_SC_MODE_CNTL_0               0x00028A48u
#define GM_R_028A4C_PA_SC_MODE_CNTL_1               0x00028A4Cu
#define GM_R_028A98_VGT_SHADER_STAGES_EN            0x00028A98u
#define GM_R_028AA0_VGT_DRAW_PAYLOAD_CNTL           0x00028AA0u
#define GM_R_028B3C_VGT_GS_INSTANCE_CNT             0x00028B3Cu
#define GM_R_028B4C_GE_NGG_SUBGRP_CNTL              0x00028B4Cu
#define GM_R_028B94_PA_SC_HIZ_INFO                  0x00028B94u
#define GM_R_028B9C_PA_SC_HIZ_BASE                  0x00028B9Cu
#define GM_R_028BA0_PA_SC_HIZ_BASE_EXT              0x00028BA0u
#define GM_R_028BA4_PA_SC_HIZ_SIZE_XY               0x00028BA4u
#define GM_R_028BBC_PA_SC_HISZ_CONTROL              0x00028BBCu
#define GM_R_028C60_CB_COLOR0_BASE                  0x00028C60u
#define GM_R_GFX12_CB_COLOR0_VIEW                   0x00028C64u
#define GM_R_028C68_CB_COLOR0_VIEW2                 0x00028C68u
#define GM_R_028C6C_CB_COLOR0_ATTRIB                0x00028C6Cu
#define GM_R_028C70_CB_COLOR0_FDCC_CONTROL          0x00028C70u
#define GM_R_028C78_CB_COLOR0_ATTRIB2               0x00028C78u
#define GM_R_028C7C_CB_COLOR0_ATTRIB3               0x00028C7Cu
#define GM_R_028E40_CB_COLOR0_BASE_EXT              0x00028E40u
#define GM_R_028EC0_CB_COLOR0_INFO                  0x00028EC0u
#define GM_GFX12_CB_COLOR_STRIDE                    0x24u
#define GM_GFX12_CB_COLOR_EXT_STRIDE                0x04u
#define GM_GFX12_CB_COLOR_INFO_STRIDE               0x04u
#define GM_GFX12_CB_BLEND_STRIDE                    0x04u
#define GM_GFX12_SX_BLEND_OPT_STRIDE                0x04u

#define GM_R_030908_VGT_PRIMITIVE_TYPE              0x00030908u
#define GM_R_03090C_VGT_INDEX_TYPE                  0x0003090Cu
#define GM_R_03096C_GE_CNTL                         0x0003096Cu
#define GM_R_030988_VGT_PRIMITIVEID_EN              0x00030988u
#define GM_R_030998_VGT_GS_OUT_PRIM_TYPE            0x00030998u

/* SPI_SHADER_EX_FORMAT encodings (GFX12) */
#define GM_SPI_SHADER_ZERO                          0u
#define GM_SPI_SHADER_FP16_ABGR                     4u
#define GM_SPI_SHADER_32_ABGR                       9u

/* VGT_SHADER_STAGES_EN fields (GFX12 NGG-VS+PS) */
#define GM_VGT_STAGES_GS_EN                         (1u << 5)
#define GM_VGT_STAGES_GS_W32_EN                     (1u << 22)
#define GM_VGT_STAGES_PRIMGEN_PASSTHRU_NO_MSG       (1u << 26)

/* DB_SHADER_CONTROL / DB_STENCIL_INFO / DB_RENDER_OVERRIDE* / DB_VIEWPORT_CONTROL (GFX12) */
#define GM_DB_Z_ORDER_EARLY_Z_THEN_LATE_Z           (1u << 4)
#define GM_DB_ALPHA_TO_MASK_DISABLE                 (1u << 11)
#define GM_DB_STENCIL_INFO_TILE_STENCIL_DISABLE     (1u << 29)
#define GM_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ    (1u << 12)
#define GM_DB_RENDER_OVERRIDE_FORCE_STENCIL_VALID   (1u << 30)
#define GM_DB_RENDER_OVERRIDE2_CENTROID_MODE_1      (1u << 27)
#define GM_DB_VIEWPORT_CONTROL_DISABLE_CLAMP        (1u << 0)
#define GM_PA_CL_CLIP_ZCLIP_NEAR_DISABLE            (1u << 26)
#define GM_PA_CL_CLIP_ZCLIP_FAR_DISABLE             (1u << 27)

/* SPI_PS_INPUT_ENA / ADDR fields (GFX12) */
#define GM_SPI_PS_INPUT_LINEAR_CENTER_ENA           (1u << 5)
#define GM_SPI_PS_INPUT_POS_X_FLOAT_ENA             (1u << 8)
#define GM_SPI_PS_INPUT_POS_Y_FLOAT_ENA             (1u << 9)

/* PA_CL_VTE_CNTL / PA_SC_MODE_CNTL_0..1 / CB_COLOR0_FDCC_CONTROL fields (GFX12) */
#define GM_PA_CL_VTE_VPORT_XY_W0 \
    ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10))
#define GM_PA_CL_VTE_VPORT_XYZ_W0 \
    ((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 10))
#define GM_PA_SC_MODE0_VPORT_SCISSOR_EN             (1u << 1)
#define GM_PA_SC_MODE1_WALK_DEFAULTS                ((1u << 2) | (1u << 3) | (2u << 4))
#define GM_CB_FDCC_FRAGMENT_COMPRESS_DISABLE        (1u << 24)

/* PA_SU_SC_MODE_CNTL fields (GFX12 @ 0x2881C) */
#define GM_PA_SU_SC_CULL_FRONT                      (1u << 0)
#define GM_PA_SU_SC_CULL_BACK                       (1u << 1)
#define GM_PA_SU_SC_FACE_CW                         (1u << 2)
#define GM_PA_SU_SC_POLY_MODE_DUAL                  (1u << 3)
#define GM_PA_SU_SC_POLY_FRONT_SHIFT                5u
#define GM_PA_SU_SC_POLY_BACK_SHIFT                 8u
#define GM_PA_SU_SC_POLY_PTYPE_LINES                1u
#define GM_PA_SU_SC_POLY_PTYPE_TRIANGLES            2u

/* VGT_PRIMITIVE_TYPE (DI_PT_*) and VGT_GS_OUT_PRIM_TYPE encodings */
#define GM_VGT_PT_POINTLIST                         1u
#define GM_VGT_PT_LINELIST                          2u
#define GM_VGT_PT_LINESTRIP                         3u
#define GM_VGT_PT_TRILIST                           4u
#define GM_VGT_PT_TRISTRIP                          6u
#define GM_VGT_PT_RECTLIST                          17u

#define GM_VGT_OUTPRIM_POINTLIST                    0u
#define GM_VGT_OUTPRIM_LINESTRIP                    1u
#define GM_VGT_OUTPRIM_TRISTRIP                     2u

/* VGT_INDEX_TYPE & Draw Initiator (DI_SRC_SEL_*) encodings */
#define GM_VGT_INDEX_16                             0u
#define GM_VGT_INDEX_32                             1u
#define GM_DI_SRC_SEL_DMA                           0u
#define GM_DI_SRC_SEL_AUTO_INDEX                    2u
#define GM_UCFG_REG_IDX_PRIM_TYPE                   1u
#define GM_UCFG_REG_IDX_INDEX_TYPE                  2u

/* DRAW_INDIRECT_MULTI / DRAW_INDEX_INDIRECT_MULTI control dword bits */
#define GM_DIM_DRAW_INDEX_ENABLE                    (1u << 29)
#define GM_DIM_COUNT_INDIRECT_ENABLE                (1u << 30)

/* CB_COLOR_CONTROL fields */
#define GM_CB_MODE_DISABLE                          0u
#define GM_CB_MODE_NORMAL                           1u
#define GM_CB_ROP3_COPY                             0xCCu
#define GM_CB_COLOR_CONTROL_NORMAL_COPY \
    ((GM_CB_MODE_NORMAL << 4) | (GM_CB_ROP3_COPY << 16))

/* CB_BLEND0_CONTROL fields (GFX12 BlendOp / CombFunc) */
#define GM_BLEND_ZERO                               0u
#define GM_BLEND_ONE                                1u
#define GM_BLEND_SRC_ALPHA                          4u
#define GM_BLEND_ONE_MINUS_SRC_ALPHA                5u
#define GM_COMB_DST_PLUS_SRC                        0u

static inline uint32_t gm_gfx12_cb_blend_control(bool enable,
                                                 uint32_t color_src, uint32_t color_dst,
                                                 uint32_t alpha_src, uint32_t alpha_dst) {
    if (!enable) return (1u << 31); /* DISABLE_ROP3=1, ENABLE=0 */
    return (color_src & 0x1Fu) |
           ((GM_COMB_DST_PLUS_SRC & 0x7u) << 5) |
           ((color_dst & 0x1Fu) << 8) |
           ((alpha_src & 0x1Fu) << 16) |
           ((GM_COMB_DST_PLUS_SRC & 0x7u) << 21) |
           ((alpha_dst & 0x1Fu) << 24) |
           (1u << 29) | /* SEPARATE_ALPHA_BLEND */
           (1u << 30) | /* ENABLE */
           (1u << 31);  /* DISABLE_ROP3 */
}

/* GFX12 CB_COLOR0_INFO format / number / swap encodings */
#define GM_CB_FMT_2_10_10_10                        9u
#define GM_CB_FMT_8_8_8_8                           10u
#define GM_CB_FMT_16_16_16_16                       12u
#define GM_CB_NUM_UNORM                             0u
#define GM_CB_NUM_SRGB                              6u
#define GM_CB_NUM_FLOAT                             7u
#define GM_CB_SWAP_STD                              0u /* RGBA */
#define GM_CB_SWAP_ALT                              1u /* BGRA */

/* ---- GFX12 EVENT_WRITE event types & indices ---- */
#define GM_GFX12_EVENT_CS_PARTIAL_FLUSH             0x07u
#define GM_GFX12_EVENT_PS_PARTIAL_FLUSH             0x10u
#define GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS       0x14u
#define GM_GFX12_EVENT_CACHE_FLUSH_AND_INV          0x16u
#define GM_GFX12_EVENT_VGT_FLUSH                    0x24u
#define GM_GFX12_EVENT_BOTTOM_OF_PIPE_TS            0x28u
#define GM_GFX12_EVENT_DB_CACHE_FLUSH_AND_INV       0x2Au
#define GM_GFX12_EVENT_FLUSH_AND_INV_CB_DATA_TS     0x2Du

#define GM_GFX12_EVENT_INDEX_NON_TS                 0u
#define GM_GFX12_EVENT_INDEX_PARTIAL_FLUSH          4u
#define GM_GFX12_EVENT_INDEX_TS_FENCE               5u

#define GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH \
    ((GM_GFX12_EVENT_INDEX_PARTIAL_FLUSH << 8) | GM_GFX12_EVENT_CS_PARTIAL_FLUSH)
#define GM_GFX12_EVENT_WORD_PS_PARTIAL_FLUSH \
    ((GM_GFX12_EVENT_INDEX_PARTIAL_FLUSH << 8) | GM_GFX12_EVENT_PS_PARTIAL_FLUSH)
#define GM_GFX12_EVENT_WORD_CACHE_FLUSH_AND_INV \
    ((GM_GFX12_EVENT_INDEX_NON_TS << 8) | GM_GFX12_EVENT_CACHE_FLUSH_AND_INV)
#define GM_GFX12_EVENT_WORD_DB_CACHE_FLUSH_AND_INV \
    ((GM_GFX12_EVENT_INDEX_NON_TS << 8) | GM_GFX12_EVENT_DB_CACHE_FLUSH_AND_INV)
#define GM_GFX12_EVENT_WORD_VGT_FLUSH \
    ((GM_GFX12_EVENT_INDEX_NON_TS << 8) | GM_GFX12_EVENT_VGT_FLUSH)

/* ---- GFX12 ACQUIRE_MEM GCR_CNTL bitfields (DW7) ---- */
#define GM_GCR_GLI_INV_ALL                          (1u << 0)
#define GM_GCR_GLM_WB                               (1u << 4)
#define GM_GCR_GLM_INV                              (1u << 5)
#define GM_GCR_GLK_WB                               (1u << 6)
#define GM_GCR_GLK_INV                              (1u << 7)
#define GM_GCR_GLV_INV                              (1u << 8)
#define GM_GCR_GL1_INV                              (1u << 9)
#define GM_GCR_GL2_US                               (1u << 10)
#define GM_GCR_GL2_DISCARD                          (1u << 13)
#define GM_GCR_GL2_INV                              (1u << 14)
#define GM_GCR_GL2_WB                               (1u << 15)
#define GM_GCR_SEQ_FORWARD                          (1u << 16)

/* MEC compute queue ACQUIRE_MEM COHER_SIZE_HI uses [7:0] (matches Mesa ac_cmdbuf_cp.c / ac_darwin_umq.c). */
#define GM_GFX12_MEC_COHER_SIZE_HI                  0x000000FFu

/* Proven RX 9060 XT full device rinse (matches native_buffer_pure.h = 0x1C3F1). */
#define GM_GCR_CNTL_DEVICE_FULL \
    (GM_GCR_SEQ_FORWARD | GM_GCR_GL2_WB | GM_GCR_GL2_INV | \
     GM_GCR_GL1_INV | GM_GCR_GLV_INV | GM_GCR_GLK_INV | GM_GCR_GLK_WB | \
     GM_GCR_GLM_INV | GM_GCR_GLM_WB | GM_GCR_GLI_INV_ALL)

/*
 * GFX12 intra-compute shader->shader barrier (buffer & texture):
 * All GFX12 compute WGPs and texture units share a unified coherent TC L2 cache
 * (tcc_rb_non_coherent == false; GL1 and GLM caches do not exist on GFX12).
 * Only WGP L0 vector/scalar caches (GLV_INV | GLK_INV = 0x00000180) need
 * invalidation after CS_PARTIAL_FLUSH — matching Mesa RADV ac_barrier.c +
 * radv_gfx12_barrier_opt.h (RADV_GFX12_SRC_L2_SKIP). Flushing GL2_WB|GL2_INV
 * per dispatch evicts hot working sets out of the 4 MiB L2 and throttles
 * compute bandwidth down to GDDR6 writeback speed.
 */
#define GM_GCR_CNTL_COMPUTE_BUFFER \
    (GM_GCR_GLV_INV | GM_GCR_GLK_INV)

#define GM_GCR_CNTL_COMPUTE_TEXTURE \
    (GM_GCR_GLV_INV | GM_GCR_GLK_INV)

/*
 * GFX12 shader->CP indirect dispatch barrier (0x00018180):
 * CP MEC indirect dispatch fetch reads via system memory scope (bypassing GL2),
 * so write back dirty GL2 lines (GL2_WB=1, GL2_INV=0) plus L0 INV without
 * invalidating clean lines in GL2 (matches Mesa RADV_GFX12_SRC_L2_WB_ONLY).
 */
#define GM_GCR_CNTL_COMPUTE_INDIRECT \
    (GM_GCR_SEQ_FORWARD | GM_GCR_GL2_WB | GM_GCR_GLV_INV | GM_GCR_GLK_INV)

/* ---- GFX12 RELEASE_MEM bitfields (DW1 & DW2, matches amdgpu_pm4.h) ---- */
#define GM_RM_GLV_INV                               (1u << 14)
#define GM_RM_GL2_INV                               (1u << 20)
#define GM_RM_GL2_WB                                (1u << 21)
#define GM_RM_SEQ_FORWARD                           (1u << 22)
#define GM_RM_CACHE_POLICY_BYPASS                   (3u << 25)

#define GM_RM_DATA_SEL_DISCARD                      0u
#define GM_RM_DATA_SEL_32BIT                        1u
#define GM_RM_DATA_SEL_64BIT                        2u
#define GM_RM_DATA_SEL_TIMESTAMP                    3u

#define GM_RM_INT_SEL_NONE                          0u
#define GM_RM_INT_SEL_SEND_INT                      2u

static inline uint32_t gm_pm4_release_mem_dw1(uint32_t event_type, bool inv_l2) {
    return (event_type & 0x3Fu) |
           (GM_GFX12_EVENT_INDEX_TS_FENCE << 8) |
           (inv_l2 ? GM_RM_GL2_INV : 0u) |
           GM_RM_GL2_WB |
           GM_RM_SEQ_FORWARD |
           GM_RM_CACHE_POLICY_BYPASS;
}

static inline uint32_t gm_pm4_release_mem_dw2(uint32_t data_sel, uint32_t int_sel) {
    return ((data_sel & 0x7u) << 29) | ((int_sel & 0x3u) << 24);
}

/* ---- GFX12 ISA sentinel instructions (verified against build-shader.sh) ---- */
#define GM_GFX12_ISA_S_ENDPGM                       0xBFB00000u
#define GM_GFX12_ISA_S_CODE_END                     0xBF9F0000u
#define GM_GFX12_CODE_ALIGN_BYTES                   256u
#define GM_GFX12_CODE_GUARD_BYTES                   64u
#define GM_GFX12_MAX_LDS_BYTES                      (64u * 1024u)
#define GM_GFX12_MAX_IB_DWORDS                      0xFFFFFu

/* ---- Compile-time parity assertions against RX 9060 XT kernel constants ---- */
#ifdef __cplusplus
#define GM_PM4_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GM_PM4_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

GM_PM4_STATIC_ASSERT(GM_PM4_PKT3_NOP1 == 0xFFFF1000u, "GFX12 1-dword NOP encoding");
GM_PM4_STATIC_ASSERT(GM_GFX12_DISP_INITIATOR_W32 == 0x8045u, "GFX12 Wave32 dispatch initiator");
GM_PM4_STATIC_ASSERT(GM_GCR_CNTL_DEVICE_FULL == 0x1C3F1u, "GFX12 full GCR_CNTL rinse");
GM_PM4_STATIC_ASSERT(GM_GCR_CNTL_COMPUTE_BUFFER == 0x00180u, "GFX12 L2-coherent compute L0 inv");
GM_PM4_STATIC_ASSERT(GM_GCR_CNTL_COMPUTE_TEXTURE == 0x00180u, "GFX12 L2-coherent texture L0 inv");
GM_PM4_STATIC_ASSERT(GM_GCR_CNTL_COMPUTE_INDIRECT == 0x18180u, "GFX12 CP indirect GL2 WB + L0 inv");
GM_PM4_STATIC_ASSERT(((GM_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x22Fu,
                     "COMPUTE_DISPATCH_INTERLEAVE SH dword offset");
GM_PM4_STATIC_ASSERT(GM_GFX12_EVENT_WORD_CS_PARTIAL_FLUSH == 0x407u, "GFX12 CS_PARTIAL_FLUSH");
GM_PM4_STATIC_ASSERT(((GM_R_00B830_COMPUTE_PGM_LO - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x20Cu,
                     "COMPUTE_PGM_LO SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B900_COMPUTE_USER_DATA_0 - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x240u,
                     "COMPUTE_USER_DATA_0 SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B210_SPI_SHADER_PGM_LO_GS - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x084u,
                     "SPI_SHADER_PGM_LO_GS SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B218_SPI_SHADER_PGM_HI_ES - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x086u,
                     "SPI_SHADER_PGM_HI_ES SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B224_SPI_SHADER_PGM_LO_ES - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x089u,
                     "SPI_SHADER_PGM_LO_ES SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x08Au,
                     "SPI_SHADER_PGM_RSRC1_GS SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028C60_CB_COLOR0_BASE - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x318u,
                     "CB_COLOR0_BASE CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028A98_VGT_SHADER_STAGES_EN - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x2A6u,
                     "VGT_SHADER_STAGES_EN CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_03096C_GE_CNTL - GM_GFX12_UCFG_REG_BASE_BYTE) >> 2) == 0x25Bu,
                     "GE_CNTL UCFG dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS - GM_GFX12_SH_REG_BASE_BYTE) >> 2) == 0x031u,
                     "SPI_SHADER_GS_OUT_CONFIG_PS SH dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_02843C_PA_CL_VPORT_XSCALE - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x10Fu,
                     "PA_CL_VPORT_XSCALE CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028664_SPI_PS_INPUT_CNTL_0 - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x199u,
                     "SPI_PS_INPUT_CNTL_0 CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028818_PA_CL_VS_OUT_CNTL - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x206u,
                     "PA_CL_VS_OUT_CNTL CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_02881C_PA_SU_SC_MODE_CNTL - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x207u,
                     "PA_SU_SC_MODE_CNTL CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028088_DB_STENCIL_REF - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x022u,
                     "DB_STENCIL_REF CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_028414_CB_BLEND_RED - GM_GFX12_CTX_REG_BASE_BYTE) >> 2) == 0x105u,
                     "CB_BLEND_RED CTX dword offset");
GM_PM4_STATIC_ASSERT(((GM_R_03090C_VGT_INDEX_TYPE - GM_GFX12_UCFG_REG_BASE_BYTE) >> 2) == 0x243u,
                     "VGT_INDEX_TYPE UCFG dword offset");

static inline const char *gm_pm4_fallback_reason_str(gm_pm4_fallback_reason_t reason) {
    switch (reason) {
        case GM_PM4_FB_NONE:                        return "none";
        case GM_PM4_FB_KILL_SWITCH:                 return "GARNET_NATIVE_PM4=0";
        case GM_PM4_FB_UNSUPPORTED_GPU:             return "unsupported-gpu-gc-version";
        case GM_PM4_FB_UNCACHED_SHADER:             return "uncached-shader-binary";
        case GM_PM4_FB_INVALID_SHADER_META:         return "invalid-shader-metadata";
        case GM_PM4_FB_INDIRECT_CMD_BUFFER:         return "indirect-command-buffer";
        case GM_PM4_FB_UNSUPPORTED_TEXTURE_SAMPLER: return "unsupported-texture-or-sampler";
        case GM_PM4_FB_UNSUPPORTED_BINDING_COUNT:   return "unsupported-user-sgpr-count";
        case GM_PM4_FB_SCRATCH_REQUIRED:            return "shader-requires-scratch";
        case GM_PM4_FB_THREADGROUP_MEM_OVERFLOW:    return "threadgroup-lds-overflow";
        case GM_PM4_FB_WS2D_COMPLEX_FILTER:         return "ws2d-complex-filter";
        case GM_PM4_FB_WS2D_3D_PERSPECTIVE:         return "ws2d-3d-perspective";
        case GM_PM4_FB_WS2D_UNSUPPORTED_BLEND:      return "ws2d-unsupported-blend";
        case GM_PM4_FB_WS2D_UNSUPPORTED_FORMAT:     return "ws2d-unsupported-format";
        case GM_PM4_FB_WS2D_DEPTH_STENCIL:          return "ws2d-depth-stencil";
        case GM_PM4_FB_WS2D_MSAA_OR_MRT:            return "ws2d-msaa-or-mrt";
        case GM_PM4_FB_WS2D_UNSUPPORTED_OP:         return "ws2d-unsupported-op";
        case GM_PM4_FB_IB_CAPACITY_EXCEEDED:        return "ib-capacity-exceeded";
        case GM_PM4_FB_SHARED_QUEUE_FORBIDDEN:      return "dedicated-compute-queue-required";
        case GM_PM4_FB_WS2D_OPT_IN_REQUIRED:        return "GARNET_NATIVE_PM4_WS=1-opt-in-required";
        case GM_PM4_FB_VA_OUTSIDE_ADDR32_HI:        return "va-outside-address32-hi";
        case GM_PM4_FB_UNSUPPORTED_USER_SGPR:       return "unsupported-aco-user-sgpr";
        case GM_PM4_FB_ACO_EXPORT_FAILED:           return "aco-compute-pm4-export-failed";
        case GM_PM4_FB_GFX3D_KILL_SWITCH:           return "GARNET_NATIVE_PM4_GFX3D=0";
        case GM_PM4_FB_GFX3D_UNSUPPORTED_STAGE:     return "gfx3d-unsupported-shader-stage";
        case GM_PM4_FB_GFX3D_UNSUPPORTED_MRT:       return "gfx3d-unsupported-mrt-count";
        case GM_PM4_FB_GFX3D_MSAA_OR_RESOLVE:       return "gfx3d-msaa-or-resolve";
        case GM_PM4_FB_GFX3D_UNSUPPORTED_LOAD_STORE: return "gfx3d-unsupported-load-store";
        case GM_PM4_FB_GFX3D_QUERY_OR_XFB:          return "gfx3d-query-or-xfb";
        case GM_PM4_FB_GFX3D_FEEDBACK_LOOP:         return "gfx3d-feedback-loop";
        case GM_PM4_FB_GFX3D_MISSING_RADV_TEMPLATE: return "gfx3d-missing-radv-template";
        case GM_PM4_FB_GFX3D_UNSUPPORTED_STATE:     return "gfx3d-unsupported-state";
        default:                                    return "unknown";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_PM4_GM_PM4_GFX12_DEFS_H */
