/*
 * Apple Kauai ATA/100 controller
 *
 * The ATA-100 channel on the internal PCI bus of Macs with an Intrepid
 * or later UniNorth chip (Mac mini G4, PowerBook G4, iBook G4, eMac).
 * Its memory BAR holds a feature control register, one DBDMA channel and
 * the task file and timing registers that the MacIO ATA channels have.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/pci/pci_device.h"
#include "hw/misc/macio/macio.h"
#include "hw/ppc/mac_dbdma.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_KAUAI_ATA "kauai-ata"
OBJECT_DECLARE_SIMPLE_TYPE(KauaiATAState, KAUAI_ATA)

#define PCI_DEVICE_ID_APPLE_KAUAI_ATA   0x003b

#define KAUAI_BAR_SIZE      0x4000
#define KAUAI_FCR_OFFSET    0x0000      /* feature control */
#define KAUAI_DMA_OFFSET    0x1000      /* DBDMA channel */
#define KAUAI_IDE_OFFSET    0x2000      /* task file, as a MacIO channel */
#define KAUAI_CFG_OFFSET    0x2210      /* registers MacIO channels lack */
#define KAUAI_CFG_SIZE      0x20

#define KAUAI_FCR_UATA_ENABLE   0x00000001
#define KAUAI_FCR_UATA_RESET_N  0x00000002
#define KAUAI_FCR_UATA_MAGIC    0x00000004

struct KauaiATAState {
    PCIDevice parent_obj;

    MemoryRegion bar;
    MemoryRegion fcr_mem;
    MemoryRegion dma_mem;
    MemoryRegion cfg_mem;
    DBDMAState dbdma;
    MACIOIDEState ide;
    qemu_irq irq;

    uint32_t fcr;
    uint32_t cfg[KAUAI_CFG_SIZE / 4];
};

static uint64_t kauai_fcr_read(void *opaque, hwaddr addr, unsigned size)
{
    KauaiATAState *s = opaque;

    return addr ? 0 : s->fcr;
}

static void kauai_fcr_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    KauaiATAState *s = opaque;

    if (!addr) {
        trace_kauai_ata_fcr_write(val);
        s->fcr = val;
    }
}

static const MemoryRegionOps kauai_fcr_ops = {
    .read = kauai_fcr_read,
    .write = kauai_fcr_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* The Ultra DMA and polling timing registers, after the PIO one */
static uint64_t kauai_cfg_read(void *opaque, hwaddr addr, unsigned size)
{
    KauaiATAState *s = opaque;

    return s->cfg[addr >> 2];
}

static void kauai_cfg_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    KauaiATAState *s = opaque;

    s->cfg[addr >> 2] = val;
}

static const MemoryRegionOps kauai_cfg_ops = {
    .read = kauai_cfg_read,
    .write = kauai_cfg_write,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static void kauai_ata_realize(PCIDevice *d, Error **errp)
{
    KauaiATAState *s = KAUAI_ATA(d);
    SysBusDevice *sbd;

    d->config[PCI_INTERRUPT_PIN] = 1;
    s->irq = pci_allocate_irq(d);

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->dbdma), errp)) {
        return;
    }
    /* Only the first of the DBDMA device's channels is wired */
    sbd = SYS_BUS_DEVICE(&s->dbdma);
    memory_region_init_alias(&s->dma_mem, OBJECT(s), "kauai-ata-dbdma",
                             sysbus_mmio_get_region(sbd, 0), 0, 0x100);
    memory_region_add_subregion(&s->bar, KAUAI_DMA_OFFSET, &s->dma_mem);

    qdev_prop_set_uint32(DEVICE(&s->ide), "channel", 0);
    object_property_set_link(OBJECT(&s->ide), "dbdma", OBJECT(&s->dbdma),
                             &error_abort);
    macio_ide_register_dma(&s->ide);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->ide), errp)) {
        return;
    }
    /* The drive's interrupt is the PCI interrupt; DMA raises none */
    sysbus_connect_irq(SYS_BUS_DEVICE(&s->ide), 0, s->irq);
    memory_region_add_subregion(&s->bar, KAUAI_IDE_OFFSET, &s->ide.mem);
    memory_region_add_subregion_overlap(&s->bar, KAUAI_CFG_OFFSET,
                                        &s->cfg_mem, 1);

    pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar);
}

static void kauai_ata_exit(PCIDevice *d)
{
    KauaiATAState *s = KAUAI_ATA(d);

    qemu_free_irq(s->irq);
}

static void kauai_ata_reset(DeviceState *dev)
{
    KauaiATAState *s = KAUAI_ATA(dev);

    s->fcr = 0;
    memset(s->cfg, 0, sizeof(s->cfg));
}

static void kauai_ata_init(Object *obj)
{
    KauaiATAState *s = KAUAI_ATA(obj);

    memory_region_init(&s->bar, obj, "kauai-ata", KAUAI_BAR_SIZE);
    memory_region_init_io(&s->fcr_mem, obj, &kauai_fcr_ops, s,
                          "kauai-ata-fcr", 0x1000);
    memory_region_add_subregion(&s->bar, KAUAI_FCR_OFFSET, &s->fcr_mem);
    memory_region_init_io(&s->cfg_mem, obj, &kauai_cfg_ops, s,
                          "kauai-ata-cfg", KAUAI_CFG_SIZE);

    object_initialize_child(obj, "dbdma", &s->dbdma, TYPE_MAC_DBDMA);
    object_initialize_child(obj, "ide", &s->ide, TYPE_MACIO_IDE);
    qdev_prop_set_uint32(DEVICE(&s->ide), "addr", KAUAI_IDE_OFFSET);
}

static const VMStateDescription vmstate_kauai_ata = {
    .name = "kauai-ata",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, KauaiATAState),
        VMSTATE_UINT32(fcr, KauaiATAState),
        VMSTATE_UINT32_ARRAY(cfg, KauaiATAState, KAUAI_CFG_SIZE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void kauai_ata_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->realize = kauai_ata_realize;
    k->exit = kauai_ata_exit;
    k->vendor_id = PCI_VENDOR_ID_APPLE;
    k->device_id = PCI_DEVICE_ID_APPLE_KAUAI_ATA;
    k->class_id = PCI_CLASS_STORAGE_IDE;
    device_class_set_legacy_reset(dc, kauai_ata_reset);
    dc->vmsd = &vmstate_kauai_ata;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo kauai_ata_info = {
    .name = TYPE_KAUAI_ATA,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(KauaiATAState),
    .instance_init = kauai_ata_init,
    .class_init = kauai_ata_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void kauai_ata_register_types(void)
{
    type_register_static(&kauai_ata_info);
}

type_init(kauai_ata_register_types)
