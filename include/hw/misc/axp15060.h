/*
 * X-Powers AXP15060 power management chip
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_AXP15060_H
#define HW_MISC_AXP15060_H

#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_AXP15060 "axp15060"
OBJECT_DECLARE_SIMPLE_TYPE(AXP15060State, AXP15060)

#define AXP15060_NUM_REGS 0x50

struct AXP15060State {
    I2CSlave parent_obj;

    uint8_t regs[AXP15060_NUM_REGS];
    uint8_t reg;
    bool have_reg;
};

/* The voltage of ALDO1 to ALDO5 in mV, or 0 when the output is off */
unsigned int axp15060_aldo_mv(AXP15060State *s, unsigned int n);

#endif
