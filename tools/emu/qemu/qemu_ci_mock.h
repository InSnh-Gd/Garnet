/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * qemu_ci_mock.h: Minimal QEMU PCIe, QOM, MemoryRegion, and intel-iommu
 * AddressSpace mock enabled ONLY when compiling garnet_rdna4_qemu.c with
 * -DGARNET_QEMU_CI_MOCK on Linux CI hosts without an upstream QEMU tree.
 */
#ifndef GARNET_QEMU_CI_MOCK_H
#define GARNET_QEMU_CI_MOCK_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Error {
    char message[256];
} Error;

static inline void error_setg(Error **errp, const char *fmt, ...) {
    if (!errp || *errp != NULL) return;
    Error *e = (Error *)calloc(1u, sizeof(Error));
    if (!e) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->message, sizeof(e->message), fmt, ap);
    va_end(ap);
    *errp = e;
}

static inline const char *error_get_pretty(const Error *err) {
    return err ? err->message : "";
}

static inline void error_free(Error *err) {
    free(err);
}

static inline char *g_strdup(const char *s) {
    if (!s) return NULL;
    const size_t n = strlen(s) + 1u;
    char *copy = (char *)malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

static inline char *g_strdup_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int needed = vsnprintf(NULL, 0u, fmt, ap);
    va_end(ap);
    if (needed < 0) return NULL;
    char *buf = (char *)malloc((size_t)needed + 1u);
    if (!buf) return NULL;
    va_start(ap, fmt);
    vsnprintf(buf, (size_t)needed + 1u, fmt, ap);
    va_end(ap);
    return buf;
}

static inline void g_free(void *ptr) {
    free(ptr);
}

typedef struct Object Object;

typedef char *(*QemuMockStrGetter)(Object *obj, Error **errp);
typedef void (*QemuMockStrSetter)(Object *obj, const char *value, Error **errp);

#define QEMU_MOCK_MAX_PROPS 16u

typedef struct QemuMockStrProp {
    const char        *name;
    QemuMockStrGetter  get;
    QemuMockStrSetter  set;
} QemuMockStrProp;

struct Object {
    const char      *type_name;
    QemuMockStrProp  str_props[QEMU_MOCK_MAX_PROPS];
    uint32_t         str_prop_count;
};

typedef struct DeviceState {
    Object parent_obj;
} DeviceState;

typedef struct PCIDevice PCIDevice;

typedef enum MemTxResult {
    MEMTX_OK = 0,
    MEMTX_ERROR = 1,
    MEMTX_DECODE_ERROR = 2,
    MEMTX_ACCESS_ERROR = 3,
} MemTxResult;

typedef enum DMADirection {
    DMA_DIRECTION_TO_DEVICE = 0,
    DMA_DIRECTION_FROM_DEVICE = 1,
} DMADirection;

typedef enum QemuMockIommuFaultReason {
    QEMU_MOCK_IOMMU_FAULT_NONE = 0,
    QEMU_MOCK_IOMMU_FAULT_UNMAPPED = 1,
    QEMU_MOCK_IOMMU_FAULT_UAF = 2,
    QEMU_MOCK_IOMMU_FAULT_PERM = 3,
    QEMU_MOCK_IOMMU_FAULT_CROSS_DOMAIN = 4,
} QemuMockIommuFaultReason;

typedef enum device_endian {
    DEVICE_LITTLE_ENDIAN = 0,
} device_endian;

typedef struct MemoryRegionOps {
    uint64_t (*read)(void *opaque, uint64_t addr, unsigned size);
    void (*write)(void *opaque, uint64_t addr, uint64_t data, unsigned size);
    device_endian endianness;
    struct {
        unsigned min_access_size;
        unsigned max_access_size;
    } impl;
} MemoryRegionOps;

typedef struct MemoryRegion {
    const MemoryRegionOps *ops;
    void                  *opaque;
    const char            *name;
    uint64_t               size;
} MemoryRegion;

#define PCI_ROM_SLOT    6
#define PCI_NUM_REGIONS 7

struct PCIDevice {
    DeviceState  parent_obj;
    uint8_t      config[4096];
    uint16_t     vendor_id;
    uint16_t     device_id;
    uint8_t      revision;
    uint16_t     class_id;
    const char  *romfile;
    bool         has_rom;
    MemoryRegion *bars[PCI_NUM_REGIONS];
    uint8_t      bar_types[PCI_NUM_REGIONS];
    bool         bar_sizing[PCI_NUM_REGIONS];
    bool         msi_enabled;
    uint32_t     last_msi_vector;
    uint32_t     msi_count;
    PCIDevice   *mock_fn0_peer;
    MemTxResult (*mock_dma_rw)(PCIDevice *dev, uint64_t addr, void *buf,
                               uint64_t len, DMADirection dir);
    void        *mock_dma_ctx;
    uint32_t     mock_iommu_domain_id;
    QemuMockIommuFaultReason last_dma_fault_reason;
    uint32_t     last_dma_fault_owner_domain;
};

typedef struct Property {
    const char *name;
    size_t      offset;
} Property;

typedef struct DeviceClass {
    void (*reset)(DeviceState *dev);
    const Property *props;
} DeviceClass;

typedef struct PCIDeviceClass {
    DeviceClass parent_class;
    void (*realize)(PCIDevice *dev, Error **errp);
    void (*exit)(PCIDevice *dev);
    uint32_t (*config_read)(PCIDevice *d, uint32_t addr, int len);
    void (*config_write)(PCIDevice *d, uint32_t addr, uint32_t val, int len);
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t  revision;
    uint16_t class_id;
} PCIDeviceClass;

typedef struct ObjectClass {
    PCIDeviceClass pci_class;
} ObjectClass;

typedef struct TypeInfo {
    const char *name;
    const char *parent;
    size_t      instance_size;
    void (*instance_init)(Object *obj);
    void (*class_init)(ObjectClass *klass, const void *data);
} TypeInfo;

/* Standard PCI configuration space register offsets & flags */
#define PCI_VENDOR_ID                       0x00u
#define PCI_DEVICE_ID                       0x02u
#define PCI_COMMAND                         0x04u
#define PCI_COMMAND_IO                      0x0001u
#define PCI_COMMAND_MEMORY                  0x0002u
#define PCI_COMMAND_MASTER                  0x0004u
#define PCI_STATUS                          0x06u
#define PCI_STATUS_CAP_LIST                 0x0010u
#define PCI_REVISION_ID                     0x08u
#define PCI_CLASS_DEVICE                    0x0Au
#define PCI_HEADER_TYPE                     0x0Eu
#define PCI_HEADER_TYPE_MULTI_FUNCTION      0x80u
#define PCI_BASE_ADDRESS_0                  0x10u
#define PCI_SUBSYSTEM_VENDOR_ID             0x2Cu
#define PCI_SUBSYSTEM_ID                    0x2Eu
#define PCI_ROM_ADDRESS                     0x30u
#define PCI_CAPABILITY_LIST                 0x34u

#define TYPE_PCI_DEVICE                     "pci-device"
#define PCI_BASE_ADDRESS_SPACE_MEMORY       0x00u
#define PCI_BASE_ADDRESS_MEM_TYPE_64        0x04u
#define PCI_BASE_ADDRESS_MEM_PREFETCH       0x08u
#define PCI_CLASS_DISPLAY_VGA               0x0300u
#define PCI_CLASS_MULTIMEDIA_AUDIO          0x0403u
#define OBJECT(obj)                         ((Object *)(obj))
#define DEVICE_CLASS(k)                     (&((k)->pci_class.parent_class))
#define PCI_DEVICE_CLASS(k)                 (&((k)->pci_class))
#define PCI_DEVICE(obj)                     ((PCIDevice *)(obj))
#define DEFINE_PROP_STRING(n, s, f)         { (n), offsetof(s, f) }
#define DEFINE_PROP_BOOL(n, s, f, d)        { (n), offsetof(s, f) }
#define DEFINE_PROP_UINT32(n, s, f, d)      { (n), offsetof(s, f) }
#define DEFINE_PROP_END_OF_LIST()           { NULL, 0u }
#define OBJECT_DECLARE_SIMPLE_TYPE(T, M)    \
    typedef struct T T;                     \
    static inline T *M(void *obj) { return (T *)obj; }
#define type_init(fn)                       /* invoked explicitly in CI test */
#define MEMTXATTRS_UNSPECIFIED              0u

/* Little-endian PCI config byte/word/long helpers */
static inline void pci_set_byte(uint8_t *cfg, uint8_t val) {
    cfg[0] = val;
}

static inline uint8_t pci_get_byte(const uint8_t *cfg) {
    return cfg[0];
}

static inline void pci_set_word(uint8_t *cfg, uint16_t val) {
    cfg[0] = (uint8_t)(val & 0xFFu);
    cfg[1] = (uint8_t)((val >> 8) & 0xFFu);
}

static inline uint16_t pci_get_word(const uint8_t *cfg) {
    return (uint16_t)cfg[0] | ((uint16_t)cfg[1] << 8);
}

static inline void pci_set_long(uint8_t *cfg, uint32_t val) {
    pci_set_word(cfg, (uint16_t)(val & 0xFFFFu));
    pci_set_word(cfg + 2u, (uint16_t)((val >> 16) & 0xFFFFu));
}

static inline uint32_t pci_get_long(const uint8_t *cfg) {
    return (uint32_t)pci_get_word(cfg) | ((uint32_t)pci_get_word(cfg + 2u) << 16);
}

static inline void pci_config_set_vendor_id(uint8_t *pci_config, uint16_t val) {
    pci_set_word(pci_config + PCI_VENDOR_ID, val);
}

static inline void pci_config_set_device_id(uint8_t *pci_config, uint16_t val) {
    pci_set_word(pci_config + PCI_DEVICE_ID, val);
}

static inline void pci_config_set_revision(uint8_t *pci_config, uint8_t val) {
    pci_set_byte(pci_config + PCI_REVISION_ID, val);
}

static inline void pci_config_set_class(uint8_t *pci_config, uint16_t val) {
    pci_set_word(pci_config + PCI_CLASS_DEVICE, val);
}

/* QOM dynamic string properties (mirrors QMP qom-set / qom-get) */
static inline void object_property_add_str(Object *obj, const char *name,
                                           QemuMockStrGetter get,
                                           QemuMockStrSetter set) {
    if (!obj || !name) return;
    for (uint32_t i = 0u; i < obj->str_prop_count; ++i) {
        if (strcmp(obj->str_props[i].name, name) == 0) {
            obj->str_props[i].get = get;
            obj->str_props[i].set = set;
            return;
        }
    }
    if (obj->str_prop_count < QEMU_MOCK_MAX_PROPS) {
        QemuMockStrProp *p = &obj->str_props[obj->str_prop_count++];
        p->name = name;
        p->get = get;
        p->set = set;
    }
}

static inline bool object_property_set_str(Object *obj, const char *name,
                                           const char *value, Error **errp) {
    if (!obj || !name || !value) {
        error_setg(errp, "invalid object_property_set_str arguments");
        return false;
    }
    for (uint32_t i = 0u; i < obj->str_prop_count; ++i) {
        if (strcmp(obj->str_props[i].name, name) == 0) {
            if (!obj->str_props[i].set) {
                error_setg(errp, "property '%s' is read-only", name);
                return false;
            }
            Error *local_err = NULL;
            obj->str_props[i].set(obj, value, &local_err);
            if (local_err) {
                if (errp && !*errp) *errp = local_err;
                else error_free(local_err);
                return false;
            }
            return true;
        }
    }
    error_setg(errp, "property '%s' not found", name);
    return false;
}

static inline char *object_property_get_str(Object *obj, const char *name, Error **errp) {
    if (!obj || !name) {
        error_setg(errp, "invalid object_property_get_str arguments");
        return NULL;
    }
    for (uint32_t i = 0u; i < obj->str_prop_count; ++i) {
        if (strcmp(obj->str_props[i].name, name) == 0) {
            if (!obj->str_props[i].get) {
                error_setg(errp, "property '%s' is write-only", name);
                return NULL;
            }
            return obj->str_props[i].get(obj, errp);
        }
    }
    error_setg(errp, "property '%s' not found", name);
    return NULL;
}

static inline Object *object_dynamic_cast(Object *obj, const char *type_name) {
    if (!obj || !type_name || !obj->type_name) return NULL;
    return strcmp(obj->type_name, type_name) == 0 ? obj : NULL;
}

static inline PCIDevice *pci_get_function_0(PCIDevice *pci_dev) {
    return pci_dev ? pci_dev->mock_fn0_peer : NULL;
}

static inline void memory_region_init_io(MemoryRegion *mr, Object *owner,
                                         const MemoryRegionOps *ops, void *opaque,
                                         const char *name, uint64_t size) {
    (void)owner;
    mr->ops = ops;
    mr->opaque = opaque;
    mr->name = name;
    mr->size = size;
}

static inline void memory_region_set_size(MemoryRegion *mr, uint64_t size) {
    if (mr) mr->size = size;
}

static inline void pci_register_bar(PCIDevice *d, int region_num, uint8_t type, MemoryRegion *mr) {
    if (!d || region_num < 0 || region_num >= PCI_NUM_REGIONS) return;
    d->bars[region_num] = mr;
    d->bar_types[region_num] = type;
    d->bar_sizing[region_num] = false;
    if (region_num == PCI_ROM_SLOT) {
        d->has_rom = true;
        pci_set_long(d->config + PCI_ROM_ADDRESS, 0u);
    } else {
        const uint32_t bar_off = PCI_BASE_ADDRESS_0 + (uint32_t)region_num * 4u;
        const uint32_t cur = pci_get_long(d->config + bar_off);
        pci_set_long(d->config + bar_off, (cur & ~0xFu) | (type & 0xFu));
    }
}

/* Standard PCI config space read/write with BAR sizing mask emulation */
static inline int qemu_mock_bar_for_cfg_off(const PCIDevice *d, uint32_t addr, bool *is_hi) {
    *is_hi = false;
    if (addr == PCI_ROM_ADDRESS && d->bars[PCI_ROM_SLOT] != NULL) {
        return PCI_ROM_SLOT;
    }
    if (addr >= PCI_BASE_ADDRESS_0 && addr < PCI_BASE_ADDRESS_0 + 24u && ((addr & 3u) == 0u)) {
        const int idx = (int)((addr - PCI_BASE_ADDRESS_0) / 4u);
        if (d->bars[idx] != NULL) {
            return idx;
        }
        if (idx > 0 && d->bars[idx - 1] != NULL &&
            (d->bar_types[idx - 1] & PCI_BASE_ADDRESS_MEM_TYPE_64) != 0u) {
            *is_hi = true;
            return idx - 1;
        }
    }
    return -1;
}

static inline uint32_t pci_default_read_config(PCIDevice *d, uint32_t addr, int len) {
    if (!d || len <= 0 || len > 4 || addr + (uint32_t)len > sizeof(d->config)) {
        return 0xFFFFFFFFu;
    }
    if (len == 4) {
        bool is_hi = false;
        const int region = qemu_mock_bar_for_cfg_off(d, addr, &is_hi);
        if (region >= 0 && d->bar_sizing[region] && d->bars[region] != NULL) {
            const uint64_t sz = d->bars[region]->size;
            const uint64_t mask = (sz > 0u) ? ~(sz - 1ULL) : 0ULL;
            if (region == PCI_ROM_SLOT) {
                return (uint32_t)(mask & 0xFFFFF800u);
            }
            if (is_hi) {
                return (uint32_t)(mask >> 32);
            }
            return ((uint32_t)(mask & 0xFFFFFFF0u)) | (d->bar_types[region] & 0xFu);
        }
    }
    uint32_t v = 0u;
    for (int i = 0; i < len; ++i) {
        v |= ((uint32_t)d->config[addr + (uint32_t)i]) << ((uint32_t)i * 8u);
    }
    return v;
}

static inline void pci_default_write_config(PCIDevice *d, uint32_t addr, uint32_t val, int len) {
    if (!d || len <= 0 || len > 4 || addr + (uint32_t)len > sizeof(d->config)) {
        return;
    }
    /* Vendor/Device ID are read-only */
    if (addr < 0x04u) return;

    if (len == 4) {
        bool is_hi = false;
        const int region = qemu_mock_bar_for_cfg_off(d, addr, &is_hi);
        if (region >= 0) {
            if (region == PCI_ROM_SLOT) {
                if ((val & 0xFFFFF800u) == 0xFFFFF800u) {
                    d->bar_sizing[region] = true;
                    return;
                }
                d->bar_sizing[region] = false;
            } else {
                const uint32_t probe_mask = is_hi ? 0xFFFFFFFFu : 0xFFFFFFF0u;
                if ((val & probe_mask) == probe_mask) {
                    d->bar_sizing[region] = true;
                    return;
                }
                d->bar_sizing[region] = false;
                if (!is_hi) {
                    val = (val & 0xFFFFFFF0u) | (d->bar_types[region] & 0xFu);
                }
            }
        }
    }
    for (int i = 0; i < len; ++i) {
        d->config[addr + (uint32_t)i] = (uint8_t)((val >> ((uint32_t)i * 8u)) & 0xFFu);
    }
}

static inline int msi_init(PCIDevice *dev, uint8_t offset, unsigned int nr_vectors,
                           bool msi64bit, bool msi_per_vector_mask, Error **errp) {
    (void)nr_vectors; (void)msi_per_vector_mask; (void)errp;
    if (dev) {
        dev->msi_enabled = true;
        if ((uint32_t)offset + 16u <= sizeof(dev->config)) {
            dev->config[offset + 0u] = 0x05u; /* PCI_CAP_ID_MSI */
            dev->config[offset + 1u] = dev->config[PCI_CAPABILITY_LIST];
            pci_set_word(dev->config + offset + 2u, msi64bit ? 0x0080u : 0x0000u);
            dev->config[PCI_CAPABILITY_LIST] = offset;
            const uint16_t st = pci_get_word(dev->config + PCI_STATUS);
            pci_set_word(dev->config + PCI_STATUS, (uint16_t)(st | PCI_STATUS_CAP_LIST));
        }
    }
    return 0;
}

static inline void msi_uninit(PCIDevice *dev) {
    if (dev) dev->msi_enabled = false;
}

static inline void msi_notify(PCIDevice *dev, unsigned int vector) {
    if (dev && dev->msi_enabled) {
        dev->last_msi_vector = vector;
        dev->msi_count++;
    }
}

static inline MemTxResult pci_dma_rw(PCIDevice *dev, uint64_t addr, void *buf,
                                     uint64_t len, DMADirection dir, uint32_t attrs) {
    (void)attrs;
    if (!dev) return MEMTX_ERROR;
    dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_NONE;
    dev->last_dma_fault_owner_domain = 0u;
    if (dev->mock_dma_rw) {
        return dev->mock_dma_rw(dev, addr, buf, len, dir);
    }
    dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_UNMAPPED;
    return MEMTX_DECODE_ERROR;
}

static inline void device_class_set_props(DeviceClass *dc, const Property *props) {
    if (dc) dc->props = props;
}

static inline void device_class_set_legacy_reset(DeviceClass *dc, void (*reset)(DeviceState *dev)) {
    if (dc) dc->reset = reset;
}

static inline void type_register_static(const TypeInfo *info) {
    (void)info;
}

/* ---- Multi-Domain intel-iommu AddressSpace Simulator (CI Mock Only) ---- */
#define QEMU_MOCK_IOMMU_MAX_DOMAINS    4u
#define QEMU_MOCK_IOMMU_MAX_MAPS       128u
#define QEMU_MOCK_IOMMU_MAX_TOMBSTONES 64u

typedef struct QemuMockIommuMap {
    bool     active;
    uint32_t domain_id;
    uint64_t iova;
    size_t   size;
    uint8_t *host_ptr;
    bool     readable;
    bool     writable;
} QemuMockIommuMap;

typedef struct QemuMockIommuTombstone {
    bool     valid;
    uint32_t domain_id;
    uint64_t iova;
    size_t   size;
} QemuMockIommuTombstone;

typedef struct QemuMockIommu {
    QemuMockIommuMap       maps[QEMU_MOCK_IOMMU_MAX_MAPS];
    QemuMockIommuTombstone tombstones[QEMU_MOCK_IOMMU_MAX_TOMBSTONES];
    uint32_t               tombstone_head;
    uint64_t               dma_reads;
    uint64_t               dma_writes;
    uint64_t               faults;
    QemuMockIommuFaultReason last_fault_reason;
    uint32_t               last_fault_domain;
    uint32_t               last_fault_owner_domain;
    uint64_t               last_fault_iova;
    uint64_t               last_fault_len;
    bool                   last_fault_is_write;
} QemuMockIommu;

static inline void qemu_mock_iommu_init(QemuMockIommu *iommu) {
    if (iommu) memset(iommu, 0, sizeof(*iommu));
}

static inline bool qemu_mock_iommu_map(QemuMockIommu *iommu, uint32_t domain_id,
                                       uint64_t iova, void *host_ptr, size_t size,
                                       bool readable, bool writable) {
    if (!iommu || !host_ptr || size == 0u || domain_id >= QEMU_MOCK_IOMMU_MAX_DOMAINS) {
        return false;
    }
    if (iova > UINT64_MAX - (uint64_t)size) return false;
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_MAPS; ++i) {
        const QemuMockIommuMap *m = &iommu->maps[i];
        if (!m->active || m->domain_id != domain_id) continue;
        if (iova < m->iova + m->size && iova + size > m->iova) {
            return false;
        }
    }
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_TOMBSTONES; ++i) {
        QemuMockIommuTombstone *t = &iommu->tombstones[i];
        if (t->valid && t->domain_id == domain_id &&
            iova < t->iova + t->size && iova + size > t->iova) {
            t->valid = false;
        }
    }
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_MAPS; ++i) {
        QemuMockIommuMap *m = &iommu->maps[i];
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

static inline bool qemu_mock_iommu_unmap(QemuMockIommu *iommu, uint32_t domain_id, uint64_t iova) {
    if (!iommu || domain_id >= QEMU_MOCK_IOMMU_MAX_DOMAINS) return false;
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_MAPS; ++i) {
        QemuMockIommuMap *m = &iommu->maps[i];
        if (m->active && m->domain_id == domain_id && m->iova == iova) {
            QemuMockIommuTombstone *t = &iommu->tombstones[iommu->tombstone_head];
            t->valid = true;
            t->domain_id = domain_id;
            t->iova = m->iova;
            t->size = m->size;
            iommu->tombstone_head = (iommu->tombstone_head + 1u) % QEMU_MOCK_IOMMU_MAX_TOMBSTONES;
            m->active = false;
            m->host_ptr = NULL;
            return true;
        }
    }
    return false;
}

static inline MemTxResult qemu_mock_iommu_dma_rw(PCIDevice *dev, uint64_t addr, void *buf,
                                                 uint64_t len, DMADirection dir) {
    if (!dev || !dev->mock_dma_ctx || !buf || len == 0u) {
        return MEMTX_ERROR;
    }
    QemuMockIommu *iommu = (QemuMockIommu *)dev->mock_dma_ctx;
    const uint32_t dom = dev->mock_iommu_domain_id;
    const bool is_write = (dir == DMA_DIRECTION_FROM_DEVICE);

    if (addr > UINT64_MAX - len) {
        dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_UNMAPPED;
        iommu->faults++;
        return MEMTX_DECODE_ERROR;
    }

    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_MAPS; ++i) {
        const QemuMockIommuMap *m = &iommu->maps[i];
        if (!m->active || m->domain_id != dom) continue;
        if (addr >= m->iova && len <= m->size && (addr - m->iova) <= (m->size - len)) {
            if ((is_write && !m->writable) || (!is_write && !m->readable)) {
                dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_PERM;
                iommu->faults++;
                iommu->last_fault_reason = QEMU_MOCK_IOMMU_FAULT_PERM;
                iommu->last_fault_domain = dom;
                iommu->last_fault_owner_domain = dom;
                iommu->last_fault_iova = addr;
                iommu->last_fault_len = len;
                iommu->last_fault_is_write = is_write;
                return MEMTX_ACCESS_ERROR;
            }
            const size_t off = (size_t)(addr - m->iova);
            if (is_write) {
                memcpy(m->host_ptr + off, buf, (size_t)len);
                iommu->dma_writes++;
            } else {
                memcpy(buf, m->host_ptr + off, (size_t)len);
                iommu->dma_reads++;
            }
            return MEMTX_OK;
        }
    }

    iommu->faults++;
    iommu->last_fault_domain = dom;
    iommu->last_fault_owner_domain = dom;
    iommu->last_fault_iova = addr;
    iommu->last_fault_len = len;
    iommu->last_fault_is_write = is_write;

    /* 1. Post-unmap UAF check */
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_TOMBSTONES; ++i) {
        const QemuMockIommuTombstone *t = &iommu->tombstones[i];
        if (t->valid && t->domain_id == dom &&
            addr < t->iova + t->size && addr + len > t->iova) {
            dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_UAF;
            iommu->last_fault_reason = QEMU_MOCK_IOMMU_FAULT_UAF;
            return MEMTX_ACCESS_ERROR;
        }
    }

    /* 2. Cross-domain access check (e.g. Func 1 accessing Func 0's IOVA) */
    for (uint32_t i = 0u; i < QEMU_MOCK_IOMMU_MAX_MAPS; ++i) {
        const QemuMockIommuMap *m = &iommu->maps[i];
        if (m->active && m->domain_id != dom &&
            addr < m->iova + m->size && addr + len > m->iova) {
            dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_CROSS_DOMAIN;
            dev->last_dma_fault_owner_domain = m->domain_id;
            iommu->last_fault_reason = QEMU_MOCK_IOMMU_FAULT_CROSS_DOMAIN;
            iommu->last_fault_owner_domain = m->domain_id;
            return MEMTX_ACCESS_ERROR;
        }
    }

    /* 3. Unmapped IOVA */
    dev->last_dma_fault_reason = QEMU_MOCK_IOMMU_FAULT_UNMAPPED;
    iommu->last_fault_reason = QEMU_MOCK_IOMMU_FAULT_UNMAPPED;
    return MEMTX_DECODE_ERROR;
}

static inline void qemu_mock_iommu_attach_dev(QemuMockIommu *iommu, PCIDevice *dev,
                                              uint32_t domain_id) {
    if (!dev) return;
    dev->mock_dma_ctx = iommu;
    dev->mock_iommu_domain_id = domain_id;
    dev->mock_dma_rw = iommu ? qemu_mock_iommu_dma_rw : NULL;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_QEMU_CI_MOCK_H */
