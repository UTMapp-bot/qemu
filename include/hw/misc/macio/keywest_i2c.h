/*
 * Apple's "KeyWest" I2C controller, a part of the K2
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_MACIO_KEYWEST_I2C_H
#define HW_MISC_MACIO_KEYWEST_I2C_H

#include "hw/core/sysbus.h"
#include "hw/i2c/i2c.h"
#include "qom/object.h"

#define TYPE_KEYWEST_I2C "keywest-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(KeyWestI2CState, KEYWEST_I2C)

struct KeyWestI2CState {
    SysBusDevice parent_obj;

    MemoryRegion mem;
    I2CBus *bus;
    qemu_irq irq;
    QEMUTimer *byte_timer;

    uint8_t mode;
    uint8_t control;
    uint8_t status;
    uint8_t isr;
    uint8_t ier;
    uint8_t addr;
    uint8_t subaddr;
    uint8_t data;
    bool active;        /* a device has answered, and there was no stop yet */
    bool read_waits;    /* the first byte comes once ISR_ADDR is cleared */
    bool last_nak;      /* the last byte read was not acknowledged */
};

#endif
