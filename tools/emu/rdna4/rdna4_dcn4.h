/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_dcn4.h: DCN 4.01 4-pipe display hardware model with power-gated
 * DOMAIN0..3 MMIO traps, DET/CRB budget verification, MPCC_OGAM double-buffer
 * checks, DIO DP/AUX/DPCD/MST hub, HPO HDMI 2.1 FRL + degraded-cable fallback
 * + SCDC CED counters, parametric 1..8-block HF-EEODB EDID generator, HPD/DPMS
 * state machines, and built-in hardware invariant traps.
 */
#ifndef GARNET_RDNA4_DCN4_H
#define GARNET_RDNA4_DCN4_H

#include "rdna4_emu_types.h"
#include "rdna4_gmc_iommu.h"
#include "rdna4_psp_smu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4_DCN_MAX_PIPES           4u
#define RDNA4_DCN_MAX_PORTS           4u
#define RDNA4_DCN_CRB_MAX_SEGMENTS    21u   /* 21 x 64 KiB = 1344 KiB */
#define RDNA4_DCN_EDID_MAX_BLOCKS     8u
#define RDNA4_DCN_EDID_MAX_BYTES      (RDNA4_DCN_EDID_MAX_BLOCKS * 128u)
#define RDNA4_DCN_MST_MAX_SINKS       4u

/* DMU Segment sizes (in dwords) */
#define RDNA4_DMU_SEG1_DWORDS         0x0200u
#define RDNA4_DMU_SEG2_DWORDS         0x3400u
#define RDNA4_DMU_SEG3_DWORDS         0x1000u

/* Hazard register: ODM_MEM_PWR_CTRL2 (seg2 + 0x1e2f, abs 0x52ef) */
#define RDNA4_DCN_SEG2_HAZARD_OFF     0x1E2Fu

/* Pixel formats (CNVC_SURFACE_PIXEL_FORMAT) */
#define RDNA4_PIXFMT_ARGB8888         8u
#define RDNA4_PIXFMT_ARGB2101010      10u
#define RDNA4_PIXFMT_RGBA16F          25u

/* HDMI 2.1 FRL rates (matching dcn_hdmi_modeset_pure.h FrlRate enum) */
typedef enum rdna4_frl_rate {
    RDNA4_FRL_NONE  = 0, /* TMDS only */
    RDNA4_FRL_3X3   = 1, /*  9 Gbps */
    RDNA4_FRL_3X6   = 2, /* 18 Gbps */
    RDNA4_FRL_4X6   = 3, /* 24 Gbps */
    RDNA4_FRL_4X8   = 4, /* 32 Gbps */
    RDNA4_FRL_4X10  = 5, /* 40 Gbps */
    RDNA4_FRL_4X12  = 6, /* 48 Gbps */
} rdna4_frl_rate_t;

typedef enum rdna4_port_kind {
    RDNA4_PORT_NONE = 0,
    RDNA4_PORT_DP_SST,
    RDNA4_PORT_DP_MST,
    RDNA4_PORT_HDMI_TMDS,
    RDNA4_PORT_HDMI_FRL,
} rdna4_port_kind_t;

typedef enum rdna4_edid_corrupt_mode {
    RDNA4_EDID_VALID = 0,
    RDNA4_EDID_BAD_CHECKSUM_BLOCK0,
    RDNA4_EDID_BAD_CHECKSUM_LAST_BLOCK,
    RDNA4_EDID_TRUNCATED_BLOCK,
} rdna4_edid_corrupt_mode_t;

typedef struct rdna4_edid_spec {
    uint16_t                  mfg_id;          /* 2-byte compressed EISA ID */
    uint16_t                  product_code;
    uint32_t                  serial_number;
    const char               *monitor_name;
    uint32_t                  width;
    uint32_t                  height;
    uint32_t                  refresh_hz;
    uint32_t                  pixel_clock_khz;
    uint32_t                  hblank;
    uint32_t                  vblank;
    uint8_t                   bpc;             /* 8, 10, or 12 */
    uint8_t                   total_blocks;    /* 1..8 (uses HF-EEODB when > 2) */
    bool                      hdr10;
    bool                      vrr;
    uint8_t                   vrr_min_hz;
    uint8_t                   vrr_max_hz;
    bool                      dsc_12;
    rdna4_frl_rate_t          max_frl_rate;    /* 0 = TMDS only, 1..6 = FRL */
    rdna4_edid_corrupt_mode_t corrupt_mode;
} rdna4_edid_spec_t;

/* Parametric 1..8-block HF-EEODB EDID generator */
size_t rdna4_dcn4_generate_edid(const rdna4_edid_spec_t *spec, uint8_t *out_buf, size_t cap);
bool   rdna4_dcn4_edid_block_checksum_ok(const uint8_t *block128);

/* DP MST downstream sink entry */
typedef struct rdna4_mst_sink {
    bool     connected;
    uint8_t  port_num;
    uint8_t  vcpi;
    uint16_t full_pbn;
    uint16_t avail_pbn;
    uint8_t  edid[RDNA4_DCN_EDID_MAX_BYTES];
    size_t   edid_len;
} rdna4_mst_sink_t;

/* HDMI SCDC (I2C slave 0x54) + FRL link training state */
typedef struct rdna4_hdmi_scdc_state {
    uint8_t          regs[256];           /* SCDC 0x00..0xFF */
    rdna4_frl_rate_t max_cable_frl_rate;  /* Programmable cable ceiling for fallback */
    rdna4_frl_rate_t active_frl_rate;
    bool             frl_trained;
    bool             tmds_scrambling_en;
    bool             tmds_clk_ratio_40;
    uint32_t         training_attempts;
    uint32_t         rate_drop_count;
    uint16_t         ced_errors[4];       /* Channels 0..3 Character Error Detection counts */
} rdna4_hdmi_scdc_state_t;

/* Virtual DisplayPort / HDMI Sink attached to a DCN connector port */
typedef struct rdna4_dcn_port {
    rdna4_port_kind_t      kind;
    bool                   connected;
    bool                   link_trained;
    bool                   dpms_d3;
    bool                   dsc_enabled;
    bool                   hdr10_enabled;
    uint8_t                dp_link_rate_code; /* 0x06/0x0a/0x14/0x1e/0x01/0x04/0x02 */
    uint8_t                dp_lane_count;
    uint8_t                dpcd[0x2400];      /* DPCD address space 0x0000..0x23FF */

    /* EDID storage (1..8 blocks, up to 1024 bytes) */
    uint8_t                edid[RDNA4_DCN_EDID_MAX_BYTES];
    size_t                 edid_len;
    uint8_t                i2c_edid_segment;  /* E-DDC segment pointer (I2C 0x30) */
    uint16_t               i2c_edid_offset;

    /* DP MST hub state */
    bool                   mst_enabled;
    uint32_t               mst_sink_count;
    rdna4_mst_sink_t       mst_sinks[RDNA4_DCN_MST_MAX_SINKS];
    uint8_t                mst_vcpi_slots[64]; /* 64 MTP time slots -> VCPI */

    /* HDMI SCDC + FRL state */
    rdna4_hdmi_scdc_state_t scdc;
    bool                   phy_frl_enabled; /* DMUB HDMI FRL PHY active on this port */

    /* AUX FIFO engine state (aligned with dp_aux_transport.h) */
    uint32_t               aux_ctl;
    uint32_t               aux_sw_ctl;
    uint32_t               aux_arb_ctl;
    uint32_t               aux_int_ctl;
    uint32_t               aux_sw_status;
    uint8_t                aux_tx_buf[32];
    uint32_t               aux_tx_len;
    uint8_t                aux_rx_buf[32];
    uint32_t               aux_rx_len;
    uint32_t               aux_rx_pos;

    /* HPD register state */
    uint32_t               hpd_int_status;
    uint32_t               hpd_int_control;
    uint32_t               hpd_events;
} rdna4_dcn_port_t;

/* Per-pipe DCN 4.01 runtime state */
typedef struct rdna4_dcn_pipe {
    bool     domain_powered;          /* DOMAIN{i}_PG_STATUS: true=ON(0), false=OFF(2) */
    bool     dsc_domain_powered;      /* DOMAIN16+i_PG_STATUS */
    uint32_t det_programmed_segs;
    uint32_t det_current_segs;

    /* HUBP / Surface state */
    uint64_t surface_addr;
    uint64_t earliest_inuse_addr;
    uint32_t surface_pitch_px;
    uint32_t pixel_format;            /* 8 / 10 / 25 */
    uint32_t surface_vmid;            /* Programmed HUBPREQ_VMID_SETTINGS_0[3:0] */
    uint32_t active_vmid;             /* Latched VMID after surface commit */
    uint32_t tiling_sw_mode;          /* Programmed HUBP_DCSURF_TILING_CONFIG[2:0] */
    bool     dcc_enabled;             /* Programmed DCSURF_SURFACE_CONTROL.PRIMARY_SURFACE_DCC_EN */
    uint32_t mcache_id_config;        /* Programmed HUBP_DCHUBP_MCACHEID_CONFIG (0x05FB) */
    uint32_t mcache_split_coord;      /* Programmed HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE (0x05EA) */
    bool     last_vm_walk_ok;
    bool     last_vm_dcc;
    uint64_t last_vm_phys_addr;
    uint32_t vm_fault_count;
    bool     surface_update_locked;
    uint32_t surface_lock_held_frames;
    bool     hubp_blanked;
    uint32_t hubp_underflow_sticky;
    uint32_t flip_count;

    /* OTG / VRR / Lock state */
    bool     otg_enabled;
    bool     otg_master_locked;
    uint32_t otg_lock_held_frames;
    uint32_t otg_frame_count;
    bool     vrr_hw_active;
    uint32_t otg_vtotal;
    uint32_t otg_vtotal_min;
    uint32_t otg_vtotal_max;
    uint32_t odm_combine_mode;        /* 0=1:1 bypass, 1=2:1 ODM combine */
    uint32_t odm_seg_pipes[2];        /* Primary & partner pipe when 2:1 ODM */
    uint32_t bound_port;              /* 0..3 */

    /* MPCC_OGAM double-buffered LUT bank state */
    uint32_t ogam_mode_prog;          /* 0=bypass, 2=RAM */
    uint32_t ogam_mode_cur;
    uint32_t ogam_bank_prog;          /* 0=RAMA, 1=RAMB */
    uint32_t ogam_bank_cur;
    uint32_t ogam_host_sel;           /* 0=RAMA, 1=RAMB */
    uint32_t ogam_lut_writes[2];
} rdna4_dcn_pipe_t;

typedef struct rdna4_dcn4_ctx {
    const rdna4_sku_profile_t *sku;
    rdna4_psp_smu_ctx_t       *psp_smu;
    rdna4_gmc_iommu_ctx_t     *gmc;
    rdna4_trap_log_t          *traps;
    rdna4_host_dma_ops_t       host_ops;

    /* Backing register arrays for DMU segments 1, 2, 3 */
    uint32_t                   seg1[RDNA4_DMU_SEG1_DWORDS];
    uint32_t                   seg2[RDNA4_DMU_SEG2_DWORDS];
    uint32_t                   seg3[RDNA4_DMU_SEG3_DWORDS];

    uint32_t                   compbuf_programmed_segs;
    uint32_t                   compbuf_current_segs;
    bool                       compbuf_config_error;
    bool                       strict_det_check;

    rdna4_dcn_pipe_t           pipes[RDNA4_DCN_MAX_PIPES];
    rdna4_dcn_port_t           ports[RDNA4_DCN_MAX_PORTS];
} rdna4_dcn4_ctx_t;

void rdna4_dcn4_init(rdna4_dcn4_ctx_t *ctx,
                     const rdna4_sku_profile_t *sku,
                     rdna4_psp_smu_ctx_t *psp_smu,
                     rdna4_trap_log_t *traps,
                     const rdna4_host_dma_ops_t *host_ops);
void rdna4_dcn4_bind_gmc(rdna4_dcn4_ctx_t *ctx, rdna4_gmc_iommu_ctx_t *gmc);
void rdna4_dcn4_reset(rdna4_dcn4_ctx_t *ctx, bool preserve_sinks);

/* ---- Sink Attachment, Hotplug, MST & HDMI FRL/SCDC Control ---- */
bool rdna4_dcn4_attach_sink(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                            rdna4_port_kind_t kind, const rdna4_edid_spec_t *edid_spec,
                            rdna4_frl_rate_t cable_max_frl);
bool rdna4_dcn4_attach_mst_sink(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                uint32_t mst_idx, const rdna4_edid_spec_t *edid_spec,
                                uint16_t pbn);
bool rdna4_dcn4_mst_allocate_vcpi(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                  uint32_t mst_idx, uint8_t vcpi, uint8_t slots);

void rdna4_dcn4_hotplug(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool connected, bool short_irq);
void rdna4_dcn4_set_link_trained(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool trained,
                                 uint8_t dp_rate_code, uint8_t dp_lanes);

/* HDMI 2.1 SCDC I2C (0x54) & FRL Training / Degraded Cable Simulation */
bool rdna4_dcn4_set_phy_frl_enabled(rdna4_dcn4_ctx_t *ctx, uint32_t port, bool enabled);
bool rdna4_dcn4_scdc_read(rdna4_dcn4_ctx_t *ctx, uint32_t port, uint8_t offset, uint8_t *out_val);
bool rdna4_dcn4_scdc_write(rdna4_dcn4_ctx_t *ctx, uint32_t port, uint8_t offset, uint8_t val);
bool rdna4_dcn4_hdmi_train_frl(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                               rdna4_frl_rate_t requested_rate,
                               rdna4_frl_rate_t *out_achieved_rate);
void rdna4_dcn4_hdmi_inject_ced(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                                uint16_t ch0, uint16_t ch1, uint16_t ch2, uint16_t ch3);

/* Direct I2C EDID read (for HDMI DDC & E-DDC 0x30/0x50) */
bool rdna4_dcn4_ddc_read_edid(rdna4_dcn4_ctx_t *ctx, uint32_t port,
                              uint8_t *out_buf, size_t cap, size_t *out_len);

/* ---- Frame Tick & Hardware Invariant Audit ---- */
void rdna4_dcn4_tick_frame(rdna4_dcn4_ctx_t *ctx);
bool rdna4_dcn4_check_invariants(rdna4_dcn4_ctx_t *ctx);

/* ---- MMIO Dispatch (BAR5 absolute dword or per-segment helpers) ---- */
bool rdna4_dcn4_mmio_read(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val);
bool rdna4_dcn4_mmio_write(rdna4_dcn4_ctx_t *ctx, uint32_t reg_dw, uint32_t val);

uint32_t rdna4_dcn4_read_seg(rdna4_dcn4_ctx_t *ctx, uint32_t seg_idx, uint32_t off);
bool     rdna4_dcn4_write_seg(rdna4_dcn4_ctx_t *ctx, uint32_t seg_idx, uint32_t off, uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_DCN4_H */
