/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_mes_ring.h: MES 12.1 Doorbell scheduler + UMQ / KCQ / GFX ring engine,
 * 64-bit timeline fence writeback, and programmable hang injection with
 * isolated single-queue reset verification.
 */
#ifndef GARNET_RDNA4_MES_RING_H
#define GARNET_RDNA4_MES_RING_H

#include "rdna4_emu_types.h"
#include "rdna4_gmc_iommu.h"
#include "rdna4_psp_smu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- MES 12.1 Registers (aligned with src/garnet/src/amd/amdgpu_mes.h) ---- */
/* Relative to RDNA4_GC_SEG1_BASE (0xE000) */
#define RDNA4_GC1_GRBM_GFX_CNTL         0x0900u
#define RDNA4_GC1_CP_MES_CNTL           0x2807u
#define RDNA4_GC1_CP_MES_INSTR_PNTR     0x2813u
#define RDNA4_GC1_CP_MES_DOORBELL_CTL1  0x283Cu
#define RDNA4_GC1_CP_MES_GP3_LO         0x2849u

/* MES Scheduler Opcodes */
#define RDNA4_MES_OP_SET_HW_RSRC        0u
#define RDNA4_MES_OP_SET_SCHED_CONFIG   1u
#define RDNA4_MES_OP_ADD_QUEUE          2u
#define RDNA4_MES_OP_REMOVE_QUEUE       3u
#define RDNA4_MES_OP_RESET              8u
#define RDNA4_MES_OP_QUERY_STATUS       11u
#define RDNA4_MES_OP_SET_HW_RSRC_1      19u

/* PM4 Type-3 Opcodes supported on UMQ / KCQ / GFX rings */
#define RDNA4_PM4_TYPE3(op, count_m1)   (0xC0000000u | (((uint32_t)(count_m1) & 0x3FFFu) << 16) | (((uint32_t)(op) & 0xFFu) << 8))
#define RDNA4_PM4_OP_NOP                0x10u
#define RDNA4_PM4_OP_WRITE_DATA         0x37u
#define RDNA4_PM4_OP_RELEASE_MEM        0x49u
#define RDNA4_PM4_OP_INJECT_HANG        0xFEu

#define RDNA4_MES_MAX_QUEUES            16u

typedef enum rdna4_queue_kind {
    RDNA4_Q_GFX = 0,
    RDNA4_Q_KCQ = 1,
    RDNA4_Q_UMQ = 2,
    RDNA4_Q_SDMA = 3,
} rdna4_queue_kind_t;

typedef struct rdna4_ring_queue {
    bool               active;
    bool               hung;
    rdna4_queue_kind_t kind;
    uint32_t           queue_id;
    uint32_t           vmid;
    uint32_t           doorbell_offset; /* Byte offset in BAR2 */
    uint64_t           ring_gpu_va;     /* GPU VA or MC addr in queue's VMID */
    uint32_t           ring_size_dwords;/* Power-of-two dwords */
    uint32_t           rptr;            /* Dword index */
    uint32_t           wptr;            /* Dword index */
    uint64_t           last_fence_addr;
    uint64_t           last_fence_value;
    uint32_t           packets_executed;
    uint32_t           doorbell_hits;
    uint32_t           reset_count;
} rdna4_ring_queue_t;

typedef struct rdna4_mes_ring_ctx {
    rdna4_gmc_iommu_ctx_t *gmc;
    rdna4_psp_smu_ctx_t   *psp_smu;
    rdna4_trap_log_t      *traps;

    uint32_t               cp_mes_cntl;
    uint32_t               cp_mes_instr_pntr;
    uint32_t               cp_mes_gp3_lo;
    uint32_t               grbm_gfx_cntl;
    bool                   hw_rsrc_configured;
    bool                   hw_rsrc1_configured;

    /* MES scheduler ring */
    uint32_t               mes_doorbell_off;
    uint64_t               mes_ring_va;
    uint32_t               mes_ring_size_dwords;
    uint32_t               mes_rptr;
    uint32_t               mes_wptr;
    uint32_t               mes_cmds_processed;

    /* User & kernel queues (UMQ / KCQ / GFX / SDMA) */
    rdna4_ring_queue_t     queues[RDNA4_MES_MAX_QUEUES];
} rdna4_mes_ring_ctx_t;

void rdna4_mes_ring_init(rdna4_mes_ring_ctx_t *ctx,
                         rdna4_gmc_iommu_ctx_t *gmc,
                         rdna4_psp_smu_ctx_t *psp_smu,
                         rdna4_trap_log_t *traps);
void rdna4_mes_ring_reset(rdna4_mes_ring_ctx_t *ctx);

/* Configure MES scheduler ring (doorbell byte offset + VMID 0 ring VA) */
bool rdna4_mes_configure_sched_ring(rdna4_mes_ring_ctx_t *ctx,
                                    uint32_t doorbell_off,
                                    uint64_t ring_mc_addr,
                                    uint32_t ring_size_dwords);

/* Direct queue registration (also invoked by MES_OP_ADD_QUEUE) */
bool rdna4_mes_add_queue(rdna4_mes_ring_ctx_t *ctx,
                         uint32_t queue_id,
                         rdna4_queue_kind_t kind,
                         uint32_t vmid,
                         uint32_t doorbell_off,
                         uint64_t ring_gpu_va,
                         uint32_t ring_size_dwords);
bool rdna4_mes_remove_queue(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id);

/* Hang injection & isolated single-queue reset */
bool rdna4_mes_inject_queue_hang(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id, bool hung);
bool rdna4_mes_reset_queue(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id);

/* BAR2 Doorbell write handler (triggers MES or bound UMQ/KCQ/GFX queue) */
bool rdna4_mes_ring_doorbell(rdna4_mes_ring_ctx_t *ctx, uint64_t bar2_byte_off, uint64_t val);

/* GC/MES MMIO register dispatch */
bool rdna4_mes_mmio_read(rdna4_mes_ring_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val);
bool rdna4_mes_mmio_write(rdna4_mes_ring_ctx_t *ctx, uint32_t reg_dw, uint32_t val);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_RDNA4_MES_RING_H */
