/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * qemu_ci_mock.h: Minimal QEMU PCI/MemoryRegion header mock enabled ONLY when
 * compiling garnet_rdna4_qemu.c with -DGARNET_QEMU_CI_MOCK on Linux CI hosts
 * without a full QEMU source tree.
 */
#ifndef GARNET_QEMU_CI_MOCK_H
#define GARNET_QEMU_CI_MOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct Error Error;
typedef struct Object Object;
typedef struct DeviceState { int unused; } DeviceState;
typedef struct PCIDevice PCIDevice;

typedef enum MemTxResult {
    MEMTX_OK = 0,
    MEMTX_ERROR = 1,
} MemTxResult;

typedef enum DMADirection {
    DMA_DIRECTION_TO_DEVICE = 0,
    DMA_DIRECTION_FROM_DEVICE = 1,
} DMADirection;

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

struct PCIDevice {
    DeviceState parent_obj;
    uint8_t     config[4096];
    uint16_t    vendor_id;
    uint16_t    device_id;
    uint8_t     revision;
    uint16_t    class_id;
    MemoryRegion *bars[6];
    bool        msi_enabled;
    uint32_t    last_msi_vector;
    uint32_t    msi_count;
    MemTxResult (*mock_dma_rw)(PCIDevice *dev, uint64_t addr, void *buf,
                               uint64_t len, DMADirection dir);
    void       *mock_dma_ctx;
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
    void (*class_init)(ObjectClass *klass, void *data);
} TypeInfo;

#define TYPE_PCI_DEVICE                     "pci-device"
#define PCI_BASE_ADDRESS_SPACE_MEMORY       0x00u
#define PCI_BASE_ADDRESS_MEM_TYPE_64        0x04u
#define PCI_BASE_ADDRESS_MEM_PREFETCH       0x08u
#define PCI_CLASS_DISPLAY_VGA               0x0300u
#define PCI_CLASS_MULTIMEDIA_AUDIO          0x0403u
#define DEVICE_CLASS(k)                     (&((k)->pci_class.parent_class))
#define PCI_DEVICE_CLASS(k)                 (&((k)->pci_class))
#define PCI_DEVICE(obj)                     ((PCIDevice *)(obj))
#define DEFINE_PROP_STRING(n, s, f)         { (n), offsetof(s, f) }
#define DEFINE_PROP_END_OF_LIST()           { NULL, 0u }
#define OBJECT_DECLARE_SIMPLE_TYPE(T, M)    typedef struct T T;
#define type_init(fn)                       /* invoked explicitly in CI test */

static inline void memory_region_init_io(MemoryRegion *mr, Object *owner,
                                         const MemoryRegionOps *ops, void *opaque,
                                         const char *name, uint64_t size) {
    (void)owner;
    mr->ops = ops;
    mr->opaque = opaque;
    mr->name = name;
    mr->size = size;
}

static inline void pci_register_bar(PCIDevice *d, int region_num, uint8_t type, MemoryRegion *mr) {
    (void)type;
    if (d && region_num >= 0 && region_num < 6) {
        d->bars[region_num] = mr;
    }
}

static inline int msi_init(PCIDevice *dev, uint8_t offset, unsigned int nr_vectors,
                           bool msi64bit, bool msi_per_vector_mask, Error **errp) {
    (void)offset; (void)nr_vectors; (void)msi64bit; (void)msi_per_vector_mask; (void)errp;
    if (dev) dev->msi_enabled = true;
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
    if (dev && dev->mock_dma_rw) {
        return dev->mock_dma_rw(dev, addr, buf, len, dir);
    }
    return MEMTX_ERROR;
}

#define MEMTXATTRS_UNSPECIFIED 0u

static inline void device_class_set_props(DeviceClass *dc, const Property *props) {
    if (dc) dc->props = props;
}

static inline void type_register_static(const TypeInfo *info) {
    (void)info;
}

#endif /* GARNET_QEMU_CI_MOCK_H */
