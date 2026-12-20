/*
 * Apple "Keywest" I2C controller, as found in UniNorth/Intrepid and KeyLargo
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_I2C_KEYWEST_I2C_H
#define HW_I2C_KEYWEST_I2C_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_KEYWEST_I2C "keywest-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(KeywestI2CState, KEYWEST_I2C)

#define KEYWEST_I2C_PORTS       2
#define KEYWEST_I2C_REGS        16
#define KEYWEST_I2C_MMIO_SIZE   0x1000

struct KeywestI2CState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    qemu_irq irq;
    I2CBus *bus[KEYWEST_I2C_PORTS];
    QEMUTimer *timer;

    /* registers, 16 bytes apart */
    uint8_t regs[KEYWEST_I2C_REGS];
    uint8_t status;
    uint8_t isr;

    uint8_t state;
    uint8_t pending;
    uint8_t port;           /* port of the open transfer */
    bool dumb_addressed;    /* manual mode: address byte sent */
};

/* The I2C bus of port n, to attach devices to */
I2CBus *keywest_i2c_bus(KeywestI2CState *s, unsigned n);

#endif
