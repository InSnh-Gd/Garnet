/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * rdna4_gmc_iommu.c: GMC 12.0 VMID 0 PDB0 GART + MMHUB VMID 15 4-level GPUVM
 * page-table walker (PTE.DCC bit 58 & VRAM-only boundary validation) +
 * strict multi-domain IOMMU/DMAR address translator & UAF fault trap.
 */
#include "rdna4_gmc_iommu.h"

#include <stdio.h>
#include <string.h>

static void gmc_record_vm_fault(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                                uint64_t gpu_va, bool is_write,
                                rdna4_trap_code_t code, const char *origin,
                                const char *msg) {
    const uint64_t pfn = gpu_va >> 12;
    ctx->l2_pf_addr_lo = (uint32_t)(pfn & 0xFFFFFFFFu);
    ctx->l2_pf_addr_hi = (uint32_t)(pfn >> 32);
    /* PROTECTION_FAULT_STATUS: bit 0=valid, bits [23:20]=vmid, bit 25=rw */
    ctx->l2_pf_status = 1u | ((vmid & 0xFu) << 20) | (is_write ? (1u << 25) : 0u);

    rdna4_trap_record_push(ctx->traps,
                           code,
                           true,
                           vmid,
                           gpu_va,
                           is_write ? 1u : 0u,
                           origin ? origin : "gmc/vm",
                           msg);
    if (ctx->iommu.host_ops.raise_irq) {
        ctx->iommu.host_ops.raise_irq(ctx->iommu.host_ops.ctx, 0u, 0u, RDNA4_IRQ_SRC_VM_FAULT);
    }
}

void rdna4_gmc_iommu_init(rdna4_gmc_iommu_ctx_t *ctx,
                          const rdna4_sku_profile_t *sku,
                          rdna4_pci_rom_state_t *pci,
                          rdna4_trap_log_t *traps,
                          const rdna4_host_dma_ops_t *host_ops) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->sku = sku;
    ctx->pci = pci;
    ctx->traps = traps;
    ctx->iommu.strict_enabled = true;
    if (host_ops) {
        ctx->iommu.host_ops = *host_ops;
    }
    rdna4_gmc_iommu_reset(ctx, true);
}

void rdna4_gmc_iommu_reset(rdna4_gmc_iommu_ctx_t *ctx, bool clear_iommu_maps) {
    if (!ctx || !ctx->sku || !ctx->pci) return;
    const uint64_t vram_start = ctx->pci->vram_mc_base;
    const uint64_t vram_end = vram_start + ctx->sku->vram_total_bytes - 1ULL;
    ctx->fb_location_base = (uint32_t)((vram_start >> 24) & 0x00FFFFFFu);
    ctx->fb_location_top  = (uint32_t)((vram_end >> 24) & 0x00FFFFFFu);
    ctx->fb_offset        = 0u;
    ctx->l2_pf_status     = 0u;
    ctx->l2_pf_addr_lo    = 0u;
    ctx->l2_pf_addr_hi    = 0u;
    ctx->tlb_inv_ack      = 0u;
    ctx->tlb_flush_count  = 0u;
    memset(ctx->vm, 0, sizeof(ctx->vm));

    if (clear_iommu_maps) {
        memset(ctx->iommu.maps, 0, sizeof(ctx->iommu.maps));
        memset(ctx->iommu.tombstones, 0, sizeof(ctx->iommu.tombstones));
        ctx->iommu.tombstone_head = 0u;
        ctx->iommu.dma_reads = 0u;
        ctx->iommu.dma_writes = 0u;
        ctx->iommu.faults = 0u;
    }
}

/* ---- Strict Multi-Domain IOMMU / DMAR ---- */
bool rdna4_iommu_map(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                     uint64_t iova, void *host_ptr, size_t size,
                     bool readable, bool writable) {
    if (!ctx || !host_ptr || size == 0u || domain_id >= RDNA4_IOMMU_MAX_DOMAINS) {
        return false;
    }
    /* Reject overlapping active mapping in the same domain */
    for (uint32_t i = 0u; i < RDNA4_IOMMU_MAX_MAPPINGS; ++i) {
        const rdna4_iommu_mapping_t *m = &ctx->iommu.maps[i];
        if (!m->active || m->domain_id != domain_id) continue;
        if (iova < m->iova + m->size && iova + size > m->iova) {
            return false;
        }
    }
    /* Clear matching tombstones on explicit remap */
    for (uint32_t i = 0u; i < RDNA4_IOMMU_TOMBSTONE_CAP; ++i) {
        rdna4_iommu_tombstone_t *t = &ctx->iommu.tombstones[i];
        if (t->valid && t->domain_id == domain_id &&
            iova < t->iova + t->size && iova + size > t->iova) {
            t->valid = false;
        }
    }
    for (uint32_t i = 0u; i < RDNA4_IOMMU_MAX_MAPPINGS; ++i) {
        rdna4_iommu_mapping_t *m = &ctx->iommu.maps[i];
        if (!m->active) {
            m->active = true;
            m->domain_id = domain_id;
            m->iova = iova;
            m->size = size;
            m->host_ptr = (uint8_t *)host_ptr;
            m->readable = readable;
            m->writable = writable;
            return true;
        }
    }
    return false;
}

bool rdna4_iommu_unmap(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id, uint64_t iova) {
    if (!ctx || domain_id >= RDNA4_IOMMU_MAX_DOMAINS) return false;
    for (uint32_t i = 0u; i < RDNA4_IOMMU_MAX_MAPPINGS; ++i) {
        rdna4_iommu_mapping_t *m = &ctx->iommu.maps[i];
        if (m->active && m->domain_id == domain_id && m->iova == iova) {
            rdna4_iommu_tombstone_t *t = &ctx->iommu.tombstones[ctx->iommu.tombstone_head];
            t->valid = true;
            t->domain_id = domain_id;
            t->iova = m->iova;
            t->size = m->size;
            ctx->iommu.tombstone_head = (ctx->iommu.tombstone_head + 1u) % RDNA4_IOMMU_TOMBSTONE_CAP;
            m->active = false;
            m->host_ptr = NULL;
            return true;
        }
    }
    return false;
}

static bool iommu_access(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                         uint64_t iova, void *buf, size_t len, bool is_write,
                         const char *origin) {
    if (!ctx || !buf || len == 0u || domain_id >= RDNA4_IOMMU_MAX_DOMAINS) return false;

    /* External host DMA hook (e.g. QEMU pci_dma_rw via intel-iommu AddressSpace) */
    if (!is_write && ctx->iommu.host_ops.dma_read) {
        const bool ok = ctx->iommu.host_ops.dma_read(ctx->iommu.host_ops.ctx, domain_id, iova, buf, len);
        if (ok) {
            ctx->iommu.dma_reads++;
            return true;
        }
        ctx->iommu.faults++;
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_UNMAPPED, true,
                               domain_id, iova, (uint32_t)len,
                               origin ? origin : "iommu/ext",
                               "External host DMA read rejected by IOMMU");
        return false;
    }
    if (is_write && ctx->iommu.host_ops.dma_write) {
        const bool ok = ctx->iommu.host_ops.dma_write(ctx->iommu.host_ops.ctx, domain_id, iova, buf, len);
        if (ok) {
            ctx->iommu.dma_writes++;
            return true;
        }
        ctx->iommu.faults++;
        rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_UNMAPPED, true,
                               domain_id, iova, (uint32_t)len,
                               origin ? origin : "iommu/ext",
                               "External host DMA write rejected by IOMMU");
        return false;
    }

    /* Built-in strict multi-domain DMAR translator */
    for (uint32_t i = 0u; i < RDNA4_IOMMU_MAX_MAPPINGS; ++i) {
        const rdna4_iommu_mapping_t *m = &ctx->iommu.maps[i];
        if (!m->active || m->domain_id != domain_id) continue;
        if (iova >= m->iova && len <= m->size && (iova - m->iova) <= (m->size - len)) {
            if (is_write && !m->writable) {
                ctx->iommu.faults++;
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_PERM, true,
                                       domain_id, iova, (uint32_t)len,
                                       origin ? origin : "iommu",
                                       "DMA write to read-only IOMMU mapping");
                return false;
            }
            if (!is_write && !m->readable) {
                ctx->iommu.faults++;
                rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_PERM, true,
                                       domain_id, iova, (uint32_t)len,
                                       origin ? origin : "iommu",
                                       "DMA read from write-only IOMMU mapping");
                return false;
            }
            const size_t off = (size_t)(iova - m->iova);
            if (is_write) {
                memcpy(m->host_ptr + off, buf, len);
                ctx->iommu.dma_writes++;
            } else {
                memcpy(buf, m->host_ptr + off, len);
                ctx->iommu.dma_reads++;
            }
            return true;
        }
    }

    /* Fault classification: 1. Post-unmap UAF? */
    ctx->iommu.faults++;
    for (uint32_t i = 0u; i < RDNA4_IOMMU_TOMBSTONE_CAP; ++i) {
        const rdna4_iommu_tombstone_t *t = &ctx->iommu.tombstones[i];
        if (t->valid && t->domain_id == domain_id &&
            iova < t->iova + t->size && iova + len > t->iova) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Post-unmap DMA %s UAF at IOVA 0x%llx (len=%zu, dom=%u)",
                     is_write ? "write" : "read", (unsigned long long)iova, len, domain_id);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_UAF, true,
                                   domain_id, iova, (uint32_t)len,
                                   origin ? origin : "iommu", msg);
            return false;
        }
    }

    /* 2. Cross-domain access (IOVA belongs to a different PCI function's domain)? */
    for (uint32_t i = 0u; i < RDNA4_IOMMU_MAX_MAPPINGS; ++i) {
        const rdna4_iommu_mapping_t *m = &ctx->iommu.maps[i];
        if (m->active && m->domain_id != domain_id &&
            iova < m->iova + m->size && iova + len > m->iova) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Cross-domain DMA %s at IOVA 0x%llx (caller dom=%u, owner dom=%u)",
                     is_write ? "write" : "read", (unsigned long long)iova, domain_id, m->domain_id);
            rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_CROSS_DOMAIN, true,
                                   domain_id, iova, m->domain_id,
                                   origin ? origin : "iommu", msg);
            return false;
        }
    }

    /* 3. Unmapped physical DMA */
    char msg[128];
    snprintf(msg, sizeof(msg), "Unmapped DMA %s at IOVA 0x%llx (len=%zu, dom=%u)",
             is_write ? "write" : "read", (unsigned long long)iova, len, domain_id);
    rdna4_trap_record_push(ctx->traps, RDNA4_TRAP_IOMMU_UNMAPPED, true,
                           domain_id, iova, (uint32_t)len,
                           origin ? origin : "iommu", msg);
    return false;
}

bool rdna4_iommu_dma_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                          uint64_t iova, void *dst, size_t len, const char *origin) {
    return iommu_access(ctx, domain_id, iova, dst, len, false, origin);
}

bool rdna4_iommu_dma_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t domain_id,
                           uint64_t iova, const void *src, size_t len, const char *origin) {
    return iommu_access(ctx, domain_id, iova, (void *)src, len, true, origin);
}

/* ---- GPUVM Page Table Walker (VMID 0 PDB0 GART & VMID 1..15 4-level MMHUB) ---- */
static bool read_pt_entry(rdna4_gmc_iommu_ctx_t *ctx, uint64_t table_addr,
                          bool in_system, uint32_t index, uint64_t *out_entry,
                          const char *origin) {
    const uint64_t addr = table_addr + (uint64_t)index * 8ULL;
    uint8_t raw[8];
    if (in_system) {
        if (!rdna4_iommu_dma_read(ctx, RDNA4_IOMMU_DOMAIN_GPU, addr, raw, sizeof(raw), origin)) {
            return false;
        }
    } else {
        uint64_t vram_off = addr;
        if (vram_off >= ctx->pci->vram_mc_base) {
            vram_off -= ctx->pci->vram_mc_base;
        }
        if (!rdna4_vram_read(ctx->pci, vram_off, raw, sizeof(raw))) {
            return false;
        }
    }
    uint64_t v = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        v |= ((uint64_t)raw[i]) << (i * 8u);
    }
    *out_entry = v;
    return true;
}

static bool validate_leaf_pte(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                              uint64_t gpu_va, uint64_t pte, uint64_t page_mask,
                              bool is_write, uint32_t levels_walked,
                              const char *origin, rdna4_vm_walk_result_t *out) {
    const bool valid    = (pte & RDNA4_PTE_VALID) != 0u;
    const bool is_sys   = (pte & RDNA4_PTE_SYSTEM) != 0u;
    const bool readable = (pte & RDNA4_PTE_READABLE) != 0u;
    const bool writable = (pte & RDNA4_PTE_WRITEABLE) != 0u;
    const bool prt      = (pte & RDNA4_PTE_PRT_GFX12) != 0u;
    const bool dcc      = (pte & RDNA4_PTE_DCC_GFX12) != 0u;

    if (!valid && !prt) {
        gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                            origin, "GPUVM leaf PTE not valid");
        return false;
    }

    if (valid) {
        if (!is_write && !readable) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, false, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "GPUVM leaf PTE missing READABLE permission");
            return false;
        }
        if (is_write && !writable) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, true, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "GPUVM leaf PTE missing WRITEABLE permission");
            return false;
        }
    }

    uint64_t base_addr = (pte & RDNA4_PTE_ADDR_MASK) & ~page_mask;
    uint64_t phys = base_addr | (gpu_va & page_mask);

    /* Hardware invariant: GFX12 PTE.DCC (bit 58) is strictly VRAM-only! */
    if (dcc) {
        if (is_sys) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_DCC_SYSMEM,
                                origin, "PTE.DCC (bit 58) illegally set on SYSTEM/host memory");
            return false;
        }
        uint64_t vram_off = phys;
        if (vram_off >= ctx->pci->vram_mc_base) {
            vram_off -= ctx->pci->vram_mc_base;
        }
        if (vram_off >= ctx->sku->vram_total_bytes) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_DCC_OOB,
                                origin, "PTE.DCC (bit 58) target exceeds physical VRAM boundary");
            return false;
        }
    }

    /* Normalize VRAM offset if phys uses MC base */
    if (!is_sys && phys >= ctx->pci->vram_mc_base) {
        phys -= ctx->pci->vram_mc_base;
    }
    if (!is_sys && valid && phys >= ctx->sku->vram_total_bytes) {
        gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                            origin, "GPUVM VRAM target address out of bounds");
        return false;
    }

    out->ok = true;
    out->is_system = is_sys;
    out->dcc_enabled = dcc;
    out->prt_leaf = prt;
    out->readable = readable;
    out->writable = writable;
    out->levels_walked = levels_walked;
    out->phys_addr = phys;
    out->raw_pte = pte;
    return true;
}

bool rdna4_gmc_vm_walk(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                       uint64_t gpu_va, bool is_write, const char *origin,
                       rdna4_vm_walk_result_t *out) {
    if (!ctx || !out || vmid >= RDNA4_VM_NUM_VMIDS) return false;
    memset(out, 0, sizeof(*out));

    const rdna4_vm_context_t *vc = &ctx->vm[vmid];
    const uint64_t vram_start = ctx->pci->vram_mc_base;
    const uint64_t vram_end = vram_start + ctx->sku->vram_total_bytes;

    /* VMID 0 direct VRAM identity aperture when inside [vram_start, vram_end) */
    if (vmid == 0u && gpu_va >= vram_start && gpu_va < vram_end) {
        out->ok = true;
        out->is_system = false;
        out->readable = true;
        out->writable = true;
        out->levels_walked = 0u;
        out->phys_addr = gpu_va - vram_start;
        return true;
    }

    if ((vc->cntl & 1u) == 0u) {
        gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                            origin, "VMID context is disabled");
        return false;
    }

    const uint64_t pfn = gpu_va >> 12;
    if (vc->pt_end_pfn > vc->pt_start_pfn &&
        (pfn < vc->pt_start_pfn || pfn > vc->pt_end_pfn)) {
        gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                            origin, "GPU VA outside VMID page-table start/end aperture");
        return false;
    }

    /* Page-table depth: bits [2:1] of CONTEXT_CNTL (0 = 1-level, 1 = 2-level PDB0+PTB, 3 = 4-level PDB2->PDB1->PDB0->PTB) */
    const uint32_t depth = (vc->cntl >> 1) & 0x3u;
    const uint32_t total_levels = depth + 1u;

    /* For VMID 0 PDB0 GART: 2-level walk relative to pt_start_pfn */
    if (vmid == 0u && total_levels == 2u) {
        const uint64_t rel_va = (pfn >= vc->pt_start_pfn) ? ((pfn - vc->pt_start_pfn) << 12) : gpu_va;
        const uint32_t pdb0_idx = (uint32_t)((rel_va >> 21) & 0x1FFu);
        const uint32_t ptb_idx  = (uint32_t)((rel_va >> 12) & 0x1FFu);
        uint64_t pde = 0u;
        if (!read_pt_entry(ctx, vc->pt_base_addr & RDNA4_PTE_ADDR_MASK,
                           (vc->pt_base_addr & RDNA4_PTE_SYSTEM) != 0u,
                           pdb0_idx, &pde, origin)) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "VMID 0 PDB0 read failed");
            return false;
        }
        if ((pde & RDNA4_PTE_VALID) == 0u) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "VMID 0 PDB0 entry invalid");
            return false;
        }
        if ((pde & RDNA4_PTE_IS_PTE) != 0u) {
            return validate_leaf_pte(ctx, vmid, gpu_va, pde, (2ULL << 20) - 1ULL,
                                     is_write, 1u, origin, out);
        }
        uint64_t pte = 0u;
        if (!read_pt_entry(ctx, pde & RDNA4_PTE_ADDR_MASK,
                           (pde & RDNA4_PTE_SYSTEM) != 0u,
                           ptb_idx, &pte, origin)) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "VMID 0 PTB read failed");
            return false;
        }
        return validate_leaf_pte(ctx, vmid, gpu_va, pte, 0xFFFull, is_write, 2u, origin, out);
    }

    /* General 1..4-level GPUVM page-table walk (MMHUB VMID 15 uses 4 levels:
     * L0=PDB2 [47:39], L1=PDB1 [38:30], L2=PDB0 [29:21], L3=PTB [20:12]) */
    uint64_t cur_table = vc->pt_base_addr & RDNA4_PTE_ADDR_MASK;
    bool cur_sys = (vc->pt_base_addr & RDNA4_PTE_SYSTEM) != 0u;

    for (uint32_t lvl = 0u; lvl < total_levels; ++lvl) {
        const uint32_t rem = total_levels - 1u - lvl;
        const uint32_t shift = 12u + rem * 9u;
        const uint32_t idx = (uint32_t)((gpu_va >> shift) & 0x1FFu);

        uint64_t entry = 0u;
        if (!read_pt_entry(ctx, cur_table, cur_sys, idx, &entry, origin)) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "GPUVM page-table level read failed");
            return false;
        }

        const bool is_leaf = (lvl + 1u == total_levels) || ((entry & RDNA4_PTE_IS_PTE) != 0u);
        if (is_leaf) {
            const uint64_t page_mask = (1ULL << shift) - 1ULL;
            return validate_leaf_pte(ctx, vmid, gpu_va, entry, page_mask,
                                     is_write, lvl + 1u, origin, out);
        }

        if ((entry & RDNA4_PTE_VALID) == 0u) {
            gmc_record_vm_fault(ctx, vmid, gpu_va, is_write, RDNA4_TRAP_VM_PAGE_FAULT,
                                origin, "GPUVM intermediate PDE not valid");
            return false;
        }
        cur_table = entry & RDNA4_PTE_ADDR_MASK;
        cur_sys = (entry & RDNA4_PTE_SYSTEM) != 0u;
    }

    return false;
}

bool rdna4_gmc_vm_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                       uint64_t gpu_va, void *dst, size_t len, const char *origin) {
    if (!ctx || !dst) return false;
    uint8_t *out = (uint8_t *)dst;
    size_t done = 0u;
    while (done < len) {
        const uint64_t cur_va = gpu_va + done;
        const size_t page_off = (size_t)(cur_va & 0xFFFu);
        size_t chunk = 4096u - page_off;
        if (chunk > len - done) chunk = len - done;

        rdna4_vm_walk_result_t wr;
        if (!rdna4_gmc_vm_walk(ctx, vmid, cur_va, false, origin, &wr)) {
            return false;
        }
        if (wr.prt_leaf && (wr.raw_pte & RDNA4_PTE_VALID) == 0u) {
            memset(out + done, 0, chunk);
        } else if (wr.is_system) {
            if (!rdna4_iommu_dma_read(ctx, RDNA4_IOMMU_DOMAIN_GPU, wr.phys_addr, out + done, chunk, origin)) {
                return false;
            }
        } else {
            if (!rdna4_vram_read(ctx->pci, wr.phys_addr, out + done, chunk)) {
                return false;
            }
        }
        done += chunk;
    }
    return true;
}

bool rdna4_gmc_vm_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t vmid,
                        uint64_t gpu_va, const void *src, size_t len, const char *origin) {
    if (!ctx || !src) return false;
    const uint8_t *in = (const uint8_t *)src;
    size_t done = 0u;
    while (done < len) {
        const uint64_t cur_va = gpu_va + done;
        const size_t page_off = (size_t)(cur_va & 0xFFFu);
        size_t chunk = 4096u - page_off;
        if (chunk > len - done) chunk = len - done;

        rdna4_vm_walk_result_t wr;
        if (!rdna4_gmc_vm_walk(ctx, vmid, cur_va, true, origin, &wr)) {
            return false;
        }
        if (wr.prt_leaf && (wr.raw_pte & RDNA4_PTE_VALID) == 0u) {
            /* PRT unmapped write is silently dropped per GFX12 spec */
        } else if (wr.is_system) {
            if (!rdna4_iommu_dma_write(ctx, RDNA4_IOMMU_DOMAIN_GPU, wr.phys_addr, in + done, chunk, origin)) {
                return false;
            }
        } else {
            if (!rdna4_vram_write(ctx->pci, wr.phys_addr, in + done, chunk)) {
                return false;
            }
        }
        done += chunk;
    }
    return true;
}

/* ---- GMC MMHUB/GFXHUB MMIO Dispatch ---- */
static bool is_hub_range(uint32_t reg_dw, uint32_t *out_off) {
    if (reg_dw >= RDNA4_MMHUB_BASE && reg_dw < RDNA4_MMHUB_BASE + 0x1000u) {
        *out_off = reg_dw - RDNA4_MMHUB_BASE;
        return true;
    }
    if (reg_dw >= RDNA4_GFXHUB_BASE && reg_dw < RDNA4_GFXHUB_BASE + 0x1000u) {
        *out_off = reg_dw - RDNA4_GFXHUB_BASE;
        return true;
    }
    return false;
}

bool rdna4_gmc_mmio_read(rdna4_gmc_iommu_ctx_t *ctx, uint32_t reg_dw, uint32_t *out_val) {
    uint32_t off = 0u;
    if (!ctx || !out_val || !is_hub_range(reg_dw, &off)) return false;

    if (off == RDNA4_MMHUB_FB_LOCATION_BASE) { *out_val = ctx->fb_location_base; return true; }
    if (off == RDNA4_MMHUB_FB_LOCATION_TOP)  { *out_val = ctx->fb_location_top; return true; }
    if (off == RDNA4_MMHUB_FB_OFFSET)        { *out_val = ctx->fb_offset; return true; }
    if (off == RDNA4_MMHUB_L2_PF_STATUS)     { *out_val = ctx->l2_pf_status; return true; }
    if (off == RDNA4_MMHUB_L2_PF_ADDR_LO)    { *out_val = ctx->l2_pf_addr_lo; return true; }
    if (off == RDNA4_MMHUB_L2_PF_ADDR_HI)    { *out_val = ctx->l2_pf_addr_hi; return true; }
    if (off >= RDNA4_MMHUB_INV_ENG0_ACK && off < RDNA4_MMHUB_INV_ENG0_ACK + 18u) {
        *out_val = ctx->tlb_inv_ack;
        return true;
    }

    if (off >= RDNA4_MMHUB_CTX0_CNTL && off < RDNA4_MMHUB_CTX0_CNTL + RDNA4_VM_NUM_VMIDS) {
        *out_val = ctx->vm[off - RDNA4_MMHUB_CTX0_CNTL].cntl;
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_BASE_LO && off < RDNA4_MMHUB_CTX0_PT_BASE_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_BASE_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_BASE_LO) & 1u) != 0u;
        *out_val = hi ? (uint32_t)(ctx->vm[idx].pt_base_addr >> 32)
                      : (uint32_t)(ctx->vm[idx].pt_base_addr & 0xFFFFFFFFu);
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_START_LO && off < RDNA4_MMHUB_CTX0_PT_START_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_START_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_START_LO) & 1u) != 0u;
        *out_val = hi ? (uint32_t)(ctx->vm[idx].pt_start_pfn >> 32)
                      : (uint32_t)(ctx->vm[idx].pt_start_pfn & 0xFFFFFFFFu);
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_END_LO && off < RDNA4_MMHUB_CTX0_PT_END_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_END_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_END_LO) & 1u) != 0u;
        *out_val = hi ? (uint32_t)(ctx->vm[idx].pt_end_pfn >> 32)
                      : (uint32_t)(ctx->vm[idx].pt_end_pfn & 0xFFFFFFFFu);
        return true;
    }

    *out_val = 0u;
    return true;
}

bool rdna4_gmc_mmio_write(rdna4_gmc_iommu_ctx_t *ctx, uint32_t reg_dw, uint32_t val) {
    uint32_t off = 0u;
    if (!ctx || !is_hub_range(reg_dw, &off)) return false;

    if (off == RDNA4_MMHUB_FB_LOCATION_BASE) { ctx->fb_location_base = val; return true; }
    if (off == RDNA4_MMHUB_FB_LOCATION_TOP)  { ctx->fb_location_top = val; return true; }
    if (off == RDNA4_MMHUB_FB_OFFSET)        { ctx->fb_offset = val; return true; }
    if (off == RDNA4_MMHUB_L2_PF_STATUS) {
        /* Clear fault status on write */
        ctx->l2_pf_status = 0u;
        return true;
    }
    if (off >= RDNA4_MMHUB_INV_ENG0_REQ && off < RDNA4_MMHUB_INV_ENG0_REQ + 18u) {
        /* Acknowledge TLB invalidation for requested VMIDs [15:0] */
        ctx->tlb_inv_ack = val & 0xFFFFu;
        ctx->tlb_flush_count++;
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_CNTL && off < RDNA4_MMHUB_CTX0_CNTL + RDNA4_VM_NUM_VMIDS) {
        ctx->vm[off - RDNA4_MMHUB_CTX0_CNTL].cntl = val;
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_BASE_LO && off < RDNA4_MMHUB_CTX0_PT_BASE_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_BASE_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_BASE_LO) & 1u) != 0u;
        if (hi) {
            ctx->vm[idx].pt_base_addr = (ctx->vm[idx].pt_base_addr & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
        } else {
            ctx->vm[idx].pt_base_addr = (ctx->vm[idx].pt_base_addr & 0xFFFFFFFF00000000ULL) | val;
        }
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_START_LO && off < RDNA4_MMHUB_CTX0_PT_START_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_START_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_START_LO) & 1u) != 0u;
        if (hi) {
            ctx->vm[idx].pt_start_pfn = (ctx->vm[idx].pt_start_pfn & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
        } else {
            ctx->vm[idx].pt_start_pfn = (ctx->vm[idx].pt_start_pfn & 0xFFFFFFFF00000000ULL) | val;
        }
        return true;
    }
    if (off >= RDNA4_MMHUB_CTX0_PT_END_LO && off < RDNA4_MMHUB_CTX0_PT_END_LO + RDNA4_VM_NUM_VMIDS * 2u) {
        const uint32_t idx = (off - RDNA4_MMHUB_CTX0_PT_END_LO) / 2u;
        const bool hi = ((off - RDNA4_MMHUB_CTX0_PT_END_LO) & 1u) != 0u;
        if (hi) {
            ctx->vm[idx].pt_end_pfn = (ctx->vm[idx].pt_end_pfn & 0x00000000FFFFFFFFULL) | ((uint64_t)val << 32);
        } else {
            ctx->vm[idx].pt_end_pfn = (ctx->vm[idx].pt_end_pfn & 0xFFFFFFFF00000000ULL) | val;
        }
        return true;
    }
    return true;
}
