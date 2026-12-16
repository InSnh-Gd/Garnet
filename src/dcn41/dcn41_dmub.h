#ifndef DCN41_DMUB_API_H
#define DCN41_DMUB_API_H

#include "dcn41.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Command slot and ring-buffer dimensions */
#define DCN41_DMUB_CMD_SIZE 64u
#define DCN41_DMUB_RB_SIZE  (64u * 128u)

/* Inbox command types and VBIOS subtypes */
#define DCN41_DMUB_CMD_QUERY_FEATURE_CAPS        6u
#define DCN41_DMUB_CMD_VBIOS                     128u
#define DCN41_DMUB_VBIOS_DIGX_ENCODER_CONTROL    0u
#define DCN41_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL 1u
#define DCN41_DMUB_VBIOS_SET_PIXEL_CLOCK         2u
#define DCN41_DMUB_VBIOS_ENABLE_DISP_POWER_GATING 3u

/* Firmware trailer magic and GPINT constants */
#define DCN41_DMUB_FW_META_MAGIC          0x444D5542u
#define DCN41_DMUB_GPINT_STOP_FW_RESPONSE 0xDEADDEADu
#define DCN41_DMUB_GPINT_GET_FW_VERSION   1u
#define DCN41_DMUB_GPINT_STOP_FW          2u

/* DMCUB internal address-space bases */
#define DCN41_DMUB_CW0_BASE            0x60000000u
#define DCN41_DMUB_CW1_BASE            0x61000000u
#define DCN41_DMUB_CW3_BASE            0x63000000u
#define DCN41_DMUB_CW4_BASE            0x64000000u
#define DCN41_DMUB_CW5_BASE            0x65000000u
#define DCN41_DMUB_CW6_BASE            0x66000000u
#define DCN41_DMUB_REGION4_INBOX1_BASE 0x80000000u
#define DCN41_DMUB_TRACE_ENTRY_OFFSET  16u
#define DCN41_DMUB_OUTBOX0_TRACE_BASE  (0xa0000000u + DCN41_DMUB_TRACE_ENTRY_OFFSET)

/* Command header bit definitions */
#define DCN41_DMUB_HDR_TYPE_SHIFT            0u
#define DCN41_DMUB_HDR_TYPE_MASK             0x000000FFu
#define DCN41_DMUB_HDR_SUB_TYPE_SHIFT        8u
#define DCN41_DMUB_HDR_SUB_TYPE_MASK         0x0000FF00u
#define DCN41_DMUB_HDR_RET_STATUS_MASK       0x00010000u
#define DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK 0x00020000u
#define DCN41_DMUB_HDR_IS_REG_BASED_MASK     0x00040000u
#define DCN41_DMUB_HDR_PAYLOAD_BYTES_SHIFT   24u
#define DCN41_DMUB_HDR_PAYLOAD_BYTES_MASK    0x3F000000u

/* GPINT mailbox bit definitions */
#define DCN41_DMUB_GPINT_PARAM_MASK    0x0000FFFFu
#define DCN41_DMUB_GPINT_COMMAND_SHIFT 16u
#define DCN41_DMUB_GPINT_COMMAND_MASK  0x0FFF0000u
#define DCN41_DMUB_GPINT_STATUS_SHIFT  28u
#define DCN41_DMUB_GPINT_STATUS_MASK   0xF0000000u

/* SCRATCH0 boot status flags */
#define DCN41_DMUB_BOOT_DAL_FW              0x001u
#define DCN41_DMUB_BOOT_MAILBOX_RDY         0x002u
#define DCN41_DMUB_BOOT_OPTIMIZED_INIT_DONE 0x004u
#define DCN41_DMUB_BOOT_RESTORE_REQUIRED    0x008u
#define DCN41_DMUB_BOOT_DEFER_LOAD          0x010u
#define DCN41_DMUB_BOOT_FAMS_ENABLED        0x020u
#define DCN41_DMUB_BOOT_DETECTION_REQUIRED  0x040u
#define DCN41_DMUB_BOOT_HW_POWER_INIT_DONE  0x080u
#define DCN41_DMUB_BOOT_ONO_REGIONS_ENABLED 0x100u

/* SCRATCH14 boot option bits */
#define DCN41_DMUB_BOOT_OPT_PEMU_ENV                (1u << 0)
#define DCN41_DMUB_BOOT_OPT_FPGA_ENV                (1u << 1)
#define DCN41_DMUB_BOOT_OPT_OPTIMIZED_INIT          (1u << 2)
#define DCN41_DMUB_BOOT_OPT_SKIP_PHY_ACCESS         (1u << 3)
#define DCN41_DMUB_BOOT_OPT_DISABLE_CLK_GATE        (1u << 4)
#define DCN41_DMUB_BOOT_OPT_SKIP_PHY_INIT_PANEL_SEQ (1u << 5)
#define DCN41_DMUB_BOOT_OPT_Z10_DISABLE             (1u << 6)

/* Firmware ABI wire-format structures (byte-packed, little-endian) */
struct __attribute__((packed)) dcn41_dmub_cmd {
    uint32_t header;
    uint8_t  payload[60];
};

struct __attribute__((packed)) dcn41_dmub_encoder_stream_setup_v1_5 {
    uint8_t  digid;
    uint8_t  action;
    uint8_t  digmode;
    uint8_t  lanenum;
    uint32_t pclk_10khz;
    uint8_t  bitpercolor;
    uint8_t  dplinkrate_270mhz;
    uint8_t  reserved[2];
};

struct __attribute__((packed)) dcn41_dmub_transmitter_control_v1_7 {
    uint8_t  phyid;
    uint8_t  action;
    uint8_t  mode_laneset;
    uint8_t  lanenum;
    uint32_t symclk;
    uint8_t  hpdsel;
    uint8_t  digfe_sel;
    uint8_t  connobj_id;
    uint8_t  hpo_instance;
    uint8_t  txffe_lane_sel;
    uint8_t  skip_phy_ssc_reduction;
    uint8_t  reserved2[2];
    uint32_t reserved3[11];
};

struct __attribute__((packed)) dcn41_dmub_set_pixel_clock_v1_7 {
    uint32_t pixclk_100hz;
    uint8_t  pll_id;
    uint8_t  encoderobjid;
    uint8_t  encoder_mode;
    uint8_t  miscinfo;
    uint8_t  crtc_id;
    uint8_t  deep_color_ratio;
    uint8_t  reserved1[2];
    uint32_t reserved2;
};

struct __attribute__((packed)) dcn41_dmub_disp_power_gating_v2_1 {
    uint8_t disp_pipe_id;
    uint8_t enable;
    uint8_t padding[2];
};

struct __attribute__((packed)) dcn41_dmub_feature_caps {
    uint8_t psr;
    uint8_t fw_assisted_mclk_switch_ver;
    uint8_t reserved[4];
    uint8_t subvp_psr_support;
    uint8_t gecc_enable;
    uint8_t replay_supported;
    uint8_t replay_reserved[3];
    uint8_t abm_aux_backlight_support;
    uint8_t lsdma_support_in_dmu;
};

struct __attribute__((packed)) dcn41_dmub_fw_meta_info {
    uint32_t magic_value;
    uint32_t fw_region_size;
    uint32_t trace_buffer_size;
    uint32_t fw_version;
    uint8_t  dal_fw;
    uint8_t  reserved[3];
    uint32_t shared_state_size;
    uint16_t shared_state_features;
    uint16_t reserved2;
    uint32_t feature_bits;
};

enum dcn41_dmub_verdict {
    DCN41_DMUB_ALIVE_IDLE = 0,
    DCN41_DMUB_ALIVE_BUSY,
    DCN41_DMUB_NOT_RUNNING,
    DCN41_DMUB_IN_RESET,
    DCN41_DMUB_NOT_READY,
    DCN41_DMUB_RING_INSANE
};

enum dcn41_dmub_ring_map {
    DCN41_DMUB_MAP_UNKNOWN = 0,
    DCN41_DMUB_MAP_CW4,
    DCN41_DMUB_MAP_REGION4
};

struct dcn41_dmub_state {
    uint32_t cntl;
    uint32_t cntl2;
    uint32_t sec_cntl;
    uint32_t scratch0;
    uint32_t scratch7;
    uint32_t scratch14;
    uint32_t scratch15;
    uint32_t gpint_datain1;
    uint32_t fault_addr;
    uint32_t inbox1_base;
    uint32_t inbox1_size;
    uint32_t inbox1_wptr;
    uint32_t inbox1_rptr;
    uint32_t outbox1_base;
    uint32_t outbox1_size;
    uint32_t outbox1_wptr;
    uint32_t outbox1_rptr;
    uint32_t cw4_offset;
    uint32_t cw4_offset_high;
    uint32_t cw4_base;
    uint32_t cw4_top;
    uint32_t region4_offset;
    uint32_t region4_offset_high;
    uint32_t region4_top;
    uint32_t fb_location_base;
    uint32_t fb_location_top;
    uint32_t fb_offset;
    uint8_t  enabled;
    uint8_t  soft_reset;
    uint8_t  dal_fw;
    uint8_t  mailbox_rdy;
    uint8_t  verdict;
    uint8_t  ring_map;
    uint64_t ring_addr;
    uint64_t fb_base_mc;
};

typedef uint32_t (*dcn41_mem_read32_fn)(void *ctx, uint64_t mc);
typedef void (*dcn41_mem_write32_fn)(void *ctx, uint64_t mc, uint32_t val);

struct dcn41_dmub_ring {
    struct dcn41_dev    *dev;
    dcn41_mem_read32_fn  mread;
    dcn41_mem_write32_fn mwrite;
    void                *mcookie;
    uint64_t             ring_addr;
    uint32_t             capacity;
    uint32_t             wptr;
    uint32_t             rptr;
    uint32_t             submitted;
    uint32_t             reported;
    uint32_t             magic;
};

struct dcn41_dmub_window {
    uint64_t gpu_addr;
    uint32_t base;
    uint32_t top;
};

struct dcn41_dmub_handoff_windows {
    struct dcn41_dmub_window cw0;
    struct dcn41_dmub_window cw1;
    struct dcn41_dmub_window cw2;
    struct dcn41_dmub_window cw3;
    struct dcn41_dmub_window cw4;
    struct dcn41_dmub_window cw5;
    struct dcn41_dmub_window cw6;
    struct dcn41_dmub_window region6;
    uint32_t                 inbox1_base;
    uint32_t                 inbox1_size;
    uint32_t                 outbox1_base;
    uint32_t                 outbox1_size;
    uint32_t                 outbox0_base;
    uint32_t                 outbox0_size;
};

/* Probe, VRAM bounds, and GPINT mailbox */
bool dcn41_dmub_ring_in_vram_reservation(const struct dcn41_dmub_state *state,
                                         uint64_t vram_bytes,
                                         uint64_t res_off, uint64_t res_bytes);
int  dcn41_dmub_probe(struct dcn41_dev *dev, struct dcn41_dmub_state *state);
int  dcn41_dmub_gpint(struct dcn41_dev *dev, uint32_t cmd_code,
                      uint16_t param, uint32_t limit_us);
int  dcn41_dmub_gpint_response(struct dcn41_dev *dev, uint32_t *out_val);

/* Inbox1 ring submission and completion */
int  dcn41_dmub_ring_attach(struct dcn41_dmub_ring *ring, struct dcn41_dev *dev,
                            const struct dcn41_dmub_state *state,
                            dcn41_mem_read32_fn rfn, dcn41_mem_write32_fn wfn,
                            void *ctx);
bool dcn41_dmub_ring_full(const struct dcn41_dmub_ring *ring);
int  dcn41_dmub_ring_submit_batch(struct dcn41_dmub_ring *ring,
                                  const struct dcn41_dmub_cmd *cmds,
                                  uint32_t count);
int  dcn41_dmub_ring_submit(struct dcn41_dmub_ring *ring,
                            const struct dcn41_dmub_cmd *cmd);
int  dcn41_dmub_ring_wait_idle(struct dcn41_dmub_ring *ring, uint32_t limit_us);
int  dcn41_dmub_ring_return_data(const struct dcn41_dmub_ring *ring,
                                 struct dcn41_dmub_cmd *out_cmd);

/* Pure command builders */
uint32_t dcn41_dmub_header(uint8_t type, uint8_t sub, uint8_t bytes, bool ret);
void     dcn41_dmub_cmd_zero(struct dcn41_dmub_cmd *cmd);
void     dcn41_dmub_build_encoder_control(struct dcn41_dmub_cmd *cmd,
                                          uint8_t digid, uint8_t action,
                                          uint8_t digmode, uint8_t lanenum,
                                          uint32_t pclk_khz, uint8_t bpc_atom,
                                          bool hdmi);
void     dcn41_dmub_build_transmitter_control(struct dcn41_dmub_cmd *cmd,
                                              uint8_t phyid, uint8_t action,
                                              uint8_t mode_laneset, uint8_t lanenum,
                                              uint32_t pclk_khz, uint8_t hpdsel,
                                              uint8_t digfe_sel, uint8_t connobj_id,
                                              uint8_t hpo_instance, bool skip_ssc);
void     dcn41_dmub_build_transmitter_control_uhbr(struct dcn41_dmub_cmd *cmd,
                                                   uint8_t phyid, uint8_t action,
                                                   uint8_t mode_laneset, uint8_t lanenum,
                                                   uint32_t symclk_10khz, uint8_t hpdsel,
                                                   uint8_t connobj_id, uint8_t hpo_instance,
                                                   uint8_t txffe_lane_sel, bool skip_ssc);
void     dcn41_dmub_build_set_pixel_clock(struct dcn41_dmub_cmd *cmd,
                                          uint32_t pclk_100hz, uint8_t pll_id,
                                          uint8_t enc_obj, uint8_t enc_mode,
                                          uint8_t misc, uint8_t crtc, uint8_t dcr);
void     dcn41_dmub_build_disp_power_gating(struct dcn41_dmub_cmd *cmd,
                                            uint8_t pipe_id, bool en);
void     dcn41_dmub_build_query_feature_caps(struct dcn41_dmub_cmd *cmd);

/* Firmware metadata parsers */
int dcn41_dmub_fw_meta_from_blob(const uint8_t *buf, uint32_t len, uint32_t tail_off,
                                 struct dcn41_dmub_fw_meta_info *out);
int dcn41_dmub_fw_meta_scan(const uint8_t *buf, uint32_t len,
                            struct dcn41_dmub_fw_meta_info *out);
int dcn41_dmub_fw_meta_from_psp(const uint8_t *signed_buf, uint32_t signed_len,
                                struct dcn41_dmub_fw_meta_info *out,
                                uint32_t *out_code_len);

/* VBIOS-to-DAL firmware handoff helpers */
int dcn41_dmub_is_supported(struct dcn41_dev *dev, bool *out_sup);
int dcn41_dmub_verify_reset(struct dcn41_dev *dev);
int dcn41_dmub_write_boot_options(struct dcn41_dev *dev, uint32_t opts);
int dcn41_dmub_stop_and_reset(struct dcn41_dev *dev, uint32_t limit_us);
int dcn41_dmub_prepare_cold_reset(struct dcn41_dev *dev);
int dcn41_dmub_program_windows(struct dcn41_dev *dev,
                               const struct dcn41_dmub_handoff_windows *cfg);
int dcn41_dmub_release_and_wait(struct dcn41_dev *dev, uint32_t psp_ver,
                                uint32_t limit_us);

#ifdef __cplusplus
}
#endif

#include "dcn41_dmub_layout.h"

#endif /* DCN41_DMUB_API_H */
