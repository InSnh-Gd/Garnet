/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet_qemu_mock_api.h: Mock-only test inspection helpers for exercising
 * garnet_rdna4_qemu.c under Linux CI (-DGARNET_QEMU_CI_MOCK) without duplicating
 * device state structs. Not included in upstream QEMU builds.
 */
#ifndef GARNET_QEMU_MOCK_API_H
#define GARNET_QEMU_MOCK_API_H

#include "qemu_ci_mock.h"
#include "rdna4_emu_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum GarnetDmarFaultKind {
    GARNET_DMAR_FAULT_NONE = 0,
    GARNET_DMAR_FAULT_UNMAPPED,
    GARNET_DMAR_FAULT_UAF,
    GARNET_DMAR_FAULT_PERM,
    GARNET_DMAR_FAULT_CROSS_DOMAIN,
    GARNET_DMAR_FAULT_BUS_MASTER_OFF,
    GARNET_DMAR_FAULT_POWER_STATE_D3,
    GARNET_DMAR_FAULT_NO_PEER,
    GARNET_DMAR_FAULT_INJECTED,
} GarnetDmarFaultKind;

typedef struct GarnetDmarDiag {
    uint64_t            dma_reads;
    uint64_t            dma_writes;
    uint64_t            fault_count;
    uint64_t            injected_hits;
    GarnetDmarFaultKind last_reason;
    uint32_t            last_domain;
    uint32_t            last_owner_domain;
    uint64_t            last_iova;
    uint64_t            last_len;
    bool                last_is_write;
} GarnetDmarDiag;

const TypeInfo *garnet_rdna4_get_type_info(void);
const TypeInfo *garnet_hdau_get_type_info(void);

PCIDevice *garnet_rdna4_mock_alloc(void);
PCIDevice *garnet_hdau_mock_alloc(void);
void       garnet_qemu_mock_free(PCIDevice *pdev);

void garnet_rdna4_mock_set_props(PCIDevice *gpu_pdev,
                                 const char *sku,
                                 const char *bar,
                                 bool dmar_strict,
                                 bool s3_vram_loss,
                                 uint32_t s3_vram_poison,
                                 bool attach_default_sinks);
void garnet_hdau_mock_set_gpu_peer(PCIDevice *hdau_pdev, PCIDevice *gpu_pdev);

rdna4_emu_device_t   *garnet_rdna4_mock_get_emu(PCIDevice *gpu_pdev);
const GarnetDmarDiag *garnet_rdna4_mock_get_dmar_diag(const PCIDevice *gpu_pdev);
PCIDevice            *garnet_rdna4_mock_get_hdau_peer(const PCIDevice *gpu_pdev);

int garnet_qemu_mock_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_QEMU_MOCK_API_H */
