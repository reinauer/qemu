/*
 * Am7930 sound chip, as the SPARCserver 600MP has it
 *
 * Copyright (c) 2026 Stefan Reinauer
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Only the way from the CPU to the loudspeaker: channel Bb, which takes a
 * mu-law sample every 125 us. There is no ISDN, no recording, and the filters
 * and gains have no effect.
 */

#include "qemu/osdep.h"
#include "qemu/audio.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_AM7930 "am7930"
OBJECT_DECLARE_SIMPLE_TYPE(AM7930State, AM7930)

#define SAMPLE_NS       125000
#define FIFO_SIZE       4096
#define MAX_DUE         80

/* Registers of the CPU, and the numbers of some of those behind them */
enum { REG_CR, REG_DR, REG_BB = 5 };
enum { INIT = 0x21, MCR1 = 0x41, MCR4 = 0x44, MMR2 = 0x6a };

#define IR_BBUF         0x10
#define INIT_ACTIVE     0x01
#define INIT_NO_INT     0x04
#define MCR4_INT        0x08
#define MMR2_LS         0x02

struct AM7930State {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *timer;
    int64_t next;
    AudioBackend *audio_be;
    SWVoiceOut *voice;

    uint8_t index;
    unsigned int due;
    uint8_t regs[256];
    int16_t fifo[FIFO_SIZE];
    unsigned int head, count;
};

static int16_t mulaw_to_linear(uint8_t u)
{
    int t;

    u = ~u;
    t = (((u & 0xf) << 3) + 0x84) << ((u >> 4) & 7);
    return u & 0x80 ? 0x84 - t : t - 0x84;
}

static bool am7930_running(AM7930State *s)
{
    return (s->regs[INIT] & 3) == INIT_ACTIVE && s->regs[MCR1];
}

static void am7930_update(AM7930State *s)
{
    qemu_set_irq(s->irq, s->due && !(s->regs[INIT] & INIT_NO_INT));
    if (am7930_running(s)) {
        if (!timer_pending(s->timer)) {
            s->next = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SAMPLE_NS;
            timer_mod(s->timer, s->next);
        }
    } else {
        timer_del(s->timer);
    }
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, am7930_running(s));
    }
}

/*
 * The timers of the host can be late by several samples. Count them, so that
 * the guest can catch up.
 */
static void am7930_tick(void *opaque)
{
    AM7930State *s = opaque;

    if ((s->regs[MCR4] & MCR4_INT) && s->due < MAX_DUE) {
        s->due++;
        qemu_set_irq(s->irq, !(s->regs[INIT] & INIT_NO_INT));
    }
    s->next += SAMPLE_NS;
    timer_mod(s->timer, s->next);
}

static void am7930_audio(void *opaque, int free)
{
    AM7930State *s = opaque;

    while (free >= 2 && s->count) {
        unsigned int n = MIN(s->count, FIFO_SIZE - s->head);

        n = MIN(n, free / 2);
        n = audio_be_write(s->audio_be, s->voice, &s->fifo[s->head], n * 2);
        if (!n) {
            break;
        }
        free -= n;
        s->head = (s->head + n / 2) % FIFO_SIZE;
        s->count -= n / 2;
    }
}

static uint64_t am7930_read(void *opaque, hwaddr addr, unsigned size)
{
    AM7930State *s = opaque;
    uint8_t val = 0;

    switch (addr) {
    case REG_CR:
        if (s->due) {
            s->due--;
            val = IR_BBUF;
        }
        am7930_update(s);
        break;
    case REG_DR:
        val = s->regs[s->index];
        break;
    case REG_BB:
        val = 0xff;
        break;
    }
    return val;
}

static void am7930_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    AM7930State *s = opaque;

    switch (addr) {
    case REG_CR:
        s->index = val;
        break;
    case REG_DR:
        s->regs[s->index] = val;
        am7930_update(s);
        break;
    case REG_BB:
        if (s->count < FIFO_SIZE) {
            s->fifo[(s->head + s->count++) % FIFO_SIZE] =
                s->regs[MMR2] & MMR2_LS ? mulaw_to_linear(val) : 0;
        }
        break;
    }
}

static const MemoryRegionOps am7930_ops = {
    .read = am7930_read,
    .write = am7930_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
};

static void am7930_reset(DeviceState *dev)
{
    AM7930State *s = AM7930(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->index = s->due = s->head = s->count = 0;
    am7930_update(s);
}

static void am7930_realize(DeviceState *dev, Error **errp)
{
    AM7930State *s = AM7930(dev);
    struct audsettings as = { 8000, 1, AUDIO_FORMAT_S16, HOST_BIG_ENDIAN };

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, am7930_tick, s);
    if (s->audio_be && audio_be_check(&s->audio_be, errp)) {
        s->voice = audio_be_open_out(s->audio_be, s->voice, "am7930", s,
                                     am7930_audio, &as);
    }
}

static void am7930_init(Object *obj)
{
    AM7930State *s = AM7930(obj);

    memory_region_init_io(&s->iomem, obj, &am7930_ops, s, "am7930", 8);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const Property am7930_properties[] = {
    DEFINE_AUDIO_PROPERTIES(AM7930State, audio_be),
};

static void am7930_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = am7930_realize;
    device_class_set_legacy_reset(dc, am7930_reset);
    device_class_set_props(dc, am7930_properties);
    set_bit(DEVICE_CATEGORY_SOUND, dc->categories);
}

static const TypeInfo am7930_info = {
    .name          = TYPE_AM7930,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(AM7930State),
    .instance_init = am7930_init,
    .class_init    = am7930_class_init,
};

static void am7930_register_types(void)
{
    type_register_static(&am7930_info);
}

type_init(am7930_register_types)
