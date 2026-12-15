#ifndef DCN41_CORE_API_H
#define DCN41_CORE_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dcn41_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Display controller geometry */
#define DCN41_NUM_SEGS  5u
#define DCN41_NUM_PIPES 4u
#define DCN41_NUM_HPD   4u

/* Canonical DMU IP-discovery segment bases for DCN 4.1.0 */
#define DCN41_SEG0_EXPECTED 0x00000012u
#define DCN41_SEG1_EXPECTED 0x000000c0u
#define DCN41_SEG2_EXPECTED 0x000034c0u
#define DCN41_SEG3_EXPECTED 0x00009000u
#define DCN41_SEG4_EXPECTED 0x02403c00u

/* Interrupt Handler client and source identifiers */
#define DCN41_IH_CLIENT_DCE                0x04u
#define DCN41_IH_SRC_HPD                   0x09u
#define DCN41_IH_SRC_VLINE0_OTG0           0x1Eu
#define DCN41_IH_SRC_VLINE0_OTG5           0x38u
#define DCN41_IH_SRC_VSTARTUP_OTG0         0x3Cu
#define DCN41_IH_SRC_PFLIP_HUBP0           0x4Fu
#define DCN41_IH_SRC_VUPDATE_NO_LOCK_OTG0  0x57u
#define DCN41_IH_SRC_DMCUB_OUTBOX          0x68u

/* Device sentinel, flags, and masks */
#define DCN41_DEV_MAGIC           0x31344e44u
#define DCN41_F_ALLOW_OTHER_BASES 0x1u
#define DCN41_BASE_IDX_READ_MASK  0xEu
#define DCN41_FRAME_COUNT_MASK    DCN41_OTG_OTG_STATUS_FRAME_COUNT__OTG_FRAME_COUNT_MASK

/* Return status codes */
enum {
    DCN41_OK         = 0,
    DCN41_E_ARG      = -1,
    DCN41_E_INST     = -2,
    DCN41_E_BASES    = -3,
    DCN41_E_WINDOW   = -4,
    DCN41_E_ADDR     = -5,
    DCN41_E_TIMEOUT  = -6,
    DCN41_E_UNINIT   = -7,
    DCN41_E_NOREQ    = -8,
    DCN41_E_RACE     = -9,
    DCN41_E_FULL     = -10,
    DCN41_E_READBACK = -11,
    DCN41_E_STATE    = -12,
    DCN41_E_HW       = -13
};

/* Host-supplied MMIO and microsecond delay callbacks */
typedef uint32_t (*dcn41_rreg_fn)(void *ctx, uint32_t dword_addr);
typedef void (*dcn41_wreg_fn)(void *ctx, uint32_t dword_addr, uint32_t val);
typedef void (*dcn41_udelay_fn)(void *ctx, uint32_t us);

/* DCN 4.1 runtime device context */
struct dcn41_dev {
    uint32_t        magic;
    uint32_t        flags;
    void           *cookie;
    dcn41_rreg_fn   rreg;
    dcn41_wreg_fn   wreg;
    dcn41_udelay_fn udelay;
    uint32_t        seg[DCN41_NUM_SEGS];
    uint32_t        mmio_dwords;
    uint64_t        scanout_lo;
    uint64_t        scanout_hi;
    uint64_t        hubp_request_addr[DCN41_NUM_PIPES];
    uint8_t         hubp_request_valid[DCN41_NUM_PIPES];
    uint8_t         hubp_power_gated[DCN41_NUM_PIPES];
    uint64_t        flip_exact[2];
    uint32_t        flip_exact_n;
};

/* Logical interrupt categories decoded from IH ring entries */
enum dcn41_irq_kind {
    DCN41_IRQ_NONE = 0,
    DCN41_IRQ_HPD,
    DCN41_IRQ_HPD_RX,
    DCN41_IRQ_VLINE0,
    DCN41_IRQ_VSTARTUP,
    DCN41_IRQ_PFLIP,
    DCN41_IRQ_VUPDATE_NO_LOCK,
    DCN41_IRQ_DMCUB_OUTBOX,
    DCN41_IRQ_KIND_COUNT
};

struct dcn41_irq {
    uint8_t kind;
    uint8_t inst;
};

struct dcn41_otg_irq_status {
    uint32_t raw;
    uint8_t  vstartup_int_en;
    uint8_t  vstartup_occurred;
    uint8_t  vstartup_int_status;
    uint8_t  vupdate_no_lock_int_en;
    uint8_t  vupdate_no_lock_occurred;
    uint8_t  vupdate_no_lock_int_status;
};

struct dcn41_flip_irq_status {
    uint32_t raw;
    uint8_t  int_mask;
    uint8_t  int_type;
    uint8_t  occurred;
    uint8_t  int_status;
};

struct dcn41_otg_position {
    uint32_t horizontal_count;
    uint32_t vertical_count;
    uint32_t nominal_vcount;
};

/* Core setup, address resolution, and integer refresh calculations */
int dcn41_dev_init(struct dcn41_dev *d, void *ctx,
                   dcn41_rreg_fn rfn, dcn41_wreg_fn wfn, dcn41_udelay_fn ufn,
                   const uint32_t segs[DCN41_NUM_SEGS],
                   uint32_t bar_dwords, uint32_t init_flags);

int dcn41_dev_set_scanout_window(struct dcn41_dev *d, uint64_t low, uint64_t high);
int dcn41_dev_set_flip_exact(struct dcn41_dev *d, const uint64_t *list, uint32_t count);

uint32_t dcn41_abs(const struct dcn41_dev *dev, uint32_t offset, uint32_t base_idx);
uint32_t dcn41_abs_rd(const struct dcn41_dev *dev, uint32_t offset, uint32_t base_idx);

uint32_t dcn41_frame_delta(uint32_t start_cnt, uint32_t end_cnt);
uint64_t dcn41_refresh_mhz(uint32_t start_cnt, uint32_t end_cnt, uint64_t dt_ns);
uint64_t dcn41_nominal_refresh_mhz(uint32_t pclk_100hz, uint32_t htot, uint32_t vtot);

/* HUBP surface programming and status queries */
int dcn41_hubp_require_linear(struct dcn41_dev *dev, uint32_t pipe);
int dcn41_hubp_require_supported_tiling(struct dcn41_dev *dev, uint32_t pipe);
int dcn41_hubp_set_sw_mode(struct dcn41_dev *dev, uint32_t pipe, uint32_t sw_mode);
int dcn41_hubp_set_dcc_mcache(struct dcn41_dev *dev, uint32_t pipe, bool dcc_en,
                              uint32_t mcache_id_first, uint32_t mcache_id_second,
                              uint32_t split_location);
int dcn41_hubp_program_flip(struct dcn41_dev *dev, uint32_t pipe,
                            uint64_t addr, uint32_t vmid,
                            bool is_tmz, bool is_immediate);
int dcn41_hubp_is_flip_pending(struct dcn41_dev *dev, uint32_t pipe,
                               bool *out_pending, uint64_t *out_earliest);
int dcn41_hubp_set_flip_int(struct dcn41_dev *dev, uint32_t pipe);
int dcn41_hubp_in_blank(struct dcn41_dev *dev, uint32_t pipe, bool *out_blank);
int dcn41_hubp_read_primary_addr(struct dcn41_dev *dev, uint32_t pipe, uint64_t *out_addr);

/* Display interrupt routing and control */
struct dcn41_irq dcn41_ih_to_irq(uint32_t client, uint32_t src, uint32_t ctx0);
int dcn41_irq_ack(struct dcn41_dev *dev, struct dcn41_irq irq);
int dcn41_irq_set(struct dcn41_dev *dev, struct dcn41_irq irq, bool on);
int dcn41_otg_irq_status(struct dcn41_dev *dev, uint32_t pipe,
                         struct dcn41_otg_irq_status *out);
int dcn41_hubp_flip_irq_status(struct dcn41_dev *dev, uint32_t pipe,
                               struct dcn41_flip_irq_status *out);

/* OTG locking, raster counters, and active geometry */
int dcn41_otg_lock(struct dcn41_dev *dev, uint32_t pipe);
int dcn41_otg_unlock(struct dcn41_dev *dev, uint32_t pipe);
int dcn41_otg_get_position(struct dcn41_dev *dev, uint32_t pipe,
                           struct dcn41_otg_position *pos);
int dcn41_otg_get_frame_count(struct dcn41_dev *dev, uint32_t pipe, uint32_t *out_cnt);
int dcn41_otg_get_scanoutpos(struct dcn41_dev *dev, uint32_t pipe,
                             uint32_t *vb_start, uint32_t *vb_end,
                             uint32_t *hpos, uint32_t *vpos);
int dcn41_otg_get_active_size(struct dcn41_dev *dev, uint32_t pipe,
                              bool *out_en, uint32_t *out_w, uint32_t *out_h);
int dcn41_otg_is_counter_moving(struct dcn41_dev *dev, uint32_t pipe, bool *out_moving);
int dcn41_otg_get_totals(struct dcn41_dev *dev, uint32_t pipe,
                         uint32_t *out_h, uint32_t *out_v);

#ifdef __cplusplus
}
#endif

#endif /* DCN41_CORE_API_H */
