/*
 * tpm_crb.h - QEMU's TPM CRB interface emulator
 *
 * Copyright (c) 2018 Red Hat, Inc.
 *
 * Authors:
 *   Marc-André Lureau <marcandre.lureau@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 * The part of tpm_crb and tpm_crb_sysbus that does not depend on how the
 * registers are mapped
 */
#ifndef TPM_TPM_CRB_H
#define TPM_TPM_CRB_H

#include "hw/acpi/tpm.h"
#include "system/memory.h"
#include "system/tpm_backend.h"

#define CRB_CTRL_CMD_SIZE (TPM_CRB_ADDR_SIZE - A_CRB_DATA_BUFFER)

typedef struct TPMCRBState {
    TPMBackend *tpmbe;
    TPMBackendCmd cmd;
    size_t be_buffer_size;

    /* TPM_CRB_R_MAX registers */
    uint32_t *regs;
    /* where the command buffer of CRB_CTRL_CMD_SIZE bytes is */
    MemoryRegion *cmdmem;
    hwaddr cmdmem_offset;

    GByteArray *command_buffer;
    GByteArray *response_buffer;
    uint32_t response_offset;

    bool cap_chunk;
} TPMCRBState;

void tpm_crb_init(TPMCRBState *s, uint32_t *regs, MemoryRegion *cmdmem,
                  hwaddr cmdmem_offset);
void tpm_crb_uninit(TPMCRBState *s);
void tpm_crb_reg_write(TPMCRBState *s, hwaddr addr, uint64_t val,
                       unsigned size);
void tpm_crb_complete(TPMCRBState *s, int ret);
/* @baseaddr: guest physical address of the registers */
void tpm_crb_reset_regs(TPMCRBState *s, uint64_t baseaddr);
bool tpm_crb_chunk_pending(TPMCRBState *s);
bool tpm_crb_chunk_check(TPMCRBState *s, Error **errp);

#endif /* TPM_TPM_CRB_H */
