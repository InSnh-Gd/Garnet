/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_vcn5_hdau.c: VCN 5.0 ring stub + PCI Function 1 GarnetHDAU (1002:ab40)
 * with independent IOMMU domain isolation.
 */
#include "rdna4_vcn5_hdau.h"

#include <string.h>

static inline void wr_le16(uint8_t *p, size_t off, uint16_t v) {
    p[off]     = (uint8_t)(v & 0xFFu);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, size_t off, uint32_t v) {
    wr_le16(p, off, (uint16_t)(v & 0xFFFFu));
    wr_le16(p, off + 2u, (uint16_t)((v >> 16) & 0xFFFFu));
}

static inline uint32_t rd_le32(const uint8_t *p, size_t off) {
    return (uint32_t)p[off] |
           ((uint32_t)p[off + 1u] << 8) |
           ((uint32_t)p[off + 2u] << 16) |
           ((uint32_t)p[off + 3u] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p, size_t off) {
    return (uint64_t)rd_le32(p, off) | ((uint64_t)rd_le32(p, off + 4u) << 32);
}

static void init_hdau_pci_cfg(rdna4_hdau_state_t *h) {
    memset(h->pci_cfg, 0, sizeof(h->pci_cfg));
    wr_le16(h->pci_cfg, 0x00u, RDNA4_PCI_VENDOR_AMD);
    wr_le16(h->pci_cfg, 0x02u, RDNA4_PCI_DEV_HDAU);
    wr_le16(h->pci_cfg, 0x04u, 0x0006u); /* MEM | BusMaster */
    wr_le16(h->pci_cfg, 0x06u, 0x0010u); /* Capabilities List */
    h->pci_cfg[0x08u] = 0x00u;
    h->pci_cfg[0x09u] = 0x00u;
    h->pci_cfg[0x0Au] = 0x03u; /* Audio device */
    h->pci_cfg[0x0Bu] = 0x04u; /* Multimedia controller */
    h->pci_cfg[0x0Eu] = 0x00u; /* Function 1 */
    wr_le32(h->pci_cfg, 0x10u, 0xFC100000u); /* BAR0 16 KiB HDA MMIO */
    h->pci_cfg[0x34u] = RDNA4_HDA_PM_CAP_OFF;
    /* PM Capability */
    h->pci_cfg[RDNA4_HDA_PM_CAP_OFF + 0u] = 0x01u;
    h->pci_cfg[RDNA4_HDA_PM_CAP_OFF + 1u] = 0x00u;
    wr_le16(h->pci_cfg, RDNA4_HDA_PM_CAP_OFF + 2u, 0x0003u);
    wr_le16(h->pci_cfg, RDNA4_HDA_PM_CAP_OFF + 4u, 0x0000u); /* D0 */
}

void rdna4_vcn5_hdau_init(rdna4_vcn5_hdau_ctx_t *ctx,
                          rdna4_gmc_iommu_ctx_t *gmc,
                          rdna4_psp_smu_ctx_t *psp_smu,
                          rdna4_trap_log_t *traps) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->gmc = gmc;
    ctx->psp_smu = psp_smu;
    ctx->traps = traps;
    rdna4_vcn5_hdau_reset(ctx);
}

void rdna4_vcn5_hdau_reset(rdna4_vcn5_hdau_ctx_t *ctx) {
    if (!ctx) return;
    memset(&ctx->vcn, 0, sizeof(ctx->vcn));
    memset(&ctx->hdau, 0, sizeof(ctx->hdau));
    ctx->hdau.iommu_domain_id = RDNA4_IOMMU_DOMAIN_HDAU;
    ctx->hdau.pm_state = 0u;
    ctx->hdau.statests = 0x0001u; /* Codec 0 (AMD RDNA 4 HDMI/DP Audio) present */
    init_hdau_pci_cfg(&ctx->hdau);
}

/* ---- VCN 5.0 Ring Stub ---- */
bool rdna4_vcn5_mmio_read(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val) {
    if (!ctx || !out_val) return false;
    if (reg_dw < RDNA4_VCN0_BASE || reg_dw >= RDNA4_VCN0_BASE + 0x400u) return false;

    const uint32_t off = reg_dw - RDNA4_VCN0_BASE;
    switch (off) {
        case RDNA4_VCN_RB_BASE_LO: *out_val = (uint32_t)(ctx->vcn.rb_base_mc & 0xFFFFFFFFu); return true;
        case RDNA4_VCN_RB_BASE_HI: *out_val = (uint32_t)(ctx->vcn.rb_base_mc >> 32); return true;
        case RDNA4_VCN_RB_SIZE:    *out_val = ctx->vcn.rb_size_dwords; return true;
        case RDNA4_VCN_RB_RPTR:    *out_val = ctx->vcn.rb_rptr; return true;
        case RDNA4_VCN_RB_WPTR:    *out_val = ctx->vcn.rb_wptr; return true;
        case RDNA4_VCN_FENCE_LO:   *out_val = (uint32_t)(ctx->vcn.fence_mc & 0xFFFFFFFFu); return true;
        case RDNA4_VCN_FENCE_HI:   *out_val = (uint32_t)(ctx->vcn.fence_mc >> 32); return true;
        case RDNA4_VCN_FENCE_VAL:  *out_val = ctx->vcn.fence_val; return true;
        case RDNA4_VCN_STATUS:
            *out_val = (ctx->psp_smu && ctx->psp_smu->smu.vcn_powered) ? 0x00000001u : 0x00000000u;
            return true;
        default:
            *out_val = 0u;
            return true;
    }
}

bool rdna4_vcn5_mmio_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t reg_dw, uint32_t val) {
    if (!ctx) return false;
    if (reg_dw < RDNA4_VCN0_BASE || reg_dw >= RDNA4_VCN0_BASE + 0x400u) return false;

    const uint32_t off = reg_dw - RDNA4_VCN0_BASE;
    switch (off) {
        case RDNA4_VCN_RB_BASE_LO:
            ctx->vcn.rb_base_mc = (ctx->vcn.rb_base_mc & 0xFFFFFFFF00000000ULL) | val;
            return true;
        case RDNA4_VCN_RB_BASE_HI:
            ctx->vcn.rb_base_mc = (ctx->vcn.rb_base_mc & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
            return true;
        case RDNA4_VCN_RB_SIZE:
            ctx->vcn.rb_size_dwords = val;
            return true;
        case RDNA4_VCN_FENCE_LO:
            ctx->vcn.fence_mc = (ctx->vcn.fence_mc & 0xFFFFFFFF00000000ULL) | val;
            return true;
        case RDNA4_VCN_FENCE_HI:
            ctx->vcn.fence_mc = (ctx->vcn.fence_mc & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
            return true;
        case RDNA4_VCN_FENCE_VAL:
            ctx->vcn.fence_val = val;
            return true;
        case RDNA4_VCN_RB_WPTR:
            ctx->vcn.rb_wptr = val;
            if (ctx->psp_smu && ctx->psp_smu->smu.vcn_powered && ctx->gmc) {
                /* Execute VCN ring submission and write completion fence */
                ctx->vcn.rb_rptr = ctx->vcn.rb_wptr;
                ctx->vcn.jobs_completed++;
                if (ctx->vcn.fence_mc != 0u) {
                    uint8_t fbuf[4];
                    wr_le32(fbuf, 0u, ctx->vcn.fence_val);
                    (void)rdna4_gmc_vm_write(ctx->gmc, 0u, ctx->vcn.fence_mc, fbuf, 4u, "vcn5/fence");
                }
            }
            return true;
        default:
            return true;
    }
}

/* ---- GarnetHDAU PCI Function 1 (1002:ab40) ---- */
uint32_t rdna4_hdau_pci_cfg_read(const rdna4_vcn5_hdau_ctx_t *ctx, uint32_t offset, uint32_t size) {
    if (!ctx || size == 0u || size > 4u || offset + size > RDNA4_HDA_PCI_CFG_SIZE) {
        return 0xFFFFFFFFu;
    }
    uint32_t v = 0u;
    for (uint32_t i = 0u; i < size; ++i) {
        v |= ((uint32_t)ctx->hdau.pci_cfg[offset + i]) << (i * 8u);
    }
    return v;
}

void rdna4_hdau_pci_cfg_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t offset, uint32_t size, uint32_t val) {
    if (!ctx || size == 0u || size > 4u || offset + size > RDNA4_HDA_PCI_CFG_SIZE) return;
    if (offset < 0x04u) return;
    if (offset == RDNA4_HDA_PM_CAP_OFF + 4u) {
        ctx->hdau.pm_state = (uint8_t)(val & 0x3u);
        wr_le16(ctx->hdau.pci_cfg, RDNA4_HDA_PM_CAP_OFF + 4u, (uint16_t)(val & 0x8103u));
        return;
    }
    for (uint32_t i = 0u; i < size; ++i) {
        ctx->hdau.pci_cfg[offset + i] = (uint8_t)((val >> (i * 8u)) & 0xFFu);
    }
}

uint32_t rdna4_hdau_mmio_read(const rdna4_vcn5_hdau_ctx_t *ctx, uint32_t byte_off, uint32_t size) {
    (void)size;
    if (!ctx) return 0xFFFFFFFFu;
    const rdna4_hdau_state_t *h = &ctx->hdau;
    switch (byte_off) {
        case RDNA4_HDA_REG_GCAP:     return 0x4401u; /* 4 OSS, 4 ISS, 64-bit OK */
        case RDNA4_HDA_REG_GCTL:     return h->gctl;
        case RDNA4_HDA_REG_STATESTS: return h->statests;
        case RDNA4_HDA_REG_INTCTL:   return h->intctl;
        case RDNA4_HDA_REG_INTSTS:   return h->intsts;
        case RDNA4_HDA_REG_CORBLBASE:return (uint32_t)(h->corb_base & 0xFFFFFFFFu);
        case RDNA4_HDA_REG_CORBUBASE:return (uint32_t)(h->corb_base >> 32);
        case RDNA4_HDA_REG_CORBWP:   return h->corb_wp;
        case RDNA4_HDA_REG_CORBRP:   return h->corb_rp;
        case RDNA4_HDA_REG_CORBCTL:  return h->corb_ctl;
        case RDNA4_HDA_REG_RIRBLBASE:return (uint32_t)(h->rirb_base & 0xFFFFFFFFu);
        case RDNA4_HDA_REG_RIRBUBASE:return (uint32_t)(h->rirb_base >> 32);
        case RDNA4_HDA_REG_RIRBWP:   return h->rirb_wp;
        case RDNA4_HDA_REG_RIRBCTL:  return h->rirb_ctl;
        case RDNA4_HDA_REG_SD0_CTL:  return h->sd0_ctl;
        case RDNA4_HDA_REG_SD0_LPIB: return h->sd0_lpib;
        case RDNA4_HDA_REG_SD0_CBL:  return h->sd0_cbl;
        case RDNA4_HDA_REG_SD0_LVI:  return h->sd0_lvi;
        case RDNA4_HDA_REG_SD0_FMT:  return h->sd0_fmt;
        case RDNA4_HDA_REG_SD0_BDPL: return (uint32_t)(h->sd0_bdl_iova & 0xFFFFFFFFu);
        case RDNA4_HDA_REG_SD0_BDPU: return (uint32_t)(h->sd0_bdl_iova >> 32);
        default:                     return 0u;
    }
}

static void hdau_process_corb(rdna4_vcn5_hdau_ctx_t *ctx) {
    rdna4_hdau_state_t *h = &ctx->hdau;
    if (!ctx->gmc || (h->corb_ctl & 0x2u) == 0u || h->corb_base == 0u || h->rirb_base == 0u) return;

    while (h->corb_rp != h->corb_wp) {
        h->corb_rp = (uint16_t)((h->corb_rp + 1u) & 0xFFu);
        uint8_t verb_raw[4];
        if (!rdna4_iommu_dma_read(ctx->gmc, h->iommu_domain_id,
                                  h->corb_base + (uint64_t)h->corb_rp * 4u,
                                  verb_raw, sizeof(verb_raw), "hdau/corb")) {
            return;
        }
        const uint32_t verb = rd_le32(verb_raw, 0u);
        const uint32_t param = verb & 0xFFu;
        uint32_t resp = 0u;
        /* GET_PARAMETER (0xF00) vendor ID = 0x1002AA01 (AMD RDNA 4 HDA codec) */
        if (((verb >> 8) & 0xFFFu) == 0xF00u && param == 0x00u) {
            resp = 0x1002AA01u;
        } else if (((verb >> 8) & 0xFFFu) == 0xF00u && param == 0x04u) {
            resp = 0x00010001u; /* 1 AFG starting at NID 1 */
        }

        h->rirb_wp = (uint16_t)((h->rirb_wp + 1u) & 0xFFu);
        uint8_t rirb_entry[8];
        wr_le32(rirb_entry, 0u, resp);
        wr_le32(rirb_entry, 4u, 0u);
        (void)rdna4_iommu_dma_write(ctx->gmc, h->iommu_domain_id,
                                    h->rirb_base + (uint64_t)h->rirb_wp * 8u,
                                    rirb_entry, sizeof(rirb_entry), "hdau/rirb");
    }
}

void rdna4_hdau_mmio_write(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t byte_off, uint32_t size, uint32_t val) {
    (void)size;
    if (!ctx) return;
    rdna4_hdau_state_t *h = &ctx->hdau;
    switch (byte_off) {
        case RDNA4_HDA_REG_GCTL:
            h->gctl = val;
            if ((val & 1u) != 0u) {
                h->statests = 0x0001u;
            }
            break;
        case RDNA4_HDA_REG_STATESTS:
            h->statests &= (uint16_t)(~val);
            break;
        case RDNA4_HDA_REG_INTCTL:   h->intctl = val; break;
        case RDNA4_HDA_REG_INTSTS:   h->intsts &= ~val; break;
        case RDNA4_HDA_REG_CORBLBASE:
            h->corb_base = (h->corb_base & 0xFFFFFFFF00000000ULL) | val;
            break;
        case RDNA4_HDA_REG_CORBUBASE:
            h->corb_base = (h->corb_base & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case RDNA4_HDA_REG_CORBWP:
            h->corb_wp = (uint16_t)(val & 0xFFu);
            hdau_process_corb(ctx);
            break;
        case RDNA4_HDA_REG_CORBRP:
            if ((val & 0x8000u) != 0u) h->corb_rp = 0u;
            break;
        case RDNA4_HDA_REG_CORBCTL:  h->corb_ctl = (uint8_t)val; break;
        case RDNA4_HDA_REG_RIRBLBASE:
            h->rirb_base = (h->rirb_base & 0xFFFFFFFF00000000ULL) | val;
            break;
        case RDNA4_HDA_REG_RIRBUBASE:
            h->rirb_base = (h->rirb_base & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        case RDNA4_HDA_REG_RIRBWP:
            if ((val & 0x8000u) != 0u) h->rirb_wp = 0u;
            break;
        case RDNA4_HDA_REG_RIRBCTL:  h->rirb_ctl = (uint8_t)val; break;
        case RDNA4_HDA_REG_SD0_CTL:
            if ((val & 1u) != 0u) { /* SRST */
                h->sd0_lpib = 0u;
            }
            h->sd0_ctl = val & ~1u;
            break;
        case RDNA4_HDA_REG_SD0_CBL:  h->sd0_cbl = val; break;
        case RDNA4_HDA_REG_SD0_LVI:  h->sd0_lvi = (uint16_t)(val & 0xFFu); break;
        case RDNA4_HDA_REG_SD0_FMT:  h->sd0_fmt = (uint16_t)val; break;
        case RDNA4_HDA_REG_SD0_BDPL:
            h->sd0_bdl_iova = (h->sd0_bdl_iova & 0xFFFFFFFF00000000ULL) | val;
            break;
        case RDNA4_HDA_REG_SD0_BDPU:
            h->sd0_bdl_iova = (h->sd0_bdl_iova & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
            break;
        default:
            break;
    }
}

bool rdna4_hdau_step_dma(rdna4_vcn5_hdau_ctx_t *ctx, uint32_t period_bytes) {
    if (!ctx || !ctx->gmc) return false;
    rdna4_hdau_state_t *h = &ctx->hdau;
    if ((h->sd0_ctl & 0x2u) == 0u || h->sd0_bdl_iova == 0u || h->sd0_cbl == 0u) {
        return false;
    }

    /* Read first 16-byte BDL entry through Func 1's independent IOMMU Domain 1! */
    uint8_t bdl[16];
    if (!rdna4_iommu_dma_read(ctx->gmc, h->iommu_domain_id, h->sd0_bdl_iova,
                              bdl, sizeof(bdl), "hdau/bdl")) {
        return false;
    }
    h->dma_bdl_reads++;

    const uint64_t pcm_iova = rd_le64(bdl, 0u);
    const uint32_t entry_len = rd_le32(bdl, 8u);
    uint32_t to_read = period_bytes;
    if (to_read > entry_len) to_read = entry_len;
    if (to_read > 256u) to_read = 256u;

    uint8_t pcm_sample[256];
    if (to_read > 0u) {
        if (!rdna4_iommu_dma_read(ctx->gmc, h->iommu_domain_id, pcm_iova,
                                  pcm_sample, to_read, "hdau/pcm")) {
            return false;
        }
        uint32_t csum = 0u;
        for (uint32_t i = 0u; i < to_read; ++i) {
            csum = (csum * 33u) ^ pcm_sample[i];
        }
        h->last_pcm_checksum = csum;
        h->dma_pcm_bytes_read += to_read;
    }

    h->sd0_lpib = (h->sd0_lpib + period_bytes) % h->sd0_cbl;
    h->intsts |= 0x80000001u;
    if (ctx->gmc->iommu.host_ops.raise_irq) {
        ctx->gmc->iommu.host_ops.raise_irq(ctx->gmc->iommu.host_ops.ctx, 1u, 0u, RDNA4_IRQ_SRC_HDA_STREAM);
    }
    return true;
}
