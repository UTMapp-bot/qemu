/*
 * Hand-off of TCG vCPUs to another engine
 *
 * An engine can run the code of a TCG vCPU itself, and give single
 * instructions back to TCG. See target/i386/tcg/system/hvdbt.c, which is the
 * only one so far.
 *
 * Based on Virtual Intel Mac (https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon)
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ACCEL_TCG_HANDOFF_H
#define ACCEL_TCG_HANDOFF_H

#include "exec/vaddr.h"
#include "hw/core/cpu.h"

typedef struct TcgHandoffOps {
    /**
     * @init: Prepare for a machine, or say that it or the host can not use
     * the engine
     * @ms: the machine, of which only the configuration is known yet
     * @why: set to the reason if not
     */
    bool (*init)(MachineState *ms, const char **why);
    /**
     * @want_engine: Whether the engine wants to run the vCPU from here
     *
     * Called when there is no TB for the state.
     */
    bool (*want_engine)(CPUState *cpu, vaddr pc, uint32_t flags);
    /**
     * @select_cflags: Choose the cflags for the lookup of the next TB
     * @exact: @cflags are for this one TB: keep what it asks for
     * @handoff: set if the engine wants to run the vCPU instead
     *
     * The engine adds CF_HANDOFF_GUARD if code can change unseen by TCG.
     */
    uint32_t (*select_cflags)(CPUState *cpu, vaddr pc, uint32_t flags,
                              uint32_t cflags, bool exact, bool *handoff);
    /** @completed_tb: A TB with CF_HANDOFF_GUARD ran to its end. */
    void (*completed_tb)(CPUState *cpu, unsigned instructions);
    /** @left_tcg: cpu_exec() has returned, on the thread of the vCPU. */
    void (*left_tcg)(CPUState *cpu);
    /**
     * @run: Run the vCPU in the engine
     *
     * cpu_exec() returned EXCP_HANDOFF. Called on the thread of the vCPU,
     * with the BQL.
     */
    void (*run)(CPUState *cpu);
    /** @kick: Any thread: as cpu_exit(), for a vCPU which is in the engine */
    void (*kick)(CPUState *cpu);
    /**
     * @note_write: TCG (@by_tcg), or a device, writes to RAM
     *
     * Returns whether TCG has to go on reporting its writes to the page. TCG
     * calls this before the write, devices after it.
     */
    bool (*note_write)(uint64_t addr, uint64_t len, bool by_tcg);
    /**
     * @write_done: TCG has made a write that it told @note_write of
     *
     * Not called for writes of helpers through a host address: these are done
     * before the next call of @select_cflags or @left_tcg.
     */
    void (*write_done)(uint64_t addr, uint64_t len);
    /**
     * @synchronize_state: Not the thread of the vCPU: bring its CPUArchState
     * up to date, as in AccelOpsClass
     */
    void (*synchronize_state)(CPUState *cpu);
    /** @destroy: The thread of the vCPU ends, with the BQL held. */
    void (*destroy)(CPUState *cpu);
} TcgHandoffOps;

/* The engine in use, or NULL. Set for -accel tcg,hybrid=on. */
extern const TcgHandoffOps *tcg_handoff;

/* For a constructor of an engine which is part of this QEMU */
void tcg_handoff_register(const TcgHandoffOps *ops);

#endif
