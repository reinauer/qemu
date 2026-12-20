/*
 * Apple "Keywest" I2C controller
 *
 * The I2C controller of Apple's UniNorth/Intrepid host bridges and of
 * their KeyLargo I/O controllers.  Its eight registers are 16 bytes
 * apart: mode, control, status, interrupt status, interrupt enable,
 * address, subaddress and data.  The mode register selects one of
 * several ports, each its own I2C bus, and how a transfer is done:
 * manual, standard, standard with subaddress, or combined.  Linux's
 * arch/powerpc/platforms/powermac/low_i2c.c drives it.
 *
 * A transfer step (address, a data byte, stop) completes a little after
 * it was asked for, so that the guest finds it as it would on the
 * hardware, after setting the acknowledge bit for the next byte.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/i2c/keywest_i2c.h"
#include "migration/vmstate.h"
#include "trace.h"

enum {
    KW_REG_MODE,
    KW_REG_CONTROL,
    KW_REG_STATUS,
    KW_REG_ISR,
    KW_REG_IER,
    KW_REG_ADDR,
    KW_REG_SUBADDR,
    KW_REG_DATA,
};

#define KW_MODE_MODE_MASK       0x0c
#define KW_MODE_DUMB            0x00
#define KW_MODE_STANDARD        0x04
#define KW_MODE_STANDARDSUB     0x08
#define KW_MODE_COMBINED        0x0c
#define KW_MODE_PORT_SHIFT      4

#define KW_CTL_AAK              0x01
#define KW_CTL_XADDR            0x02
#define KW_CTL_STOP             0x04
#define KW_CTL_START            0x08

#define KW_STAT_BUSY            0x01
#define KW_STAT_LAST_AAK        0x02
#define KW_STAT_LAST_RW         0x04
#define KW_STAT_SDA             0x08
#define KW_STAT_SCL             0x10

#define KW_IRQ_DATA             0x01
#define KW_IRQ_ADDR             0x02
#define KW_IRQ_STOP             0x04
#define KW_IRQ_START            0x08
#define KW_IRQ_MASK             0x0f

/* time one transfer step takes */
#define KW_STEP_NS              (20 * SCALE_US)

enum {
    KW_STATE_IDLE,
    KW_STATE_READ,
    KW_STATE_WRITE,
    KW_STATE_DUMB,
};

enum {
    KW_DO_NOTHING,
    KW_DO_ADDR,
    KW_DO_READ,
    KW_DO_WRITE,
    KW_DO_STOP,
    KW_DO_START,
    KW_DO_DUMB_BYTE,
};

I2CBus *keywest_i2c_bus(KeywestI2CState *s, unsigned n)
{
    assert(n < KEYWEST_I2C_PORTS);
    return s->bus[n];
}

static void kw_update_irq(KeywestI2CState *s)
{
    qemu_set_irq(s->irq, (s->isr & s->regs[KW_REG_IER] & KW_IRQ_MASK) != 0);
}

static I2CBus *kw_port_bus(KeywestI2CState *s)
{
    unsigned port = s->regs[KW_REG_MODE] >> KW_MODE_PORT_SHIFT;

    if (port >= KEYWEST_I2C_PORTS) {
        qemu_log_mask(LOG_GUEST_ERROR, "keywest-i2c: no port %u\n", port);
        return NULL;
    }
    s->port = port;
    return s->bus[port];
}

static bool kw_open(KeywestI2CState *s)
{
    return s->state != KW_STATE_IDLE &&
           !(s->state == KW_STATE_DUMB && !s->dumb_addressed);
}

/* end the open transfer, as the controller does after a NAK */
static void kw_stop(KeywestI2CState *s)
{
    if (kw_open(s)) {
        i2c_end_transfer(s->bus[s->port]);
    }
    s->state = KW_STATE_IDLE;
    s->dumb_addressed = false;
    s->status &= ~KW_STAT_BUSY;
    s->isr |= KW_IRQ_STOP;
}

static void kw_set_ack(KeywestI2CState *s, bool nak)
{
    if (nak) {
        s->status &= ~KW_STAT_LAST_AAK;
    } else {
        s->status |= KW_STAT_LAST_AAK;
    }
}

static void kw_do_addr(KeywestI2CState *s)
{
    uint8_t addr = s->regs[KW_REG_ADDR];
    bool recv = addr & 1;
    I2CBus *bus = kw_port_bus(s);
    int nak = 1;

    if (s->state != KW_STATE_IDLE) {
        kw_stop(s);
        s->isr &= ~KW_IRQ_STOP;
    }
    if (bus) {
        switch (s->regs[KW_REG_MODE] & KW_MODE_MODE_MASK) {
        case KW_MODE_STANDARDSUB:
        case KW_MODE_COMBINED:
            nak = i2c_start_transfer(bus, addr >> 1, false);
            if (!nak) {
                nak = i2c_send(bus, s->regs[KW_REG_SUBADDR]);
                if (!nak && recv) {
                    nak = i2c_start_transfer(bus, addr >> 1, true);
                }
                if (nak) {
                    i2c_end_transfer(bus);
                }
            }
            break;
        default:
            nak = i2c_start_transfer(bus, addr >> 1, recv);
            break;
        }
    }
    trace_keywest_i2c_addr(DEVICE(s)->canonical_path, s->port, addr >> 1,
                           recv, nak);

    kw_set_ack(s, nak);
    if (recv) {
        s->status |= KW_STAT_LAST_RW;
    } else {
        s->status &= ~KW_STAT_LAST_RW;
    }
    s->isr |= KW_IRQ_ADDR;
    if (nak) {
        s->state = KW_STATE_IDLE;
        s->isr |= KW_IRQ_STOP;
    } else {
        s->state = recv ? KW_STATE_READ : KW_STATE_WRITE;
        s->status |= KW_STAT_BUSY;
    }
}

static void kw_do_read(KeywestI2CState *s)
{
    I2CBus *bus = s->bus[s->port];

    s->regs[KW_REG_DATA] = i2c_recv(bus);
    trace_keywest_i2c_data(s->port, s->regs[KW_REG_DATA], true);
    if (!(s->regs[KW_REG_CONTROL] & KW_CTL_AAK)) {
        /* the last byte: the controller sends a NAK and stops */
        i2c_nack(bus);
        kw_stop(s);
    }
    s->isr |= KW_IRQ_DATA;
}

static void kw_do_write(KeywestI2CState *s)
{
    int nak = i2c_send(s->bus[s->port], s->regs[KW_REG_DATA]);

    trace_keywest_i2c_data(s->port, s->regs[KW_REG_DATA], false);
    kw_set_ack(s, nak);
    s->isr |= KW_IRQ_DATA;
    if (nak) {
        kw_stop(s);
    }
}

/*
 * Manual mode: the guest makes the start condition, sends the address
 * byte and then the data bytes one by one, and makes the stop condition.
 */
static void kw_do_dumb_byte(KeywestI2CState *s)
{
    uint8_t b = s->regs[KW_REG_DATA];
    I2CBus *bus;
    int nak = 1;

    if (s->state != KW_STATE_DUMB) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "keywest-i2c: data without start in manual mode\n");
    } else if (!s->dumb_addressed) {
        bus = kw_port_bus(s);
        if (bus) {
            nak = i2c_start_transfer(bus, b >> 1, b & 1);
            s->dumb_addressed = !nak;
        }
        trace_keywest_i2c_addr(DEVICE(s)->canonical_path, s->port, b >> 1,
                               b & 1, nak);
    } else if (s->status & KW_STAT_LAST_RW) {
        s->regs[KW_REG_DATA] = i2c_recv(s->bus[s->port]);
        nak = 0;
    } else {
        nak = i2c_send(s->bus[s->port], b);
        trace_keywest_i2c_data(s->port, b, false);
    }
    kw_set_ack(s, nak);
    s->isr |= KW_IRQ_DATA;
}

static void kw_run(KeywestI2CState *s)
{
    uint8_t action = s->pending;

    s->pending = KW_DO_NOTHING;
    switch (action) {
    case KW_DO_ADDR:
        kw_do_addr(s);
        break;
    case KW_DO_READ:
        if (s->state == KW_STATE_READ) {
            kw_do_read(s);
        }
        break;
    case KW_DO_WRITE:
        if (s->state == KW_STATE_WRITE) {
            kw_do_write(s);
        }
        break;
    case KW_DO_STOP:
        kw_stop(s);
        break;
    case KW_DO_START:
        if (kw_open(s)) {
            /* a repeated start */
            i2c_end_transfer(s->bus[s->port]);
        }
        s->state = KW_STATE_DUMB;
        s->dumb_addressed = false;
        s->status |= KW_STAT_BUSY;
        s->isr |= KW_IRQ_START;
        break;
    case KW_DO_DUMB_BYTE:
        kw_do_dumb_byte(s);
        break;
    }
    kw_update_irq(s);
}

static void kw_timer(void *opaque)
{
    kw_run(opaque);
}

static void kw_schedule(KeywestI2CState *s, uint8_t action)
{
    if (s->pending != KW_DO_NOTHING) {
        timer_del(s->timer);
        kw_run(s);
    }
    s->pending = action;
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + KW_STEP_NS);
}

static uint64_t kw_read(void *opaque, hwaddr addr, unsigned size)
{
    KeywestI2CState *s = opaque;
    unsigned reg = (addr >> 4) & (KEYWEST_I2C_REGS - 1);
    uint8_t val;

    switch (reg) {
    case KW_REG_STATUS:
        val = s->status | KW_STAT_SDA | KW_STAT_SCL;
        break;
    case KW_REG_ISR:
        val = s->isr;
        break;
    default:
        val = s->regs[reg];
        break;
    }
    trace_keywest_i2c_read(addr, val);
    return val;
}

static void kw_write(void *opaque, hwaddr addr, uint64_t val64, unsigned size)
{
    KeywestI2CState *s = opaque;
    unsigned reg = (addr >> 4) & (KEYWEST_I2C_REGS - 1);
    uint8_t val = val64;

    trace_keywest_i2c_write(addr, val);
    switch (reg) {
    case KW_REG_CONTROL:
        /* only the acknowledge bit stays; the others start an action */
        s->regs[reg] = val & KW_CTL_AAK;
        if (val & KW_CTL_XADDR) {
            kw_schedule(s, KW_DO_ADDR);
        } else if (val & KW_CTL_START) {
            kw_schedule(s, KW_DO_START);
        } else if (val & KW_CTL_STOP) {
            kw_schedule(s, KW_DO_STOP);
        }
        break;
    case KW_REG_STATUS:
        break;
    case KW_REG_ISR:
        s->isr &= ~val;
        /* the next byte of a read starts once the last one is taken */
        if ((val & (KW_IRQ_ADDR | KW_IRQ_DATA)) &&
            s->state == KW_STATE_READ) {
            kw_schedule(s, KW_DO_READ);
        }
        kw_update_irq(s);
        break;
    case KW_REG_IER:
        s->regs[reg] = val;
        kw_update_irq(s);
        break;
    case KW_REG_DATA:
        s->regs[reg] = val;
        if (s->state == KW_STATE_WRITE) {
            kw_schedule(s, KW_DO_WRITE);
        } else if (s->state == KW_STATE_DUMB) {
            kw_schedule(s, KW_DO_DUMB_BYTE);
        }
        break;
    default:
        s->regs[reg] = val;
        break;
    }
}

static const MemoryRegionOps kw_ops = {
    .read = kw_read,
    .write = kw_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void kw_reset(DeviceState *dev)
{
    KeywestI2CState *s = KEYWEST_I2C(dev);

    timer_del(s->timer);
    if (kw_open(s)) {
        i2c_end_transfer(s->bus[s->port]);
    }
    memset(s->regs, 0, sizeof(s->regs));
    s->status = 0;
    s->isr = 0;
    s->state = KW_STATE_IDLE;
    s->pending = KW_DO_NOTHING;
    s->port = 0;
    s->dumb_addressed = false;
    kw_update_irq(s);
}

static void kw_realize(DeviceState *dev, Error **errp)
{
    KeywestI2CState *s = KEYWEST_I2C(dev);
    int i;

    for (i = 0; i < KEYWEST_I2C_PORTS; i++) {
        g_autofree char *name = g_strdup_printf("i2c.%d", i);
        s->bus[i] = i2c_init_bus(dev, name);
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, kw_timer, s);
    memory_region_init_io(&s->mmio, OBJECT(dev), &kw_ops, s, TYPE_KEYWEST_I2C,
                          KEYWEST_I2C_MMIO_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static const VMStateDescription vmstate_keywest_i2c = {
    .name = TYPE_KEYWEST_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(regs, KeywestI2CState, KEYWEST_I2C_REGS),
        VMSTATE_UINT8(status, KeywestI2CState),
        VMSTATE_UINT8(isr, KeywestI2CState),
        VMSTATE_UINT8(state, KeywestI2CState),
        VMSTATE_UINT8(pending, KeywestI2CState),
        VMSTATE_UINT8(port, KeywestI2CState),
        VMSTATE_BOOL(dumb_addressed, KeywestI2CState),
        VMSTATE_TIMER_PTR(timer, KeywestI2CState),
        VMSTATE_END_OF_LIST()
    }
};

static void kw_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = kw_realize;
    device_class_set_legacy_reset(dc, kw_reset);
    dc->vmsd = &vmstate_keywest_i2c;
    dc->desc = "Apple Keywest I2C controller";
}

static const TypeInfo kw_info = {
    .name          = TYPE_KEYWEST_I2C,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(KeywestI2CState),
    .class_init    = kw_class_init,
};

static void kw_register_types(void)
{
    type_register_static(&kw_info);
}

type_init(kw_register_types)
