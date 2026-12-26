/*
 * Apple's "KeyWest" I2C controller, a part of the K2
 *
 * The registers are bytes, 16 bytes apart. The guest starts a transfer by
 * setting XADDR; what follows moves on each time it clears the interrupt of the
 * step before (see drivers/macintosh/.../low_i2c.c in Linux). The mode without
 * XADDR, in which software drives the bus, is only for Apple's firmware and not
 * implemented.
 *
 * Based on the model by cat7, https://github.com/cat7/qemu
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/misc/macio/keywest_i2c.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "trace.h"

enum {
    REG_MODE,
    REG_CONTROL,
    REG_STATUS,
    REG_ISR,
    REG_IER,
    REG_ADDR,
    REG_SUBADDR,
    REG_DATA,
};

#define MODE_MASK           0x0c
#define MODE_STANDARD       0x04
#define MODE_STANDARDSUB    0x08
#define MODE_COMBINED       0x0c

#define CONTROL_AAK         0x01
#define CONTROL_XADDR       0x02
#define CONTROL_STOP        0x04

#define STATUS_BUSY         0x01
#define STATUS_LAST_AAK     0x02
#define STATUS_LAST_RW      0x04
#define STATUS_SDA          0x08
#define STATUS_SCL          0x10

#define ISR_DATA            0x01
#define ISR_ADDR            0x02
#define ISR_STOP            0x04
#define ISR_MASK            0x0f

/* A byte with its acknowledge bit at 100 kHz */
#define BYTE_NS             (90 * SCALE_US)

static void keywest_i2c_update_irq(KeyWestI2CState *s)
{
    qemu_set_irq(s->irq, (s->isr & s->ier) != 0);
}

static void keywest_i2c_stop(KeyWestI2CState *s)
{
    if (s->active) {
        i2c_end_transfer(s->bus);
        s->active = false;
    }
    timer_del(s->byte_timer);
    s->read_waits = false;
    s->status &= ~STATUS_BUSY;
    /* XADDR and STOP act when they are set, so they must be seen to be */
    s->control = 0;
}

/* Returns whether a device has answered */
static bool keywest_i2c_send_address(KeyWestI2CState *s)
{
    int mode = s->mode & MODE_MASK;
    uint8_t dev = s->addr >> 1;
    bool read = s->addr & 1;

    if (!mode) {
        qemu_log_mask(LOG_UNIMP, "keywest-i2c: mode without addressing\n");
        return false;
    }
    /* The combined mode writes the subaddress and then turns to reading */
    if (i2c_start_transfer(s->bus, dev, read && mode != MODE_COMBINED)) {
        return false;
    }
    if (mode != MODE_STANDARD && i2c_send(s->bus, s->subaddr)) {
        return false;
    }
    if (mode == MODE_COMBINED && read) {
        return !i2c_start_transfer(s->bus, dev, true);
    }
    return true;
}

static void keywest_i2c_start(KeyWestI2CState *s)
{
    if (s->active) {
        i2c_end_transfer(s->bus);
    }
    timer_del(s->byte_timer);
    s->active = keywest_i2c_send_address(s);
    s->read_waits = s->active && (s->addr & 1);
    s->status = 0;
    if (s->addr & 1) {
        s->status |= STATUS_LAST_RW;
    }
    s->isr |= ISR_ADDR;
    if (s->active) {
        s->status |= STATUS_BUSY | STATUS_LAST_AAK;
    } else {
        /* The controller stops the transfer by itself */
        i2c_end_transfer(s->bus);
        keywest_i2c_stop(s);
        s->isr |= ISR_STOP;
    }
}

static void keywest_i2c_read_byte(KeyWestI2CState *s)
{
    s->data = i2c_recv(s->bus);
    s->status |= STATUS_LAST_AAK;
    s->last_nak = !(s->control & CONTROL_AAK);
    s->isr |= ISR_DATA;
}

/*
 * The interrupt for a byte comes when it is on the bus, and not at once: the
 * guest writes the next one before it clears the interrupt of the last one.
 */
static void keywest_i2c_byte_wait(KeyWestI2CState *s)
{
    timer_mod(s->byte_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BYTE_NS);
}

static void keywest_i2c_byte_timer(void *opaque)
{
    KeyWestI2CState *s = opaque;

    if (s->addr & 1) {
        keywest_i2c_read_byte(s);
    } else if (!i2c_send(s->bus, s->data)) {
        s->status |= STATUS_LAST_AAK;
        s->isr |= ISR_DATA;
    } else {
        s->status &= ~STATUS_LAST_AAK;
        keywest_i2c_stop(s);
        s->isr |= ISR_DATA | ISR_STOP;
    }
    keywest_i2c_update_irq(s);
}

/* The guest has seen the interrupts in cleared: go on with the next step */
static void keywest_i2c_next(KeyWestI2CState *s, uint8_t cleared)
{
    if (!s->active) {
        return;
    }
    if ((cleared & ISR_ADDR) && s->read_waits) {
        s->read_waits = false;
        keywest_i2c_read_byte(s);
    } else if ((cleared & ISR_DATA) && (s->addr & 1)) {
        if (s->last_nak) {
            keywest_i2c_stop(s);
            s->isr |= ISR_STOP;
        } else {
            keywest_i2c_byte_wait(s);
        }
    }
}

static uint64_t keywest_i2c_read(void *opaque, hwaddr addr, unsigned size)
{
    KeyWestI2CState *s = opaque;
    uint8_t val = 0;

    switch (addr >> 4) {
    case REG_MODE:
        val = s->mode;
        break;
    case REG_CONTROL:
        val = s->control;
        break;
    case REG_STATUS:
        val = s->status | STATUS_SDA | STATUS_SCL;
        break;
    case REG_ISR:
        /* Drivers give up soon, so do not let them wait for a late timer */
        if (timer_pending(s->byte_timer) &&
            timer_expired(s->byte_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL))) {
            timer_del(s->byte_timer);
            keywest_i2c_byte_timer(s);
        }
        val = s->isr;
        break;
    case REG_IER:
        val = s->ier;
        break;
    case REG_ADDR:
        val = s->addr;
        break;
    case REG_SUBADDR:
        val = s->subaddr;
        break;
    case REG_DATA:
        val = s->data;
        break;
    }
    trace_keywest_i2c_read(addr, val);
    return val;
}

static void keywest_i2c_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    KeyWestI2CState *s = opaque;
    uint8_t val = value, set;

    trace_keywest_i2c_write(addr, val);

    switch (addr >> 4) {
    case REG_MODE:
        s->mode = val;
        break;
    case REG_CONTROL:
        set = val & ~s->control;
        s->control = val;
        if (set & CONTROL_XADDR) {
            keywest_i2c_start(s);
        }
        if (set & CONTROL_STOP) {
            keywest_i2c_stop(s);
            s->isr |= ISR_STOP;
        }
        break;
    case REG_ISR:
        val &= s->isr;
        s->isr &= ~val;
        keywest_i2c_next(s, val);
        break;
    case REG_IER:
        s->ier = val & ISR_MASK;
        break;
    case REG_ADDR:
        s->addr = val;
        break;
    case REG_SUBADDR:
        s->subaddr = val;
        break;
    case REG_DATA:
        s->data = val;
        if (s->active && !(s->addr & 1)) {
            keywest_i2c_byte_wait(s);
        }
        break;
    }
    keywest_i2c_update_irq(s);
}

static const MemoryRegionOps keywest_i2c_ops = {
    .read = keywest_i2c_read,
    .write = keywest_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void keywest_i2c_reset(DeviceState *dev)
{
    KeyWestI2CState *s = KEYWEST_I2C(dev);

    keywest_i2c_stop(s);
    s->mode = 0;
    s->status = 0;
    s->isr = 0;
    s->ier = 0;
    s->addr = 0;
    s->subaddr = 0;
    s->data = 0;
    s->last_nak = false;
    keywest_i2c_update_irq(s);
}

static void keywest_i2c_init(Object *obj)
{
    KeyWestI2CState *s = KEYWEST_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
    memory_region_init_io(&s->mem, obj, &keywest_i2c_ops, s,
                          "keywest-i2c", 0x1000);
    sysbus_init_mmio(sbd, &s->mem);
    sysbus_init_irq(sbd, &s->irq);
}

static void keywest_i2c_realize(DeviceState *dev, Error **errp)
{
    KeyWestI2CState *s = KEYWEST_I2C(dev);

    s->byte_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, keywest_i2c_byte_timer, s);
}

static const VMStateDescription vmstate_keywest_i2c = {
    .name = TYPE_KEYWEST_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(mode, KeyWestI2CState),
        VMSTATE_UINT8(control, KeyWestI2CState),
        VMSTATE_UINT8(status, KeyWestI2CState),
        VMSTATE_UINT8(isr, KeyWestI2CState),
        VMSTATE_UINT8(ier, KeyWestI2CState),
        VMSTATE_UINT8(addr, KeyWestI2CState),
        VMSTATE_UINT8(subaddr, KeyWestI2CState),
        VMSTATE_UINT8(data, KeyWestI2CState),
        VMSTATE_BOOL(active, KeyWestI2CState),
        VMSTATE_BOOL(read_waits, KeyWestI2CState),
        VMSTATE_BOOL(last_nak, KeyWestI2CState),
        VMSTATE_TIMER_PTR(byte_timer, KeyWestI2CState),
        VMSTATE_END_OF_LIST()
    }
};

static void keywest_i2c_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = keywest_i2c_realize;
    dc->vmsd = &vmstate_keywest_i2c;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, keywest_i2c_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo keywest_i2c_types[] = {
    {
        .name = TYPE_KEYWEST_I2C,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(KeyWestI2CState),
        .instance_init = keywest_i2c_init,
        .class_init = keywest_i2c_class_init,
    },
};

DEFINE_TYPES(keywest_i2c_types)
