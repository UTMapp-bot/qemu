/*
 * hvdbt: the virtual machine, as the rest of QEMU sees it
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * Functions for a vCPU have to be called by the thread that has made it, except
 * for those marked "any thread".
 */
#ifndef HVDBT_HOST_H
#define HVDBT_HOST_H

typedef struct HvdbtVcpu HvdbtVcpu;

/* The vCPU calls these on its thread, without the BQL. */
typedef struct HvdbtOps {
    uint64_t (*mmio_read)(void *opaque, uint64_t gpa, unsigned size);
    void (*mmio_write)(void *opaque, uint64_t gpa, unsigned size,
                       uint64_t value);
    uint32_t (*port_read)(void *opaque, uint16_t port, unsigned size);
    void (*port_write)(void *opaque, uint16_t port, unsigned size,
                       uint32_t value);
    /* MSRs of the APIC.  False for a #GP. */
    bool (*apic_read)(void *opaque, uint32_t msr, uint64_t *value);
    bool (*apic_write)(void *opaque, uint32_t msr, uint64_t value);
    void (*cpuid)(void *opaque, uint32_t leaf, uint32_t subleaf, uint64_t cr4,
                  uint64_t xcr0, uint32_t out[4]);
    /*
     * Returns the vector of an interrupt and acknowledges it, if @acknowledge,
     * or -1.  @state: IRQ_*
     */
    int (*interrupt)(void *opaque, bool acknowledge, uint32_t *state);
} HvdbtOps;

typedef struct HvdbtConfig {
    void *ram;
    uint64_t ram_size;
    /* RAM at address 0, the rest is at 4 GB.  0: all of it is at 0. */
    uint64_t ram_below_4g;
    uint32_t phys_bits;
    uint32_t max_cpus;
    bool tzcnt_lzcnt;           /* CPUID has BMI1 and ABM */
    bool intel;                 /* the vendor: for SYSCALL and SYSENTER */
} HvdbtConfig;

typedef enum HvdbtExit {
    /* Between two instructions, see hvdbt_vcpu_stop() */
    HVDBT_EXIT_BOUNDARY,
    /* TCG has to run the instruction at RIP. */
    HVDBT_EXIT_FALLBACK,
    HVDBT_EXIT_TRIPLE_FAULT,
    /* This can not go on, see hvdbt_vcpu_error(). */
    HVDBT_EXIT_ERROR,
} HvdbtExit;

/* State which is not kept in the form of HvdbtCpu and the pages for EL0 */
typedef struct HvdbtVectors {
    uint64_t low[16][2], high[16][2];
} HvdbtVectors;

/* Whether this host can run it.  If not, @why says what is missing. */
bool hvdbt_supported(const char **why);

/* Whether translated code can use vector registers with this MXCSR */
bool hvdbt_fpu_supported(uint32_t mxcsr);

/* The first vCPU makes the VM.  NULL, and @error, if that does not work. */
HvdbtVcpu *hvdbt_vcpu_new(uint32_t index, const HvdbtConfig *config,
                          const HvdbtOps *ops, void *opaque, char **error);
void hvdbt_vcpu_free(HvdbtVcpu *v);

HvdbtExit hvdbt_vcpu_run(HvdbtVcpu *v);
const char *hvdbt_vcpu_error(HvdbtVcpu *v);
/* For the last HVDBT_EXIT_FALLBACK: an address or a register, for tracing */
uint64_t hvdbt_vcpu_detail(HvdbtVcpu *v);

/* While it is stopped.  The VM can write to these: check what is an index. */
HvdbtCpu *hvdbt_vcpu_state(HvdbtVcpu *v);
CpuPage *hvdbt_vcpu_cpu_page(HvdbtVcpu *v);
KernelPage *hvdbt_vcpu_kernel_page(HvdbtVcpu *v);
ClockPage *hvdbt_vcpu_clock_page(HvdbtVcpu *v);
void hvdbt_vcpu_get_vectors(HvdbtVcpu *v, HvdbtVectors *to);
void hvdbt_vcpu_set_vectors(HvdbtVcpu *v, const HvdbtVectors *from);
/* TSC = nanoseconds of CLOCK_MONOTONIC_RAW + @offset */
void hvdbt_vcpu_set_tsc_offset(HvdbtVcpu *v, uint64_t offset);

/* Any thread: hvdbt_vcpu_run() returns before the next instruction. */
void hvdbt_vcpu_stop(HvdbtVcpu *v);
/* Any thread: there may be an interrupt. */
void hvdbt_vcpu_interrupt(HvdbtVcpu *v);

/*
 * With all vCPUs stopped: guest memory, or the map of it, has changed.  Drops
 * all that depends on it.  hvdbt_map_reset() takes all of RAM away, and
 * hvdbt_map_ram() makes parts of it accessible.
 */
void hvdbt_forget_all(void);
void hvdbt_map_reset(void);
void hvdbt_map_ram(uint64_t gpa, uint64_t size, bool readonly);

/*
 * Any thread: memory of a device that the guest can use like RAM.
 * hvdbt_direct_written() returns whether vCPUs have written to it since the
 * last call, or may have.
 */
bool hvdbt_map_direct(uint64_t gpa, void *host, uint64_t size);
void hvdbt_unmap_direct(uint64_t gpa);
bool hvdbt_direct_written(uint64_t gpa);

/*
 * Any thread: something has written to RAM, not from the VM.  Returns whether
 * there was translated code.  It is gone then.
 */
bool hvdbt_written(uint64_t gpa, uint64_t size);

#endif
