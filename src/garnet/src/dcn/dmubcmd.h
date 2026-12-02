// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_DMUBCMD_H
#define GARNET_DCN_DMUBCMD_H

#include <stdint.h>
#include "dispread.h"

#ifdef __cplusplus
extern "C" {
#endif

// Selector action IDs for DMUB command submission, mode-block editing, and context markers.
#define RDNA4DM_ACT_SEND 95u
#define RDNA4DM_ACT_MODE 96u
#define RDNA4DM_ACT_CTX  97u

// Opt-in boot-arg latch states (enabled only when garnet-dmubcmd=1).
#define RDNA4DM_LATCH_UNSET 0u
#define RDNA4DM_LATCH_OFF   1u
#define RDNA4DM_LATCH_ON    2u

// DMU BASE_IDX 2 register dword offsets.
#define RDNA4DM_REG_BASE_IDX        2u
#define RDNA4DM_REG_INBOX1_WPTR     0x01d6u
#define RDNA4DM_REG_INBOX1_RPTR     0x01d7u
#define RDNA4DM_REG_OTG0_FRAMECOUNT 0x1b4du

// REGION4 window layout constants.
#define RDNA4DM_SLOT_BYTES        64u
#define RDNA4DM_SLOT_DWORDS       16u
#define RDNA4DM_VAR_STATUS        0x3100u
#define RDNA4DM_VAR_LASTSIZE      0x3114u
#define RDNA4DM_VAR_RPTR          0x3118u
#define RDNA4DM_VAR_WPTR          0x311cu
#define RDNA4DM_VAR_CMDSIZE_VALUE 0x40u
#define RDNA4DM_MODE_BLOCK        0x4c00u
#define RDNA4DM_MODE_DWORDS       8u
#define RDNA4DM_CTX_STATUS        0x1a0u
#define RDNA4DM_RING_MAX          0x10000u
#define RDNA4DM_RING_SIZE    0x2000u

// Bounded firmware polling limits (no automatic retries).
#define RDNA4DM_POLL_STEP_US        10u
#define RDNA4DM_POLL_MAX            10000u
#define RDNA4DM_POLL_BOUND_US       (RDNA4DM_POLL_STEP_US * RDNA4DM_POLL_MAX)
#define RDNA4DM_POLL_MAX_VBIOS      200000u
#define RDNA4DM_POLL_BOUND_VBIOS_US (RDNA4DM_POLL_STEP_US * RDNA4DM_POLL_MAX_VBIOS)

// Allowlisted DMUB command headers and context offsets.
#define RDNA4DM_HDR_DETECT  0x04000a80u
#define RDNA4DM_HDR_BEGIN   0x08000680u
#define RDNA4DM_HDR_SETMODE 0x08000580u
#define RDNA4DM_HDR_ENABLE  0x04000780u
#define RDNA4DM_HDR_DISABLE 0x04000880u
#define RDNA4DM_HDR_DIGENC  0x0C000080u
#define RDNA4DM_HDR_XMIT    0x3C000180u
#define RDNA4DM_HDR_PCLK    0x10000280u

#define RDNA4DM_CTX_DFP2    0x6800u
#define RDNA4DM_CTX_DFP3    0x7000u
#define RDNA4DM_CTX_DFP4    0x7800u
#define RDNA4DM_D2_BEGIN    0x101u

// Replay and template selector tags.
#define RDNA4DM_REPLAY_TAG  0x52504c59u
#define RDNA4DM_NO_REPLAY   0xFFFFFFFFu
#define RDNA4DM_TPL_TAG     0x314c5054u

// Mode-block operation opcodes.
#define RDNA4DM_MODE_SAVE    1u
#define RDNA4DM_MODE_RESTORE 2u
#define RDNA4DM_VBE_1080P    0x1a6u
#define RDNA4DM_VBE_DP       0x1d4u

enum {
    RDNA4DM_K_DETECT = 1,
    RDNA4DM_K_BEGIN = 2,
    RDNA4DM_K_END = 3,
    RDNA4DM_K_SETMODE = 4,
    RDNA4DM_K_ENABLE = 5,
    RDNA4DM_K_DISABLE = 6,
};

enum {
    RDNA4DM_TPL_NONE = 0,
    RDNA4DM_TPL_PCLK_OTG3_ON = 1,
    RDNA4DM_TPL_PCLK_OTG3_OFF = 2,
    RDNA4DM_TPL_PCLK_OTG1_ON = 3,
    RDNA4DM_TPL_PCLK_OTG1_OFF = 4,
    RDNA4DM_TPL_PHYC_ENABLE_DVI = 5,
    RDNA4DM_TPL_PHYC_DISABLE = 6,
    RDNA4DM_TPL_DIGC_SETUP_DVI = 7,
    RDNA4DM_TPL_PCLK_OTG2_ON = 8,
    RDNA4DM_TPL_PCLK_OTG2_OFF = 9,
    RDNA4DM_TPL_PHYD_ENABLE_DVI = 10,
    RDNA4DM_TPL_PHYD_DISABLE = 11,
    RDNA4DM_TPL_DIGD_SETUP_DVI = 12,
    RDNA4DM_TPL_PCLK_OTG2_1440_ON = 13,
    RDNA4DM_TPL_PHYD_ENABLE_DVI_1440 = 14,
    RDNA4DM_TPL_DIGD_SETUP_DVI_1440 = 15,
    RDNA4DM_TPL_COUNT = 15,
};

struct rdna4dm_pre {
    uint32_t enabled;
    uint32_t soft_reset;
    uint32_t ring_region4;
    uint32_t ring_at_base;
    uint32_t size;
    uint32_t wptr;
    uint32_t rptr;
};

struct rdna4dm_tpl {
    const char *name;
    uint32_t dw[5];
};

struct rdna4dm_mode_state {
    uint32_t saved;
    uint32_t dirty;
    uint32_t buf[RDNA4DM_MODE_DWORDS];
};

struct rdna4dm_send_out {
    uint32_t status;
    uint32_t sent;
    uint32_t vars;
    uint32_t polls;
    uint32_t old_wptr;
    uint32_t new_wptr;
    uint32_t rptr_end;
    uint32_t elapsed_us;
    uint32_t frames0;
    uint32_t frames1;
    uint32_t hdr;
    uint32_t d1;
    uint32_t d2;
    uint32_t rptr_start;
    uint64_t base;
};

// Encoded ATOM/DMUB VBIOS template payload helpers (fields from atomfirmware / dmub_cmd).
#define RDNA4DM_PCLK_1080P_100HZ 1485000u
#define RDNA4DM_PCLK_1440P_100HZ 2415000u
#define RDNA4DM_SYMCLK_1080P_10K 14850u
#define RDNA4DM_SYMCLK_1440P_10K 24150u
#define RDNA4DM_PACK_U8(b0, b1, b2, b3) \
    (((uint32_t)(b0)) | ((uint32_t)(b1) << 8) | ((uint32_t)(b2) << 16) | ((uint32_t)(b3) << 24))

static const struct rdna4dm_tpl rdna4dm_tpls[RDNA4DM_TPL_COUNT] = {
    { "pclk-otg3-on",         { RDNA4DM_HDR_PCLK,   RDNA4DM_PCLK_1080P_100HZ, RDNA4DM_PACK_U8(0x17u, 0x20u, 2u, 0u), 3u, 0u } },
    { "pclk-otg3-off",        { RDNA4DM_HDR_PCLK,   0u,                       RDNA4DM_PACK_U8(0x17u, 0x20u, 2u, 0u), 3u, 0u } },
    { "pclk-otg1-on",         { RDNA4DM_HDR_PCLK,   RDNA4DM_PCLK_1080P_100HZ, RDNA4DM_PACK_U8(0x16u, 0x20u, 2u, 0u), 1u, 0u } },
    { "pclk-otg1-off",        { RDNA4DM_HDR_PCLK,   0u,                       RDNA4DM_PACK_U8(0x16u, 0x20u, 2u, 0u), 1u, 0u } },
    { "phyc-enable-dvi",      { RDNA4DM_HDR_XMIT,   RDNA4DM_PACK_U8(2u, 1u, 2u, 4u),    RDNA4DM_SYMCLK_1080P_10K, RDNA4DM_PACK_U8(3u, 0u, 0x0Cu, 0u), 0u } },
    { "phyc-disable",         { RDNA4DM_HDR_XMIT,   RDNA4DM_PACK_U8(2u, 0u, 2u, 4u),    RDNA4DM_SYMCLK_1080P_10K, RDNA4DM_PACK_U8(3u, 0u, 0x0Cu, 0u), 0u } },
    { "digc-setup-dvi",       { RDNA4DM_HDR_DIGENC, RDNA4DM_PACK_U8(2u, 0x0Fu, 2u, 4u), RDNA4DM_SYMCLK_1080P_10K, 0u, 0u } },
    { "pclk-otg2-on",         { RDNA4DM_HDR_PCLK,   RDNA4DM_PCLK_1080P_100HZ, RDNA4DM_PACK_U8(0x17u, 0x20u, 2u, 0u), 2u, 0u } },
    { "pclk-otg2-off",        { RDNA4DM_HDR_PCLK,   0u,                       RDNA4DM_PACK_U8(0x17u, 0x20u, 2u, 0u), 2u, 0u } },
    { "phyd-enable-dvi",      { RDNA4DM_HDR_XMIT,   RDNA4DM_PACK_U8(3u, 1u, 2u, 4u),    RDNA4DM_SYMCLK_1080P_10K, RDNA4DM_PACK_U8(4u, 0u, 0x0Cu, 0u), 0u } },
    { "phyd-disable",         { RDNA4DM_HDR_XMIT,   RDNA4DM_PACK_U8(3u, 0u, 2u, 4u),    RDNA4DM_SYMCLK_1080P_10K, RDNA4DM_PACK_U8(4u, 0u, 0x0Cu, 0u), 0u } },
    { "digd-setup-dvi",       { RDNA4DM_HDR_DIGENC, RDNA4DM_PACK_U8(3u, 0x0Fu, 2u, 4u), RDNA4DM_SYMCLK_1080P_10K, 0u, 0u } },
    { "pclk-otg2-1440-on",    { RDNA4DM_HDR_PCLK,   RDNA4DM_PCLK_1440P_100HZ, RDNA4DM_PACK_U8(0x17u, 0x20u, 2u, 0u), 2u, 0u } },
    { "phyd-enable-dvi-1440", { RDNA4DM_HDR_XMIT,   RDNA4DM_PACK_U8(3u, 1u, 2u, 4u),    RDNA4DM_SYMCLK_1440P_10K, RDNA4DM_PACK_U8(4u, 0u, 0x0Cu, 0u), 0u } },
    { "digd-setup-dvi-1440",  { RDNA4DM_HDR_DIGENC, RDNA4DM_PACK_U8(3u, 0x0Fu, 2u, 4u), RDNA4DM_SYMCLK_1440P_10K, 0u, 0u } },
};

static const uint32_t rdna4dm_block_1a6[RDNA4DM_MODE_DWORDS] = {
    (1080u << 16) | 1920u,
    (2u << 16) | 1920u,
    (0x41a6u << 16) | 1u,
    RDNA4DM_PACK_U8(8u, 16u, 8u, 8u),
    8u,
    (RDNA4DM_SYMCLK_1080P_10K << 16) | 0x7fu,
    0u,
    0u,
};

static const uint32_t rdna4dm_block_1d4[RDNA4DM_MODE_DWORDS] = {
    (1440u << 16) | 2560u,
    (2u << 16) | 2560u,
    (0x41d4u << 16) | 1u,
    RDNA4DM_PACK_U8(8u, 16u, 8u, 8u),
    8u,
    0xe2u,
    0u,
    0u,
};

static inline uint32_t rdna4dm_latch_value(int hasArg, uint32_t argVal) {
    return (hasArg && argVal == 1u) ? RDNA4DM_LATCH_ON : RDNA4DM_LATCH_OFF;
}

static inline int rdna4dm_latch_is_on(uint32_t state) {
    return state == RDNA4DM_LATCH_ON;
}

static inline int rdna4dm_hdr_ok(uint32_t hdrWord) {
    switch (hdrWord) {
        case RDNA4DM_HDR_DETECT:
        case RDNA4DM_HDR_BEGIN:
        case RDNA4DM_HDR_SETMODE:
        case RDNA4DM_HDR_ENABLE:
        case RDNA4DM_HDR_DISABLE:
            return 1;
        default:
            return 0;
    }
}

static inline int rdna4dm_ctx3_ok(uint32_t ctxOff) {
    return (ctxOff == RDNA4DM_CTX_DFP2) || (ctxOff == RDNA4DM_CTX_DFP3) || (ctxOff == RDNA4DM_CTX_DFP4);
}

static inline int rdna4dm_ctx_ok(uint32_t ctxOff) {
    return (ctxOff == RDNA4DM_CTX_DFP3) || (ctxOff == RDNA4DM_CTX_DFP4);
}

static inline uint32_t rdna4dm_slot_check(uint32_t hdrWord, uint32_t d1, uint32_t d2) {
    if (!rdna4dm_hdr_ok(hdrWord)) {
        return RDNA4DR_HDR_REFUSED;
    }
    const uint32_t subType = (hdrWord >> 8) & 0xFFu;
    switch (subType) {
        case 0x05u:
            return (d1 == RDNA4DM_MODE_BLOCK && rdna4dm_ctx3_ok(d2)) ? 0u : (uint32_t)RDNA4DR_PAYLOAD_REFUSED;
        case 0x06u:
            return (d1 == 0u && (d2 == RDNA4DM_D2_BEGIN || d2 == 0u)) ? 0u : (uint32_t)RDNA4DR_PAYLOAD_REFUSED;
        case 0x07u:
        case 0x0au:
            return (rdna4dm_ctx3_ok(d1) && d2 == 0u) ? 0u : (uint32_t)RDNA4DR_PAYLOAD_REFUSED;
        case 0x08u:
            return (rdna4dm_ctx_ok(d1) && d2 == 0u) ? 0u : (uint32_t)RDNA4DR_PAYLOAD_REFUSED;
        default:
            return RDNA4DR_HDR_REFUSED;
    }
}

static inline void rdna4dm_build_slot(uint32_t slotOut[RDNA4DM_SLOT_DWORDS], uint32_t hdrWord, uint32_t d1, uint32_t d2) {
    for (unsigned idx = 0u; idx < RDNA4DM_SLOT_DWORDS; ++idx) {
        slotOut[idx] = 0u;
    }
    slotOut[0] = hdrWord;
    slotOut[1] = d1;
    slotOut[2] = d2;
}

static inline uint32_t rdna4dm_spec(uint32_t kind, uint32_t ctxOff, uint32_t *hdrOut, uint32_t *d1Out, uint32_t *d2Out) {
    switch (kind) {
        case RDNA4DM_K_DETECT:
            *hdrOut = RDNA4DM_HDR_DETECT;
            *d1Out = ctxOff;
            *d2Out = 0u;
            return 0u;
        case RDNA4DM_K_BEGIN:
            *hdrOut = RDNA4DM_HDR_BEGIN;
            *d1Out = 0u;
            *d2Out = RDNA4DM_D2_BEGIN;
            return 0u;
        case RDNA4DM_K_END:
            *hdrOut = RDNA4DM_HDR_BEGIN;
            *d1Out = 0u;
            *d2Out = 0u;
            return 0u;
        case RDNA4DM_K_SETMODE:
            *hdrOut = RDNA4DM_HDR_SETMODE;
            *d1Out = RDNA4DM_MODE_BLOCK;
            *d2Out = ctxOff;
            return 0u;
        case RDNA4DM_K_ENABLE:
            *hdrOut = RDNA4DM_HDR_ENABLE;
            *d1Out = ctxOff;
            *d2Out = 0u;
            return 0u;
        case RDNA4DM_K_DISABLE:
            *hdrOut = RDNA4DM_HDR_DISABLE;
            *d1Out = ctxOff;
            *d2Out = 0u;
            return 0u;
        default:
            *hdrOut = 0u;
            *d1Out = 0u;
            *d2Out = 0u;
            return RDNA4DR_BAD_ARG;
    }
}

static inline int rdna4dm_send_encodable(uint32_t d1, uint32_t d2) {
    return (d1 <= 0xFFFFu) && (d2 <= 0xFFFFu);
}

static inline uint64_t rdna4dm_send_arg(uint32_t hdrWord, uint32_t d1, uint32_t d2) {
    return (uint64_t)hdrWord | ((uint64_t)(d1 & 0xFFFFu) << 32) | ((uint64_t)(d2 & 0xFFFFu) << 48);
}

static inline void rdna4dm_send_unarg(uint64_t packed, uint32_t *hdrOut, uint32_t *d1Out, uint32_t *d2Out) {
    *hdrOut = (uint32_t)(packed & 0xFFFFFFFFULL);
    *d1Out = (uint32_t)((packed >> 32) & 0xFFFFu);
    *d2Out = (uint32_t)((packed >> 48) & 0xFFFFu);
}

static inline uint32_t rdna4dm_precheck(const struct rdna4dm_pre *p) {
    if (!p->enabled || p->soft_reset) return RDNA4DR_DMUB_NOT_READY;
    if (!p->ring_region4 || !p->ring_at_base) {
        return RDNA4DR_RING_NOT_REGION4;
    }
    const int geomBad = (p->size == 0u) || (p->size > RDNA4DM_RING_MAX) ||
                        ((p->size % RDNA4DM_SLOT_BYTES) != 0u) ||
                        ((p->wptr % RDNA4DM_SLOT_BYTES) != 0u) ||
                        ((p->rptr % RDNA4DM_SLOT_BYTES) != 0u) ||
                        (p->wptr >= p->size) || (p->rptr >= p->size);
    if (geomBad) {
        return RDNA4DR_NO_RING;
    }
    if (p->size != RDNA4DM_RING_SIZE) return RDNA4DR_RING_SIZE_REFUSED;
    if (p->wptr != p->rptr) return RDNA4DR_RING_BUSY;
    if (p->wptr + RDNA4DM_SLOT_BYTES >= p->size) return RDNA4DR_RING_WRAP;
    return 0u;
}

static inline uint32_t rdna4dm_idle_gate(const struct rdna4dm_pre *p) {
    return (p->wptr == p->rptr) ? 0u : (uint32_t)RDNA4DR_RING_NOT_IDLE;
}

static inline uint64_t rdna4dm_replay_arg(uint32_t srcSlotOff) {
    return (uint64_t)RDNA4DM_REPLAY_TAG | ((uint64_t)(srcSlotOff & 0xFFFFu) << 32);
}

static inline int rdna4dm_is_replay_arg(uint64_t packed) {
    return (uint32_t)(packed & 0xFFFFFFFFULL) == RDNA4DM_REPLAY_TAG;
}

static inline uint32_t rdna4dm_replay_unarg(uint64_t packed, uint32_t *slotOffOut) {
    *slotOffOut = RDNA4DM_NO_REPLAY;
    if (!rdna4dm_is_replay_arg(packed) || (packed >> 48) != 0ULL) {
        return RDNA4DR_REPLAY_REFUSED;
    }
    const uint32_t candidate = (uint32_t)((packed >> 32) & 0xFFFFu);
    if ((candidate % RDNA4DM_SLOT_BYTES) != 0u || candidate >= RDNA4DM_RING_SIZE) {
        return RDNA4DR_REPLAY_REFUSED;
    }
    *slotOffOut = candidate;
    return 0u;
}

static inline const struct rdna4dm_tpl *rdna4dm_tpl_get(uint32_t tplId) {
    if (tplId < 1u || tplId > RDNA4DM_TPL_COUNT) {
        return (const struct rdna4dm_tpl *)0;
    }
    return &rdna4dm_tpls[tplId - 1u];
}

static inline int rdna4dm_tpl_held_refuses(uint32_t tplId) {
    return (tplId >= RDNA4DM_TPL_PCLK_OTG2_ON) && (tplId <= RDNA4DM_TPL_DIGD_SETUP_DVI_1440);
}

static inline int rdna4dm_tpl_mona_held_refuses(uint32_t tplId) {
    return (tplId >= RDNA4DM_TPL_PCLK_OTG1_ON) && (tplId <= RDNA4DM_TPL_DIGC_SETUP_DVI);
}

static inline int rdna4dm_slot_targets_ctx(uint32_t hdrWord, uint32_t d1, uint32_t d2, uint32_t targetCtx) {
    if (rdna4dm_slot_check(hdrWord, d1, d2) != 0u) {
        return 0;
    }
    const uint32_t subType = (hdrWord >> 8) & 0xFFu;
    if (subType == 0x05u) {
        return d2 == targetCtx;
    }
    if (subType == 0x07u || subType == 0x08u || subType == 0x0au) {
        return d1 == targetCtx;
    }
    return 0;
}

static inline int rdna4dm_slot_held_refuses(uint32_t hdrWord, uint32_t d1, uint32_t d2) {
    return rdna4dm_slot_targets_ctx(hdrWord, d1, d2, RDNA4DM_CTX_DFP4);
}

static inline int rdna4dm_slot_mona_held_refuses(uint32_t hdrWord, uint32_t d1, uint32_t d2) {
    return rdna4dm_slot_targets_ctx(hdrWord, d1, d2, RDNA4DM_CTX_DFP3);
}

static inline int rdna4dm_hdr_is_vbios_new(uint32_t hdrWord) {
    return (hdrWord == RDNA4DM_HDR_PCLK) || (hdrWord == RDNA4DM_HDR_XMIT) || (hdrWord == RDNA4DM_HDR_DIGENC);
}

static inline void rdna4dm_tpl_slot(uint32_t slotOut[RDNA4DM_SLOT_DWORDS], const struct rdna4dm_tpl *tpl) {
    for (unsigned idx = 0u; idx < RDNA4DM_SLOT_DWORDS; ++idx) {
        slotOut[idx] = (idx < 5u) ? tpl->dw[idx] : 0u;
    }
}

static inline uint32_t rdna4dm_tpl_slot_check(const uint32_t candidate[RDNA4DM_SLOT_DWORDS]) {
    for (unsigned idx = 0u; idx < RDNA4DM_TPL_COUNT; ++idx) {
        int matched = 1;
        for (unsigned w = 0u; w < RDNA4DM_SLOT_DWORDS; ++w) {
            const uint32_t expect = (w < 5u) ? rdna4dm_tpls[idx].dw[w] : 0u;
            if (candidate[w] != expect) {
                matched = 0;
                break;
            }
        }
        if (matched) {
            return 0u;
        }
    }
    return (uint32_t)RDNA4DR_PAYLOAD_REFUSED;
}

static inline uint32_t rdna4dm_poll_max_for(uint32_t hdrWord) {
    return rdna4dm_hdr_is_vbios_new(hdrWord) ? RDNA4DM_POLL_MAX_VBIOS : RDNA4DM_POLL_MAX;
}

static inline uint64_t rdna4dm_tpl_arg(uint32_t tplId) {
    return (uint64_t)RDNA4DM_TPL_TAG | ((uint64_t)(tplId & 0xFFu) << 32);
}

static inline int rdna4dm_is_tpl_arg(uint64_t packed) {
    return (uint32_t)(packed & 0xFFFFFFFFULL) == RDNA4DM_TPL_TAG;
}

static inline uint32_t rdna4dm_tpl_unarg(uint64_t packed, uint32_t *tplIdOut) {
    *tplIdOut = RDNA4DM_TPL_NONE;
    if (!rdna4dm_is_tpl_arg(packed) || (packed >> 40) != 0ULL) {
        return RDNA4DR_PAYLOAD_REFUSED;
    }
    const uint32_t candidate = (uint32_t)((packed >> 32) & 0xFFu);
    if (!rdna4dm_tpl_get(candidate)) {
        return RDNA4DR_PAYLOAD_REFUSED;
    }
    *tplIdOut = candidate;
    return 0u;
}

static inline int rdna4dm_mode_op_ok(uint64_t opCode) {
    return (opCode == RDNA4DM_MODE_SAVE) || (opCode == RDNA4DM_MODE_RESTORE) ||
           (opCode == RDNA4DM_VBE_1080P) || (opCode == RDNA4DM_VBE_DP);
}

static inline uint32_t rdna4dm_mode_gate(uint64_t opCode, const struct rdna4dm_mode_state *state) {
    if (!rdna4dm_mode_op_ok(opCode)) {
        return RDNA4DR_MODE_REFUSED;
    }
    if (opCode == RDNA4DM_MODE_SAVE) {
        return state->dirty ? (uint32_t)RDNA4DR_SAVE_DIRTY : 0u;
    }
    return state->saved ? 0u : (uint32_t)RDNA4DR_NO_SAVE;
}

static inline void rdna4dm_mode_words(uint64_t opCode,
                                      const struct rdna4dm_mode_state *state,
                                      uint32_t wordsOut[RDNA4DM_MODE_DWORDS]) {
    const uint32_t *src = state->buf;
    if (opCode == RDNA4DM_VBE_1080P) {
        src = rdna4dm_block_1a6;
    } else if (opCode == RDNA4DM_VBE_DP) {
        src = rdna4dm_block_1d4;
    }
    for (unsigned idx = 0u; idx < RDNA4DM_MODE_DWORDS; ++idx) {
        wordsOut[idx] = src[idx];
    }
}

static inline uint64_t rdna4dm_ctx_arg(uint32_t ctxOff, uint32_t valWord) {
    return (uint64_t)(ctxOff & 0xFFFFu) | ((uint64_t)valWord << 32);
}

static inline uint32_t rdna4dm_ctx_gate(uint64_t packed) {
    const uint32_t ctxOff = (uint32_t)(packed & 0xFFFFu);
    if ((packed & 0xFFFF0000ULL) != 0ULL || !rdna4dm_ctx_ok(ctxOff)) {
        return (uint32_t)RDNA4DR_CTX_REFUSED;
    }
    return 0u;
}

static inline void rdna4dm_send_pack(uint64_t *reply, const struct rdna4dm_send_out *res) {
    for (unsigned idx = 0u; idx < 13u; ++idx) {
        reply[idx] = 0ULL;
    }
    reply[0] = (uint64_t)(res->status & 0xFFu) |
               ((uint64_t)(res->sent & 1u) << 8) |
               ((uint64_t)(res->vars & 1u) << 9) |
               ((uint64_t)res->polls << 32);
    reply[1] = (uint64_t)res->old_wptr | ((uint64_t)res->new_wptr << 32);
    reply[2] = (uint64_t)res->rptr_end | ((uint64_t)res->elapsed_us << 32);
    reply[3] = (uint64_t)res->frames0 | ((uint64_t)res->frames1 << 32);
    reply[4] = res->base;
    reply[5] = (uint64_t)res->hdr | ((uint64_t)res->d1 << 32);
    reply[6] = (uint64_t)res->d2 | ((uint64_t)res->rptr_start << 32);
}

static inline void rdna4dm_send_unpack(const uint64_t *reply, struct rdna4dm_send_out *resOut) {
    resOut->status = (uint32_t)(reply[0] & 0xFFu);
    resOut->sent = (uint32_t)((reply[0] >> 8) & 1u);
    resOut->vars = (uint32_t)((reply[0] >> 9) & 1u);
    resOut->polls = (uint32_t)(reply[0] >> 32);
    resOut->old_wptr = (uint32_t)reply[1];
    resOut->new_wptr = (uint32_t)(reply[1] >> 32);
    resOut->rptr_end = (uint32_t)reply[2];
    resOut->elapsed_us = (uint32_t)(reply[2] >> 32);
    resOut->frames0 = (uint32_t)reply[3];
    resOut->frames1 = (uint32_t)(reply[3] >> 32);
    resOut->base = reply[4];
    resOut->hdr = (uint32_t)reply[5];
    resOut->d1 = (uint32_t)(reply[5] >> 32);
    resOut->d2 = (uint32_t)reply[6];
    resOut->rptr_start = (uint32_t)(reply[6] >> 32);
}

static inline void rdna4dm_dwords_pack(uint64_t *reply, unsigned baseSlot, const uint32_t *words, unsigned count) {
    for (unsigned idx = 0u; idx < count; ++idx) {
        const unsigned shift = (idx & 1u) * 32u;
        reply[baseSlot + (idx >> 1)] |= (uint64_t)words[idx] << shift;
    }
}

static inline void rdna4dm_dwords_unpack(const uint64_t *reply, unsigned baseSlot, uint32_t *wordsOut, unsigned count) {
    for (unsigned idx = 0u; idx < count; ++idx) {
        const unsigned shift = (idx & 1u) * 32u;
        wordsOut[idx] = (uint32_t)(reply[baseSlot + (idx >> 1)] >> shift);
    }
}

#ifdef __cplusplus
}
#endif

#endif // GARNET_DCN_DMUBCMD_H
