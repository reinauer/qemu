/*
 * X-Powers AXP15060 power management chip
 *
 * The registers of the regulators, as far as they are known from
 * drivers/regulator/axp20x-regulator.c in Linux.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/misc/axp15060.h"
#include "migration/vmstate.h"

#define PWR_OUT_CTRL1   0x10
#define PWR_OUT_CTRL2   0x11
#define PWR_OUT_CTRL3   0x12
#define DCDC1_V_CTRL    0x13
#define DCDC2_V_CTRL    0x14
#define ALDO1_V_CTRL    0x19
#define ALDO2_V_CTRL    0x20
#define ALDO4_V_CTRL    0x22

unsigned int axp15060_aldo_mv(AXP15060State *s, unsigned int n)
{
    unsigned int reg = n == 1 ? ALDO1_V_CTRL : ALDO2_V_CTRL + n - 2;

    assert(n >= 1 && n <= 5);
    if (!(s->regs[PWR_OUT_CTRL2] & (1 << (n - 1)))) {
        return 0;
    }
    return MIN(700 + 100 * (s->regs[reg] & 0x1f), 3300);
}

static int axp15060_event(I2CSlave *i2c, enum i2c_event event)
{
    AXP15060State *s = AXP15060(i2c);

    if (event == I2C_START_SEND) {
        s->have_reg = false;
    }
    return 0;
}

static uint8_t axp15060_rx(I2CSlave *i2c)
{
    AXP15060State *s = AXP15060(i2c);
    uint8_t reg = s->reg++;

    return reg < AXP15060_NUM_REGS ? s->regs[reg] : 0;
}

static int axp15060_tx(I2CSlave *i2c, uint8_t data)
{
    AXP15060State *s = AXP15060(i2c);

    if (!s->have_reg) {
        s->reg = data;
        s->have_reg = true;
        return 0;
    }
    if (s->reg < AXP15060_NUM_REGS) {
        s->regs[s->reg] = data;
    } else {
        qemu_log_mask(LOG_UNIMP, "axp15060: write to register 0x%02x\n",
                      s->reg);
    }
    s->reg++;
    return 0;
}

static void axp15060_reset_hold(Object *obj, ResetType type)
{
    AXP15060State *s = AXP15060(obj);

    memset(s->regs, 0, sizeof(s->regs));
    s->reg = 0;
    s->have_reg = false;
    /*
     * What the board needs to start: 3.3 V, the CPU, and the eMMC with
     * 1.8 V. The other outputs are off until somebody wants them.
     */
    s->regs[PWR_OUT_CTRL1] = 0x3f;
    s->regs[PWR_OUT_CTRL2] = 0x08;
    s->regs[DCDC1_V_CTRL] = 0x12;
    s->regs[DCDC2_V_CTRL] = 0x28;
    s->regs[ALDO4_V_CTRL] = 0x0b;
}

static const VMStateDescription vmstate_axp15060 = {
    .name = TYPE_AXP15060,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, AXP15060State),
        VMSTATE_UINT8_ARRAY(regs, AXP15060State, AXP15060_NUM_REGS),
        VMSTATE_UINT8(reg, AXP15060State),
        VMSTATE_BOOL(have_reg, AXP15060State),
        VMSTATE_END_OF_LIST()
    }
};

static void axp15060_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    I2CSlaveClass *isc = I2C_SLAVE_CLASS(oc);

    RESETTABLE_CLASS(oc)->phases.hold = axp15060_reset_hold;
    dc->vmsd = &vmstate_axp15060;
    isc->event = axp15060_event;
    isc->recv = axp15060_rx;
    isc->send = axp15060_tx;
}

static const TypeInfo axp15060_types[] = {
    {
        .name = TYPE_AXP15060,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(AXP15060State),
        .class_init = axp15060_class_init,
    },
};

DEFINE_TYPES(axp15060_types)
