/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_mes_ring.c: MES 12.1 Doorbell scheduler, UMQ/KCQ/GFX PM4 execution,
 * 64-bit timeline fence writeback, hang injection, and isolated queue reset.
 */
#include "rdna4_mes_ring.h"

#include <string.h>

static inline uint32_t rd_le32(const uint8_t *p, size_t off) {
    return (uint32_t)p[off] |
           ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) |
           ((uint32_t)p[off + 3u] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p, size_t off) {
    return (uint64_t)rd_le32(p, off) | ((uint64_t)rd_le32(p, off + 4u) << 32);
}

static inline void wr_le64(uint8_t *p, uint64_t v) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        p[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
    }
}

void rdna4_mes_ring_init(rdna4_mes_ring_ctx_t *ctx,
                         rdna4_gmc_iommu_ctx_t *gmc,
                         rdna4_psp_smu_ctx_t *psp_smu,
                         rdna4_trap_log_t *traps) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->gmc = gmc;
    ctx->psp_smu = psp_smu;
    ctx->traps = traps;
    rdna4_mes_ring_reset(ctx);
}

void rdna4_mes_ring_reset(rdna4_mes_ring_ctx_t *ctx) {
    if (!ctx) return;
    ctx->cp_mes_cntl = 0u;
    ctx->cp_mes_instr_pntr = 0x00001200u; /* MES running PC (> 1) */
    ctx->cp_mes_gp3_lo = 0x0000008Fu;     /* Sched version >= 0x8b */
    ctx->grbm_gfx_cntl = 0u;
    ctx->hw_rsrc_configured = false;
    ctx->hw_rsrc1_configured = false;
    ctx->mes_doorbell_off = 0u;
    ctx->mes_ring_va = 0u;
    ctx->mes_ring_size_dwords = 0u;
    ctx->mes_rptr = 0u;
    ctx->mes_wptr = 0u;
    ctx->mes_cmds_processed = 0u;
    memset(ctx->queues, 0, sizeof(ctx->queues));
}

bool rdna4_mes_configure_sched_ring(rdna4_mes_ring_ctx_t *ctx,
                                    uint32_t doorbell_off,
                                    uint64_t ring_mc_addr,
                                    uint32_t ring_size_dwords) {
    if (!ctx || ring_size_dwords < 64u || (ring_size_dwords & (ring_size_dwords - 1u)) != 0u) {
        return false;
    }
    ctx->mes_doorbell_off = doorbell_off;
    ctx->mes_ring_va = ring_mc_addr;
    ctx->mes_ring_size_dwords = ring_size_dwords;
    ctx->mes_rptr = 0u;
    ctx->mes_wptr = 0u;
    ctx->cp_mes_cntl |= (1u << 26); /* MES_PIPE0_ACTIVE */
    return true;
}

static rdna4_ring_queue_t *find_queue_by_id(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id) {
    for (uint32_t i = 0u; i < RDNA4_MES_MAX_QUEUES; ++i) {
        if (ctx->queues[i].active && ctx->queues[i].queue_id == queue_id) {
            return &ctx->queues[i];
        }
    }
    return NULL;
}

bool rdna4_mes_add_queue(rdna4_mes_ring_ctx_t *ctx,
                         uint32_t queue_id,
                         rdna4_queue_kind_t kind,
                         uint32_t vmid,
                         uint32_t doorbell_off,
                         uint64_t ring_gpu_va,
                         uint32_t ring_size_dwords) {
    if (!ctx || vmid >= RDNA4_VM_NUM_VMIDS || ring_size_dwords < 16u ||
        (ring_size_dwords & (ring_size_dwords - 1u)) != 0u) {
        return false;
    }
    if (find_queue_by_id(ctx, queue_id) != NULL) {
        return false;
    }
    for (uint32_t i = 0u; i < RDNA4_MES_MAX_QUEUES; ++i) {
        if (!ctx->queues[i].active) {
            rdna4_ring_queue_t *q = &ctx->queues[i];
            memset(q, 0, sizeof(*q));
            q->active = true;
            q->hung = false;
            q->kind = kind;
            q->queue_id = queue_id;
            q->vmid = vmid;
            q->doorbell_offset = doorbell_off;
            q->ring_gpu_va = ring_gpu_va;
            q->ring_size_dwords = ring_size_dwords;
            return true;
        }
    }
    return false;
}

bool rdna4_mes_remove_queue(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id) {
    rdna4_ring_queue_t *q = find_queue_by_id(ctx, queue_id);
    if (!q) return false;
    q->active = false;
    q->hung = false;
    return true;
}

bool rdna4_mes_inject_queue_hang(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id, bool hung) {
    rdna4_ring_queue_t *q = find_queue_by_id(ctx, queue_id);
    if (!q) return false;
    q->hung = hung;
    return true;
}

bool rdna4_mes_reset_queue(rdna4_mes_ring_ctx_t *ctx, uint32_t queue_id) {
    rdna4_ring_queue_t *q = find_queue_by_id(ctx, queue_id);
    if (!q) return false;
    /* Isolated single-queue reset: only clears this queue's hang and advances rptr to wptr.
     * Healthy peer queues are untouched and keep advancing monotonically. */
    q->hung = false;
    q->rptr = q->wptr;
    q->reset_count++;
    return true;
}

static void write_fence64(rdna4_mes_ring_ctx_t *ctx, uint32_t vmid,
                          uint64_t addr, uint64_t val, const char *origin) {
    if (!ctx->gmc || addr == 0u) return;
    uint8_t raw[8];
    wr_le64(raw, val);
    (void)rdna4_gmc_vm_write(ctx->gmc, vmid, addr, raw, sizeof(raw), origin);
    if (ctx->gmc->iommu.host_ops.raise_irq) {
        ctx->gmc->iommu.host_ops.raise_irq(ctx->gmc->iommu.host_ops.ctx, 0u, 0u, RDNA4_IRQ_SRC_MES_FENCE);
    }
}

/* Process 64-dword MES Scheduler API packets (aligned with amdgpu_mes.h) */
static void process_mes_sched_ring(rdna4_mes_ring_ctx_t *ctx) {
    if (!ctx->gmc || ctx->mes_ring_size_dwords < 64u) return;
    const uint32_t mask = ctx->mes_ring_size_dwords - 1u;
    uint32_t safety = 0u;

    while (((ctx->mes_wptr - ctx->mes_rptr) & mask) >= 64u && safety < 32u) {
        safety++;
        uint8_t pkt[256];
        const uint32_t off_dw = ctx->mes_rptr & mask;
        if (off_dw + 64u <= ctx->mes_ring_size_dwords) {
            if (!rdna4_gmc_vm_read(ctx->gmc, 0u, ctx->mes_ring_va + (uint64_t)off_dw * 4u,
                                   pkt, sizeof(pkt), "mes/sched")) {
                break;
            }
        } else {
            const uint32_t first = ctx->mes_ring_size_dwords - off_dw;
            if (!rdna4_gmc_vm_read(ctx->gmc, 0u, ctx->mes_ring_va + (uint64_t)off_dw * 4u,
                                   pkt, first * 4u, "mes/sched") ||
                !rdna4_gmc_vm_read(ctx->gmc, 0u, ctx->mes_ring_va,
                                   pkt + first * 4u, (64u - first) * 4u, "mes/sched")) {
                break;
            }
        }

        const uint32_t hdr = rd_le32(pkt, 0u);
        const uint32_t opcode = (hdr >> 4) & 0xFFu;
        uint64_t fence_addr = 0u;
        uint64_t fence_val = 0u;

        switch (opcode) {
            case RDNA4_MES_OP_SET_HW_RSRC:
                ctx->hw_rsrc_configured = true;
                fence_addr = rd_le64(pkt, 200u);
                fence_val  = rd_le64(pkt, 208u);
                break;
            case RDNA4_MES_OP_SET_HW_RSRC_1:
                ctx->hw_rsrc1_configured = true;
                fence_addr = rd_le64(pkt, 8u);
                fence_val  = rd_le64(pkt, 16u);
                break;
            case RDNA4_MES_OP_QUERY_STATUS:
                fence_addr = rd_le64(pkt, 8u);
                fence_val  = rd_le64(pkt, 16u);
                break;
            case RDNA4_MES_OP_RESET: {
                /* Compact reset payload: queue_id at offset 4, api_status at offset 8 */
                const uint32_t target_qid = rd_le32(pkt, 4u);
                (void)rdna4_mes_reset_queue(ctx, target_qid);
                fence_addr = rd_le64(pkt, 8u);
                fence_val  = rd_le64(pkt, 16u);
                break;
            }
            case RDNA4_MES_OP_ADD_QUEUE: {
                /* AddQueue fields: queue_id @4, kind @8, vmid @12, db_off @16, ring_va @24, size_dw @32, api_status @40 */
                const uint32_t qid = rd_le32(pkt, 4u);
                const rdna4_queue_kind_t kind = (rdna4_queue_kind_t)rd_le32(pkt, 8u);
                const uint32_t vmid = rd_le32(pkt, 12u);
                const uint32_t db_off = rd_le32(pkt, 16u);
                const uint64_t rva = rd_le64(pkt, 24u);
                const uint32_t rdw = rd_le32(pkt, 32u);
                (void)rdna4_mes_add_queue(ctx, qid, kind, vmid, db_off, rva, rdw);
                fence_addr = rd_le64(pkt, 40u);
                fence_val  = rd_le64(pkt, 48u);
                break;
            }
            case RDNA4_MES_OP_REMOVE_QUEUE: {
                const uint32_t qid = rd_le32(pkt, 4u);
                (void)rdna4_mes_remove_queue(ctx, qid);
                fence_addr = rd_le64(pkt, 8u);
                fence_val  = rd_le64(pkt, 16u);
                break;
            }
            default:
                fence_addr = rd_le64(pkt, 8u);
                fence_val  = rd_le64(pkt, 16u);
                break;
        }

        write_fence64(ctx, 0u, fence_addr, fence_val, "mes/sched-fence");
        ctx->mes_cmds_processed++;
        ctx->mes_rptr = (ctx->mes_rptr + 64u) & mask;
    }
}

static bool ring_read_dw(rdna4_mes_ring_ctx_t *ctx, const rdna4_ring_queue_t *q,
                         uint32_t idx, uint32_t *out_dw) {
    const uint32_t mask = q->ring_size_dwords - 1u;
    const uint64_t addr = q->ring_gpu_va + (uint64_t)(idx & mask) * 4ULL;
    uint8_t raw[4];
    if (!rdna4_gmc_vm_read(ctx->gmc, q->vmid, addr, raw, sizeof(raw), "mes/ring")) {
        return false;
    }
    *out_dw = rd_le32(raw, 0u);
    return true;
}

/* Execute PM4 Type-3 packets on a user/kernel queue (UMQ / KCQ / GFX) */
static void process_ring_queue(rdna4_mes_ring_ctx_t *ctx, rdna4_ring_queue_t *q) {
    if (!ctx->gmc || !q->active) return;
    /* Hung queue freezes completely until isolated queue reset clears q->hung */
    if (q->hung) return;

    const uint32_t mask = q->ring_size_dwords - 1u;
    uint32_t safety = 0u;
    while (q->rptr != q->wptr && safety < 256u) {
        safety++;
        uint32_t hdr = 0u;
        if (!ring_read_dw(ctx, q, q->rptr, &hdr)) {
            q->hung = true;
            return;
        }
        if ((hdr & 0xC0000000u) != 0xC0000000u) {
            /* Skip non-type3 padding dword */
            q->rptr = (q->rptr + 1u) & mask;
            continue;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t body_dws = ((hdr >> 16) & 0x3FFFu) + 1u;
        const uint32_t total_dws = 1u + body_dws;
        const uint32_t avail = (q->wptr - q->rptr) & mask;
        if (avail < total_dws) {
            break;
        }

        if (op == RDNA4_PM4_OP_INJECT_HANG) {
            q->hung = true;
            return;
        } else if (op == RDNA4_PM4_OP_RELEASE_MEM && body_dws >= 5u) {
            /* Payload: [0]=event, [1]=data_sel, [2]=addr_lo, [3]=addr_hi, [4]=val_lo, ([5]=val_hi) */
            uint32_t alo = 0u, ahi = 0u, vlo = 0u, vhi = 0u;
            (void)ring_read_dw(ctx, q, q->rptr + 3u, &alo);
            (void)ring_read_dw(ctx, q, q->rptr + 4u, &ahi);
            (void)ring_read_dw(ctx, q, q->rptr + 5u, &vlo);
            if (body_dws >= 6u) {
                (void)ring_read_dw(ctx, q, q->rptr + 6u, &vhi);
            }
            const uint64_t faddr = (uint64_t)alo | ((uint64_t)ahi << 32);
            const uint64_t fval  = (uint64_t)vlo | ((uint64_t)vhi << 32);
            write_fence64(ctx, q->vmid, faddr, fval, "mes/timeline-fence");
            q->last_fence_addr = faddr;
            q->last_fence_value = fval;
        } else if (op == RDNA4_PM4_OP_WRITE_DATA && body_dws >= 4u) {
            /* Payload: [0]=ctrl, [1]=addr_lo, [2]=addr_hi, [3]=val_lo, ([4]=val_hi) */
            uint32_t alo = 0u, ahi = 0u, vlo = 0u, vhi = 0u;
            (void)ring_read_dw(ctx, q, q->rptr + 2u, &alo);
            (void)ring_read_dw(ctx, q, q->rptr + 3u, &ahi);
            (void)ring_read_dw(ctx, q, q->rptr + 4u, &vlo);
            const uint64_t dst_addr = (uint64_t)alo | ((uint64_t)ahi << 32);
            if (body_dws >= 5u) {
                (void)ring_read_dw(ctx, q, q->rptr + 5u, &vhi);
                const uint64_t val64 = (uint64_t)vlo | ((uint64_t)vhi << 32);
                uint8_t raw8[8];
                wr_le64(raw8, val64);
                (void)rdna4_gmc_vm_write(ctx->gmc, q->vmid, dst_addr, raw8, 8u, "mes/write-data");
            } else {
                uint8_t raw4[4];
                raw4[0] = (uint8_t)(vlo & 0xFFu);
                raw4[1] = (uint8_t)((vlo >> 8) & 0xFFu);
                raw4[2] = (uint8_t)((vlo >> 16) & 0xFFu);
                raw4[3] = (uint8_t)((vlo >> 24) & 0xFFu);
                (void)rdna4_gmc_vm_write(ctx->gmc, q->vmid, dst_addr, raw4, 4u, "mes/write-data");
            }
        }

        q->packets_executed++;
        q->rptr = (q->rptr + total_dws) & mask;
    }
}

bool rdna4_mes_ring_doorbell(rdna4_mes_ring_ctx_t *ctx, uint64_t bar2_byte_off, uint64_t val) {
    if (!ctx) return false;
    if (ctx->mes_ring_size_dwords >= 64u && bar2_byte_off == (uint64_t)ctx->mes_doorbell_off) {
        ctx->mes_wptr = (uint32_t)(val & (ctx->mes_ring_size_dwords - 1u));
        process_mes_sched_ring(ctx);
        return true;
    }
    for (uint32_t i = 0u; i < RDNA4_MES_MAX_QUEUES; ++i) {
        rdna4_ring_queue_t *q = &ctx->queues[i];
        if (q->active && (uint64_t)q->doorbell_offset == bar2_byte_off) {
            q->doorbell_hits++;
            q->wptr = (uint32_t)(val & (q->ring_size_dwords - 1u));
            process_ring_queue(ctx, q);
            return true;
        }
    }
    return false;
}

bool rdna4_mes_mmio_read(rdna4_mes_ring_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val) {
    if (!ctx || !out_val) return false;
    if (reg_dw >= RDNA4_GC_SEG1_BASE && reg_dw < RDNA4_GC_SEG1_BASE + 0x6000u) {
        if (ctx->psp_smu && !rdna4_smu_check_gc_awake(ctx->psp_smu, reg_dw)) {
            *out_val = 0xFFFFFFFFu;
            return true;
        }
        const uint32_t off = reg_dw - RDNA4_GC_SEG1_BASE;
        switch (off) {
            case RDNA4_GC1_GRBM_GFX_CNTL:    *out_val = ctx->grbm_gfx_cntl; return true;
            case RDNA4_GC1_CP_MES_CNTL:      *out_val = ctx->cp_mes_cntl; return true;
            case RDNA4_GC1_CP_MES_INSTR_PNTR:*out_val = ctx->cp_mes_instr_pntr; return true;
            case RDNA4_GC1_CP_MES_GP3_LO:    *out_val = ctx->cp_mes_gp3_lo; return true;
            default:                         *out_val = 0u; return true;
        }
    }
    return false;
}

bool rdna4_mes_mmio_write(rdna4_mes_ring_ctx_t *ctx, uint32_t reg_dw, uint32_t val) {
    if (!ctx) return false;
    if (reg_dw >= RDNA4_GC_SEG1_BASE && reg_dw < RDNA4_GC_SEG1_BASE + 0x6000u) {
        if (ctx->psp_smu && !rdna4_smu_check_gc_awake(ctx->psp_smu, reg_dw)) {
            return true;
        }
        const uint32_t off = reg_dw - RDNA4_GC_SEG1_BASE;
        switch (off) {
            case RDNA4_GC1_GRBM_GFX_CNTL: ctx->grbm_gfx_cntl = val; return true;
            case RDNA4_GC1_CP_MES_CNTL:   ctx->cp_mes_cntl = val; return true;
            default: return true;
        }
    }
    return false;
}
