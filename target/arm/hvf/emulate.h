/*
 * Emulation of loads and stores that Hypervisor.framework cannot describe.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef TARGET_ARM_HVF_EMULATE_H
#define TARGET_ARM_HVF_EMULATE_H

#include "hw/core/cpu.h"

typedef enum HVFEmulation {
    HVF_EMULATION_DONE,         /* the caller has to advance the PC */
    HVF_EMULATION_UNSUPPORTED,  /* or refused by the memory */
    HVF_EMULATION_FAULT,        /* a translation fault for the guest */
} HVFEmulation;

typedef struct HVFEmulationFault {
    vaddr vaddr;
    bool is_store;
    bool s1ptw;
    uint32_t fsc;
} HVFEmulationFault;

/**
 * hvf_emulate_load_store: run the load, store or DC ZVA at the PC
 * @cpu: the vCPU, on whose thread this is called, with the BQL held
 * @fault: set when HVF_EMULATION_FAULT is returned
 *
 * Atomic and exclusive accesses, SVE, and structure accesses to single vector
 * elements are not supported.
 */
HVFEmulation hvf_emulate_load_store(CPUState *cpu, HVFEmulationFault *fault);

#endif
