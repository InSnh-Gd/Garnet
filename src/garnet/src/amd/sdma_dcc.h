/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/* Pure helpers for RDNA 4 SDMA0_DCC_CNTL no-PTE compression bit control. */

#ifndef RDNA4_SDMA_DCC_H
#define RDNA4_SDMA_DCC_H

#include <stdint.h>

/* GC v12.0.0/12.0.1 BASE_IDX 0 dword offsets for SDMA0/1_DCC_CNTL. */
#define RDNA4_SDMA0_DCC_CNTL_OFF        0x0034u
#define RDNA4_SDMA1_DCC_CNTL_OFF        0x0634u

/* SDMA0_DCC_CNTL bitmasks:
 *   bit 0      : DCC_FORCE_BYPASS
 *   bits 1+4*s : NOPTE_RD_OVERRIDE_s (s = 0..3)
 *   bits 2+4*s : NOPTE_RD_COMP_EN_s  (s = 0..3)
 *   bits 3+4*s : NOPTE_WR_OVERRIDE_s (s = 0..3)
 *   bits 4+4*s : NOPTE_WR_COMP_EN_s  (s = 0..3)
 */
#define RDNA4_DCC_FORCE_BYPASS_MASK     0x00000001u
#define RDNA4_DCC_NOPTE_OVERRIDE_MASK   0x0000AAAAu
#define RDNA4_DCC_NOPTE_COMP_EN_MASK    0x00015554u
#define RDNA4_DCC_DEFINED_MASK          0x0001FFFFu

enum {
    kRDNA4DccOpRead    = 0u,
    kRDNA4DccOpSet     = 1u,
    kRDNA4DccOpRestore = 2u,
    kRDNA4DccOpRefused = 3u,
};

enum {
    kRDNA4DccStOk        = 0u,
    kRDNA4DccStBadArg    = 1u,
    kRDNA4DccStNoContext = 2u,
    kRDNA4DccStNoGc      = 3u,
    kRDNA4DccStMismatch  = 4u,
};

static inline uint32_t rdna4_sdma_dcc_cleared(uint32_t regVal) {
    return regVal & ~RDNA4_DCC_NOPTE_COMP_EN_MASK;
}

static inline uint32_t rdna4_sdma_dcc_force_bypass(uint32_t regVal) {
    return regVal & RDNA4_DCC_FORCE_BYPASS_MASK;
}

static inline uint32_t rdna4_sdma_dcc_rd_override(uint32_t regVal, uint32_t setIdx) {
    if (setIdx >= 4u) return 0u;
    return (regVal >> (1u + setIdx * 4u)) & 1u;
}

static inline uint32_t rdna4_sdma_dcc_rd_comp(uint32_t regVal, uint32_t setIdx) {
    if (setIdx >= 4u) return 0u;
    return (regVal >> (2u + setIdx * 4u)) & 1u;
}

static inline uint32_t rdna4_sdma_dcc_wr_override(uint32_t regVal, uint32_t setIdx) {
    if (setIdx >= 4u) return 0u;
    return (regVal >> (3u + setIdx * 4u)) & 1u;
}

static inline uint32_t rdna4_sdma_dcc_wr_comp(uint32_t regVal, uint32_t setIdx) {
    if (setIdx >= 4u) return 0u;
    return (regVal >> (4u + setIdx * 4u)) & 1u;
}

static inline uint32_t rdna4_sdma_dcc_op(uint64_t arg, int captured) {
    if (arg == 0ull) return kRDNA4DccOpRead;
    if (arg == 1ull) return kRDNA4DccOpSet;
    if (arg == 2ull) return captured ? kRDNA4DccOpRestore : kRDNA4DccOpRefused;
    return kRDNA4DccOpRefused;
}

static inline uint32_t rdna4_sdma_dcc_default_on(uint32_t bootArgPresent, uint32_t bootArgValue) {
    if (bootArgPresent && bootArgValue == 0u) return 0u;
    return 1u;
}

static inline uint32_t rdna4_sdma_dcc_all_applied(uint32_t sdma0Ok, uint32_t hasSdma1, uint32_t sdma1Ok) {
    return (sdma0Ok != 0u && (!hasSdma1 || sdma1Ok != 0u)) ? 1u : 0u;
}

#endif /* RDNA4_SDMA_DCC_H */
