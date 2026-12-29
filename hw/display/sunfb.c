/*
 * QEMU models of two SBus display cards from Sun: bwtwo (monochrome) and
 * cgsix (GX, without its graphics engine)
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "ui/console.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"

#define TYPE_SUNFB "sunfb"
OBJECT_DECLARE_SIMPLE_TYPE(SunFBState, SUNFB)

struct SunFBState {
    SysBusDevice parent_obj;

    QemuConsole *con;
    qemu_irq irq;
    MemoryRegion vram, regs, dac, fhc, fbc;
    uint16_t width, height;
    bool mono;
    uint8_t rev;

    uint8_t bw_regs[0x20];
    uint32_t fhc_regs[0x800];
    uint32_t fbc_regs[0x800];
    uint8_t palette[256][3];
    uint8_t dac_regs[256];
    uint8_t dac_index, dac_state;
};

static bool sunfb_video_on(SunFBState *s)
{
    if (s->mono) {
        /* timing and video, and timing registers that are not all zero */
        return (s->bw_regs[0x10] & 0x60) == 0x60 && s->bw_regs[0x14];
    }
    return s->fhc_regs[0x1818 >> 2] & 0x400 && s->dac_regs[4] == 0xff;
}

static bool sunfb_update(void *opaque)
{
    SunFBState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    const uint8_t *vram = memory_region_get_ram_ptr(&s->vram);
    bool on = sunfb_video_on(s);

    for (int y = 0; y < s->height; y++) {
        uint32_t *line = (uint32_t *)((uint8_t *)surface_data(surface) +
                                      y * surface_stride(surface));

        for (int x = 0; x < s->width; x++) {
            uint32_t color = 0;

            if (on && s->mono) {
                /* A set bit is black */
                color = vram[y * s->width / 8 + x / 8] >> (7 - x % 8) & 1 ?
                        0 : 0xffffff;
            } else if (on) {
                const uint8_t *c = s->palette[vram[y * s->width + x]];
                color = c[0] << 16 | c[1] << 8 | c[2];
            }
            line[x] = color;
        }
    }
    qemu_console_update(s->con, 0, 0, s->width, s->height);
    return true;
}

static void sunfb_invalidate(void *opaque)
{
}

static const GraphicHwOps sunfb_ops = {
    .invalidate = sunfb_invalidate,
    .gfx_update = sunfb_update,
};

static uint64_t bw2_read(void *opaque, hwaddr addr, unsigned size)
{
    SunFBState *s = opaque;

    if (addr == 0x11) {
        /* 1600x1280 ECL, or multisync at 1152x900 and 76 Hz */
        return s->width == 1600 ? 0x53 : 0x64;
    }
    return s->bw_regs[addr];
}

static void bw2_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SunFBState *s = opaque;

    if (addr != 0x11) {
        s->bw_regs[addr] = val;
    }
}

static const MemoryRegionOps bw2_ops = {
    .read = bw2_read,
    .write = bw2_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

/* The DAC is on the upper 8 bits of the bus */
static uint64_t cg6_dac_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void cg6_dac_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    SunFBState *s = opaque;

    val >>= 24;
    switch (addr) {
    case 0:
        s->dac_index = val;
        s->dac_state = 0;
        break;
    case 4:
        s->palette[s->dac_index][s->dac_state++] = val;
        if (s->dac_state == 3) {
            s->dac_state = 0;
            s->dac_index++;
        }
        break;
    case 8:
        s->dac_regs[s->dac_index] = val;
        break;
    }
}

static const MemoryRegionOps cg6_dac_ops = {
    .read = cg6_dac_read,
    .write = cg6_dac_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t cg6_fhc_read(void *opaque, hwaddr addr, unsigned size)
{
    SunFBState *s = opaque;

    return s->fhc_regs[addr >> 2];
}

static void cg6_fhc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    SunFBState *s = opaque;

    if (addr == 0) {
        /* The upper bits are the type and the revision of the chip */
        val = (s->fhc_regs[0] & 0xfff00000) | (val & 0xfffff);
    }
    s->fhc_regs[addr >> 2] = val;
}

static const MemoryRegionOps cg6_fhc_ops = {
    .read = cg6_fhc_read,
    .write = cg6_fhc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t cg6_fbc_read(void *opaque, hwaddr addr, unsigned size)
{
    SunFBState *s = opaque;

    return s->fbc_regs[addr >> 2];
}

static void cg6_fbc_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    SunFBState *s = opaque;

    if (addr >= 0x800 && addr < 0x1000) {
        qemu_log_mask(LOG_UNIMP, "cgsix: no graphics engine, reg 0x%x\n",
                      (unsigned)addr);
    }
    s->fbc_regs[addr >> 2] = val;
}

static const MemoryRegionOps cg6_fbc_ops = {
    .read = cg6_fbc_read,
    .write = cg6_fbc_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void sunfb_reset(DeviceState *dev)
{
    SunFBState *s = SUNFB(dev);
    int res = s->width == 1024 ? 0 : s->width == 1152 ? 1 :
              s->width == 1280 ? 2 : 3;

    memset(s->bw_regs, 0, sizeof(s->bw_regs));
    memset(s->fhc_regs, 0, sizeof(s->fhc_regs));
    memset(s->fbc_regs, 0, sizeof(s->fbc_regs));
    memset(s->palette, 0, sizeof(s->palette));
    memset(s->dac_regs, 0, sizeof(s->dac_regs));
    s->fhc_regs[0] = 0x63000000 | s->rev << 20 | res << 11;
    /* The card has been set up, so the sync signals are on */
    s->fhc_regs[0x1818 >> 2] = 0x80;
}

static void sunfb_realize(DeviceState *dev, Error **errp)
{
    SunFBState *s = SUNFB(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    Object *obj = OBJECT(dev);

    /* Region 0 is always the picture */
    if (!memory_region_init_ram(&s->vram, obj, "sunfb.vram", 2 * MiB, errp)) {
        return;
    }
    sysbus_init_mmio(sbd, &s->vram);
    if (s->mono) {
        memory_region_init_io(&s->regs, obj, &bw2_ops, s, "bwtwo.regs", 0x20);
        sysbus_init_mmio(sbd, &s->regs);
    } else {
        memory_region_init_io(&s->dac, obj, &cg6_dac_ops, s, "cgsix.dac",
                              0x10);
        sysbus_init_mmio(sbd, &s->dac);
        memory_region_init_io(&s->fhc, obj, &cg6_fhc_ops, s, "cgsix.fhc",
                              0x2000);
        sysbus_init_mmio(sbd, &s->fhc);
        memory_region_init_io(&s->fbc, obj, &cg6_fbc_ops, s, "cgsix.fbc",
                              0x2000);
        sysbus_init_mmio(sbd, &s->fbc);
    }
    sysbus_init_irq(sbd, &s->irq);

    s->con = qemu_graphic_console_create(dev, 0, &sunfb_ops, s);
    qemu_console_resize(s->con, s->width, s->height);
}

static const Property sunfb_properties[] = {
    DEFINE_PROP_UINT16("width", SunFBState, width, 1152),
    DEFINE_PROP_UINT16("height", SunFBState, height, 900),
    DEFINE_PROP_BOOL("mono", SunFBState, mono, false),
    DEFINE_PROP_UINT8("revision", SunFBState, rev, 11),
};

static void sunfb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sunfb_realize;
    dc->desc = "Sun bwtwo or cgsix display";
    device_class_set_legacy_reset(dc, sunfb_reset);
    device_class_set_props(dc, sunfb_properties);
}

static const TypeInfo sunfb_info = {
    .name          = TYPE_SUNFB,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(SunFBState),
    .class_init    = sunfb_class_init,
};

static void sunfb_register_types(void)
{
    type_register_static(&sunfb_info);
}

type_init(sunfb_register_types)
