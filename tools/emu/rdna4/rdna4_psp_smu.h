/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_psp_smu.h: PSP v14.0.2/v14.0.3 bring-up & GPCOM command processor,
 * SMU 14.0.2/14.0.3 PPSMC mailbox engine, UCLK pin/unpin governor, FAMS2 v2.1
 * state machine, GFXOFF entry/exit tracker, and OverDrive 5-point fan curve +
 * PPT power-cap bounds validator.
 */
#ifndef GARNET_RDNA4_PSP_SMU_H
#define GARNET_RDNA4_PSP_SMU_H

#include "rdna4_emu_types.h"
#include "rdna4_pci_rom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- MP0 / PSP Register Offsets (relative to RDNA4_MP0_BASE = 0x16000) ---- */
#define RDNA4_MP0_C2PMSG_33           0x0061u /* IFWI ready (bit 31) */
#define RDNA4_MP0_C2PMSG_35           0x0063u /* Bootloader cmd / ready */
#define RDNA4_MP0_C2PMSG_36           0x0064u /* Bootloader status / param */
#define RDNA4_MP0_C2PMSG_64           0x0080u /* Ring control cmd */
#define RDNA4_MP0_C2PMSG_67           0x0083u /* GPCOM ring WPTR */
#define RDNA4_MP0_C2PMSG_69           0x0085u /* Ring base lo */
#define RDNA4_MP0_C2PMSG_70           0x0086u /* Ring base hi */
#define RDNA4_MP0_C2PMSG_71           0x0087u /* Ring size */
#define RDNA4_MP0_C2PMSG_81           0x0091u /* SOS alive counter/version */
#define RDNA4_MP0_C2PMSG_101          0x00A5u /* GPCOM ring base lo */
#define RDNA4_MP0_C2PMSG_102          0x00A6u /* GPCOM ring base hi */
#define RDNA4_MP0_C2PMSG_103          0x00A7u /* GPCOM ring size */

/* ---- MP1 / SMU Register Offsets (relative to RDNA4_MP1_SEG1_BASE = 0x16200) ---- */
#define RDNA4_MP1_C2PMSG_53           0x0075u /* DebugSMC param */
#define RDNA4_MP1_C2PMSG_54           0x0076u /* DebugSMC resp */
#define RDNA4_MP1_C2PMSG_66           0x0082u /* PPSMC msg ID */
#define RDNA4_MP1_C2PMSG_75           0x008Bu /* DebugSMC msg ID */
#define RDNA4_MP1_C2PMSG_82           0x0092u /* PPSMC param / return arg */
#define RDNA4_MP1_C2PMSG_90           0x009Au /* PPSMC response */
#define RDNA4_MP1_C2PMSG_92           0x009Cu /* Aux mailbox */

/* ---- PPSMC Message IDs (aligned with amdgpu_ip.h) ---- */
#define RDNA4_PPSMC_TEST_MESSAGE             0x01u
#define RDNA4_PPSMC_GET_SMU_VERSION          0x02u
#define RDNA4_PPSMC_GET_DRIVER_IF_VERSION    0x03u
#define RDNA4_PPSMC_SET_ALLOWED_FEAT_LO      0x04u
#define RDNA4_PPSMC_SET_ALLOWED_FEAT_HI      0x05u
#define RDNA4_PPSMC_ENABLE_ALL_FEATURES      0x06u
#define RDNA4_PPSMC_DISABLE_ALL_FEATURES     0x07u
#define RDNA4_PPSMC_GET_RUNNING_FEAT_LO      0x0Cu
#define RDNA4_PPSMC_GET_RUNNING_FEAT_HI      0x0Du
#define RDNA4_PPSMC_SET_DRIVER_DRAM_HI       0x0Eu
#define RDNA4_PPSMC_SET_DRIVER_DRAM_LO       0x0Fu
#define RDNA4_PPSMC_TRANSFER_SMU2DRAM        0x12u
#define RDNA4_PPSMC_TRANSFER_DRAM2SMU        0x13u
#define RDNA4_PPSMC_USE_DEFAULT_PPTABLE      0x14u
#define RDNA4_PPSMC_ENTER_BACO               0x15u
#define RDNA4_PPSMC_EXIT_BACO                0x16u
#define RDNA4_PPSMC_ARM_D3                   0x17u
#define RDNA4_PPSMC_BACO_AUDIO_D3_PME        0x18u
#define RDNA4_PPSMC_SET_SOFT_MIN_BY_FREQ     0x19u

/* D3HOT sequences for RDNA4_PPSMC_ARM_D3 / RDNA4_PPSMC_ENTER_BACO */
#define RDNA4_D3HOT_SEQ_BACO                 0u
#define RDNA4_D3HOT_SEQ_MSR                  1u
#define RDNA4_D3HOT_SEQ_BAMACO               2u
#define RDNA4_D3HOT_SEQ_ULPS                 3u
#define RDNA4_PPSMC_SET_SOFT_MAX_BY_FREQ     0x1Au
#define RDNA4_PPSMC_SET_HARD_MIN_BY_FREQ     0x1Bu
#define RDNA4_PPSMC_SET_HARD_MAX_BY_FREQ     0x1Cu
#define RDNA4_PPSMC_GET_MIN_DPM_FREQ         0x1Du
#define RDNA4_PPSMC_GET_MAX_DPM_FREQ         0x1Eu
#define RDNA4_PPSMC_GET_DPM_FREQ_BY_INDEX    0x1Fu
#define RDNA4_PPSMC_SET_WORKLOAD_MASK        0x24u
#define RDNA4_PPSMC_ALLOW_GFXOFF             0x28u
#define RDNA4_PPSMC_DISALLOW_GFXOFF          0x29u
#define RDNA4_PPSMC_POWER_UP_VCN             0x2Au
#define RDNA4_PPSMC_POWER_DOWN_VCN           0x2Bu
#define RDNA4_PPSMC_PREPARE_MP1_FOR_UNLOAD   0x2Eu

#define RDNA4_SMU_RESP_OK                    0x01u
#define RDNA4_SMU_RESP_FAILED                0xFFu
#define RDNA4_SMU_RESP_UNKNOWN_CMD           0xFEu
#define RDNA4_SMU_RESP_REJECTED_PREREQ       0xFDu

#define RDNA4_SMU_TABLE_METRICS              5u
#define RDNA4_SMU_TABLE_OVERDRIVE            8u

#define RDNA4_PPCLK_GFXCLK                   0u
#define RDNA4_PPCLK_SOCCLK                   1u
#define RDNA4_PPCLK_UCLK                     2u
#define RDNA4_PPCLK_FCLK                     3u
#define RDNA4_PPCLK_DCLK_0                   4u
#define RDNA4_PPCLK_VCLK_0                   5u
#define RDNA4_PPCLK_COUNT                    8u

/* OverDrive table binary layout (156 bytes, matching smu14_od_pure.h) */
#define RDNA4_OD_TABLE_BYTES                 156u
#define RDNA4_OD_FAN_CURVE_POINTS            5u
#define RDNA4_OD_FEAT_PPT_BIT                3u
#define RDNA4_OD_FEAT_FAN_CURVE_BIT          4u
#define RDNA4_OD_FEAT_ZERO_FAN_BIT           11u

/* FAMS2 v2.1 state machine states */
typedef enum rdna4_fams2_state {
    RDNA4_FAMS2_DISABLED = 0,
    RDNA4_FAMS2_CONFIGURED,
    RDNA4_FAMS2_ACTIVE,
} rdna4_fams2_state_t;

typedef struct rdna4_psp_state {
    bool     ifwi_ready;
    bool     sos_alive;
    bool     ring_created;
    bool     tmr_ready;
    bool     toc_loaded;
    bool     rlc_autoloaded;
    uint32_t sos_version;
    uint32_t bl_cmd;
    uint32_t bl_status;
    uint64_t ring_base_mc;
    uint32_t ring_size;
    uint32_t ring_rptr;
    uint32_t ring_wptr;
    uint64_t tmr_mc_addr;
    uint32_t tmr_size;
    uint64_t fw_loaded_mask_lo; /* bits 0..63 of PSPGfxFwType */
    uint64_t fw_loaded_mask_hi; /* bits 64..127 */
    uint32_t cmds_processed;
    uint32_t last_resp_status;
} rdna4_psp_state_t;

typedef struct rdna4_smu_od_state {
    uint32_t feature_ctrl_mask;
    int16_t  ppt_offset_pct;       /* Validated against SKU [od_ppt_min_pct, od_ppt_max_pct] */
    uint8_t  fan_temp_pts[RDNA4_OD_FAN_CURVE_POINTS];
    uint8_t  fan_pwm_pts[RDNA4_OD_FAN_CURVE_POINTS];
    uint16_t fan_min_pwm;
    uint8_t  fan_zero_rpm_enable;
    uint8_t  fan_mode;             /* 0=auto, 1=manual linear */
    uint8_t  max_op_temp;
    uint32_t apply_count;
    uint32_t reject_count;
} rdna4_smu_od_state_t;

typedef struct rdna4_smu_state {
    bool                  online;
    bool                  dpm_enabled;
    bool                  gfxoff_allowed;
    bool                  gfxoff_entered;
    bool                  baco_entered;
    bool                  d3_armed;
    bool                  audio_d3_pme_armed;
    uint32_t              d3_seq;
    uint32_t              baco_enter_count;
    uint32_t              baco_exit_count;
    uint32_t              baco_reject_count;
    bool                  vcn_powered;

    uint32_t              smu_version;
    uint32_t              driver_if_version;
    uint32_t              allowed_feat_lo;
    uint32_t              allowed_feat_hi;
    uint32_t              running_feat_lo;
    uint32_t              running_feat_hi;

    uint64_t              driver_dram_mc;
    uint32_t              c2pmsg_66;
    uint32_t              c2pmsg_82;
    uint32_t              c2pmsg_90;
    uint32_t              c2pmsg_53;
    uint32_t              c2pmsg_54;
    uint32_t              c2pmsg_75;

    uint32_t              hard_min_mhz[RDNA4_PPCLK_COUNT];
    uint32_t              hard_max_mhz[RDNA4_PPCLK_COUNT];
    uint32_t              soft_min_mhz[RDNA4_PPCLK_COUNT];
    uint32_t              soft_max_mhz[RDNA4_PPCLK_COUNT];
    uint32_t              curr_clk_mhz[RDNA4_PPCLK_COUNT];
    bool                  uclk_pinned;

    /* FAMS2 v2.1 state machine */
    rdna4_fams2_state_t   fams2_state;
    uint32_t              fams2_stream_mask;
    uint32_t              fams2_offload_flips;
    bool                  fams2_allow_uclk_pstate;

    /* OverDrive state & bounds */
    rdna4_smu_od_state_t  od;

    /* Telemetry / Golden TSC */
    uint64_t              golden_tsc;
    uint32_t              metrics_counter;
    uint32_t              temp_edge_c;
    uint32_t              fan_rpm;
} rdna4_smu_state_t;

typedef struct rdna4_psp_smu_ctx {
    const rdna4_sku_profile_t *sku;
    rdna4_pci_rom_state_t     *pci;
    rdna4_trap_log_t          *traps;
    bool (*baco_precond_fn)(void *cb_ctx, uint32_t msg, uint32_t param);
    void                      *baco_precond_ctx;
    rdna4_psp_state_t          psp;
    rdna4_smu_state_t          smu;
} rdna4_psp_smu_ctx_t;

void rdna4_psp_smu_init(rdna4_psp_smu_ctx_t *ctx,
                        const rdna4_sku_profile_t *sku,
                        rdna4_pci_rom_state_t *pci,
                        rdna4_trap_log_t *traps);
void rdna4_psp_smu_reset(rdna4_psp_smu_ctx_t *ctx);

bool rdna4_psp_smu_mmio_read(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val);
bool rdna4_psp_smu_mmio_write(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw, uint32_t val);

/* FAMS2 v2.1 control API (invoked by DMUB or direct test harness) */
bool rdna4_smu_fams2_configure(rdna4_psp_smu_ctx_t *ctx, bool enable, uint32_t stream_mask);
bool rdna4_smu_fams2_is_active(const rdna4_psp_smu_ctx_t *ctx);

/* GFXOFF guard check for GC register accesses */
bool rdna4_smu_check_gc_awake(rdna4_psp_smu_ctx_t *ctx, uint32_t reg_dw);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_PSP_SMU_H */
