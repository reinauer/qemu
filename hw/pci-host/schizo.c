/*
 * Schizo and tomatillo PCI host bridges
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Both have two busses with registers, an IOMMU and interrupts of their own.
 * Each bus is a device here. The addresses and the interrupts of the slots
 * are those of a Sun Blade 1000 and a Sun Blade 1500. This does not model
 * error reporting, and interrupts go to the first CPU.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/pci/pci_device.h"
#include "hw/pci-host/schizo.h"
#include "hw/sparc/sparc64.h"
#include "cpu.h"

#define REG_IOMMU       0x0200
#define REG_IMAP        0x1000
#define REG_ICLR        0x1400
#define REG_FSYNC       0x2810

#define IMAP_VALID      0x80000000ULL
#define IMAP_INR        0x7ffULL

typedef struct PBMInfo {
    uint64_t regs, controller, sync, config, io, mem;
    unsigned int portid;
    uint8_t slot_ino[16];
} PBMInfo;

static const PBMInfo pbm_info[2][2] = {
    {
        {   /* pci@8,700000 */
            0x40004700000ULL, 0x40004410000ULL, 0,
            0x7ffee000000ULL, 0x7ffef000000ULL, 0x7fe00000000ULL, 8,
            { [1] = 0x0c, [2] = 0x10, [3] = 0x14, [5] = 0x1c, [6] = 0x18 },
        }, {    /* pci@8,600000 */
            0x40004600000ULL, 0, 0,
            0x7ffec000000ULL, 0x7ffed000000ULL, 0x7fd00000000ULL, 8,
            { [1] = 0x00, [4] = 0x04 },
        },
    }, {
        {   /* pci@1e,600000 */
            0x4000f600000ULL, 0x4000f410000ULL, 0x4000f780000ULL,
            0x7fe00000000ULL, 0x7fe01000000ULL, 0x7ff00000000ULL, 0x1e,
            { [1] = 0x00, [2] = 0x10, [3] = 0x0c, [4] = 0x08, [5] = 0x04 },
        }, {    /* pci@1f,700000 */
            0x4000ff00000ULL, 0x4000fc10000ULL, 0x4000ff80000ULL,
            0x7f600000000ULL, 0x7f601000000ULL, 0x7f700000000ULL, 0x1f,
            { [2] = 0x1c, [3] = 0x14 },
        },
    },
};

static const PBMInfo *pbm_get_info(SchizoPBMState *s)
{
    return &pbm_info[s->tomatillo][s->second];
}

static void pbm_check_irqs(SchizoPBMState *s)
{
    unsigned int ino;

    if (s->irq_request >= 0) {
        return;
    }
    for (ino = 0; ino < SCHIZO_NR_INO; ino++) {
        if ((s->irq_in >> ino & 1) && (s->regs[REG_IMAP / 8 + ino] &
                                       IMAP_VALID)) {
            s->irq_request = ino;
            sparc64_cpu_set_ivec_irq(s->cpu,
                                     pbm_get_info(s)->portid << 6 | ino, 1);
            return;
        }
    }
}

static void pbm_end_irq(SchizoPBMState *s, unsigned int ino)
{
    if (s->irq_request == ino) {
        s->irq_request = -1;
        sparc64_cpu_set_ivec_irq(s->cpu,
                                 pbm_get_info(s)->portid << 6 | ino, 0);
    }
}

static void pbm_set_irq(void *opaque, int ino, int level)
{
    SchizoPBMState *s = opaque;

    s->irq_in = deposit64(s->irq_in, ino, 1, !!level);
    pbm_check_irqs(s);
}

static int pbm_map_irq(PCIDevice *dev, int pin)
{
    BusState *bus = qdev_get_parent_bus(DEVICE(dev));
    SchizoPBMState *s = SCHIZO_PBM(bus->parent);

    return pbm_get_info(s)->slot_ino[PCI_SLOT(dev->devfn) & 0xf] + pin;
}

static uint64_t pbm_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    SchizoPBMState *s = opaque;
    uint64_t val = s->regs[addr / 8];

    if (addr >= REG_IMAP && addr < REG_IMAP + SCHIZO_NR_INO * 8) {
        /* The two halves of a tomatillo have the same number here */
        val &= ~IMAP_INR;
        val |= (pbm_get_info(s)->portid & (s->tomatillo ? 0x1e : 0x1f)) << 6;
        val |= (addr - REG_IMAP) / 8;
    }
    return val;
}

static void pbm_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    SchizoPBMState *s = opaque;
    unsigned int ino;

    s->regs[addr / 8] = val;
    if (addr >= REG_IMAP && addr < REG_IMAP + SCHIZO_NR_INO * 8) {
        if (!(val & IMAP_VALID)) {
            pbm_end_irq(s, (addr - REG_IMAP) / 8);
        }
        pbm_check_irqs(s);
    } else if (addr >= REG_ICLR && addr < REG_ICLR + SCHIZO_NR_INO * 8) {
        ino = (addr - REG_ICLR) / 8;
        if (!(val & 3)) {
            pbm_end_irq(s, ino);
            pbm_check_irqs(s);
        }
    } else if (addr == REG_FSYNC) {
        /* Nothing is in the streaming buffer, so tell that at once */
        address_space_stq_be(&address_space_memory, val & ~0x3fULL, ~0ULL,
                             MEMTXATTRS_UNSPECIFIED, NULL);
    }
}

static const MemoryRegionOps pbm_regs_ops = {
    .read = pbm_regs_read,
    .write = pbm_regs_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 8, .max_access_size = 8 },
    .impl = { .min_access_size = 8, .max_access_size = 8 },
};

/* Controller and synchronization registers: no errors, all DMA is done */
static uint64_t pbm_zero_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void pbm_zero_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
}

static const MemoryRegionOps pbm_zero_ops = {
    .read = pbm_zero_read,
    .write = pbm_zero_write,
    .endianness = DEVICE_BIG_ENDIAN,
};

static uint64_t pbm_config_read(void *opaque, hwaddr addr, unsigned size)
{
    return pci_data_read(PCI_HOST_BRIDGE(opaque)->bus, addr, size);
}

static void pbm_config_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    pci_data_write(PCI_HOST_BRIDGE(opaque)->bus, addr, val, size);
}

static const MemoryRegionOps pbm_config_ops = {
    .read = pbm_config_read,
    .write = pbm_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static AddressSpace *pbm_dma_iommu(PCIBus *bus, void *opaque, int devfn)
{
    return &((IOMMUState *)opaque)->iommu_as;
}

static const PCIIOMMUOps pbm_iommu_ops = {
    .get_address_space = pbm_dma_iommu,
};

static void pbm_reset(DeviceState *dev)
{
    SchizoPBMState *s = SCHIZO_PBM(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->irq_in = 0;
    s->irq_request = -1;
}

static void pbm_realize(DeviceState *dev, Error **errp)
{
    SchizoPBMState *s = SCHIZO_PBM(dev);
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    const PBMInfo *info = pbm_get_info(s);
    MemoryRegion *sysmem = get_system_memory();
    Object *obj = OBJECT(dev);

    s->cpu = SPARC_CPU(first_cpu);

    memory_region_init_io(&s->regs_mr, obj, &pbm_regs_ops, s, "pbm-regs",
                          s->tomatillo ? 0xb000 : SCHIZO_PBM_REGS);
    memory_region_add_subregion_overlap(&s->regs_mr, REG_IOMMU,
                    sysbus_mmio_get_region(SYS_BUS_DEVICE(s->iommu), 0), 1);
    memory_region_add_subregion(sysmem, info->regs, &s->regs_mr);
    if (info->controller) {
        memory_region_init_io(&s->controller_mr, obj, &pbm_zero_ops, s,
                              "pbm-controller", 0x8000);
        memory_region_add_subregion(sysmem, info->controller,
                                    &s->controller_mr);
    }
    if (info->sync) {
        memory_region_init_io(&s->sync_mr, obj, &pbm_zero_ops, s, "pbm-sync",
                              0x10000);
        memory_region_add_subregion(sysmem, info->sync, &s->sync_mr);
    }
    memory_region_init_io(&s->config_mr, obj, &pbm_config_ops, s,
                          "pbm-config", 0x1000000);
    memory_region_add_subregion(sysmem, info->config, &s->config_mr);
    memory_region_init(&s->ioport, obj, "pbm-ioport", 0x1000000);
    memory_region_add_subregion(sysmem, info->io, &s->ioport);
    memory_region_init(&s->mmio, obj, "pbm-mmio", 0x100000000ULL);
    memory_region_add_subregion(sysmem, info->mem, &s->mmio);

    phb->bus = pci_register_root_bus(dev, s->second ? "pciA" : "pciB",
                                     pbm_set_irq, pbm_map_irq, s,
                                     &s->mmio, &s->ioport, 0, SCHIZO_NR_INO,
                                     TYPE_PCI_BUS);
    pci_create_simple(phb->bus, 0,
                      s->tomatillo ? "tomatillo-pci" : "schizo-pci");
    pci_setup_iommu(phb->bus, &pbm_iommu_ops, s->iommu);
}

static void pbm_init(Object *obj)
{
    SchizoPBMState *s = SCHIZO_PBM(obj);

    /* For the devices of the board that are not on PCI */
    qdev_init_gpio_in_named(DEVICE(obj), pbm_set_irq, "pbm-irq",
                            SCHIZO_NR_INO);
    object_property_add_link(obj, "iommu", TYPE_SUN4U_IOMMU,
                             (Object **)&s->iommu,
                             qdev_prop_allow_set_link_before_realize, 0);
}

static const Property pbm_properties[] = {
    DEFINE_PROP_BOOL("tomatillo", SchizoPBMState, tomatillo, false),
    DEFINE_PROP_BOOL("second", SchizoPBMState, second, false),
};

static void pbm_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pbm_realize;
    device_class_set_legacy_reset(dc, pbm_reset);
    device_class_set_props(dc, pbm_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    dc->user_creatable = false;
}

static void pbm_pci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_SUN;
    k->device_id = (uintptr_t)data;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    DEVICE_CLASS(klass)->user_creatable = false;
}

static const InterfaceInfo pbm_pci_interfaces[] = {
    { INTERFACE_CONVENTIONAL_PCI_DEVICE },
    { },
};

static const TypeInfo schizo_types[] = {
    {
        .name          = TYPE_SCHIZO_PBM,
        .parent        = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(SchizoPBMState),
        .instance_init = pbm_init,
        .class_init    = pbm_class_init,
    }, {
        .name          = "schizo-pci",
        .parent        = TYPE_PCI_DEVICE,
        .class_init    = pbm_pci_class_init,
        .class_data    = (void *)0x8001,
        .interfaces    = pbm_pci_interfaces,
    }, {
        .name          = "tomatillo-pci",
        .parent        = TYPE_PCI_DEVICE,
        .class_init    = pbm_pci_class_init,
        .class_data    = (void *)0xa801,
        .interfaces    = pbm_pci_interfaces,
    },
};

DEFINE_TYPES(schizo_types)
