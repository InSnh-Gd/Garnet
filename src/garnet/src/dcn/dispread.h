// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// DC_I2C register sequence follows RDNA4FB readEDIDI2C (BSD-3-Clause).

#ifndef GARNET_DCN_DISPREAD_H
#define GARNET_DCN_DISPREAD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Accel selector action codes for read-only display telemetry verbs.
#define RDNA4DR_ACT_DDCREAD     91u
#define RDNA4DR_ACT_DMUBRING    92u
#define RDNA4DR_ACT_DISPCENSUS  93u
#define RDNA4DR_ACT_REGION4READ 94u
#define RDNA4DR_ACT_SCDCREAD    99u

// Status codes carried in reply word 0 low byte (0 indicates success).
enum {
    RDNA4DR_OK = 0,
    RDNA4DR_BAD_ARG = 1,
    RDNA4DR_NO_DEVICE = 2,
    RDNA4DR_ENGINE_DEAD = 3,
    RDNA4DR_HW_OWNED = 4,
    RDNA4DR_SW_BUSY = 5,
    RDNA4DR_NOT_GRANTED = 6,
    RDNA4DR_NACK = 7,
    RDNA4DR_TIMEOUT = 8,
    RDNA4DR_ABORTED = 9,
    RDNA4DR_OVERFLOW = 10,
    RDNA4DR_NO_DATA = 11,
    RDNA4DR_BUSY = 12,
    RDNA4DR_WRITE_REFUSED = 13,
    RDNA4DR_RING_UNREACHABLE = 14,
    RDNA4DR_NO_RING = 15,
    RDNA4DR_PAGE_RANGE = 16,
    RDNA4DR_REGION4_BAD = 17,
    RDNA4DR_VRAM_READ_FAILED = 18,
    RDNA4DR_CMD_OFF = 19,
    RDNA4DR_HDR_REFUSED = 20,
    RDNA4DR_PAYLOAD_REFUSED = 21,
    RDNA4DR_DMUB_NOT_READY = 22,
    RDNA4DR_RING_BUSY = 23,
    RDNA4DR_RING_WRAP = 24,
    RDNA4DR_RING_NOT_REGION4 = 25,
    RDNA4DR_SLOT_WRITE_FAILED = 26,
    RDNA4DR_READBACK_MISMATCH = 27,
    RDNA4DR_WPTR_REFUSED = 28,
    RDNA4DR_POLL_TIMEOUT = 29,
    RDNA4DR_VARS_FAILED = 30,
    RDNA4DR_NO_SAVE = 31,
    RDNA4DR_SAVE_DIRTY = 32,
    RDNA4DR_MODE_REFUSED = 33,
    RDNA4DR_CTX_REFUSED = 34,
    RDNA4DR_RING_NOT_IDLE = 35,
    RDNA4DR_RING_SIZE_REFUSED = 36,
    RDNA4DR_REPLAY_REFUSED = 37,
    RDNA4DR_HELD_REFUSED = 38,
    RDNA4DR_STATUS_COUNT = 39
};

// DC_I2C controller offsets (BASE_IDX 2, except time base div on BASE_IDX 1).
#define RDNA4DR_MICROSECOND_TIME_BASE_DIV 0x007bu
#define RDNA4DR_I2C_CONTROL               0x1e98u
#define RDNA4DR_I2C_ARBITRATION           0x1e99u
#define RDNA4DR_I2C_SW_STATUS             0x1e9bu
#define RDNA4DR_I2C_DDC1_SPEED            0x1ea2u
#define RDNA4DR_I2C_DDC1_SETUP            0x1ea3u
#define RDNA4DR_I2C_TRANSACTION0          0x1eaeu
#define RDNA4DR_I2C_DATA                  0x1eb2u
#define RDNA4DR_DIO_MEM_PWR_STATUS        0x1eddu
#define RDNA4DR_DIO_MEM_PWR_CTRL          0x1edeu

// DC_I2C bitfields.
#define RDNA4DR_CTL_GO              (1u << 0)
#define RDNA4DR_CTL_SOFT_RESET      (1u << 1)
#define RDNA4DR_CTL_SW_STATUS_RESET (1u << 3)
#define RDNA4DR_CTL_DDC_SELECT_SHIFT 8u
#define RDNA4DR_CTL_TXN_COUNT_SHIFT  20u

#define RDNA4DR_ARB_RW_STATUS_SHIFT 2u
#define RDNA4DR_ARB_RW_STATUS_MASK  (3u << 2)
#define RDNA4DR_ARB_NO_QUEUED_SW_GO (1u << 4)
#define RDNA4DR_ARB_SW_USE_REQ      (1u << 20)
#define RDNA4DR_ARB_SW_DONE_USING   (1u << 21)

#define RDNA4DR_ST_DONE     (1u << 2)
#define RDNA4DR_ST_ABORTED  (1u << 4)
#define RDNA4DR_ST_TIMEOUT  (1u << 5)
#define RDNA4DR_ST_OVERFLOW (1u << 7)
#define RDNA4DR_ST_NACK     (1u << 8)
#define RDNA4DR_ST_FAIL_MASK \
    (RDNA4DR_ST_ABORTED | RDNA4DR_ST_TIMEOUT | RDNA4DR_ST_OVERFLOW | RDNA4DR_ST_NACK)

#define RDNA4DR_SETUP_CLK_EN (1u << 3)
#define RDNA4DR_SETUP_ENABLE (1u << 6)
#define RDNA4DR_SETUP_VALUE  (RDNA4DR_SETUP_ENABLE | RDNA4DR_SETUP_CLK_EN | (1u << 2) | (3u << 24))

#define RDNA4DR_TXN_READ         (1u << 0)
#define RDNA4DR_TXN_STOP_ON_NACK (1u << 8)
#define RDNA4DR_TXN_START        (1u << 12)
#define RDNA4DR_TXN_STOP         (1u << 13)
#define RDNA4DR_TXN_COUNT_SHIFT  16u

#define RDNA4DR_DATA_READ        (1u << 0)
#define RDNA4DR_DATA_SHIFT       8u
#define RDNA4DR_DATA_INDEX_SHIFT 16u
#define RDNA4DR_DATA_INDEX_WRITE (1u << 31)

// DDC / E-DDC and SCDC protocol limits.
#define RDNA4DR_DDC_LINE_MIN     2u
#define RDNA4DR_DDC_LINE_MAX     3u
#define RDNA4DR_DDC_BLOCK_MAX    3u
#define RDNA4DR_EDDC_MAX_LINES   4u
#define RDNA4DR_EDDC_MAX_BLOCKS  8u
#define RDNA4DR_EDID_BLOCK       128u
#define RDNA4DR_DDC_PAGE0_BYTES  88u
#define RDNA4DR_DDC_ADDR_EDID_W  0xA0u
#define RDNA4DR_DDC_ADDR_EDID_R  0xA1u
#define RDNA4DR_DDC_ADDR_SEG_W   0x60u
#define RDNA4DR_DDC_MAX_TXN      3u
#define RDNA4DR_DDC_POLL_STEP_US 10u
#define RDNA4DR_DDC_POLL_PER_TXN 2000u
#define RDNA4DR_DDC_FIFO_MAX     8u

#define RDNA4DR_SCDC_ADDR_W           0xA8u
#define RDNA4DR_SCDC_ADDR_R           0xA9u
#define RDNA4DR_SCDC_OFF_MAX          0x5Fu
#define RDNA4DR_SCDC_END              0x60u
#define RDNA4DR_SCDC_LEN_MAX          16u
#define RDNA4DR_SCDC_SINK_VERSION     0x01u
#define RDNA4DR_SCDC_TMDS_CONFIG      0x20u
#define RDNA4DR_SCDC_SCRAMBLER_STATUS 0x21u
#define RDNA4DR_SCDC_STATUS_FLAGS     0x40u
#define RDNA4DR_SCDC_ERR_DETECT       0x50u

// DMUB ring & REGION4 limits.
#define RDNA4DR_DMUB_CMD_SIZE                      64u
#define RDNA4DR_DMUB_MAX_DECODE                    25u
#define RDNA4DR_DMUB_PAYLOAD_SHOWN                 32u
#define RDNA4DR_DMUB_PAGE_SCRATCH                  0x80u
#define RDNA4DR_DMUB_SCRATCH_FIRST                 0x01e3u
#define RDNA4DR_DMUB_SCRATCH_COUNT                 19u
#define RDNA4DR_DMUB_TYPE_QUERY_FEATURE_CAPS       6u
#define RDNA4DR_DMUB_TYPE_VBIOS                    128u
#define RDNA4DR_DMUB_VBIOS_DIGX_ENCODER_CONTROL    0u
#define RDNA4DR_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL 1u
#define RDNA4DR_DMUB_VBIOS_SET_PIXEL_CLOCK         2u
#define RDNA4DR_DMUB_VBIOS_ENABLE_DISP_POWER_GATING 3u

#define RDNA4DR_R4_WINDOW     0x10000u
#define RDNA4DR_R4_MAX_DWORDS 64u
#define RDNA4DR_R4_PER_PAGE   22u
#define RDNA4DR_R4_PAGES      3u

// DMU segment bases for absolute register address formatting.
#define RDNA4DR_SEG1 0x000000c0u
#define RDNA4DR_SEG2 0x000034c0u
#define RDNA4DR_SEG3 0x00009000u

// Register census page counts.
#define RDNA4DR_CENSUS_COUNT        40u
#define RDNA4DR_CENSUS_PER_PAGE     24u
#define RDNA4DR_CENSUS_PAGES        2u
#define RDNA4DR_CENSUS2_COUNT       135u
#define RDNA4DR_CENSUS2_PAGES       6u
#define RDNA4DR_CENSUS3_PAGE8_COUNT 23u
#define RDNA4DR_CENSUS3_PAGE9_COUNT 2u
#define RDNA4DR_CENSUS3_COUNT       (RDNA4DR_CENSUS3_PAGE8_COUNT + RDNA4DR_CENSUS3_PAGE9_COUNT)
#define RDNA4DR_CENSUS4_COUNT       9u
#define RDNA4DR_CENSUS5_COUNT       762u
#define RDNA4DR_CENSUS5_PAGES       32u
#define RDNA4DR_CENSUS6_COUNT       6u
#define RDNA4DR_CENSUS7_COUNT       361u
#define RDNA4DR_CENSUS7_PAGES       16u
#define RDNA4DR_CENSUS7_FIRST_PAGE  44u
#define RDNA4DR_CENSUS4_PAGE        (RDNA4DR_CENSUS_PAGES + RDNA4DR_CENSUS2_PAGES + 2u)
#define RDNA4DR_CENSUS5_FIRST_PAGE  (RDNA4DR_CENSUS4_PAGE + 1u)
#define RDNA4DR_CENSUS6_PAGE        (RDNA4DR_CENSUS5_FIRST_PAGE + RDNA4DR_CENSUS5_PAGES)
#define RDNA4DR_CENSUS_ALL_PAGES    (RDNA4DR_CENSUS7_FIRST_PAGE + RDNA4DR_CENSUS7_PAGES)

struct rdna4dr_txn {
    uint8_t addr8;
    uint8_t is_read;
    uint8_t wlen;
    uint8_t wdata;
    uint16_t rlen;
    uint8_t stop;
};

struct rdna4dr_plan {
    uint8_t ntxn;
    uint8_t has_seg;
    uint8_t offset;
    uint8_t seg;
    uint8_t fifo_len;
    uint8_t fifo[RDNA4DR_DDC_FIFO_MAX];
    uint8_t read_index;
    struct rdna4dr_txn t[RDNA4DR_DDC_MAX_TXN];
};

struct rdna4dr_dmub_hdr {
    uint8_t type;
    uint8_t sub_type;
    uint8_t ret_status;
    uint8_t multi_cmd_pending;
    uint8_t is_reg_based;
    uint8_t payload_bytes;
    uint8_t reserved_bits_clear;
};

struct rdna4dr_dmub_summary {
    uint32_t status;
    uint32_t verdict;
    uint32_t ring_map;
    uint32_t enabled;
    uint32_t soft_reset;
    uint32_t dal_fw;
    uint32_t mailbox_rdy;
    uint32_t reachable;
    uint32_t ncmd;
    uint32_t ring_sane;
    uint32_t cntl;
    uint32_t cntl2;
    uint32_t sec_cntl;
    uint32_t scratch0;
    uint32_t scratch7;
    uint32_t scratch14;
    uint32_t scratch15;
    uint32_t fault_addr;
    uint32_t inbox_base;
    uint32_t inbox_size;
    uint32_t inbox_wptr;
    uint32_t inbox_rptr;
    uint32_t region4_off;
    uint32_t region4_off_hi;
    uint64_t ring_addr;
    uint64_t fb_base_mc;
    uint64_t ring_vram_off;
    uint64_t bar0_size;
};

struct rdna4dr_reg {
    const char *name;
    uint8_t base_idx;
    uint16_t off;
};

static inline const char *rdna4dr_status_name(uint32_t code) {
    switch (code) {
        case RDNA4DR_OK:                return "OK";
        case RDNA4DR_BAD_ARG:           return "invalid telemetry argument";
        case RDNA4DR_NO_DEVICE:         return "display layer unavailable";
        case RDNA4DR_ENGINE_DEAD:       return "DC_I2C arbitration reads 0xFFFFFFFF";
        case RDNA4DR_HW_OWNED:          return "DC_I2C owned by hardware/DMUB";
        case RDNA4DR_SW_BUSY:           return "DC_I2C already held by software";
        case RDNA4DR_NOT_GRANTED:       return "DC_I2C software arbitration not granted";
        case RDNA4DR_NACK:              return "I2C sink NACK";
        case RDNA4DR_TIMEOUT:           return "I2C transaction timed out";
        case RDNA4DR_ABORTED:           return "I2C transaction aborted";
        case RDNA4DR_OVERFLOW:          return "I2C FIFO overflow";
        case RDNA4DR_NO_DATA:           return "no cached page for requested read";
        case RDNA4DR_BUSY:              return "concurrent telemetry operation active";
        case RDNA4DR_WRITE_REFUSED:     return "DCN allowlist rejected register write";
        case RDNA4DR_RING_UNREACHABLE:  return "DMUB inbox outside BAR0 aperture";
        case RDNA4DR_NO_RING:           return "DMUB inbox ring unavailable or malformed";
        case RDNA4DR_PAGE_RANGE:        return "command page index out of range";
        case RDNA4DR_REGION4_BAD:       return "DMUB REGION4 window invalid or disabled";
        case RDNA4DR_VRAM_READ_FAILED:  return "VRAM read failed or out of bounds";
        case RDNA4DR_CMD_OFF:           return "garnet-dmubcmd boot-arg not enabled";
        case RDNA4DR_HDR_REFUSED:       return "DMUB command header not allowlisted";
        case RDNA4DR_PAYLOAD_REFUSED:   return "DMUB command payload not allowlisted";
        case RDNA4DR_DMUB_NOT_READY:    return "DMCUB disabled or held in soft reset";
        case RDNA4DR_RING_BUSY:         return "inbox1 WPTR differs from RPTR";
        case RDNA4DR_RING_WRAP:         return "inbox1 next slot would wrap ring";
        case RDNA4DR_RING_NOT_REGION4:  return "inbox1 not anchored at REGION4 base";
        case RDNA4DR_SLOT_WRITE_FAILED: return "VRAM write to REGION4 failed";
        case RDNA4DR_READBACK_MISMATCH: return "VRAM readback verification mismatch";
        case RDNA4DR_WPTR_REFUSED:      return "allowlist rejected DMCUB_INBOX1_WPTR write";
        case RDNA4DR_POLL_TIMEOUT:      return "DMUB RPTR poll timed out";
        case RDNA4DR_VARS_FAILED:       return "VBIOS ring tracking dword update failed";
        case RDNA4DR_NO_SAVE:           return "mode block not saved yet";
        case RDNA4DR_SAVE_DIRTY:        return "mode block already modified since save";
        case RDNA4DR_MODE_REFUSED:      return "unsupported dmubmode operation";
        case RDNA4DR_CTX_REFUSED:       return "disallowed dmubctx target context";
        case RDNA4DR_RING_NOT_IDLE:     return "inbox1 ring must be idle before write";
        case RDNA4DR_RING_SIZE_REFUSED: return "inbox1 ring size differs from 0x2000";
        case RDNA4DR_REPLAY_REFUSED:    return "invalid dmubsend replay slot offset";
        case RDNA4DR_HELD_REFUSED:      return "target display context HELD; command blocked";
        default:                        return "unknown";
    }
}

static inline int rdna4dr_ddc_line_ok(uint32_t lineIdx) {
    return (lineIdx >= RDNA4DR_DDC_LINE_MIN) && (lineIdx <= RDNA4DR_DDC_LINE_MAX);
}

static inline int rdna4dr_ddc_block_ok(uint32_t blockIdx) {
    return blockIdx <= RDNA4DR_DDC_BLOCK_MAX;
}

static inline void rdna4dr_zero_plan(struct rdna4dr_plan *plan) {
    uint8_t *raw = (uint8_t *)plan;
    for (unsigned idx = 0u; idx < sizeof(*plan); ++idx) {
        raw[idx] = 0u;
    }
}

static inline void rdna4dr_populate_fifo(struct rdna4dr_plan *plan) {
    plan->fifo_len = 0u;
    for (unsigned idx = 0u; idx < plan->ntxn; ++idx) {
        plan->fifo[plan->fifo_len++] = plan->t[idx].addr8;
        if (!plan->t[idx].is_read && plan->t[idx].wlen != 0u) {
            plan->fifo[plan->fifo_len++] = plan->t[idx].wdata;
        }
    }
    plan->read_index = plan->fifo_len;
}

static inline int rdna4dr_eddc_line_ok(uint32_t lineIdx) {
    return lineIdx < RDNA4DR_EDDC_MAX_LINES;
}

static inline int rdna4dr_eddc_block_ok(uint32_t blockIdx) {
    return blockIdx < RDNA4DR_EDDC_MAX_BLOCKS;
}

static inline uint32_t rdna4dr_plan_eddc_unchecked(uint32_t blockIdx, struct rdna4dr_plan *plan) {
    plan->offset = (uint8_t)((blockIdx * RDNA4DR_EDID_BLOCK) & 0xFFu);
    plan->has_seg = (blockIdx >= 2u) ? 1u : 0u;
    plan->seg = (uint8_t)(blockIdx >> 1);

    unsigned count = 0u;
    if (plan->has_seg) {
        plan->t[count].addr8 = RDNA4DR_DDC_ADDR_SEG_W;
        plan->t[count].wlen = 1u;
        plan->t[count].wdata = plan->seg;
        count += 1u;
    }
    plan->t[count].addr8 = RDNA4DR_DDC_ADDR_EDID_W;
    plan->t[count].wlen = 1u;
    plan->t[count].wdata = plan->offset;
    count += 1u;

    plan->t[count].addr8 = RDNA4DR_DDC_ADDR_EDID_R;
    plan->t[count].is_read = 1u;
    plan->t[count].rlen = RDNA4DR_EDID_BLOCK;
    plan->t[count].stop = 1u;
    count += 1u;

    plan->ntxn = (uint8_t)count;
    rdna4dr_populate_fifo(plan);
    return 0u;
}

static inline uint32_t rdna4dr_plan_ddc(uint32_t lineIdx, uint32_t blockIdx, struct rdna4dr_plan *plan) {
    if (!plan) {
        return RDNA4DR_BAD_ARG;
    }
    rdna4dr_zero_plan(plan);
    if (!rdna4dr_ddc_line_ok(lineIdx) || !rdna4dr_ddc_block_ok(blockIdx)) {
        return RDNA4DR_BAD_ARG;
    }
    return rdna4dr_plan_eddc_unchecked(blockIdx, plan);
}

static inline uint32_t rdna4dr_plan_eddc(uint32_t lineIdx, uint32_t blockIdx, struct rdna4dr_plan *plan) {
    if (!plan) {
        return RDNA4DR_BAD_ARG;
    }
    rdna4dr_zero_plan(plan);
    if (!rdna4dr_eddc_line_ok(lineIdx) || !rdna4dr_eddc_block_ok(blockIdx)) {
        return RDNA4DR_BAD_ARG;
    }
    return rdna4dr_plan_eddc_unchecked(blockIdx, plan);
}

static inline uint32_t rdna4dr_txn_reg(const struct rdna4dr_txn *txn) {
    uint32_t bits = RDNA4DR_TXN_STOP_ON_NACK | RDNA4DR_TXN_START;
    const uint32_t count = txn->is_read ? (uint32_t)txn->rlen : (uint32_t)txn->wlen;
    if (txn->is_read) {
        bits |= RDNA4DR_TXN_READ;
    }
    if (txn->stop) {
        bits |= RDNA4DR_TXN_STOP;
    }
    return bits | (count << RDNA4DR_TXN_COUNT_SHIFT);
}

static inline uint32_t rdna4dr_poll_bound(const struct rdna4dr_plan *plan) {
    return (uint32_t)plan->ntxn * RDNA4DR_DDC_POLL_PER_TXN;
}

static inline uint32_t rdna4dr_arb_entry(uint32_t arbReg) {
    if (arbReg == 0xFFFFFFFFu) {
        return RDNA4DR_ENGINE_DEAD;
    }
    const uint32_t owner = (arbReg & RDNA4DR_ARB_RW_STATUS_MASK) >> RDNA4DR_ARB_RW_STATUS_SHIFT;
    if (owner == 2u) {
        return RDNA4DR_HW_OWNED;
    }
    if (owner != 0u) {
        return RDNA4DR_SW_BUSY;
    }
    return 0u;
}

static inline int rdna4dr_arb_granted(uint32_t arbReg) {
    if (arbReg == 0xFFFFFFFFu) {
        return 0;
    }
    return ((arbReg & RDNA4DR_ARB_RW_STATUS_MASK) >> RDNA4DR_ARB_RW_STATUS_SHIFT) == 1u;
}

static inline int rdna4dr_sw_status_verdict(uint32_t swReg) {
    if ((swReg & RDNA4DR_ST_NACK) != 0u) return (int)RDNA4DR_NACK;
    if ((swReg & RDNA4DR_ST_TIMEOUT) != 0u) return (int)RDNA4DR_TIMEOUT;
    if ((swReg & RDNA4DR_ST_ABORTED) != 0u) return (int)RDNA4DR_ABORTED;
    if ((swReg & RDNA4DR_ST_OVERFLOW) != 0u) return (int)RDNA4DR_OVERFLOW;
    if ((swReg & RDNA4DR_ST_DONE) != 0u) return 0;
    return -1;
}

static inline uint32_t rdna4dr_edid_sum(const uint8_t *block) {
    uint32_t acc = 0u;
    for (unsigned idx = 0u; idx < RDNA4DR_EDID_BLOCK; ++idx) {
        acc += block[idx];
    }
    return acc & 0xFFu;
}

static inline int rdna4dr_edid_header_ok(const uint8_t *block) {
    static const uint8_t kSig[8] = { 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u };
    for (unsigned idx = 0u; idx < 8u; ++idx) {
        if (block[idx] != kSig[idx]) {
            return 0;
        }
    }
    return 1;
}

static inline int rdna4dr_ddc_arg_ok(uint64_t packed) {
    if ((packed >> 24) != 0ULL) {
        return 0;
    }
    const uint32_t blk = (uint32_t)(packed & 0xFFu);
    const uint32_t line = (uint32_t)((packed >> 8) & 0xFFu);
    const uint32_t page = (uint32_t)((packed >> 16) & 0xFFu);
    return rdna4dr_ddc_line_ok(line) && rdna4dr_ddc_block_ok(blk) && (page <= 1u);
}

static inline uint64_t rdna4dr_ddc_arg(uint32_t lineIdx, uint32_t blockIdx, uint32_t pageIdx) {
    return (uint64_t)blockIdx | ((uint64_t)lineIdx << 8) | ((uint64_t)pageIdx << 16);
}

static inline int rdna4dr_scdc_range_ok(uint32_t off, uint32_t len) {
    return off <= RDNA4DR_SCDC_OFF_MAX && len >= 1u && len <= RDNA4DR_SCDC_LEN_MAX && off + len <= RDNA4DR_SCDC_END;
}

static inline uint32_t rdna4dr_plan_i2c_reg_read_any_line(uint32_t line,
                                                          uint8_t slaveAddr7,
                                                          uint8_t off,
                                                          uint32_t len,
                                                          struct rdna4dr_plan *p) {
    if (!p) {
        return RDNA4DR_BAD_ARG;
    }
    rdna4dr_zero_plan(p);
    if (!rdna4dr_eddc_line_ok(line) || slaveAddr7 > 0x7Fu || len < 1u || len > RDNA4DR_EDID_BLOCK) {
        return RDNA4DR_BAD_ARG;
    }
    unsigned k = 0u;
    p->offset = off;
    p->t[k].addr8 = (uint8_t)(slaveAddr7 << 1); p->t[k].wlen = 1u; p->t[k].wdata = off; k++;
    p->t[k].addr8 = (uint8_t)((slaveAddr7 << 1) | 1u); p->t[k].is_read = 1u; p->t[k].rlen = (uint16_t)len; p->t[k].stop = 1u; k++;
    p->ntxn = (uint8_t)k;
    rdna4dr_populate_fifo(p);
    return 0u;
}

static inline uint32_t rdna4dr_plan_scdc_any_line(uint32_t line, uint32_t off, uint32_t len, struct rdna4dr_plan *p) {
    if (!p) {
        return RDNA4DR_BAD_ARG;
    }
    rdna4dr_zero_plan(p);
    if (!rdna4dr_eddc_line_ok(line) || !rdna4dr_scdc_range_ok(off, len)) {
        return RDNA4DR_BAD_ARG;
    }
    return rdna4dr_plan_i2c_reg_read_any_line(line, (uint8_t)(RDNA4DR_SCDC_ADDR_W >> 1), (uint8_t)off, len, p);
}

static inline uint32_t rdna4dr_plan_scdc(uint32_t line, uint32_t off, uint32_t len, struct rdna4dr_plan *p) {
    if (!p) {
        return RDNA4DR_BAD_ARG;
    }
    rdna4dr_zero_plan(p);
    if (!rdna4dr_ddc_line_ok(line) || !rdna4dr_scdc_range_ok(off, len)) {
        return RDNA4DR_BAD_ARG;
    }
    return rdna4dr_plan_scdc_any_line(line, off, len, p);
}
// argument: line | off << 8 | len << 16
static inline int rdna4dr_scdc_arg_ok(uint64_t packed) {
    if ((packed >> 24) != 0ULL) {
        return 0;
    }
    const uint32_t line = (uint32_t)(packed & 0xFFu);
    const uint32_t regOff = (uint32_t)((packed >> 8) & 0xFFu);
    const uint32_t byteLen = (uint32_t)((packed >> 16) & 0xFFu);
    return rdna4dr_ddc_line_ok(line) && rdna4dr_scdc_range_ok(regOff, byteLen);
}

static inline uint64_t rdna4dr_scdc_arg(uint32_t lineIdx, uint32_t regOff, uint32_t byteLen) {
    return (uint64_t)lineIdx | ((uint64_t)regOff << 8) | ((uint64_t)byteLen << 16);
}

static inline void rdna4dr_scdc_fill(uint64_t *reply,
                                     uint32_t status,
                                     uint32_t byteLen,
                                     uint32_t released,
                                     uint32_t seq,
                                     uint32_t arbAfter,
                                     uint32_t arbLast,
                                     uint32_t swVal,
                                     const uint8_t *bytes) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        reply[slot] = 0ULL;
    }
    uint64_t hdr = (uint64_t)arbAfter << 32;
    hdr |= (uint64_t)(seq & 0xFFu) << 24;
    hdr |= (uint64_t)(released & 1u) << 16;
    hdr |= (uint64_t)(byteLen & 0xFFu) << 8;
    hdr |= (uint64_t)(status & 0xFFu);
    reply[0] = hdr;
    reply[1] = (uint64_t)arbLast | ((uint64_t)swVal << 32);
    if (!bytes) {
        return;
    }
    const unsigned cap = (byteLen < RDNA4DR_SCDC_LEN_MAX) ? byteLen : RDNA4DR_SCDC_LEN_MAX;
    for (unsigned idx = 0u; idx < cap; ++idx) {
        reply[2u + (idx >> 3)] |= (uint64_t)bytes[idx] << ((idx & 7u) * 8u);
    }
}

static inline void rdna4dr_scdc_extract(const uint64_t *reply, uint8_t *outBytes) {
    for (unsigned idx = 0u; idx < RDNA4DR_SCDC_LEN_MAX; ++idx) {
        outBytes[idx] = (uint8_t)(reply[2u + (idx >> 3)] >> ((idx & 7u) * 8u));
    }
}

static inline int rdna4dr_scdc_clock_detected(uint8_t flags0) { return (int)(flags0 & 1u); }
static inline int rdna4dr_scdc_ch_locked(uint8_t flags0, unsigned lane) { return (int)((flags0 >> (lane + 1u)) & 1u); }
static inline int rdna4dr_scdc_locked(uint8_t flags0) { return (flags0 & 0x0Fu) == 0x0Fu; }
static inline int rdna4dr_scdc_scrambling_enabled(uint8_t tmdsCfg) { return (int)(tmdsCfg & 1u); }
static inline int rdna4dr_scdc_ratio_by_40(uint8_t tmdsCfg) { return (int)((tmdsCfg >> 1) & 1u); }
static inline int rdna4dr_scdc_scrambling_status(uint8_t scramSt) { return (int)(scramSt & 1u); }

static inline uint32_t rdna4dr_scdc_err_count(uint8_t loByte, uint8_t hiByte, int *validOut) {
    if (validOut) {
        *validOut = (int)((hiByte >> 7) & 1u);
    }
    return (uint32_t)loByte | ((uint32_t)(hiByte & 0x7Fu) << 8);
}

static inline struct rdna4dr_dmub_hdr rdna4dr_dmub_decode(uint32_t rawWord) {
    struct rdna4dr_dmub_hdr dec;
    dec.type = (uint8_t)(rawWord & 0xFFu);
    dec.sub_type = (uint8_t)((rawWord >> 8) & 0xFFu);
    dec.ret_status = (uint8_t)((rawWord >> 16) & 1u);
    dec.multi_cmd_pending = (uint8_t)((rawWord >> 17) & 1u);
    dec.is_reg_based = (uint8_t)((rawWord >> 18) & 1u);
    dec.payload_bytes = (uint8_t)((rawWord >> 24) & 0x3Fu);
    dec.reserved_bits_clear = ((rawWord & 0xC0F80000u) == 0u) ? 1u : 0u;
    return dec;
}

static inline const char *rdna4dr_dmub_type_name(uint32_t cmdType) {
    switch (cmdType) {
        case RDNA4DR_DMUB_TYPE_QUERY_FEATURE_CAPS: return "QUERY_FEATURE_CAPS";
        case RDNA4DR_DMUB_TYPE_VBIOS:              return "VBIOS";
        default:                                   return "unknown";
    }
}

static inline const char *rdna4dr_dmub_subtype_name(uint32_t cmdType, uint32_t subType) {
    if (cmdType != RDNA4DR_DMUB_TYPE_VBIOS) {
        return (subType == 0u) ? "-" : "unknown";
    }
    switch (subType) {
        case RDNA4DR_DMUB_VBIOS_DIGX_ENCODER_CONTROL:     return "DIGX_ENCODER_CONTROL";
        case RDNA4DR_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL: return "DIG1_TRANSMITTER_CONTROL";
        case RDNA4DR_DMUB_VBIOS_SET_PIXEL_CLOCK:          return "SET_PIXEL_CLOCK";
        case RDNA4DR_DMUB_VBIOS_ENABLE_DISP_POWER_GATING: return "ENABLE_DISP_POWER_GATING";
        default:                                          return "unknown";
    }
}

static inline uint32_t rdna4dr_ring_count(uint32_t ringSize, uint32_t writePtr, uint32_t *saneOut) {
    if (saneOut) {
        *saneOut = 0u;
    }
    const int bad = (ringSize == 0u) || (ringSize > 0x10000u) ||
                    ((ringSize % RDNA4DR_DMUB_CMD_SIZE) != 0u) ||
                    (writePtr > ringSize) || ((writePtr % RDNA4DR_DMUB_CMD_SIZE) != 0u);
    if (bad) {
        return 0u;
    }
    if (saneOut) {
        *saneOut = 1u;
    }
    const uint32_t slots = writePtr / RDNA4DR_DMUB_CMD_SIZE;
    return (slots > RDNA4DR_DMUB_MAX_DECODE) ? RDNA4DR_DMUB_MAX_DECODE : slots;
}

static inline int rdna4dr_dmub_arg_ok(uint64_t pageArg) {
    return (pageArg <= RDNA4DR_DMUB_MAX_DECODE) || (pageArg == RDNA4DR_DMUB_PAGE_SCRATCH);
}

static inline int rdna4dr_ring_in_bar0(uint64_t ringVramOff, uint64_t spanBytes, uint64_t bar0Bytes) {
    return (spanBytes != 0ULL) && (ringVramOff <= bar0Bytes) && (spanBytes <= (bar0Bytes - ringVramOff));
}

static inline void rdna4dr_ddc_fill(uint64_t *reply,
                                    uint32_t status,
                                    uint32_t pageIdx,
                                    uint32_t csumOk,
                                    uint32_t hdrOk,
                                    uint32_t released,
                                    uint32_t seq,
                                    uint32_t arbAfter,
                                    uint32_t arbLast,
                                    uint32_t swVal,
                                    const uint8_t *edidBytes) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        reply[slot] = 0ULL;
    }
    uint64_t hdr = (uint64_t)arbAfter << 32;
    hdr |= (uint64_t)(seq & 0xFFu) << 24;
    hdr |= (uint64_t)(released & 1u) << 18;
    hdr |= (uint64_t)(hdrOk & 1u) << 17;
    hdr |= (uint64_t)(csumOk & 1u) << 16;
    hdr |= (uint64_t)(pageIdx & 0xFFu) << 8;
    hdr |= (uint64_t)(status & 0xFFu);
    reply[0] = hdr;
    reply[1] = (uint64_t)arbLast | ((uint64_t)swVal << 32);
    if (!edidBytes) {
        return;
    }
    const unsigned baseOff = (pageIdx == 0u) ? 0u : RDNA4DR_DDC_PAGE0_BYTES;
    const unsigned qwordCount = (pageIdx == 0u)
                                    ? (RDNA4DR_DDC_PAGE0_BYTES / 8u)
                                    : ((RDNA4DR_EDID_BLOCK - RDNA4DR_DDC_PAGE0_BYTES) / 8u);
    for (unsigned q = 0u; q < qwordCount; ++q) {
        uint64_t packed = 0ULL;
        for (unsigned b = 0u; b < 8u; ++b) {
            packed |= (uint64_t)edidBytes[baseOff + q * 8u + b] << (b * 8u);
        }
        reply[2u + q] = packed;
    }
}

static inline unsigned rdna4dr_ddc_extract(const uint64_t *reply, uint32_t pageIdx, uint8_t *edidOut) {
    const unsigned baseOff = (pageIdx == 0u) ? 0u : RDNA4DR_DDC_PAGE0_BYTES;
    const unsigned qwordCount = (pageIdx == 0u)
                                    ? (RDNA4DR_DDC_PAGE0_BYTES / 8u)
                                    : ((RDNA4DR_EDID_BLOCK - RDNA4DR_DDC_PAGE0_BYTES) / 8u);
    for (unsigned q = 0u; q < qwordCount; ++q) {
        const uint64_t word = reply[2u + q];
        for (unsigned b = 0u; b < 8u; ++b) {
            edidOut[baseOff + q * 8u + b] = (uint8_t)(word >> (b * 8u));
        }
    }
    return qwordCount * 8u;
}

static inline void rdna4dr_dmub_summary_pack(const struct rdna4dr_dmub_summary *sum, uint64_t *reply) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        reply[slot] = 0ULL;
    }
    const uint32_t flagBits = (sum->enabled & 1u) |
                              ((sum->soft_reset & 1u) << 1) |
                              ((sum->dal_fw & 1u) << 2) |
                              ((sum->mailbox_rdy & 1u) << 3) |
                              ((sum->reachable & 1u) << 4) |
                              ((sum->ring_sane & 1u) << 5);
    reply[0] = (uint64_t)(sum->status & 0xFFu) |
               ((uint64_t)(sum->verdict & 0xFFu) << 8) |
               ((uint64_t)(sum->ring_map & 0xFFu) << 16) |
               ((uint64_t)flagBits << 24) |
               ((uint64_t)sum->ncmd << 32);
    reply[1] = (uint64_t)sum->cntl | ((uint64_t)sum->cntl2 << 32);
    reply[2] = (uint64_t)sum->sec_cntl | ((uint64_t)sum->scratch0 << 32);
    reply[3] = (uint64_t)sum->inbox_base | ((uint64_t)sum->inbox_size << 32);
    reply[4] = (uint64_t)sum->inbox_wptr | ((uint64_t)sum->inbox_rptr << 32);
    reply[5] = (uint64_t)sum->region4_off | ((uint64_t)sum->region4_off_hi << 32);
    reply[6] = sum->ring_addr;
    reply[7] = sum->fb_base_mc;
    reply[8] = sum->ring_vram_off;
    reply[9] = sum->bar0_size;
    reply[10] = (uint64_t)sum->scratch7 | ((uint64_t)sum->scratch14 << 32);
    reply[11] = (uint64_t)sum->scratch15 | ((uint64_t)sum->fault_addr << 32);
}

static inline void rdna4dr_dmub_cmd_pack(uint64_t *reply,
                                         uint32_t status,
                                         uint32_t cmdIdx,
                                         uint32_t headerWord,
                                         uint32_t cmdCount,
                                         const uint32_t *payloadWords) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        reply[slot] = 0ULL;
    }
    reply[0] = (uint64_t)(status & 0xFFu) |
               ((payloadWords ? 1ULL : 0ULL) << 8) |
               ((uint64_t)cmdIdx << 16);
    reply[1] = (uint64_t)headerWord | ((uint64_t)cmdCount << 32);
    if (!payloadWords) {
        return;
    }
    for (unsigned pair = 0u; pair < 4u; ++pair) {
        reply[2u + pair] = (uint64_t)payloadWords[pair * 2u] |
                           ((uint64_t)payloadWords[pair * 2u + 1u] << 32);
    }
}

static inline void rdna4dr_pack_regs(uint64_t *reply, unsigned startSlot, const uint32_t *regVals, unsigned count) {
    for (unsigned idx = 0u; idx < count; ++idx) {
        const unsigned bitShift = (idx & 1u) * 32u;
        reply[startSlot + (idx >> 1)] |= (uint64_t)regVals[idx] << bitShift;
    }
}

static inline int rdna4dr_r4_range_ok(uint64_t byteOff, uint64_t dwordCount) {
    if (dwordCount < 1ULL || dwordCount > RDNA4DR_R4_MAX_DWORDS) {
        return 0;
    }
    if ((byteOff & 3ULL) != 0ULL || byteOff > RDNA4DR_R4_WINDOW) {
        return 0;
    }
    return (dwordCount * 4ULL) <= ((uint64_t)RDNA4DR_R4_WINDOW - byteOff);
}

static inline uint32_t rdna4dr_r4_pages_for(uint32_t dwordCount) {
    return (dwordCount + RDNA4DR_R4_PER_PAGE - 1u) / RDNA4DR_R4_PER_PAGE;
}

static inline int rdna4dr_r4_arg_ok(uint64_t packed) {
    if ((packed >> 48) != 0ULL) {
        return 0;
    }
    const uint64_t byteOff = packed & 0xFFFFFFFFULL;
    const uint64_t dwords = (packed >> 32) & 0xFFu;
    const uint64_t pageIdx = (packed >> 40) & 0xFFu;
    return rdna4dr_r4_range_ok(byteOff, dwords) && (pageIdx < rdna4dr_r4_pages_for((uint32_t)dwords));
}

static inline uint64_t rdna4dr_r4_arg(uint32_t byteOff, uint32_t dwordCount, uint32_t pageIdx) {
    return (uint64_t)byteOff | ((uint64_t)dwordCount << 32) | ((uint64_t)pageIdx << 40);
}

static inline uint32_t rdna4dr_region4_base(uint32_t offLo,
                                            uint32_t offHi,
                                            uint32_t isEnabled,
                                            uint64_t fbBaseMc,
                                            uint64_t vramBytes,
                                            uint64_t *vramOffOut) {
    if (vramOffOut) {
        *vramOffOut = ~0ULL;
    }
    const uint64_t gpuAddr = ((uint64_t)offHi << 32) | (uint64_t)offLo;
    if (!isEnabled || gpuAddr == 0ULL || gpuAddr < fbBaseMc) {
        return RDNA4DR_REGION4_BAD;
    }
    const uint64_t relOff = gpuAddr - fbBaseMc;
    if ((relOff & 0xFFFULL) != 0ULL || relOff > vramBytes || (uint64_t)RDNA4DR_R4_WINDOW > (vramBytes - relOff)) {
        return RDNA4DR_REGION4_BAD;
    }
    if (vramOffOut) {
        *vramOffOut = relOff;
    }
    return RDNA4DR_OK;
}

static inline void rdna4dr_r4_fill(uint64_t *reply,
                                   uint32_t status,
                                   uint32_t pageIdx,
                                   uint32_t seq,
                                   uint32_t byteOff,
                                   uint32_t totalDwords,
                                   uint64_t winBase,
                                   const uint32_t *words) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        reply[slot] = 0ULL;
    }
    const unsigned firstWord = pageIdx * RDNA4DR_R4_PER_PAGE;
    unsigned emitCount = 0u;
    if (words && firstWord < totalDwords) {
        emitCount = totalDwords - firstWord;
        if (emitCount > RDNA4DR_R4_PER_PAGE) {
            emitCount = RDNA4DR_R4_PER_PAGE;
        }
    }
    reply[0] = (uint64_t)(status & 0xFFu) |
               ((uint64_t)(pageIdx & 0xFFu) << 8) |
               ((uint64_t)emitCount << 16) |
               ((uint64_t)(seq & 0xFFu) << 24) |
               ((uint64_t)(totalDwords & 0xFFu) << 32) |
               ((uint64_t)(byteOff & 0xFFFFu) << 40);
    reply[1] = winBase;
    for (unsigned idx = 0u; idx < emitCount; ++idx) {
        reply[2u + (idx >> 1)] |= (uint64_t)words[firstWord + idx] << ((idx & 1u) * 32u);
    }
}

static inline unsigned rdna4dr_r4_extract(const uint64_t *reply, uint32_t pageIdx, uint32_t *dstWords) {
    unsigned count = (unsigned)((reply[0] >> 16) & 0xFFu);
    if (count > RDNA4DR_R4_PER_PAGE) {
        count = RDNA4DR_R4_PER_PAGE;
    }
    const unsigned baseIdx = pageIdx * RDNA4DR_R4_PER_PAGE;
    for (unsigned idx = 0u; idx < count; ++idx) {
        dstWords[baseIdx + idx] = (uint32_t)(reply[2u + (idx >> 1)] >> ((idx & 1u) * 32u));
    }
    return count;
}

// Declarative block-instantiation macros for DCN 4.01 read-only census tables.
#define RDNA4DR_R(seg, nm, addr)          { nm, (uint8_t)(seg), (uint16_t)(addr) }
#define RDNA4DR_R2(pfx, reg, base, delta) { pfx "_" reg, 2u, (uint16_t)((base) + (delta)) }
#define RDNA4DR_R3(pfx, reg, base, delta) { pfx "_" reg, 3u, (uint16_t)((base) + (delta)) }

#define RDNA4DR_RDPCSTX_REGS(pfx, base) \
    RDNA4DR_R2(pfx, "RDPCSTX_CNTL", (base), 0x00u), \
    RDNA4DR_R2(pfx, "RDPCSTX_CLOCK_CNTL", (base), 0x01u), \
    RDNA4DR_R2(pfx, "RDPCSTX_INTERRUPT_CONTROL", (base), 0x02u), \
    RDNA4DR_R2(pfx, "RDPCS_TX_PLL_UPDATE_DATA", (base), 0x03u), \
    RDNA4DR_R2(pfx, "RDPCS_TX_CR_ADDR", (base), 0x04u), \
    RDNA4DR_R2(pfx, "RDPCS_TX_SRAM_CNTL", (base), 0x06u), \
    RDNA4DR_R2(pfx, "RDPCSTX_SCRATCH0", (base), 0x07u), \
    RDNA4DR_R2(pfx, "RDPCSTX_SPARE", (base), 0x08u), \
    RDNA4DR_R2(pfx, "RDPCSTX_CNTL2", (base), 0x09u), \
    RDNA4DR_R2(pfx, "RDPCSTX_DPALT_CNTL_SPARE", (base), 0x0au), \
    RDNA4DR_R2(pfx, "RDPCSTX_PATTERN_DETECT_CTRL", (base), 0x0bu), \
    RDNA4DR_R2(pfx, "RDPCSTX_CNTL4", (base), 0x0cu), \
    RDNA4DR_R2(pfx, "RDPCSTX_DEBUG_CONFIG", (base), 0x0du), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL0", (base), 0x10u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL1", (base), 0x11u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL2", (base), 0x12u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL3", (base), 0x13u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL4", (base), 0x14u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL5", (base), 0x15u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL6", (base), 0x16u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL7", (base), 0x17u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL8", (base), 0x18u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL9", (base), 0x19u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL10", (base), 0x1au), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL11", (base), 0x1bu), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL12", (base), 0x1cu), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL13", (base), 0x1du), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL14", (base), 0x1eu), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_FUSE0", (base), 0x1fu), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_FUSE1", (base), 0x20u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_FUSE2", (base), 0x21u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_FUSE3", (base), 0x22u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_RX_LD_VAL", (base), 0x23u), \
    RDNA4DR_R2(pfx, "RDPCSTX_SCRATCH1", (base), 0x24u), \
    RDNA4DR_R2(pfx, "RDPCSTX_SCRATCH2", (base), 0x25u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL15", (base), 0x28u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL16", (base), 0x29u), \
    RDNA4DR_R2(pfx, "RDPCSTX_PHY_CNTL17", (base), 0x2au), \
    RDNA4DR_R2(pfx, "RDPCSTX_DEBUG_CONFIG2", (base), 0x2bu), \
    RDNA4DR_R2(pfx, "RDPCS_CNTL3", (base), 0x2cu), \
    RDNA4DR_R2(pfx, "RDPCS_TX_PLL_UPDATE_ADDR_OVRRD", (base), 0x2du), \
    RDNA4DR_R2(pfx, "RDPCS_TX_PLL_UPDATE_DATA_OVRRD", (base), 0x2eu)

#define RDNA4DR_HUBP_BLOCK(hp, rq, rt, base, flBase) \
    RDNA4DR_R2(hp, "DCSURF_SURFACE_CONFIG", (base), 0x00u), \
    RDNA4DR_R2(hp, "DCSURF_ADDR_CONFIG", (base), 0x01u), \
    RDNA4DR_R2(hp, "DCSURF_TILING_CONFIG", (base), 0x02u), \
    RDNA4DR_R2(hp, "DCSURF_PRI_VIEWPORT_START", (base), 0x04u), \
    RDNA4DR_R2(hp, "DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE", (base), 0x05u), \
    RDNA4DR_R2(hp, "DCSURF_PRI_VIEWPORT_DIMENSION", (base), 0x06u), \
    RDNA4DR_R2(hp, "DCSURF_PRI_VIEWPORT_START_C", (base), 0x07u), \
    RDNA4DR_R2(hp, "DCSURF_PRI_VIEWPORT_DIMENSION_C", (base), 0x08u), \
    RDNA4DR_R2(hp, "DCSURF_SEC_VIEWPORT_START", (base), 0x09u), \
    RDNA4DR_R2(hp, "DCSURF_SEC_VIEWPORT_DIMENSION", (base), 0x0au), \
    RDNA4DR_R2(hp, "DCSURF_SEC_VIEWPORT_START_C", (base), 0x0bu), \
    RDNA4DR_R2(hp, "DCSURF_SEC_VIEWPORT_DIMENSION_C", (base), 0x0cu), \
    RDNA4DR_R2(hp, "DCHUBP_REQ_SIZE_CONFIG", (base), 0x0du), \
    RDNA4DR_R2(hp, "DCHUBP_REQ_SIZE_CONFIG_C", (base), 0x0eu), \
    RDNA4DR_R2(hp, "DCHUBP_CNTL", (base), 0x0fu), \
    RDNA4DR_R2(hp, "HUBP_CLK_CNTL", (base), 0x10u), \
    RDNA4DR_R2(hp, "DCHUBP_VMPG_CONFIG", (base), 0x11u), \
    RDNA4DR_R2(hp, "DCHUBP_MALL_CONFIG", (base), 0x12u), \
    RDNA4DR_R2(hp, "DCHUBP_MALL_SUB_VP0", (base), 0x13u), \
    RDNA4DR_R2(hp, "DCHUBP_MALL_SUB_VP1", (base), 0x14u), \
    RDNA4DR_R2(hp, "DCHUBP_MALL_SUB_VP2", (base), 0x15u), \
    RDNA4DR_R2(hp, "DCHUBP_MCACHEID_CONFIG", (base), 0x16u), \
    RDNA4DR_R2(hp, "HUBPREQ_DEBUG_DB", (base), 0x17u), \
    RDNA4DR_R2(hp, "HUBPREQ_DEBUG", (base), 0x18u), \
    RDNA4DR_R2(hp, "HUBP_DEBUG_CTRL", (base), 0x19u), \
    RDNA4DR_R2(hp, "HUBP_DEBUG_MUX_DCFCLK", (base), 0x1au), \
    RDNA4DR_R2(hp, "HUBP_DEBUG_MUX_DPPCLK", (base), 0x1bu), \
    RDNA4DR_R2(hp, "HUBP_MEASURE_WIN_CTRL_DCFCLK", (base), 0x1cu), \
    RDNA4DR_R2(hp, "HUBP_MEASURE_WIN_CTRL_DPPCLK", (base), 0x1du), \
    RDNA4DR_R2(hp, "HUBP_MALL_STATUS", (base), 0x1eu), \
    RDNA4DR_R3(hp, "3DLUT_FL_CONFIG", (flBase), 0x00u), \
    RDNA4DR_R3(hp, "3DLUT_FL_BIAS_SCALE", (flBase), 0x01u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_PITCH", (base), 0x22u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_PITCH_C", (base), 0x23u), \
    RDNA4DR_R2(rq, "DCSURF_PRIMARY_SURFACE_ADDRESS", (base), 0x25u), \
    RDNA4DR_R2(rq, "DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", (base), 0x26u), \
    RDNA4DR_R2(rq, "DCSURF_PRIMARY_SURFACE_ADDRESS_C", (base), 0x27u), \
    RDNA4DR_R2(rq, "DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH_C", (base), 0x28u), \
    RDNA4DR_R2(rq, "DCSURF_SECONDARY_SURFACE_ADDRESS", (base), 0x29u), \
    RDNA4DR_R2(rq, "DCSURF_SECONDARY_SURFACE_ADDRESS_HIGH", (base), 0x2au), \
    RDNA4DR_R2(rq, "DCSURF_SECONDARY_SURFACE_ADDRESS_C", (base), 0x2bu), \
    RDNA4DR_R2(rq, "DCSURF_SECONDARY_SURFACE_ADDRESS_HIGH_C", (base), 0x2cu), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_CONTROL", (base), 0x2du), \
    RDNA4DR_R2(rq, "DCSURF_FLIP_CONTROL", (base), 0x2eu), \
    RDNA4DR_R2(rq, "DCSURF_FLIP_CONTROL2", (base), 0x2fu), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_FLIP_INTERRUPT", (base), 0x32u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_INUSE", (base), 0x33u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_INUSE_HIGH", (base), 0x34u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_INUSE_C", (base), 0x35u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_INUSE_HIGH_C", (base), 0x36u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_EARLIEST_INUSE", (base), 0x37u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_EARLIEST_INUSE_HIGH", (base), 0x38u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_EARLIEST_INUSE_C", (base), 0x39u), \
    RDNA4DR_R2(rq, "DCSURF_SURFACE_EARLIEST_INUSE_HIGH_C", (base), 0x3au), \
    RDNA4DR_R2(rq, "DCN_EXPANSION_MODE", (base), 0x3bu), \
    RDNA4DR_R2(rq, "DCN_TTU_QOS_WM", (base), 0x3cu), \
    RDNA4DR_R2(rq, "DCN_GLOBAL_TTU_CNTL", (base), 0x3du), \
    RDNA4DR_R2(rq, "DCN_SURF0_TTU_CNTL0", (base), 0x3eu), \
    RDNA4DR_R2(rq, "DCN_SURF0_TTU_CNTL1", (base), 0x3fu), \
    RDNA4DR_R2(rq, "DCN_SURF1_TTU_CNTL0", (base), 0x40u), \
    RDNA4DR_R2(rq, "DCN_SURF1_TTU_CNTL1", (base), 0x41u), \
    RDNA4DR_R2(rq, "DCN_CUR0_TTU_CNTL0", (base), 0x42u), \
    RDNA4DR_R2(rq, "DCN_CUR0_TTU_CNTL1", (base), 0x43u), \
    RDNA4DR_R2(rq, "DCN_CUR1_TTU_CNTL0", (base), 0x44u), \
    RDNA4DR_R2(rq, "DCN_CUR1_TTU_CNTL1", (base), 0x45u), \
    RDNA4DR_R2(rq, "DCN_DMDATA_VM_CNTL", (base), 0x46u), \
    RDNA4DR_R2(rq, "BLANK_OFFSET_0", (base), 0x56u), \
    RDNA4DR_R2(rq, "BLANK_OFFSET_1", (base), 0x57u), \
    RDNA4DR_R2(rq, "DST_DIMENSIONS", (base), 0x58u), \
    RDNA4DR_R2(rq, "DST_AFTER_SCALER", (base), 0x59u), \
    RDNA4DR_R2(rq, "PREFETCH_SETTINGS", (base), 0x5au), \
    RDNA4DR_R2(rq, "PREFETCH_SETTINGS_C", (base), 0x5bu), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_0", (base), 0x5cu), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_1", (base), 0x5du), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_2", (base), 0x5eu), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_3", (base), 0x5fu), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_4", (base), 0x60u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_0", (base), 0x61u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_1", (base), 0x62u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_2", (base), 0x63u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_0", (base), 0x64u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_1", (base), 0x65u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_2", (base), 0x66u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_3", (base), 0x67u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_4", (base), 0x68u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_5", (base), 0x69u), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_6", (base), 0x6au), \
    RDNA4DR_R2(rq, "NOM_PARAMETERS_7", (base), 0x6bu), \
    RDNA4DR_R2(rq, "PER_LINE_DELIVERY_PRE", (base), 0x6cu), \
    RDNA4DR_R2(rq, "PER_LINE_DELIVERY", (base), 0x6du), \
    RDNA4DR_R2(rq, "CURSOR_SETTINGS", (base), 0x6eu), \
    RDNA4DR_R2(rq, "REF_FREQ_TO_PIX_FREQ", (base), 0x6fu), \
    RDNA4DR_R2(rq, "DST_Y_DELTA_DRQ_LIMIT", (base), 0x70u), \
    RDNA4DR_R2(rq, "HUBPREQ_MEM_PWR_CTRL", (base), 0x71u), \
    RDNA4DR_R2(rq, "HUBPREQ_MEM_PWR_STATUS", (base), 0x72u), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_5", (base), 0x75u), \
    RDNA4DR_R2(rq, "VBLANK_PARAMETERS_6", (base), 0x76u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_3", (base), 0x77u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_4", (base), 0x78u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_5", (base), 0x79u), \
    RDNA4DR_R2(rq, "FLIP_PARAMETERS_6", (base), 0x7au), \
    RDNA4DR_R2(rq, "UCLK_PSTATE_FORCE", (base), 0x7bu), \
    RDNA4DR_R2(rq, "HUBPREQ_STATUS_REG0", (base), 0x7cu), \
    RDNA4DR_R2(rq, "HUBPREQ_STATUS_REG1", (base), 0x7du), \
    RDNA4DR_R2(rq, "HUBPREQ_STATUS_REG2", (base), 0x7eu), \
    RDNA4DR_R2(rq, "HUBPREQ_STATUS_REG3", (base), 0x7fu), \
    RDNA4DR_R2(rt, "HUBPRET_CONTROL", (base), 0x88u), \
    RDNA4DR_R2(rt, "HUBPRET_MEM_PWR_CTRL", (base), 0x89u), \
    RDNA4DR_R2(rt, "HUBPRET_MEM_PWR_STATUS", (base), 0x8au), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE_CTRL0", (base), 0x8bu), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE_CTRL1", (base), 0x8cu), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE0", (base), 0x8du), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE1", (base), 0x8eu), \
    RDNA4DR_R2(rt, "HUBPRET_INTERRUPT", (base), 0x8fu), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE_VALUE", (base), 0x90u), \
    RDNA4DR_R2(rt, "HUBPRET_READ_LINE_STATUS", (base), 0x91u)

#define RDNA4DR_GAMCOR_BANK(cm, bank, base) \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_CNTL_B", (base), 0x00u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_CNTL_G", (base), 0x01u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_CNTL_R", (base), 0x02u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_SLOPE_CNTL_B", (base), 0x03u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_SLOPE_CNTL_G", (base), 0x04u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_SLOPE_CNTL_R", (base), 0x05u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_BASE_CNTL_B", (base), 0x06u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_BASE_CNTL_G", (base), 0x07u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_START_BASE_CNTL_R", (base), 0x08u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL1_B", (base), 0x09u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL2_B", (base), 0x0au), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL1_G", (base), 0x0bu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL2_G", (base), 0x0cu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL1_R", (base), 0x0du), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_END_CNTL2_R", (base), 0x0eu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_OFFSET_B", (base), 0x0fu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_OFFSET_G", (base), 0x10u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_OFFSET_R", (base), 0x11u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_0_1", (base), 0x12u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_2_3", (base), 0x13u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_4_5", (base), 0x14u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_6_7", (base), 0x15u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_8_9", (base), 0x16u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_10_11", (base), 0x17u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_12_13", (base), 0x18u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_14_15", (base), 0x19u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_16_17", (base), 0x1au), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_18_19", (base), 0x1bu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_20_21", (base), 0x1cu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_22_23", (base), 0x1du), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_24_25", (base), 0x1eu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_26_27", (base), 0x1fu), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_28_29", (base), 0x20u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_30_31", (base), 0x21u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_" bank "_REGION_32_33", (base), 0x22u)

#define RDNA4DR_CSC_MATRIX(pfx, stem, base) \
    RDNA4DR_R2(pfx, stem "_C11_C12", (base), 0x00u), \
    RDNA4DR_R2(pfx, stem "_C13_C14", (base), 0x01u), \
    RDNA4DR_R2(pfx, stem "_C21_C22", (base), 0x02u), \
    RDNA4DR_R2(pfx, stem "_C23_C24", (base), 0x03u), \
    RDNA4DR_R2(pfx, stem "_C31_C32", (base), 0x04u), \
    RDNA4DR_R2(pfx, stem "_C33_C34", (base), 0x05u)

#define RDNA4DR_PWL8(pfx, stem, base) \
    RDNA4DR_R2(pfx, stem "0", (base), 0x00u), \
    RDNA4DR_R2(pfx, stem "1", (base), 0x01u), \
    RDNA4DR_R2(pfx, stem "2", (base), 0x02u), \
    RDNA4DR_R2(pfx, stem "3", (base), 0x03u), \
    RDNA4DR_R2(pfx, stem "4", (base), 0x04u), \
    RDNA4DR_R2(pfx, stem "5", (base), 0x05u), \
    RDNA4DR_R2(pfx, stem "6", (base), 0x06u), \
    RDNA4DR_R2(pfx, stem "7", (base), 0x07u)

#define RDNA4DR_PWL6(pfx, stem, base) \
    RDNA4DR_R2(pfx, stem "0", (base), 0x00u), \
    RDNA4DR_R2(pfx, stem "1", (base), 0x01u), \
    RDNA4DR_R2(pfx, stem "2", (base), 0x02u), \
    RDNA4DR_R2(pfx, stem "3", (base), 0x03u), \
    RDNA4DR_R2(pfx, stem "4", (base), 0x04u), \
    RDNA4DR_R2(pfx, stem "5", (base), 0x05u)

#define RDNA4DR_DPP_BLOCK(dt, cv, ds, cm, base) \
    RDNA4DR_R2(dt, "DPP_CONTROL", (base), 0x00u), \
    RDNA4DR_R2(dt, "DPP_SOFT_RESET", (base), 0x01u), \
    RDNA4DR_R2(dt, "DPP_CRC_VAL_R_G", (base), 0x02u), \
    RDNA4DR_R2(dt, "DPP_CRC_VAL_B_A", (base), 0x03u), \
    RDNA4DR_R2(dt, "DPP_CRC_CTRL", (base), 0x04u), \
    RDNA4DR_R2(dt, "HOST_READ_CONTROL", (base), 0x05u), \
    RDNA4DR_R2(cv, "CNVC_SURFACE_PIXEL_FORMAT", (base), 0x0au), \
    RDNA4DR_R2(cv, "FORMAT_CONTROL", (base), 0x0bu), \
    RDNA4DR_R2(cv, "FCNV_FP_BIAS_R", (base), 0x0cu), \
    RDNA4DR_R2(cv, "FCNV_FP_BIAS_G", (base), 0x0du), \
    RDNA4DR_R2(cv, "FCNV_FP_BIAS_B", (base), 0x0eu), \
    RDNA4DR_R2(cv, "FCNV_FP_SCALE_R", (base), 0x0fu), \
    RDNA4DR_R2(cv, "FCNV_FP_SCALE_G", (base), 0x10u), \
    RDNA4DR_R2(cv, "FCNV_FP_SCALE_B", (base), 0x11u), \
    RDNA4DR_R2(cv, "COLOR_KEYER_CONTROL", (base), 0x12u), \
    RDNA4DR_R2(cv, "COLOR_KEYER_ALPHA", (base), 0x13u), \
    RDNA4DR_R2(cv, "COLOR_KEYER_RED", (base), 0x14u), \
    RDNA4DR_R2(cv, "COLOR_KEYER_GREEN", (base), 0x15u), \
    RDNA4DR_R2(cv, "COLOR_KEYER_BLUE", (base), 0x16u), \
    RDNA4DR_R2(cv, "ALPHA_2BIT_LUT", (base), 0x18u), \
    RDNA4DR_R2(cv, "PRE_DEALPHA", (base), 0x19u), \
    RDNA4DR_R2(cv, "PRE_CSC_MODE", (base), 0x1au), \
    RDNA4DR_CSC_MATRIX(cv, "PRE_CSC", (base) + 0x1bu), \
    RDNA4DR_CSC_MATRIX(cv, "PRE_CSC_B", (base) + 0x21u), \
    RDNA4DR_R2(cv, "CNVC_COEF_FORMAT", (base), 0x27u), \
    RDNA4DR_R2(cv, "PRE_DEGAM", (base), 0x28u), \
    RDNA4DR_R2(cv, "PRE_REALPHA", (base), 0x29u), \
    RDNA4DR_R2(ds, "SCL_COEF_RAM_TAP_SELECT", (base), 0x41u), \
    RDNA4DR_R2(ds, "SCL_MODE", (base), 0x43u), \
    RDNA4DR_R2(ds, "SCL_TAP_CONTROL", (base), 0x44u), \
    RDNA4DR_R2(ds, "DSCL_CONTROL", (base), 0x45u), \
    RDNA4DR_R2(ds, "DSCL_2TAP_CONTROL", (base), 0x46u), \
    RDNA4DR_R2(ds, "SCL_MANUAL_REPLICATE_CONTROL", (base), 0x47u), \
    RDNA4DR_R2(ds, "SCL_HORZ_FILTER_SCALE_RATIO", (base), 0x48u), \
    RDNA4DR_R2(ds, "SCL_HORZ_FILTER_INIT", (base), 0x49u), \
    RDNA4DR_R2(ds, "SCL_HORZ_FILTER_SCALE_RATIO_C", (base), 0x4au), \
    RDNA4DR_R2(ds, "SCL_HORZ_FILTER_INIT_C", (base), 0x4bu), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_SCALE_RATIO", (base), 0x4cu), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_INIT", (base), 0x4du), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_INIT_BOT", (base), 0x4eu), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_SCALE_RATIO_C", (base), 0x4fu), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_INIT_C", (base), 0x50u), \
    RDNA4DR_R2(ds, "SCL_VERT_FILTER_INIT_BOT_C", (base), 0x51u), \
    RDNA4DR_R2(ds, "SCL_BLACK_COLOR", (base), 0x52u), \
    RDNA4DR_R2(ds, "DSCL_UPDATE", (base), 0x53u), \
    RDNA4DR_R2(ds, "DSCL_AUTOCAL", (base), 0x54u), \
    RDNA4DR_R2(ds, "DSCL_EXT_OVERSCAN_LEFT_RIGHT", (base), 0x55u), \
    RDNA4DR_R2(ds, "DSCL_EXT_OVERSCAN_TOP_BOTTOM", (base), 0x56u), \
    RDNA4DR_R2(ds, "OTG_H_BLANK", (base), 0x57u), \
    RDNA4DR_R2(ds, "OTG_V_BLANK", (base), 0x58u), \
    RDNA4DR_R2(ds, "RECOUT_START", (base), 0x59u), \
    RDNA4DR_R2(ds, "RECOUT_SIZE", (base), 0x5au), \
    RDNA4DR_R2(ds, "MPC_SIZE", (base), 0x5bu), \
    RDNA4DR_R2(ds, "LB_DATA_FORMAT", (base), 0x5cu), \
    RDNA4DR_R2(ds, "LB_MEMORY_CTRL", (base), 0x5du), \
    RDNA4DR_R2(ds, "LB_V_COUNTER", (base), 0x5eu), \
    RDNA4DR_R2(ds, "DSCL_MEM_PWR_CTRL", (base), 0x5fu), \
    RDNA4DR_R2(ds, "DSCL_MEM_PWR_STATUS", (base), 0x60u), \
    RDNA4DR_R2(ds, "OBUF_CONTROL", (base), 0x61u), \
    RDNA4DR_R2(ds, "OBUF_MEM_PWR_CTRL", (base), 0x62u), \
    RDNA4DR_R2(ds, "DSCL_EASF_H_MODE", (base), 0x63u), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_MODE", (base), 0x64u), \
    RDNA4DR_R2(ds, "DSCL_SC_MODE", (base), 0x65u), \
    RDNA4DR_R2(ds, "DSCL_SC_MATRIX_C0C1", (base), 0x66u), \
    RDNA4DR_R2(ds, "DSCL_SC_MATRIX_C2C3", (base), 0x67u), \
    RDNA4DR_R2(ds, "DSCL_EASF_H_RINGEST_EVENTAP_GAIN", (base), 0x68u), \
    RDNA4DR_R2(ds, "DSCL_EASF_H_RINGEST_EVENTAP_REDUCE", (base), 0x69u), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_RINGEST_EVENTAP_GAIN", (base), 0x6au), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_RINGEST_EVENTAP_REDUCE", (base), 0x6bu), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_RINGEST_3TAP_CNTL1", (base), 0x6cu), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_RINGEST_3TAP_CNTL2", (base), 0x6du), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_RINGEST_3TAP_CNTL3", (base), 0x6eu), \
    RDNA4DR_R2(ds, "DSCL_EASF_RINGEST_FORCE", (base), 0x6fu), \
    RDNA4DR_R2(ds, "DSCL_EASF_H_BF_CNTL", (base), 0x70u), \
    RDNA4DR_R2(ds, "DSCL_EASF_H_BF_FINAL_MAX_MIN", (base), 0x71u), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_BF_CNTL", (base), 0x72u), \
    RDNA4DR_R2(ds, "DSCL_EASF_V_BF_FINAL_MAX_MIN", (base), 0x73u), \
    RDNA4DR_PWL8(ds, "DSCL_EASF_H_BF1_PWL_SEG", (base) + 0x74u), \
    RDNA4DR_PWL8(ds, "DSCL_EASF_V_BF1_PWL_SEG", (base) + 0x7cu), \
    RDNA4DR_PWL6(ds, "DSCL_EASF_H_BF3_PWL_SEG", (base) + 0x84u), \
    RDNA4DR_PWL6(ds, "DSCL_EASF_V_BF3_PWL_SEG", (base) + 0x8au), \
    RDNA4DR_R2(ds, "ISHARP_MODE", (base), 0x90u), \
    RDNA4DR_R2(ds, "ISHARP_DELTA_CTRL", (base), 0x91u), \
    RDNA4DR_R2(ds, "ISHARP_DELTA_INDEX", (base), 0x92u), \
    RDNA4DR_R2(ds, "ISHARP_NLDELTA_SOFT_CLIP", (base), 0x94u), \
    RDNA4DR_R2(ds, "ISHARP_NOISEDET_THRESHOLD", (base), 0x95u), \
    RDNA4DR_R2(ds, "ISHARP_NOISE_GAIN_PWL", (base), 0x96u), \
    RDNA4DR_PWL6(ds, "ISHARP_LBA_PWL_SEG", (base) + 0x97u), \
    RDNA4DR_R2(ds, "ISHARP_DELTA_LUT_MEM_PWR_CTRL", (base), 0x9du), \
    RDNA4DR_R2(cm, "CM_CONTROL", (base), 0xa2u), \
    RDNA4DR_R2(cm, "CM_POST_CSC_CONTROL", (base), 0xa3u), \
    RDNA4DR_CSC_MATRIX(cm, "CM_POST_CSC", (base) + 0xa4u), \
    RDNA4DR_CSC_MATRIX(cm, "CM_POST_CSC_B", (base) + 0xaau), \
    RDNA4DR_R2(cm, "CM_BIAS_CR_R", (base), 0xb0u), \
    RDNA4DR_R2(cm, "CM_BIAS_Y_G_CB_B", (base), 0xb1u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_CONTROL", (base), 0xb2u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_LUT_INDEX", (base), 0xb3u), \
    RDNA4DR_R2(cm, "CM_GAMCOR_LUT_CONTROL", (base), 0xb5u), \
    RDNA4DR_GAMCOR_BANK(cm, "RAMA", (base) + 0xb6u), \
    RDNA4DR_GAMCOR_BANK(cm, "RAMB", (base) + 0xd9u), \
    RDNA4DR_R2(cm, "CM_HDR_MULT_COEF", (base), 0xfcu), \
    RDNA4DR_R2(cm, "CM_MEM_PWR_CTRL", (base), 0xfdu), \
    RDNA4DR_R2(cm, "CM_MEM_PWR_STATUS", (base), 0xfeu), \
    RDNA4DR_R2(cm, "CM_DEALPHA", (base), 0x100u), \
    RDNA4DR_R2(cm, "CM_COEF_FORMAT", (base), 0x101u), \
    RDNA4DR_R2(cm, "CM_TEST_DEBUG_INDEX", (base), 0x102u)

#define RDNA4DR_MPCC_BLOCK(mp, base) \
    RDNA4DR_R3(mp, "MPCC_TOP_SEL", (base), 0x00u), \
    RDNA4DR_R3(mp, "MPCC_BOT_SEL", (base), 0x01u), \
    RDNA4DR_R3(mp, "MPCC_OPP_ID", (base), 0x02u), \
    RDNA4DR_R3(mp, "MPCC_CONTROL", (base), 0x03u), \
    RDNA4DR_R3(mp, "MPCC_SM_CONTROL", (base), 0x04u), \
    RDNA4DR_R3(mp, "MPCC_UPDATE_LOCK_SEL", (base), 0x05u), \
    RDNA4DR_R3(mp, "MPCC_TOP_GAIN", (base), 0x06u), \
    RDNA4DR_R3(mp, "MPCC_BOT_GAIN_INSIDE", (base), 0x07u), \
    RDNA4DR_R3(mp, "MPCC_BOT_GAIN_OUTSIDE", (base), 0x08u), \
    RDNA4DR_R3(mp, "MPCC_MOVABLE_CM_LOCATION_CONTROL", (base), 0x09u), \
    RDNA4DR_R3(mp, "MPCC_BG_R_CR", (base), 0x0au), \
    RDNA4DR_R3(mp, "MPCC_BG_G_Y", (base), 0x0bu), \
    RDNA4DR_R3(mp, "MPCC_BG_B_CB", (base), 0x0cu), \
    RDNA4DR_R3(mp, "MPCC_MEM_PWR_CTRL", (base), 0x0du), \
    RDNA4DR_R3(mp, "MPCC_STATUS", (base), 0x0eu)

#define RDNA4DR_MPC_OUT_BLOCK(mo, muxBase, cscAddr) \
    RDNA4DR_R3(mo, "MUX", (muxBase), 0x00u), \
    RDNA4DR_R3(mo, "DENORM_CONTROL", (muxBase), 0x01u), \
    RDNA4DR_R3(mo, "DENORM_CLAMP_G_Y", (muxBase), 0x02u), \
    RDNA4DR_R3(mo, "DENORM_CLAMP_B_CB", (muxBase), 0x03u), \
    RDNA4DR_R(3u, mo "_CSC_MODE", (cscAddr))

#define RDNA4DR_DIG_FE_BE(dig, feBase, beBase, mapAddr) \
    RDNA4DR_R2(dig, "DIG_FE_CNTL", (feBase), 0x00u), \
    RDNA4DR_R2(dig, "DIG_FE_CLK_CNTL", (feBase), 0x01u), \
    RDNA4DR_R2(dig, "DIG_FE_EN_CNTL", (feBase), 0x02u), \
    RDNA4DR_R2(dig, "DIG_BE_CNTL", (beBase), 0x01u), \
    RDNA4DR_R2(dig, "DIG_BE_CLK_CNTL", (beBase), 0x00u), \
    RDNA4DR_R(2u, dig "_STREAM_MAPPER_CONTROL", (mapAddr))

static const struct rdna4dr_reg rdna4dr_census[RDNA4DR_CENSUS_COUNT] = {
    RDNA4DR_R(2u, "DOMAIN0_PG_STATUS", 0x0081u),
    RDNA4DR_R(2u, "DOMAIN1_PG_STATUS", 0x0083u),
    RDNA4DR_R(2u, "DOMAIN2_PG_STATUS", 0x0085u),
    RDNA4DR_R(2u, "DOMAIN3_PG_STATUS", 0x0087u),
    RDNA4DR_R(2u, "DIG0_DIG_BE_EN_CNTL", 0x20bdu),
    RDNA4DR_R(2u, "DIG1_DIG_BE_EN_CNTL", 0x21e1u),
    RDNA4DR_R(2u, "DIG2_DIG_BE_EN_CNTL", 0x2305u),
    RDNA4DR_R(2u, "DIG3_DIG_BE_EN_CNTL", 0x2429u),
    RDNA4DR_R(2u, "DIG0_DIG_FE_CNTL", 0x2093u),
    RDNA4DR_R(2u, "DIG1_DIG_FE_CNTL", 0x21b7u),
    RDNA4DR_R(2u, "DIG2_DIG_FE_CNTL", 0x22dbu),
    RDNA4DR_R(2u, "DIG3_DIG_FE_CNTL", 0x23ffu),
    RDNA4DR_R(2u, "OTG0_OTG_CONTROL", 0x1b43u),
    RDNA4DR_R(2u, "OTG1_OTG_CONTROL", 0x1bc3u),
    RDNA4DR_R(2u, "OTG2_OTG_CONTROL", 0x1c43u),
    RDNA4DR_R(2u, "OTG3_OTG_CONTROL", 0x1cc3u),
    RDNA4DR_R(2u, "OTG0_OTG_STATUS_FRAME_COUNT", 0x1b4du),
    RDNA4DR_R(2u, "OTG1_OTG_STATUS_FRAME_COUNT", 0x1bcdu),
    RDNA4DR_R(2u, "OTG2_OTG_STATUS_FRAME_COUNT", 0x1c4du),
    RDNA4DR_R(2u, "OTG3_OTG_STATUS_FRAME_COUNT", 0x1ccdu),
    RDNA4DR_R(2u, "DC_GPIO_HPD_Y", 0x28f7u),
    RDNA4DR_R(1u, "OTG0_PIXEL_RATE_CNTL", 0x0080u),
    RDNA4DR_R(1u, "OTG1_PIXEL_RATE_CNTL", 0x0084u),
    RDNA4DR_R(1u, "OTG2_PIXEL_RATE_CNTL", 0x0088u),
    RDNA4DR_R(1u, "OTG3_PIXEL_RATE_CNTL", 0x008cu),
    RDNA4DR_R(1u, "PHYPLLA_PIXCLK_RESYNC_CNTL", 0x0040u),
    RDNA4DR_R(1u, "PHYPLLB_PIXCLK_RESYNC_CNTL", 0x0041u),
    RDNA4DR_R(1u, "PHYPLLC_PIXCLK_RESYNC_CNTL", 0x0042u),
    RDNA4DR_R(1u, "PHYPLLD_PIXCLK_RESYNC_CNTL", 0x0043u),
    RDNA4DR_R(1u, "PHYPLLE_PIXCLK_RESYNC_CNTL", 0x004cu),
    RDNA4DR_R(1u, "PHYPLLF_PIXCLK_RESYNC_CNTL", 0x007eu),
    RDNA4DR_R(1u, "PHYPLLG_PIXCLK_RESYNC_CNTL", 0x005fu),
    RDNA4DR_R(1u, "DP_DTO0_PHASE", 0x0081u),
    RDNA4DR_R(1u, "DP_DTO0_MODULO", 0x0082u),
    RDNA4DR_R(1u, "DP_DTO1_PHASE", 0x0085u),
    RDNA4DR_R(1u, "DP_DTO1_MODULO", 0x0086u),
    RDNA4DR_R(1u, "DP_DTO2_PHASE", 0x0089u),
    RDNA4DR_R(1u, "DP_DTO2_MODULO", 0x008au),
    RDNA4DR_R(1u, "DP_DTO3_PHASE", 0x008du),
    RDNA4DR_R(1u, "DP_DTO3_MODULO", 0x008eu),
};

static const struct rdna4dr_reg rdna4dr_census2[RDNA4DR_CENSUS2_COUNT] = {
    RDNA4DR_R(1u, "OTG0_PIXEL_RATE_CNTL", 0x0080u),
    RDNA4DR_R(1u, "OTG1_PIXEL_RATE_CNTL", 0x0084u),
    RDNA4DR_R(1u, "OTG2_PIXEL_RATE_CNTL", 0x0088u),
    RDNA4DR_R(1u, "OTG3_PIXEL_RATE_CNTL", 0x008cu),
    RDNA4DR_R(1u, "OTG0_PHYPLL_PIXEL_RATE_CNTL", 0x0083u),
    RDNA4DR_R(1u, "OTG1_PHYPLL_PIXEL_RATE_CNTL", 0x0087u),
    RDNA4DR_R(1u, "OTG2_PHYPLL_PIXEL_RATE_CNTL", 0x008bu),
    RDNA4DR_R(1u, "OTG3_PHYPLL_PIXEL_RATE_CNTL", 0x008fu),
    RDNA4DR_R(1u, "OTG_PIXEL_RATE_DIV", 0x006fu),
    RDNA4DR_R(1u, "DP_DTO0_PHASE", 0x0081u),
    RDNA4DR_R(1u, "DP_DTO0_MODULO", 0x0082u),
    RDNA4DR_R(1u, "DP_DTO1_PHASE", 0x0085u),
    RDNA4DR_R(1u, "DP_DTO1_MODULO", 0x0086u),
    RDNA4DR_R(1u, "DP_DTO2_PHASE", 0x0089u),
    RDNA4DR_R(1u, "DP_DTO2_MODULO", 0x008au),
    RDNA4DR_R(1u, "DP_DTO3_PHASE", 0x008du),
    RDNA4DR_R(1u, "DP_DTO3_MODULO", 0x008eu),
    RDNA4DR_R(1u, "SYMCLKA_CLOCK_ENABLE", 0x00a0u),
    RDNA4DR_R(1u, "SYMCLKB_CLOCK_ENABLE", 0x00a1u),
    RDNA4DR_R(1u, "SYMCLKC_CLOCK_ENABLE", 0x00a2u),
    RDNA4DR_R(1u, "SYMCLKD_CLOCK_ENABLE", 0x00a3u),
    RDNA4DR_R(1u, "SYMCLKE_CLOCK_ENABLE", 0x00a4u),
    RDNA4DR_R(2u, "PHYASYMCLK_CLOCK_CNTL", 0x0052u),
    RDNA4DR_R(2u, "PHYBSYMCLK_CLOCK_CNTL", 0x0053u),
    RDNA4DR_R(2u, "PHYCSYMCLK_CLOCK_CNTL", 0x0054u),
    RDNA4DR_R(2u, "PHYDSYMCLK_CLOCK_CNTL", 0x0055u),
    RDNA4DR_R(2u, "PHYESYMCLK_CLOCK_CNTL", 0x0056u),
    RDNA4DR_DIG_FE_BE("DIG0", 0x2093u, 0x20bbu, 0x1f0du),
    RDNA4DR_DIG_FE_BE("DIG1", 0x21b7u, 0x21dfu, 0x1f0eu),
    RDNA4DR_DIG_FE_BE("DIG2", 0x22dbu, 0x2303u, 0x1f0fu),
    RDNA4DR_DIG_FE_BE("DIG3", 0x23ffu, 0x2427u, 0x1f10u),
    RDNA4DR_RDPCSTX_REGS("RDPCSTX1", 0x2a08u),
    RDNA4DR_RDPCSTX_REGS("RDPCSTX2", 0x2ae0u),
};

static const struct rdna4dr_reg rdna4dr_census3[RDNA4DR_CENSUS3_COUNT] = {
    RDNA4DR_R(1u, "PHYPLLA_PIXCLK_RESYNC_CNTL", 0x0040u),
    RDNA4DR_R(1u, "PHYPLLB_PIXCLK_RESYNC_CNTL", 0x0041u),
    RDNA4DR_R(1u, "PHYPLLC_PIXCLK_RESYNC_CNTL", 0x0042u),
    RDNA4DR_R(1u, "PHYPLLD_PIXCLK_RESYNC_CNTL", 0x0043u),
    RDNA4DR_R(2u, "UNIPHYB_LINK_CNTL", 0x286fu),
    RDNA4DR_R(2u, "UNIPHYB_CHANNEL_XBAR_CNTL", 0x2870u),
    RDNA4DR_R(2u, "UNIPHYC_LINK_CNTL", 0x2871u),
    RDNA4DR_R(2u, "UNIPHYC_CHANNEL_XBAR_CNTL", 0x2872u),
    RDNA4DR_R(2u, "HPD2_DC_HPD_INT_STATUS", 0x176au),
    RDNA4DR_R(2u, "HPD3_DC_HPD_INT_STATUS", 0x1772u),
    RDNA4DR_R(2u, "DIG1_HDMI_CONTROL", 0x21c2u),
    RDNA4DR_R(2u, "DIG2_HDMI_CONTROL", 0x22e6u),
    RDNA4DR_R(2u, "DP1_DP_LINK_CNTL", 0x2242u),
    RDNA4DR_R(2u, "DP2_DP_LINK_CNTL", 0x2366u),
    RDNA4DR_R(2u, "DIG2_DIG_BE_EN_CNTL", 0x2305u),
    RDNA4DR_R(2u, "OTG0_OTG_CLOCK_CONTROL", 0x1b84u),
    RDNA4DR_R(2u, "OTG1_OTG_CLOCK_CONTROL", 0x1c04u),
    RDNA4DR_R(2u, "ODM0_OPTC_INPUT_CLOCK_CONTROL", 0x1ad0u),
    RDNA4DR_R(2u, "ODM1_OPTC_INPUT_CLOCK_CONTROL", 0x1ae0u),
    RDNA4DR_R(2u, "OTG0_OTG_STATUS", 0x1b49u),
    RDNA4DR_R(2u, "OTG1_OTG_STATUS", 0x1bc9u),
    RDNA4DR_R(2u, "OTG0_OTG_MASTER_UPDATE_LOCK", 0x1b89u),
    RDNA4DR_R(2u, "OTG1_OTG_MASTER_UPDATE_LOCK", 0x1c09u),
    RDNA4DR_R(2u, "OTG0_OTG_UPDATE_LOCK", 0x1b5bu),
    RDNA4DR_R(2u, "OTG1_OTG_UPDATE_LOCK", 0x1bdbu),
};

static const struct rdna4dr_reg rdna4dr_census4[RDNA4DR_CENSUS4_COUNT] = {
    RDNA4DR_R(3u, "MPC_OUT0_MUX", 0x02f2u),
    RDNA4DR_R(3u, "MPCC0_MPCC_TOP_SEL", 0x0000u),
    RDNA4DR_R(3u, "MPCC0_MPCC_BOT_SEL", 0x0001u),
    RDNA4DR_R(3u, "MPCC0_MPCC_OPP_ID", 0x0002u),
    RDNA4DR_R(2u, "HUBP0_DCHUBP_CNTL", 0x05f4u),
    RDNA4DR_R(1u, "DPPCLK0_DTO_PARAM", 0x0099u),
    RDNA4DR_R(1u, "DPPCLK_CTRL", 0x00a8u),
    RDNA4DR_R(2u, "DCHUBBUB_DET0_CTRL", 0x04bbu),
    RDNA4DR_R(2u, "DCHUBBUB_COMPBUF_CTRL", 0x04bau),
};

static const struct rdna4dr_reg rdna4dr_census6[RDNA4DR_CENSUS6_COUNT] = {
    RDNA4DR_R(2u, "ODM0_OPTC_INPUT_GLOBAL_CONTROL", 0x1acau),
    RDNA4DR_R(2u, "DPP_TOP0_DPP_CONTROL", 0x0cc5u),
    RDNA4DR_R(3u, "MPCC0_MPCC_UPDATE_LOCK_SEL", 0x0005u),
    RDNA4DR_R(2u, "OTG2_OTG_GLOBAL_CONTROL2", 0x1c90u),
    RDNA4DR_R(2u, "HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS", 0x060au),
    RDNA4DR_R(2u, "HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH", 0x060bu),
};

static const struct rdna4dr_reg rdna4dr_census7[RDNA4DR_CENSUS7_COUNT] = {
    RDNA4DR_R(2u, "OTG1_OTG_GLOBAL_CONTROL2", 0x1c10u),
    RDNA4DR_R(2u, "OTG1_OTG_MASTER_UPDATE_LOCK", 0x1c09u),
    RDNA4DR_R(2u, "OTG1_OTG_VSTARTUP_PARAM", 0x1c05u),
    RDNA4DR_R(2u, "OTG1_OTG_VUPDATE_PARAM", 0x1c06u),
    RDNA4DR_R(2u, "OTG1_OTG_VREADY_PARAM", 0x1c07u),
    RDNA4DR_R(2u, "OTG1_OTG_H_TOTAL", 0x1baau),
    RDNA4DR_R(2u, "OTG1_OTG_H_BLANK_START_END", 0x1babu),
    RDNA4DR_R(2u, "OTG1_OTG_V_TOTAL", 0x1bafu),
    RDNA4DR_R(2u, "OTG1_OTG_V_BLANK_START_END", 0x1bb8u),
    RDNA4DR_R(2u, "ODM1_OPTC_INPUT_GLOBAL_CONTROL", 0x1adau),
    RDNA4DR_R(2u, "DIG2_DIG_OUTPUT_CRC_CNTL", 0x22deu),
    RDNA4DR_R(2u, "DOMAIN1_PG_STATUS", 0x0083u),
    RDNA4DR_R(1u, "DENTIST_DISPCLK_CNTL", 0x0064u),
    RDNA4DR_MPC_OUT_BLOCK("MPC_OUT1", 0x02f6u, 0x0318u),
    RDNA4DR_R(3u, "MPCC_OGAM1_MPCC_OGAM_CONTROL", 0x00dcu),
    RDNA4DR_R(3u, "MPCC_MCM1_MPCC_MCM_SHAPER_CONTROL", 0x0503u),
    RDNA4DR_R(3u, "MPCC_MCM1_MPCC_MCM_3DLUT_MODE", 0x053au),
    RDNA4DR_R(3u, "MPCC_MCM1_MPCC_MCM_1DLUT_CONTROL", 0x0543u),
    RDNA4DR_HUBP_BLOCK("HUBP1", "HUBPREQ1", "HUBPRET1", 0x06c1u, 0x02d7u),
    RDNA4DR_DPP_BLOCK("DPP_TOP1", "CNVC_CFG1", "DSCL1", "CM1", 0x0e30u),
};

static const struct rdna4dr_reg rdna4dr_census5[RDNA4DR_CENSUS5_COUNT] = {
    RDNA4DR_R(2u, "DCHUBBUB_COMPBUF_CTRL", 0x04bau),
    RDNA4DR_R(2u, "DCHUBBUB_DET0_CTRL", 0x04bbu),
    RDNA4DR_R(2u, "DCHUBBUB_DET1_CTRL", 0x04bcu),
    RDNA4DR_R(2u, "DCHUBBUB_DET2_CTRL", 0x04bdu),
    RDNA4DR_R(2u, "DCHUBBUB_DET3_CTRL", 0x04beu),
    RDNA4DR_R(2u, "DCHUBBUB_GLOBAL_TIMER_CNTL", 0x0527u),
    RDNA4DR_R(1u, "DPPCLK_CTRL", 0x00a8u),
    RDNA4DR_R(1u, "DPPCLK0_DTO_PARAM", 0x0099u),
    RDNA4DR_R(1u, "DPPCLK1_DTO_PARAM", 0x009au),
    RDNA4DR_R(1u, "DPPCLK2_DTO_PARAM", 0x009bu),
    RDNA4DR_R(1u, "DPPCLK3_DTO_PARAM", 0x009cu),
    RDNA4DR_R(1u, "DPPCLK_DTO_CTRL", 0x00b6u),
    RDNA4DR_R(2u, "DCN_VM_FAULT_CNTL", 0x05cbu),
    RDNA4DR_R(2u, "DCN_VM_FAULT_STATUS", 0x05ccu),
    RDNA4DR_R(2u, "DCN_VM_FAULT_ADDR_MSB", 0x05cdu),
    RDNA4DR_R(2u, "DCN_VM_FAULT_ADDR_LSB", 0x05ceu),
    RDNA4DR_R(2u, "HUBPREQ0_DCN_VM_SYSTEM_APERTURE_LOW_ADDR", 0x062cu),
    RDNA4DR_R(2u, "HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR", 0x062du),
    RDNA4DR_R(2u, "HUBPREQ0_DCN_VM_MX_L1_TLB_CNTL", 0x063au),
    RDNA4DR_R(2u, "HUBPREQ0_VMID_SETTINGS_0", 0x0609u),
    RDNA4DR_R(2u, "HUBPREQ1_DCN_VM_SYSTEM_APERTURE_LOW_ADDR", 0x0708u),
    RDNA4DR_R(2u, "HUBPREQ1_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR", 0x0709u),
    RDNA4DR_R(2u, "HUBPREQ1_DCN_VM_MX_L1_TLB_CNTL", 0x0716u),
    RDNA4DR_R(2u, "HUBPREQ1_VMID_SETTINGS_0", 0x06e5u),
    RDNA4DR_R(2u, "HUBPREQ2_DCN_VM_SYSTEM_APERTURE_LOW_ADDR", 0x07e4u),
    RDNA4DR_R(2u, "HUBPREQ2_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR", 0x07e5u),
    RDNA4DR_R(2u, "HUBPREQ2_DCN_VM_MX_L1_TLB_CNTL", 0x07f2u),
    RDNA4DR_R(2u, "HUBPREQ2_VMID_SETTINGS_0", 0x07c1u),
    RDNA4DR_HUBP_BLOCK("HUBP0", "HUBPREQ0", "HUBPRET0", 0x05e5u, 0x02d5u),
    RDNA4DR_DPP_BLOCK("DPP_TOP0", "CNVC_CFG0", "DSCL0", "CM0", 0x0cc5u),
    RDNA4DR_MPCC_BLOCK("MPCC0", 0x0000u),
    RDNA4DR_MPCC_BLOCK("MPCC1", 0x0015u),
    RDNA4DR_MPCC_BLOCK("MPCC2", 0x002au),
    RDNA4DR_MPC_OUT_BLOCK("MPC_OUT0", 0x02f2u, 0x030bu),
    RDNA4DR_MPC_OUT_BLOCK("MPC_OUT2", 0x02fau, 0x0325u),
    RDNA4DR_R(2u, "OTG2_OTG_GLOBAL_CONTROL2", 0x1c90u),
    RDNA4DR_HUBP_BLOCK("HUBP2", "HUBPREQ2", "HUBPRET2", 0x079du, 0x02d9u),
    RDNA4DR_DPP_BLOCK("DPP_TOP2", "CNVC_CFG2", "DSCL2", "CM2", 0x0f9bu),
};

#undef RDNA4DR_DIG_FE_BE
#undef RDNA4DR_MPC_OUT_BLOCK
#undef RDNA4DR_MPCC_BLOCK
#undef RDNA4DR_DPP_BLOCK
#undef RDNA4DR_PWL6
#undef RDNA4DR_PWL8
#undef RDNA4DR_CSC_MATRIX
#undef RDNA4DR_GAMCOR_BANK
#undef RDNA4DR_HUBP_BLOCK
#undef RDNA4DR_RDPCSTX_REGS
#undef RDNA4DR_R3
#undef RDNA4DR_R2
#undef RDNA4DR_R

static inline uint32_t rdna4dr_census_abs(uint32_t segIdx, uint32_t regOff) {
    switch (segIdx) {
        case 1u: return RDNA4DR_SEG1 + regOff;
        case 2u: return RDNA4DR_SEG2 + regOff;
        case 3u: return RDNA4DR_SEG3 + regOff;
        default: return 0xFFFFFFFFu;
    }
}

static inline int rdna4dr_census_arg_ok(uint64_t pageArg) {
    return pageArg < RDNA4DR_CENSUS_ALL_PAGES;
}

static inline uint32_t rdna4dr_page_slice(uint32_t total, uint32_t localPage) {
    const uint32_t start = localPage * RDNA4DR_CENSUS_PER_PAGE;
    if (start >= total) {
        return 0u;
    }
    const uint32_t rem = total - start;
    return (rem > RDNA4DR_CENSUS_PER_PAGE) ? RDNA4DR_CENSUS_PER_PAGE : rem;
}

static inline uint32_t rdna4dr_census_in_page(uint32_t pageIdx) {
    if (pageIdx >= RDNA4DR_CENSUS_ALL_PAGES) {
        return 0u;
    }
    if (pageIdx < RDNA4DR_CENSUS_PAGES) {
        return rdna4dr_page_slice(RDNA4DR_CENSUS_COUNT, pageIdx);
    }
    const uint32_t page8 = RDNA4DR_CENSUS_PAGES + RDNA4DR_CENSUS2_PAGES;
    if (pageIdx < page8) {
        return rdna4dr_page_slice(RDNA4DR_CENSUS2_COUNT, pageIdx - RDNA4DR_CENSUS_PAGES);
    }
    if (pageIdx == page8) return RDNA4DR_CENSUS3_PAGE8_COUNT;
    if (pageIdx == page8 + 1u) return RDNA4DR_CENSUS3_PAGE9_COUNT;
    if (pageIdx == RDNA4DR_CENSUS4_PAGE) return RDNA4DR_CENSUS4_COUNT;
    if (pageIdx < RDNA4DR_CENSUS6_PAGE) {
        return rdna4dr_page_slice(RDNA4DR_CENSUS5_COUNT, pageIdx - RDNA4DR_CENSUS5_FIRST_PAGE);
    }
    if (pageIdx == RDNA4DR_CENSUS6_PAGE) return RDNA4DR_CENSUS6_COUNT;
    return rdna4dr_page_slice(RDNA4DR_CENSUS7_COUNT, pageIdx - RDNA4DR_CENSUS7_FIRST_PAGE);
}

static inline const struct rdna4dr_reg *rdna4dr_census_reg(uint32_t pageIdx, uint32_t slotIdx) {
    if (slotIdx >= rdna4dr_census_in_page(pageIdx)) {
        return (const struct rdna4dr_reg *)0;
    }
    if (pageIdx < RDNA4DR_CENSUS_PAGES) {
        return &rdna4dr_census[pageIdx * RDNA4DR_CENSUS_PER_PAGE + slotIdx];
    }
    const uint32_t page8 = RDNA4DR_CENSUS_PAGES + RDNA4DR_CENSUS2_PAGES;
    if (pageIdx < page8) {
        return &rdna4dr_census2[(pageIdx - RDNA4DR_CENSUS_PAGES) * RDNA4DR_CENSUS_PER_PAGE + slotIdx];
    }
    if (pageIdx == page8) return &rdna4dr_census3[slotIdx];
    if (pageIdx == page8 + 1u) return &rdna4dr_census3[RDNA4DR_CENSUS3_PAGE8_COUNT + slotIdx];
    if (pageIdx == RDNA4DR_CENSUS4_PAGE) return &rdna4dr_census4[slotIdx];
    if (pageIdx < RDNA4DR_CENSUS6_PAGE) {
        return &rdna4dr_census5[(pageIdx - RDNA4DR_CENSUS5_FIRST_PAGE) * RDNA4DR_CENSUS_PER_PAGE + slotIdx];
    }
    if (pageIdx == RDNA4DR_CENSUS6_PAGE) return &rdna4dr_census6[slotIdx];
    return &rdna4dr_census7[(pageIdx - RDNA4DR_CENSUS7_FIRST_PAGE) * RDNA4DR_CENSUS_PER_PAGE + slotIdx];
}

static inline uint32_t rdna4dr_census_first(uint32_t pageIdx) {
    return pageIdx * RDNA4DR_CENSUS_PER_PAGE;
}

#ifdef __cplusplus
}
#endif

#endif // GARNET_DCN_DISPREAD_H
