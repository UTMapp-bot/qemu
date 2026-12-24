/*
 * tpm_crb_sysbus.c - QEMU's TPM CRB interface emulator for SysBus
 *
 * Copyright (c) 2018 Red Hat, Inc.
 *
 * Authors:
 *   Marc-André Lureau <marcandre.lureau@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * tpm_crb is a device for TPM 2.0 Command Response Buffer (CRB) Interface
 * as defined in TCG PC Client Platform TPM Profile (PTP) Specification
 * Family “2.0” Level 00 Revision 01.03 v22
 *
 * The registers and the command buffer are one ROM device here: the guest
 * reads them like memory and only writes trap.  The command buffer can not be
 * RAM of its own, because it starts in the middle of a page, and hypervisors
 * can not map that.  Drivers copy from it with instructions that we can not
 * emulate if they trap (e.g. LDP on Arm).
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/acpi/tpm.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/tpm_util.h"
#include "tpm_crb.h"
#include "tpm_prop.h"
#include "trace.h"

struct TPMCRBStateSysBus {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    TPMCRBState state;
    uint32_t regs[TPM_CRB_R_MAX];
    /* What the guest sees: a copy of regs, and the command buffer */
    MemoryRegion mmio;

    /* The command buffer, for migration only */
    uint8_t saved_cmdmem[CRB_CTRL_CMD_SIZE];
};

/* A multiple of any host page size, as the guest is told about the size */
#define TPM_CRB_SYSBUS_SIZE (64 * KiB)

OBJECT_DECLARE_SIMPLE_TYPE(TPMCRBStateSysBus, TPM_CRB_SYSBUS)

static void tpm_crb_sysbus_show_regs(TPMCRBStateSysBus *s)
{
    uint32_t *mem = memory_region_get_ram_ptr(&s->mmio);

    for (int i = 0; i < TPM_CRB_R_MAX; i++) {
        if (i != R_CRB_CTRL_START) {
            qatomic_set(&mem[i], cpu_to_le32(s->regs[i]));
        }
    }

    /*
     * The guest does not trap to poll this for the end of a command, so the
     * response and the status have to be there when it changes.
     */
    qatomic_store_release(&mem[R_CRB_CTRL_START],
                          cpu_to_le32(s->regs[R_CRB_CTRL_START]));
    memory_region_set_dirty(&s->mmio, 0, A_CRB_DATA_BUFFER);
}

static void tpm_crb_sysbus_mmio_write(void *opaque, hwaddr addr,
                                      uint64_t val, unsigned size)
{
    TPMCRBStateSysBus *s = opaque;

    if (addr < A_CRB_DATA_BUFFER) {
        tpm_crb_reg_write(&s->state, addr, val, size);
        tpm_crb_sysbus_show_regs(s);
    } else if (addr + size <= TPM_CRB_ADDR_SIZE) {
        trace_tpm_crb_mmio_write(addr, size, val);
        stn_le_p(memory_region_get_ram_ptr(&s->mmio) + addr, size, val);
        memory_region_set_dirty(&s->mmio, addr, size);
    }
}

static const MemoryRegionOps tpm_crb_sysbus_ops = {
    .write = tpm_crb_sysbus_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    /* The command buffer is like memory, and drivers use memcpy() */
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
        .unaligned = true,
    },
};

static void tpm_crb_sysbus_request_completed(TPMIf *ti, int ret)
{
    TPMCRBStateSysBus *s = TPM_CRB_SYSBUS(ti);

    tpm_crb_complete(&s->state, ret);
    tpm_crb_sysbus_show_regs(s);
}

static enum TPMVersion tpm_crb_sysbus_get_tpm_version(TPMIf *ti)
{
    TPMCRBStateSysBus *s = TPM_CRB_SYSBUS(ti);

    return tpm_backend_get_tpm_version(s->state.tpmbe);
}

static int tpm_crb_sysbus_pre_save(void *opaque)
{
    TPMCRBStateSysBus *s = opaque;

    tpm_backend_finish_sync(s->state.tpmbe);
    /* The RAM was saved already, and may not have the response */
    memcpy(s->saved_cmdmem,
           memory_region_get_ram_ptr(&s->mmio) + A_CRB_DATA_BUFFER,
           CRB_CTRL_CMD_SIZE);

    return 0;
}

static int tpm_crb_sysbus_post_load(void *opaque, int version_id)
{
    TPMCRBStateSysBus *s = opaque;

    memcpy(memory_region_get_ram_ptr(&s->mmio) + A_CRB_DATA_BUFFER,
           s->saved_cmdmem, CRB_CTRL_CMD_SIZE);
    memory_region_set_dirty(&s->mmio, A_CRB_DATA_BUFFER, CRB_CTRL_CMD_SIZE);
    tpm_crb_sysbus_show_regs(s);

    return 0;
}

static bool tpm_crb_sysbus_chunk_needed(void *opaque)
{
    TPMCRBStateSysBus *s = opaque;

    return tpm_crb_chunk_pending(&s->state);
}

static bool tpm_crb_sysbus_chunk_post_load(void *opaque, int version_id,
                                           Error **errp)
{
    TPMCRBStateSysBus *s = opaque;

    return tpm_crb_chunk_check(&s->state, errp);
}

static const VMStateDescription vmstate_tpm_crb_sysbus_chunk = {
    .name = "tpm-crb-sysbus/chunk",
    .needed = tpm_crb_sysbus_chunk_needed,
    .post_load_errp = tpm_crb_sysbus_chunk_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_GBYTEARRAY(state.command_buffer, TPMCRBStateSysBus, 0),
        VMSTATE_GBYTEARRAY(state.response_buffer, TPMCRBStateSysBus, 0),
        VMSTATE_UINT32(state.response_offset, TPMCRBStateSysBus),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_tpm_crb_sysbus = {
    .name = "tpm-crb-sysbus",
    /* The registers were only in the RAM in version 0, of one host page */
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = tpm_crb_sysbus_pre_save,
    .post_load = tpm_crb_sysbus_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, TPMCRBStateSysBus, TPM_CRB_R_MAX),
        VMSTATE_BUFFER(saved_cmdmem, TPMCRBStateSysBus),
        VMSTATE_END_OF_LIST(),
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_tpm_crb_sysbus_chunk,
        NULL,
    }
};

static const Property tpm_crb_sysbus_properties[] = {
    DEFINE_PROP_TPMBE("tpmdev", TPMCRBStateSysBus, state.tpmbe),
    DEFINE_PROP_BOOL("cap-chunk", TPMCRBStateSysBus, state.cap_chunk, true),
};

/* Where the machine put us, which is not known before the device is plugged */
static uint64_t tpm_crb_sysbus_baseaddr(TPMCRBStateSysBus *s)
{
    uint64_t addr = 0;

    for (MemoryRegion *mr = &s->mmio; mr; mr = mr->container) {
        addr += mr->addr;
    }
    return addr;
}

static void tpm_crb_sysbus_get_baseaddr(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    uint64_t addr = tpm_crb_sysbus_baseaddr(TPM_CRB_SYSBUS(obj));

    visit_type_uint64(v, name, &addr, errp);
}

static void tpm_crb_sysbus_reset(DeviceState *dev)
{
    TPMCRBStateSysBus *s = TPM_CRB_SYSBUS(dev);

    tpm_crb_reset_regs(&s->state, tpm_crb_sysbus_baseaddr(s));
    /* After it has waited for the command in progress, if any */
    memset(memory_region_get_ram_ptr(&s->mmio), 0, TPM_CRB_ADDR_SIZE);
    /*
     * Reads do not trap, so this is not computed for each of them as in
     * tpm_crb. The flag of the backend only changes with the reset below.
     */
    ARRAY_FIELD_DP32(s->state.regs, CRB_LOC_STATE, tpmEstablished,
                     !tpm_backend_get_tpm_established_flag(s->state.tpmbe));

    memory_region_rom_device_set_romd(&s->mmio, true);
    memory_region_set_dirty(&s->mmio, 0, TPM_CRB_ADDR_SIZE);
    tpm_crb_sysbus_show_regs(s);
}

static void tpm_crb_sysbus_realizefn(DeviceState *dev, Error **errp)
{
    TPMCRBStateSysBus *s = TPM_CRB_SYSBUS(dev);

    if (!tpm_find()) {
        error_setg(errp, "at most one TPM device is permitted");
        return;
    }

    if (!s->state.tpmbe) {
        error_setg(errp, "'tpmdev' property is required");
        return;
    }

    if (tpm_crb_sysbus_get_tpm_version(TPM_IF(s)) != TPM_VERSION_2_0) {
        error_setg(errp, "TPM CRB only supports TPM 2.0 backends");
        return;
    }

    if (!memory_region_init_rom_device(
            &s->mmio, OBJECT(s), &tpm_crb_sysbus_ops, s, "tpm-crb-mem",
            TPM_CRB_SYSBUS_SIZE, errp)) {
        return;
    }
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);

    tpm_crb_init(&s->state, s->regs, &s->mmio, A_CRB_DATA_BUFFER);
}

static void tpm_crb_sysbus_finalize(Object *obj)
{
    tpm_crb_uninit(&TPM_CRB_SYSBUS(obj)->state);
}

static void tpm_crb_sysbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    TPMIfClass *tc = TPM_IF_CLASS(klass);

    device_class_set_props(dc, tpm_crb_sysbus_properties);
    object_class_property_add(klass, "x-baseaddr", "uint64", NULL,
                              tpm_crb_sysbus_get_baseaddr, NULL, NULL, NULL);
    dc->vmsd  = &vmstate_tpm_crb_sysbus;
    dc->realize = tpm_crb_sysbus_realizefn;
    device_class_set_legacy_reset(dc, tpm_crb_sysbus_reset);
    tc->model = TPM_MODEL_TPM_CRB;
    tc->request_completed = tpm_crb_sysbus_request_completed;
    tc->get_version = tpm_crb_sysbus_get_tpm_version;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo tpm_crb_sysbus_info = {
    .name = TYPE_TPM_CRB_SYSBUS,
    .parent = TYPE_DYNAMIC_SYS_BUS_DEVICE,
    .instance_size = sizeof(TPMCRBStateSysBus),
    .instance_finalize = tpm_crb_sysbus_finalize,
    .class_init  = tpm_crb_sysbus_class_init,
    .secure = true,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_TPM_IF },
        { }
    }
};

static void tpm_crb_sysbus_register(void)
{
    type_register_static(&tpm_crb_sysbus_info);
}

type_init(tpm_crb_sysbus_register)
