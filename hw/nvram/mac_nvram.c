/*
 * PowerMac NVRAM emulation
 *
 * Copyright (c) 2005-2007 Fabrice Bellard
 * Copyright (c) 2007 Jocelyn Mayer
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/nvram/chrp_nvram.h"
#include "hw/nvram/mac_nvram.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/block-backend.h"
#include "migration/vmstate.h"
#include "qemu/cutils.h"
#include "qemu/module.h"
#include "qemu/error-report.h"
#include "qemu/uuid.h"
#include "system/system.h"
#include "trace.h"
#include <zlib.h> /* for adler32 */

#define DEF_SYSTEM_SIZE 0xc10

/* What a read of the Core99 flash returns, or what the next write means */
enum {
    FLASH_READ_ARRAY,
    FLASH_READ_STATUS,
    FLASH_READ_ID,
    FLASH_ERASE_SETUP,
    FLASH_PROGRAM_SETUP,
};

/* Commands and values of the Sharp chip */
#define FLASH_CMD_PROGRAM_ALT   0x10
#define FLASH_CMD_ERASE_SETUP   0x20
#define FLASH_CMD_PROGRAM       0x40
#define FLASH_CMD_CLEAR_STATUS  0x50
#define FLASH_CMD_READ_STATUS   0x70
#define FLASH_CMD_READ_ID       0x90
#define FLASH_CMD_ERASE_CONFIRM 0xd0
#define FLASH_CMD_READ_ARRAY    0xff
#define FLASH_STATUS_READY      0x80
#define FLASH_ID_VENDOR         0xb0
#define FLASH_ID_DEVICE         0x4b

/*
 * OpenBIOS writes to the chip as if it were RAM. So a byte is data until the
 * guest has erased a bank. The commands which a driver uses up to then go to
 * the start of a bank, where data would have the signature of a partition.
 */
static bool macio_nvram_is_command(MacIONVRAMState *s, hwaddr addr,
                                   uint8_t value)
{
    if (s->core99_keep || s->flash_unlocked ||
        s->flash_mode != FLASH_READ_ARRAY) {
        return true;
    }
    if (addr % CORE99_NVRAM_BANK_SIZE) {
        return false;
    }
    switch (value) {
    case FLASH_CMD_ERASE_SETUP:
    case FLASH_CMD_CLEAR_STATUS:
    case FLASH_CMD_READ_ID:
    case FLASH_CMD_READ_ARRAY:
        return true;
    default:
        return false;
    }
}

static void macio_nvram_save(MacIONVRAMState *s, hwaddr addr, int64_t len)
{
    if (s->blk && blk_pwrite(s->blk, addr, len, &s->data[addr], 0) < 0) {
        error_report("%s: write of NVRAM data to backing store failed",
                     blk_name(s->blk));
    }
}

static void macio_nvram_flash_write(MacIONVRAMState *s, hwaddr addr,
                                    uint8_t value)
{
    if (!macio_nvram_is_command(s, addr, value)) {
        s->data[addr] = value;
        return;
    }

    switch (s->flash_mode) {
    case FLASH_ERASE_SETUP:
        if (value == FLASH_CMD_ERASE_CONFIRM) {
            addr -= addr % CORE99_NVRAM_BANK_SIZE;
            memset(&s->data[addr], 0xff, CORE99_NVRAM_BANK_SIZE);
            macio_nvram_save(s, addr, CORE99_NVRAM_BANK_SIZE);
            s->flash_unlocked = true;
        }
        s->flash_mode = FLASH_READ_STATUS;
        return;
    case FLASH_PROGRAM_SETUP:
        s->data[addr] &= value;
        macio_nvram_save(s, addr, 1);
        s->flash_mode = FLASH_READ_STATUS;
        return;
    }

    switch (value) {
    case FLASH_CMD_ERASE_SETUP:
        s->flash_mode = FLASH_ERASE_SETUP;
        break;
    case FLASH_CMD_PROGRAM:
    case FLASH_CMD_PROGRAM_ALT:
        s->flash_mode = FLASH_PROGRAM_SETUP;
        break;
    case FLASH_CMD_READ_STATUS:
        s->flash_mode = FLASH_READ_STATUS;
        break;
    case FLASH_CMD_READ_ID:
        s->flash_mode = FLASH_READ_ID;
        break;
    case FLASH_CMD_READ_ARRAY:
        s->flash_mode = FLASH_READ_ARRAY;
        break;
    }
}

static uint8_t macio_nvram_flash_read(MacIONVRAMState *s, hwaddr addr)
{
    switch (s->flash_mode) {
    case FLASH_READ_ARRAY:
        return s->data[addr];
    case FLASH_READ_ID:
        return addr & 1 ? FLASH_ID_DEVICE : FLASH_ID_VENDOR;
    default:
        return FLASH_STATUS_READY;
    }
}

/* macio style NVRAM device */
static void macio_nvram_writeb(void *opaque, hwaddr addr,
                               uint64_t value, unsigned size)
{
    MacIONVRAMState *s = opaque;

    addr = (addr >> s->it_shift) & (s->size - 1);
    trace_macio_nvram_write(addr, value);
    if (s->core99_flash) {
        macio_nvram_flash_write(s, addr, value);
        return;
    }
    s->data[addr] = value;
    macio_nvram_save(s, addr, 1);
}

static uint64_t macio_nvram_readb(void *opaque, hwaddr addr,
                                  unsigned size)
{
    MacIONVRAMState *s = opaque;
    uint32_t value;

    addr = (addr >> s->it_shift) & (s->size - 1);
    value = s->core99_flash ? macio_nvram_flash_read(s, addr) : s->data[addr];
    trace_macio_nvram_read(addr, value);

    return value;
}

static const MemoryRegionOps macio_nvram_ops = {
    .read = macio_nvram_readb,
    .write = macio_nvram_writeb,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 1,
    .endianness = DEVICE_BIG_ENDIAN,
};

static bool macio_nvram_flash_needed(void *opaque)
{
    MacIONVRAMState *s = opaque;

    return s->core99_flash;
}

static const VMStateDescription vmstate_macio_nvram_flash = {
    .name = "macio_nvram/core99_flash",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = macio_nvram_flash_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(flash_mode, MacIONVRAMState),
        VMSTATE_BOOL(flash_unlocked, MacIONVRAMState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_macio_nvram = {
    .name = "macio_nvram",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_VBUFFER_UINT32(data, MacIONVRAMState, 0, NULL, size),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_macio_nvram_flash,
        NULL
    }
};

static void core99_nvram_format(MacIONVRAMState *s);
static void core99_nvram_keep(MacIONVRAMState *s);

static void macio_nvram_reset(DeviceState *dev)
{
    MacIONVRAMState *s = MACIO_NVRAM(dev);

    s->flash_mode = FLASH_READ_ARRAY;
    if (s->core99_flash && !s->core99_keep) {
        /*
         * The guest saves its variables over the bank which has those for
         * OpenBIOS (-prom-env). The machine would not start again without
         * them, so start with the original contents every time.
         */
        s->flash_unlocked = false;
        core99_nvram_format(s);
    }
}

static void macio_nvram_realizefn(DeviceState *dev, Error **errp)
{
    SysBusDevice *d = SYS_BUS_DEVICE(dev);
    MacIONVRAMState *s = MACIO_NVRAM(dev);

    if (s->core99_flash && (s->size != CORE99_NVRAM_SIZE || s->it_shift ||
                            (s->blk && !s->core99_keep))) {
        error_setg(errp, "core99-flash needs size=%d, it_shift=0 and no drive",
                   CORE99_NVRAM_SIZE);
        return;
    }

    s->data = g_malloc0(s->size);

    if (s->blk) {
        int64_t len = blk_getlength(s->blk);
        if (len < 0) {
            error_setg_errno(errp, -len,
                             "could not get length of nvram backing image");
            return;
        } else if (len != s->size) {
            error_setg_errno(errp, -len,
                             "invalid size nvram backing image");
            return;
        }
        if (blk_set_perm(s->blk, BLK_PERM_CONSISTENT_READ | BLK_PERM_WRITE,
                         BLK_PERM_ALL, errp) < 0) {
            return;
        }
        if (blk_pread(s->blk, 0, s->size, s->data, 0) < 0) {
            error_setg(errp, "can't read-nvram contents");
            return;
        }
    }
    if (s->core99_flash && s->core99_keep) {
        core99_nvram_keep(s);
    }

    memory_region_init_io(&s->mem, OBJECT(s), &macio_nvram_ops, s,
                          "macio-nvram", s->size << s->it_shift);
    sysbus_init_mmio(d, &s->mem);
}

static void macio_nvram_unrealizefn(DeviceState *dev)
{
    MacIONVRAMState *s = MACIO_NVRAM(dev);

    g_free(s->data);
}

static const Property macio_nvram_properties[] = {
    DEFINE_PROP_UINT32("size", MacIONVRAMState, size, 0),
    DEFINE_PROP_UINT32("it_shift", MacIONVRAMState, it_shift, 0),
    DEFINE_PROP_BOOL("core99-flash", MacIONVRAMState, core99_flash, false),
    DEFINE_PROP_BOOL("core99-keep", MacIONVRAMState, core99_keep, false),
    DEFINE_PROP_DRIVE("drive", MacIONVRAMState, blk),
};

static void macio_nvram_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = macio_nvram_realizefn;
    dc->unrealize = macio_nvram_unrealizefn;
    device_class_set_legacy_reset(dc, macio_nvram_reset);
    dc->vmsd = &vmstate_macio_nvram;
    device_class_set_props(dc, macio_nvram_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo macio_nvram_type_info = {
    .name = TYPE_MACIO_NVRAM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(MacIONVRAMState),
    .class_init = macio_nvram_class_init,
};

static void macio_nvram_register_types(void)
{
    type_register_static(&macio_nvram_type_info);
}

/* Set up a system OpenBIOS NVRAM partition */
static void pmac_format_nvram_partition_of(MacIONVRAMState *nvr, int off,
                                           int len)
{
    int sysp_end;

    /* OpenBIOS nvram variables partition */
    sysp_end = chrp_nvram_create_system_partition(&nvr->data[off],
                                                  DEF_SYSTEM_SIZE, len) + off;

    /* Free space partition */
    chrp_nvram_create_free_partition(&nvr->data[sysp_end], len - sysp_end);
}

#define OSX_NVRAM_SIGNATURE     (0x5A)

/* Set up a Mac OS X NVRAM partition */
static void pmac_format_nvram_partition_osx(MacIONVRAMState *nvr, int off,
                                            int len)
{
    uint32_t start = off;
    ChrpNvramPartHdr *part_header;
    unsigned char *data = &nvr->data[start];

    /* empty partition */
    part_header = (ChrpNvramPartHdr *)data;
    part_header->signature = OSX_NVRAM_SIGNATURE;
    pstrcpy(part_header->name, sizeof(part_header->name), "wwwwwwwwwwww");

    chrp_nvram_finish_partition(part_header, len);

    /* Generation */
    stl_be_p(&data[20], 2);

    /* Adler32 checksum */
    stl_be_p(&data[16], adler32(0, &data[20], len - 20));
}

/* Set up NVRAM with OF and OSX partitions */
void pmac_format_nvram_partition(MacIONVRAMState *nvr, int len)
{
    /*
     * Mac OS X expects side "B" of the flash at the second half of NVRAM,
     * so we use half of the chip for OF and the other half for a free OSX
     * partition.
     */
    pmac_format_nvram_partition_of(nvr, 0, len / 2);
    pmac_format_nvram_partition_osx(nvr, len / 2, len / 2);
}

/*
 * Mac OS X reads the Open Firmware variables from a partition with the name
 * "common". These are the defaults of a real machine. OpenBIOS has its own set
 * in the other bank.
 */
static const char * const core99_osx_variables[] = {
    "little-endian?=false",
    "real-mode?=false",
    "auto-boot?=true",
    "diag-switch?=false",
    "use-nvramrc?=false",
    "boot-command=mac-boot",
    "boot-args=",
    "boot-device=hd:,\\\\:tbxi",
    "boot-file=",
    "boot-screen=",
    "console-screen=",
    "diag-device=enet",
    "diag-file=",
    "input-device=keyboard",
    "output-device=screen",
};

/* Partitions of the bank for Mac OS X, after the 32 bytes of its header */
#define CORE99_HEADER_SIZE      0x20
#define CORE99_COMMON_SIZE      0x800
/* Not 0x70, or OpenBIOS would take it for its own */
#define CORE99_COMMON_SIGNATURE 0x71

/*
 * Binary value of a variable: a run of up to 127 bytes 0x00 or 0xff is
 * replaced by 0xff and its length, which has bit 7 set for 0xff.
 */
static int core99_nvram_add_uuid(uint8_t *p, const QemuUUID *uuid)
{
    int end = sprintf((char *)p, "platform-uuid=");
    int i = 0;

    while (i < sizeof(uuid->data)) {
        uint8_t value = uuid->data[i];
        int run = 1;

        if (value != 0x00 && value != 0xff) {
            p[end++] = value;
            i++;
            continue;
        }
        while (i + run < sizeof(uuid->data) && uuid->data[i + run] == value) {
            run++;
        }
        p[end++] = 0xff;
        p[end++] = (value & 0x80) | run;
        i += run;
    }
    p[end++] = '\0';

    return end;
}

/* The header of a bank has a checksum of the rest and a generation */
static void core99_nvram_finish_bank(uint8_t *bank, uint32_t generation)
{
    ChrpNvramPartHdr *part_header = (ChrpNvramPartHdr *)bank;

    part_header->signature = OSX_NVRAM_SIGNATURE;
    pstrcpy(part_header->name, sizeof(part_header->name), "nvram");
    chrp_nvram_finish_partition(part_header, CORE99_HEADER_SIZE);
    stl_be_p(&bank[20], generation);
    stl_be_p(&bank[16], adler32(1, &bank[20], CORE99_NVRAM_BANK_SIZE - 20));
}

static void core99_nvram_format(MacIONVRAMState *s)
{
    uint8_t *bank = &s->data[CORE99_NVRAM_BANK_SIZE];
    uint8_t *common = &bank[CORE99_HEADER_SIZE];
    ChrpNvramPartHdr *part_header;
    int i, end;

    memset(s->data, 0, s->size);

    /* Bank for OpenBIOS */
    end = chrp_nvram_create_system_partition(s->data, DEF_SYSTEM_SIZE,
                                             CORE99_NVRAM_BANK_SIZE - 16);
    chrp_nvram_create_free_partition(&s->data[end],
                                     CORE99_NVRAM_BANK_SIZE - end);

    /* Bank for Mac OS X */
    part_header = (ChrpNvramPartHdr *)common;
    part_header->signature = CORE99_COMMON_SIGNATURE;
    pstrcpy(part_header->name, sizeof(part_header->name), "common");
    end = sizeof(*part_header);
    for (i = 0; i < ARRAY_SIZE(core99_osx_variables); i++) {
        end += sprintf((char *)&common[end], "%s",
                       core99_osx_variables[i]) + 1;
    }
    if (qemu_uuid_set) {
        end += core99_nvram_add_uuid(&common[end], &qemu_uuid);
    }
    assert(end < CORE99_COMMON_SIZE);
    chrp_nvram_finish_partition(part_header, CORE99_COMMON_SIZE);

    end = CORE99_HEADER_SIZE + CORE99_COMMON_SIZE;
    chrp_nvram_create_free_partition(&bank[end], CORE99_NVRAM_BANK_SIZE - end);

    core99_nvram_finish_bank(bank, 1);
}

/* The size of a partition, or 0 if its header is not valid */
static uint32_t core99_nvram_partition_size(const uint8_t *p, uint32_t max)
{
    ChrpNvramPartHdr header;
    uint32_t size;

    memcpy(&header, p, sizeof(header));
    size = be16_to_cpu(header.len) << 4;
    chrp_nvram_finish_partition(&header, size);
    return header.checksum == p[1] && size <= max ? size : 0;
}

/* 0 if the bank is not valid */
static uint32_t core99_nvram_generation(const uint8_t *bank)
{
    if (bank[0] != OSX_NVRAM_SIGNATURE ||
        !core99_nvram_partition_size(bank, CORE99_NVRAM_BANK_SIZE) ||
        ldl_be_p(&bank[16]) != adler32(1, &bank[20],
                                       CORE99_NVRAM_BANK_SIZE - 20)) {
        return 0;
    }
    return ldl_be_p(&bank[20]);
}

static bool core99_nvram_has_variables(const uint8_t *bank)
{
    uint32_t pos, len;

    for (pos = 0; pos < CORE99_NVRAM_BANK_SIZE; pos += len) {
        len = core99_nvram_partition_size(&bank[pos],
                                          CORE99_NVRAM_BANK_SIZE - pos);
        if (!len) {
            break;
        }
        if (bank[pos] == CHRP_NVPART_SYSTEM &&
            !strncmp((char *)&bank[pos + 4], "common", 12)) {
            return true;
        }
    }
    return false;
}

/*
 * The bank in use is the valid one with the higher generation. Both the OS and
 * the firmware write the other one when they change something. If there is none
 * that the firmware can use, start with a new one, which has the variables of
 * -prom-env.
 */
static void core99_nvram_keep(MacIONVRAMState *s)
{
    uint8_t *second = &s->data[CORE99_NVRAM_BANK_SIZE], *bank = second;
    uint32_t gen = core99_nvram_generation(second);
    int size, end;

    /* The firmware takes the second one if they are the same */
    if (core99_nvram_generation(s->data) > gen) {
        bank = s->data;
        gen = core99_nvram_generation(bank);
    }
    if (gen && core99_nvram_has_variables(bank)) {
        if (nb_prom_envs) {
            warn_report("-prom-env has no effect on NVRAM that is in use");
        }
        return;
    }

    memset(s->data, 0, CORE99_NVRAM_BANK_SIZE);
    memset(second, 0xff, CORE99_NVRAM_BANK_SIZE);
    end = CORE99_HEADER_SIZE;
    size = chrp_nvram_create_system_partition(&s->data[end], DEF_SYSTEM_SIZE,
                                              CORE99_NVRAM_BANK_SIZE - end -
                                              sizeof(ChrpNvramPartHdr));
    pstrcpy((char *)&s->data[end + 4], 12, "common");
    chrp_nvram_finish_partition((ChrpNvramPartHdr *)&s->data[end], size);
    end += size;
    chrp_nvram_create_free_partition(&s->data[end],
                                     CORE99_NVRAM_BANK_SIZE - end);
    core99_nvram_finish_bank(s->data, 1);
    macio_nvram_save(s, 0, s->size);
}

type_init(macio_nvram_register_types)
