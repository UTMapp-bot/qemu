/*
 * hvdbt: x86-64 code in a Hypervisor.framework VM on Apple silicon
 *
 * Based on Virtual Intel Mac (https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon)
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * The engine in target/i386/tcg/hvdbt translates x86 code and runs it in a VM
 * of the host, with shadow page tables and the host's TSO mode. TCG is its
 * other half. It runs the firmware and the boot loader. A vCPU moves to the
 * engine with the first code in the upper half of the address space, which is
 * the kernel of a 64-bit guest. What the engine does not know comes back as
 * HVDBT_EXIT_FALLBACK: TCG runs that instruction, and the vCPU returns.
 *
 * Devices with all interrupt controllers, timers and the start and stop of
 * vCPUs remain those of QEMU.
 *
 * The engine writes to RAM unseen by TCG. So while a vCPU can be in there,
 * TCG only uses TBs with CF_HANDOFF_GUARD. In the other direction TCG reports
 * its writes to the engine, which has to know of those to code it has
 * translated.
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/plugin.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "cpu.h"
#include "accel/tcg/handoff.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "exec/tb-flush.h"
#include "exec/translation-block.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "hw/i386/apic.h"
#include "hw/i386/apic_internal.h"
#include "hw/i386/x86.h"
#include "system/address-spaces.h"
#include "system/cpu-timers.h"
#include "system/cpus.h"
#include "system/memory.h"
#include "system/physmem.h"
#include "system/reset.h"
#include "system/runstate.h"
#include <pthread/qos.h>
#include "../hvdbt/abi.h"
#include "../hvdbt/host.h"
#include "../hvdbt/segments.h"
#include "../seg_helper.h"
#include "hvdbt-write-span.h"
#include "trace.h"

#define HIGH_RAM (1ULL << 32)

#define OTHER_INTERRUPTS (CPU_INTERRUPT_NMI | CPU_INTERRUPT_SMI | \
                          CPU_INTERRUPT_INIT | CPU_INTERRUPT_SIPI | \
                          CPU_INTERRUPT_MCE | CPU_INTERRUPT_EXITTB)

/* The length of a TB while others are in the engine */
#define GUARDED_TB_INSNS  256

static struct {
    bool created;
    /* vCPUs can be in the engine. */
    bool active;
    /* The engine has something that depends on what is in RAM. */
    bool tracking;
    /* It could not be created, or failed. */
    bool dead;
    /* Somebody needs the dirty bitmap, which the engine does not write. */
    bool dirty_log;
    bool map_stale;
    ram_addr_t ram_base;
    uint64_t ram_bytes, below_4g;
    HvdbtConfig config;
    uint8_t *ram_host;
} hv;

typedef struct {
    HvdbtVcpu *vcpu;
    bool in_engine;
    /* After a reset, firmware and boot loader run on TCG again. */
    bool until_kernel;
    /*
     * What TCG did since the vCPU left the engine: instructions, and whether
     * it has flushed its TLB.
     */
    unsigned tcg_insns;
    size_t tlb_flushes;
    /* All RAM may be code-dirty, not only what is in @dirtied. */
    bool protect_all;
    /*
     * Only the vCPU itself uses these. @dirtied: pages which TCG does not
     * report writes to any more. @writes: see hvdbt_writes_done().
     */
    HvdbtWriteSpan dirtied;
    struct {
        uint64_t offset, len;
    } writes[8];
    unsigned write_count;
} HvCpu;

static HvCpu hv_cpus[HVDBT_MAX_CPUS];

static HvCpu *hvdbt_cpu(CPUState *cs)
{
    return &hv_cpus[cs->cpu_index];
}

static bool hvdbt_smp(void)
{
    return current_machine->smp.max_cpus > 1;
}

/* ---- Devices: on the vCPU thread, without the BQL ---- */

/*
 * The engine has the TPR, as CR8, and guests change it a lot.  Before anything
 * looks at that of the APIC it is brought up to date.
 */
static void hvdbt_tpr_to_apic(CPUState *cs)
{
    APICCommonState *apic = X86_CPU(cs)->apic_state;
    uint32_t tpr = hvdbt_vcpu_kernel_page(hvdbt_cpu(cs)->vcpu)->tpr & 15;

    if (apic && cpu_get_apic_tpr(apic) != tpr) {
        cpu_set_apic_tpr(apic, tpr);
    }
}

/* If the device raises an interrupt the APIC compares it with the TPR. */
static void hvdbt_before_device(CPUState *cs)
{
    bql_lock();
    hvdbt_tpr_to_apic(cs);
}

/* The device may have raised an interrupt for, or stopped, this vCPU. */
static void hvdbt_after_device(CPUState *cs)
{
    if (cpu_test_interrupt(cs, OTHER_INTERRUPTS) || !cpu_can_run(cs) ||
        !cpu_work_list_empty(cs)) {
        hvdbt_vcpu_stop(hvdbt_cpu(cs)->vcpu);
    } else if (cpu_test_interrupt(cs, CPU_INTERRUPT_HARD |
                                  CPU_INTERRUPT_POLL)) {
        hvdbt_vcpu_interrupt(hvdbt_cpu(cs)->vcpu);
    }
}

static void hvdbt_tpr_from_apic(CPUState *cs)
{
    APICCommonState *apic = X86_CPU(cs)->apic_state;

    if (apic) {
        hvdbt_vcpu_kernel_page(hvdbt_cpu(cs)->vcpu)->tpr =
            cpu_get_apic_tpr(apic);
    }
}

static bool hvdbt_is_apic(CPUState *cs, uint64_t gpa)
{
    APICCommonState *apic = X86_CPU(cs)->apic_state;

    return apic && ((gpa ^ apic->apicbase) & MSR_IA32_APICBASE_BASE) == 0;
}

static uint64_t hvdbt_mmio_read(void *opaque, uint64_t gpa, unsigned size)
{
    CPUState *cs = opaque;
    uint64_t v = 0;

    hvdbt_before_device(cs);
    address_space_read(&address_space_memory, gpa,
                       cpu_get_mem_attrs(cpu_env(cs)), &v, size);
    hvdbt_after_device(opaque);
    bql_unlock();
    return v;
}

static void hvdbt_mmio_write(void *opaque, uint64_t gpa, unsigned size,
                             uint64_t value)
{
    CPUState *cs = opaque;

    hvdbt_before_device(cs);
    address_space_write(&address_space_memory, gpa,
                        cpu_get_mem_attrs(cpu_env(cs)), &value, size);
    if (hvdbt_is_apic(cs, gpa)) {
        hvdbt_tpr_from_apic(cs);
    }
    hvdbt_after_device(cs);
    bql_unlock();
}

static uint32_t hvdbt_port_read(void *opaque, uint16_t port, unsigned size)
{
    uint32_t v = 0;

    hvdbt_before_device(opaque);
    address_space_read(&address_space_io, port, MEMTXATTRS_UNSPECIFIED,
                       &v, size);
    hvdbt_after_device(opaque);
    bql_unlock();
    return v;
}

static void hvdbt_port_write(void *opaque, uint16_t port, unsigned size,
                             uint32_t value)
{
    hvdbt_before_device(opaque);
    address_space_write(&address_space_io, port, MEMTXATTRS_UNSPECIFIED,
                        &value, size);
    hvdbt_after_device(opaque);
    bql_unlock();
}

/* The registers of an APIC in x2APIC mode.  TCG has all other MSRs. */
static bool hvdbt_apic_read(void *opaque, uint32_t msr, uint64_t *value)
{
    APICCommonState *apic = X86_CPU(opaque)->apic_state;
    int ret;

    if (!apic || msr < MSR_APIC_START || msr > MSR_APIC_END) {
        return false;
    }
    hvdbt_before_device(opaque);
    ret = apic_msr_read(apic, msr - MSR_APIC_START, value);
    bql_unlock();
    return ret >= 0;
}

static bool hvdbt_apic_write(void *opaque, uint32_t msr, uint64_t value)
{
    APICCommonState *apic = X86_CPU(opaque)->apic_state;
    int ret;

    if (!apic || msr < MSR_APIC_START || msr > MSR_APIC_END) {
        return false;
    }
    hvdbt_before_device(opaque);
    ret = apic_msr_write(apic, msr - MSR_APIC_START, value);
    hvdbt_tpr_from_apic(opaque);
    hvdbt_after_device(opaque);
    bql_unlock();
    return ret >= 0;
}

/* These come from the VM: only what the engine has can be different. */
static void hvdbt_set_cr4_xcr0(CPUX86State *env, uint64_t cr4, uint64_t xcr0)
{
    env->cr[4] = (env->cr[4] & ~ENGINE_CR4) | (cr4 & ENGINE_CR4) |
                 CR4_PAE_MASK;
    env->xcr0 = (xcr0 & ENGINE_XCR0) | XSTATE_FP_MASK;
}

static void hvdbt_cpuid(void *opaque, uint32_t leaf, uint32_t subleaf,
                        uint64_t cr4, uint64_t xcr0, uint32_t out[4])
{
    CPUX86State *env = cpu_env((CPUState *)opaque);

    hvdbt_set_cr4_xcr0(env, cr4, xcr0);
    cpu_x86_cpuid(env, leaf, subleaf, &out[0], &out[1], &out[2], &out[3]);
}

/* What the I/O APIC raises from another thread */
static void hvdbt_poll_apic(CPUState *cs)
{
    if (cpu_test_interrupt(cs, CPU_INTERRUPT_POLL)) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_POLL);
        apic_poll_irq(X86_CPU(cs)->apic_state);
    }
}

/* Whether an interrupt waits in the APIC which the TPR holds back */
static bool hvdbt_below_tpr(CPUState *cs)
{
    APICCommonState *apic = X86_CPU(cs)->apic_state;

    return apic && apic->tpr &&
           !buffer_is_zero(apic->irr, sizeof(apic->irr));
}

static int hvdbt_interrupt(void *opaque, bool acknowledge, uint32_t *state)
{
    CPUState *cs = opaque;
    int vector = -1;

    bql_lock();
    hvdbt_tpr_to_apic(cs);
    hvdbt_poll_apic(cs);
    if (cpu_test_interrupt(cs, OTHER_INTERRUPTS)) {
        /* For TCG */
        *state |= IRQ_STOP;
    } else if (acknowledge && cpu_test_interrupt(cs, CPU_INTERRUPT_HARD)) {
        cpu_reset_interrupt(cs, CPU_INTERRUPT_HARD);
        vector = cpu_get_pic_interrupt(cpu_env(cs));
        hvdbt_poll_apic(cs);
    }
    if (cpu_test_interrupt(cs, CPU_INTERRUPT_HARD)) {
        *state |= IRQ_WAITING;
    } else if (hvdbt_below_tpr(cs)) {
        *state |= IRQ_BELOW_TPR;
    }
    bql_unlock();
    return vector;
}

static const HvdbtOps hvdbt_vcpu_ops = {
    .mmio_read = hvdbt_mmio_read,
    .mmio_write = hvdbt_mmio_write,
    .port_read = hvdbt_port_read,
    .port_write = hvdbt_port_write,
    .apic_read = hvdbt_apic_read,
    .apic_write = hvdbt_apic_write,
    .cpuid = hvdbt_cpuid,
    .interrupt = hvdbt_interrupt,
};

/* ---- Device memory which the guest can use without an exit ---- */

/*
 * By name, because each must be known to work without notice of the writes:
 * the VGA memory has a dirty log, see hvdbt_direct_sync().
 */
static bool hvdbt_direct_section(MemoryRegionSection *section)
{
    const char *name = memory_region_name(section->mr);
    hwaddr gpa = section->offset_within_address_space;
    uint64_t size = int128_get64(section->size);

    /* All of it at its BAR, not the window below 1 MB */
    return !g_strcmp0(name, "vga.vram") && memory_region_is_ram(section->mr) &&
           !section->readonly && !section->offset_within_region &&
           gpa >= 1 * MiB && size == memory_region_size(section->mr) &&
           QEMU_IS_ALIGNED(gpa | size, qemu_real_host_page_size());
}

/* Whether this is RAM that is where the engine has it */
static bool hvdbt_plain_ram(const MemoryRegionSection *section)
{
    uint64_t gpa = section->offset_within_address_space;
    uint64_t expected = gpa >= HIGH_RAM ? gpa - HIGH_RAM + hv.below_4g : gpa;

    return section->mr == current_machine->ram &&
           section->offset_within_region == expected;
}

/* Where RAM can be: it may be another part of it that is accessible now. */
static void hvdbt_note_section(const MemoryRegionSection *section)
{
    uint64_t gpa = section->offset_within_address_space;

    if (gpa < hv.below_4g || gpa - HIGH_RAM < hv.ram_bytes - hv.below_4g) {
        hv.map_stale = true;
    }
}

static void hvdbt_section_add(MemoryListener *listener,
                              MemoryRegionSection *section)
{
    hvdbt_note_section(section);
    if (hvdbt_direct_section(section)) {
        /* Without it the callbacks for MMIO do the same, slowly. */
        hvdbt_map_direct(section->offset_within_address_space,
                         memory_region_get_ram_ptr(section->mr),
                         int128_get64(section->size));
    }
}

/* Which part the guest has written to is not known. */
static void hvdbt_direct_sync(MemoryListener *listener,
                              MemoryRegionSection *section)
{
    if (hvdbt_direct_section(section) &&
        hvdbt_direct_written(section->offset_within_address_space)) {
        physical_memory_set_dirty_range(
            memory_region_get_ram_addr(section->mr),
            int128_get64(section->size),
            1 << DIRTY_MEMORY_VGA | 1 << DIRTY_MEMORY_MIGRATION);
    }
}

static void hvdbt_section_del(MemoryListener *listener,
                              MemoryRegionSection *section)
{
    hvdbt_note_section(section);
    hvdbt_direct_sync(listener, section);
    if (hvdbt_direct_section(section)) {
        hvdbt_unmap_direct(section->offset_within_address_space);
    }
}

/* ---- State ---- */

/* As the monitor has it for the selectors which it loads itself */
static uint32_t hvdbt_seg_bad(CPUX86State *env)
{
    static const int regs[] = { R_ES, R_DS, R_FS, R_GS };
    uint32_t bad = 0;

    for (int i = 0; i < ARRAY_SIZE(regs); i++) {
        const SegmentCache *s = &env->segs[regs[i]];

        bad |= hvdbt_segment_bad(regs[i], s->selector, s->flags, s->base,
                                 s->limit);
    }
    return bad;
}

/* G, D/B, L, AVL, P, DPL, S and the type */
#define HVDBT_SEGMENT_FLAGS 0x00f0ff00
#define HVDBT_ARITH_FLAGS   (CC_O | CC_S | CC_Z | CC_A | CC_P | CC_C)
#define HVDBT_RFLAGS        (HVDBT_ARITH_FLAGS | TF_MASK | IF_MASK | DF_MASK | \
                             IOPL_MASK | NT_MASK | AC_MASK | ID_MASK)

static size_t hvdbt_tlb_flushes(CPUState *cs)
{
    return cs->neg.tlb.c.full_flush_count + cs->neg.tlb.c.part_flush_count +
           cs->neg.tlb.c.elide_flush_count + cs->neg.tlb.c.page_flush_count;
}

static void hvdbt_put_state(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    HvCpu *cpu = hvdbt_cpu(cs);
    HvdbtCpu *s = hvdbt_vcpu_state(cpu->vcpu);
    CpuPage *page = hvdbt_vcpu_cpu_page(cpu->vcpu);
    HvdbtVectors v;

    memcpy(s->x, env->regs, 16 * sizeof(s->x[0]));
    s->rip = env->eip;
    s->rflags = env->eflags; /* complete, since cpu_exec_exit() */
    /* The TLB of the engine has to know when that of TCG was flushed. */
    if (cpu->tcg_insns > 1 || cpu->tlb_flushes != hvdbt_tlb_flushes(cs)) {
        s->tlb_flushed = 1;
    }
    s->cr0 = env->cr[0];
    s->cr2 = env->cr[2];
    s->cr3 = env->cr[3];
    s->cr4 = env->cr[4];
    s->efer = env->efer;
    s->xcr0 = env->xcr0;
    s->star = env->star;
    s->lstar = env->lstar;
    s->cstar = env->cstar;
    s->sfmask = env->fmask;
    s->x[R_FSBASE] = env->segs[R_FS].base;
    s->x[R_GSBASE] = env->segs[R_GS].base;
    hvdbt_vcpu_kernel_page(cpu->vcpu)->kernel_gs_base = env->kernelgsbase;
    s->sysenter_cs = env->sysenter_cs;
    s->sysenter_esp = env->sysenter_esp;
    s->sysenter_eip = env->sysenter_eip;
    s->gdt_base = env->gdt.base;
    s->gdt_limit = env->gdt.limit;
    s->idt_base = env->idt.base;
    s->idt_limit = env->idt.limit;
    s->tss_base = env->tr.base;
    s->tss_limit = env->tr.limit;
    s->tr = env->tr.selector;
    s->ldt_base = env->ldt.base;
    s->ldt_limit = env->ldt.limit;
    s->ldtr = env->ldt.selector;
    for (int i = 0; i < 6; i++) {
        s->sel[i] = env->segs[i].selector;
        s->seg[i] = (HvdbtSegment) {
            .base = env->segs[i].base,
            .limit = env->segs[i].limit,
            .flags = env->segs[i].flags,
        };
    }
    s->compat = !(env->hflags & HF_CS64_MASK);
    s->seg_bad = hvdbt_seg_bad(env);
    s->cpl = env->hflags & HF_CPL_MASK;
    s->irq_shadow = !!(env->hflags & HF_INHIBIT_IRQ_MASK);
    s->injecting = s->halted = 0;
    hvdbt_tpr_from_apic(cs);

    update_mxcsr_from_sse_status(env);
    s->mxcsr = env->mxcsr;
    for (int i = 0; i < 16; i++) {
        v.low[i][0] = env->xmm_regs[i].ZMM_Q(0);
        v.low[i][1] = env->xmm_regs[i].ZMM_Q(1);
        v.high[i][0] = env->xmm_regs[i].ZMM_Q(2);
        v.high[i][1] = env->xmm_regs[i].ZMM_Q(3);
    }
    hvdbt_vcpu_set_vectors(cpu->vcpu, &v);
    page->fp_tags = 0;
    for (int i = 0; i < 8; i++) {
        page->mm[i] = env->fpregs[i].mmx.MMX_Q(0);
        page->fp_exp[i] = env->fpregs[i].d.high;
        page->fp_tags |= !env->fptags[i] << i;
    }
    page->fp_top = env->fpstt;
    page->fcw = env->fpuc;
    page->fsw = env->fpus & ~0x3800;
    page->fop = env->fpop;
    page->fcs = env->fpcs;
    page->fds = env->fpds;
    page->fip = env->fpip;
    page->fdp = env->fpdp;

    /*
     * The same clock as cpu_get_tsc() has, with its offset and not one from
     * two clocks read one after the other: that differs for each hand-off,
     * and the time of the guest would go backwards.
     */
    hvdbt_vcpu_set_tsc_offset(cpu->vcpu,
                              cpu_get_ticks_offset() + env->tsc_offset);
    hvdbt_vcpu_clock_page(cpu->vcpu)->tsc_aux = env->tsc_aux;
}

/*
 * The VM can write to all of this.  Values may be anything a guest can load
 * into a register, so only those that are more than a value here are cut.
 */
static void hvdbt_get_state(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    HvCpu *cpu = hvdbt_cpu(cs);
    const HvdbtCpu *state = hvdbt_vcpu_state(cpu->vcpu);
    const CpuPage *page = hvdbt_vcpu_cpu_page(cpu->vcpu);
    HvdbtCpu copy = *state, *s = &copy;
    HvdbtVectors v;
    uint32_t cpl = s->cpl ? 3 : 0;

    hvdbt_tpr_to_apic(cs);
    memcpy(env->regs, s->x, 16 * sizeof(s->x[0]));
    env->eip = s->rip;
    /* As cpu_exec_exit() leaves it: complete, and also in its parts */
    env->eflags = (s->rflags & HVDBT_RFLAGS) | 2;
    CC_SRC = env->eflags & HVDBT_ARITH_FLAGS;
    CC_OP = CC_OP_EFLAGS;
    env->df = env->eflags & DF_MASK ? -1 : 1;
    /* The engine only runs in long mode. */
    env->cr[0] = (uint32_t)s->cr0 | CR0_PE_MASK | CR0_PG_MASK;
    env->cr[2] = s->cr2;
    env->cr[3] = s->cr3;
    env->efer = (env->efer & ~(uint64_t)(MSR_EFER_SCE | MSR_EFER_NXE)) |
                (s->efer & (MSR_EFER_SCE | MSR_EFER_NXE)) |
                MSR_EFER_LMA | MSR_EFER_LME;
    hvdbt_set_cr4_xcr0(env, s->cr4, s->xcr0);
    env->star = s->star;
    env->lstar = s->lstar;
    env->cstar = s->cstar;
    env->fmask = s->sfmask;
    env->kernelgsbase =
        hvdbt_vcpu_kernel_page(cpu->vcpu)->kernel_gs_base;
    env->sysenter_cs = s->sysenter_cs;
    env->sysenter_esp = s->sysenter_esp;
    env->sysenter_eip = s->sysenter_eip;
    env->tsc_aux = hvdbt_vcpu_clock_page(cpu->vcpu)->tsc_aux;

    env->hflags |= HF_LMA_MASK;
    tlb_flush(cs);
    env->gdt.base = s->gdt_base;
    env->gdt.limit = s->gdt_limit;
    env->idt.base = s->idt_base;
    env->idt.limit = s->idt_limit;
    /* In long mode there is just one type of each of these. */
    env->tr.selector = s->tr;
    env->tr.base = s->tss_base;
    env->tr.limit = s->tss_limit;
    env->tr.flags = DESC_P_MASK | (11 << DESC_TYPE_SHIFT);
    env->ldt.selector = s->ldtr;
    env->ldt.base = s->ldt_base;
    env->ldt.limit = s->ldt_limit;
    env->ldt.flags = s->ldtr & ~3 ? DESC_P_MASK | (2 << DESC_TYPE_SHIFT) : 0;
    /* What was loaded, not what the descriptor tables have now */
    for (int i = 0; i < 6; i++) {
        uint32_t flags = s->seg[i].flags & HVDBT_SEGMENT_FLAGS;
        uint64_t base = i == R_FS ? s->x[R_FSBASE] :
                        i == R_GS ? s->x[R_GSBASE] : s->seg[i].base;

        if (i == R_CS) {
            flags &= ~(DESC_L_MASK | DESC_B_MASK);
            flags |= s->compat ? DESC_B_MASK : DESC_L_MASK;
        } else if (i == R_SS) {
            /* The CPL */
            flags = (flags & ~DESC_DPL_MASK) | (cpl << DESC_DPL_SHIFT);
            flags |= s->compat ? DESC_B_MASK : 0;
        }
        cpu_x86_load_seg_cache(env, i, s->sel[i], base, s->seg[i].limit,
                               flags);
    }

    x86_update_hflags(env);
    env->hflags &= ~HF_INHIBIT_IRQ_MASK;
    env->hflags |= s->irq_shadow ? HF_INHIBIT_IRQ_MASK : 0;
    cpu_sync_bndcs_hflags(env);
    cpu_sync_avx_hflag(env);

    cpu_set_mxcsr(env, s->mxcsr & 0xffff);
    hvdbt_vcpu_get_vectors(cpu->vcpu, &v);
    for (int i = 0; i < 16; i++) {
        env->xmm_regs[i].ZMM_Q(0) = v.low[i][0];
        env->xmm_regs[i].ZMM_Q(1) = v.low[i][1];
        env->xmm_regs[i].ZMM_Q(2) = v.high[i][0];
        env->xmm_regs[i].ZMM_Q(3) = v.high[i][1];
    }
    for (int i = 0; i < 8; i++) {
        env->fpregs[i].mmx.MMX_Q(0) = page->mm[i];
        env->fpregs[i].d.high = page->fp_exp[i];
        env->fptags[i] = !(page->fp_tags >> i & 1);
    }
    env->fpstt = page->fp_top & 7;
    cpu_set_fpuc(env, page->fcw);
    env->fpus = page->fsw & ~0x3800;
    env->fpop = page->fop;
    env->fpcs = page->fcs;
    env->fpds = page->fds;
    env->fpip = page->fip;
    env->fpdp = page->fdp;

    cpu->tcg_insns = 0;
    cpu->tlb_flushes = hvdbt_tlb_flushes(cs);
}

/* ---- Writes to RAM by TCG and by devices ---- */

/* Calls the engine for the parts of a range below and above 4 GB. */
static bool hvdbt_tell_engine(uint64_t offset, uint64_t len)
{
    bool tracked = false;

    if (offset < hv.below_4g) {
        uint64_t n = MIN(len, hv.below_4g - offset);

        tracked = hvdbt_written(offset, n);
        offset += n;
        len -= n;
    }
    if (len) {
        tracked |= hvdbt_written(HIGH_RAM + offset - hv.below_4g, len);
    }
    return tracked;
}

/*
 * TCG tells of a write before it does it. In the meantime another vCPU can
 * have looked at the page again, and still have seen what was there before. So
 * tell the engine once more when the write is done. For most of them
 * hvdbt_write_done() does that. Those that a helper makes itself are done when
 * TCG gets to another TB.
 */
static void hvdbt_writes_done(HvCpu *cpu)
{
    for (unsigned i = 0; i < cpu->write_count; i++) {
        hvdbt_tell_engine(cpu->writes[i].offset, cpu->writes[i].len);
    }
    cpu->write_count = 0;
}

static void hvdbt_write_begins(HvCpu *cpu, uint64_t offset, uint64_t len)
{
    const unsigned max = ARRAY_SIZE(cpu->writes);

    if (cpu->write_count == max) {
        /* No instruction has as many at a time, so the first one is done. */
        hvdbt_tell_engine(cpu->writes[0].offset, cpu->writes[0].len);
        memmove(&cpu->writes[0], &cpu->writes[1],
                (max - 1) * sizeof(cpu->writes[0]));
        cpu->write_count--;
    }
    cpu->writes[cpu->write_count].offset = offset;
    cpu->writes[cpu->write_count++].len = len;
}

/* As hvdbt_writes_done(), but just after the write */
static void hvdbt_write_done(uint64_t addr, uint64_t len)
{
    HvCpu *cpu = hvdbt_cpu(current_cpu);
    uint64_t offset = addr - hv.ram_base;

    for (unsigned i = 0; i < cpu->write_count; i++) {
        if (cpu->writes[i].offset == offset && cpu->writes[i].len == len) {
            hvdbt_tell_engine(offset, len);
            cpu->write_count--;
            memmove(&cpu->writes[i], &cpu->writes[i + 1],
                    (cpu->write_count - i) * sizeof(cpu->writes[0]));
            break;
        }
    }
}

static bool hvdbt_note_write(uint64_t addr, uint64_t len, bool by_tcg)
{
    HvCpu *cpu;
    bool tracked;

    if (!qatomic_load_acquire(&hv.tracking) || !len || addr < hv.ram_base ||
        addr >= hv.ram_base + hv.ram_bytes) {
        return false;
    }
    len = MIN(len, hv.ram_bytes - (addr - hv.ram_base));
    tracked = hvdbt_tell_engine(addr - hv.ram_base, len);
    if (!by_tcg) {
        return true;
    }
    cpu = hvdbt_cpu(current_cpu);
    if (hvdbt_smp()) {
        /* Another vCPU can make the page one of interest at any time. */
        hvdbt_write_begins(cpu, addr - hv.ram_base, len);
        return true;
    }
    if (tracked) {
        return true;
    }
    hvdbt_write_span_note(&cpu->dirtied, addr, len, TARGET_PAGE_SIZE);
    return false;
}

/* Make TCG report writes to all of RAM, by having no page code-dirty. */
static void hvdbt_protect_ram(HvCpu *cpu)
{
    if (cpu->protect_all) {
        physical_memory_test_and_clear_dirty(hv.ram_base, hv.ram_bytes,
                                             DIRTY_MEMORY_CODE, NULL);
    } else if (cpu->dirtied.pending) {
        RAMDirtyRange ranges[ARRAY_SIZE(cpu->dirtied.ranges)];

        for (unsigned i = 0; i < cpu->dirtied.count; i++) {
            ranges[i].start = cpu->dirtied.ranges[i].first;
            ranges[i].length = cpu->dirtied.ranges[i].last - ranges[i].start +
                               TARGET_PAGE_SIZE;
        }
        physical_memory_test_and_clear_dirty_ranges(ranges, cpu->dirtied.count,
                                                    DIRTY_MEMORY_CODE);
    }
    cpu->protect_all = false;
    cpu->dirtied.pending = false;
}

/* ---- Creating the engine ---- */

static void hvdbt_map_add(MemoryListener *listener,
                          MemoryRegionSection *section)
{
    if (hvdbt_plain_ram(section)) {
        hvdbt_map_ram(section->offset_within_address_space,
                      int128_get64(section->size), section->readonly);
    }
}

/* What of RAM is there, and what of that can be written.  No vCPU runs. */
static void hvdbt_update_map(void)
{
    MemoryListener listener = {
        .name = "hvdbt-map",
        .region_add = hvdbt_map_add,
    };

    hvdbt_map_reset();
    /* This calls it for all there is. */
    memory_listener_register(&listener, &address_space_memory);
    memory_listener_unregister(&listener);
    hv.map_stale = false;
}

/* Back to plain TCG. No vCPU is in the engine, or can go there. */
static void hvdbt_forget(void)
{
    if (hv.created) {
        hvdbt_forget_all();
    }
    qatomic_set(&hv.active, false);
    qatomic_set(&hv.tracking, false);
    for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
        hv_cpus[i].protect_all = true;
        hv_cpus[i].dirtied.pending = false;
        hv_cpus[i].write_count = 0;
    }
}

/* A reset, or a snapshot which is loaded: RAM changes. vCPUs are stopped. */
static void hvdbt_reset(void *opaque)
{
    hvdbt_forget();
    hv.map_stale = true;
    for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
        hv_cpus[i].until_kernel = true;
    }
}

/* These run while no vCPU does. */

static void hvdbt_give_up(CPUState *cs, run_on_cpu_data data)
{
    hvdbt_forget();
}

static void hvdbt_remap(CPUState *cs, run_on_cpu_data data)
{
    BQL_LOCK_GUARD();
    if (hv.active && hv.map_stale) {
        hvdbt_update_map();
        hvdbt_forget_all();
    }
}

/* What the vCPUs have written until now is not in the bitmap: all of RAM is. */
static void hvdbt_start_log(CPUState *cs, run_on_cpu_data data)
{
    hvdbt_forget();
    physical_memory_set_dirty_range(hv.ram_base, hv.ram_bytes,
                                    1 << DIRTY_MEMORY_MIGRATION);
}

static void hvdbt_commit(MemoryListener *listener)
{
    if (hv.active && hv.map_stale) {
        /* The vCPU which has changed it does not go on before this is done. */
        async_safe_run_on_cpu(current_cpu ?: first_cpu, hvdbt_remap,
                              RUN_ON_CPU_NULL);
    }
}

/*
 * The dirty bitmap has to be right while a guest is migrated, and the engine
 * does not write it. Use TCG for that time. Snapshots do not need this: the
 * guest is stopped for them.
 */
static bool hvdbt_log_start(MemoryListener *listener, Error **errp)
{
    qatomic_set(&hv.dirty_log, true);
    if (runstate_is_running()) {
        async_safe_run_on_cpu(first_cpu, hvdbt_start_log, RUN_ON_CPU_NULL);
    }
    return true;
}

static void hvdbt_log_stop(MemoryListener *listener)
{
    qatomic_set(&hv.dirty_log, false);
    /* The engine takes over when there is no TB. */
    queue_tb_flush(first_cpu);
}

static MemoryListener hvdbt_listener = {
    .name = "hvdbt",
    .region_add = hvdbt_section_add,
    .region_del = hvdbt_section_del,
    .commit = hvdbt_commit,
    .log_sync = hvdbt_direct_sync,
    .log_global_start = hvdbt_log_start,
    .log_global_stop = hvdbt_log_stop,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
};

static bool hvdbt_init(MachineState *ms, const char **why)
{
    if (!object_dynamic_cast(OBJECT(ms), TYPE_X86_MACHINE)) {
        *why = "not available for this machine";
        return false;
    }
    if (ms->smp.max_cpus > HVDBT_MAX_CPUS) {
        *why = "it can have at most 64 vCPUs";
        return false;
    }
    if (ms->maxram_size > ms->ram_size) {
        *why = "memory can be added while the guest runs";
        return false;
    }
    if (!hvdbt_supported(why)) {
        return false;
    }
    return true;
}

/* What all vCPUs share */
static const char *hvdbt_make_config(CPUState *cs)
{
    MachineState *ms = current_machine;
    X86MachineState *x86ms = X86_MACHINE(ms);
    CPUX86State *env = cpu_env(cs);

    if (!ms->ram || !ms->ram->ram_block) {
        /* -numa node,memdev= */
        return "guest memory is not in one piece";
    }
    if (x86ms->above_4g_mem_size && x86ms->above_4g_mem_start != HIGH_RAM) {
        return "the high part of guest memory is not at 4 GB";
    }
    if (env->user_tsc_khz && env->user_tsc_khz != 1000000) {
        return "its time stamp counter does not have another frequency";
    }
    hv.ram_base = memory_region_get_ram_addr(ms->ram);
    hv.ram_bytes = ms->ram_size;
    hv.below_4g = x86ms->above_4g_mem_size ? x86ms->below_4g_mem_size :
                                             ms->ram_size;
    hv.ram_host = memory_region_get_ram_ptr(ms->ram);
    hv.config = (HvdbtConfig) {
        .ram = hv.ram_host,
        .ram_size = ms->ram_size,
        .ram_below_4g = x86ms->above_4g_mem_size ? hv.below_4g : 0,
        .phys_bits = X86_CPU(cs)->phys_bits,
        .max_cpus = ms->smp.max_cpus,
        .tzcnt_lzcnt = (env->features[FEAT_7_0_EBX] & CPUID_7_0_EBX_BMI1) &&
                       (env->features[FEAT_8000_0001_ECX] & CPUID_EXT3_ABM),
        .intel = IS_INTEL_CPU(env),
    };
    return NULL;
}

static bool hvdbt_create(CPUState *cs)
{
    HvCpu *cpu = hvdbt_cpu(cs);
    g_autofree char *error = NULL;

    if (!hv.created) {
        error = g_strdup(hvdbt_make_config(cs));
    }
    if (!error) {
        cpu->vcpu = hvdbt_vcpu_new(cs->cpu_index, &hv.config, &hvdbt_vcpu_ops,
                                   cs, &error);
    }
    if (!cpu->vcpu) {
        warn_report("hybrid=on has no effect: %s", error);
        return false;
    }
    cpu->protect_all = true;
    cpu->tcg_insns = UINT_MAX;
    if (!hv.created) {
        hv.created = true;
        hv.map_stale = true;
        qemu_register_reset(hvdbt_reset, NULL);
        memory_listener_register(&hvdbt_listener, &address_space_memory);
    }
    return true;
}

/* A vCPU which is unplugged. The first one can not be. */
static void hvdbt_destroy(CPUState *cs)
{
    HvCpu *cpu;

    if (cs->cpu_index >= HVDBT_MAX_CPUS) {
        return;
    }
    cpu = hvdbt_cpu(cs);
    if (cpu->vcpu) {
        hvdbt_vcpu_free(cpu->vcpu);
    }
    memset(cpu, 0, sizeof(*cpu));
}

/* ---- Hand-off ---- */

/*
 * What keeps the vCPU on TCG. @short_stay is set for what an operating system
 * does now and then for a few instructions.
 */
static bool hvdbt_accepts(CPUState *cs, uint32_t flags, bool *short_stay)
{
    CPUX86State *env = cpu_env(cs);

    *short_stay = false;
    if (!(flags & HF_LMA_MASK) ||
        (flags & (HF_SMM_MASK | HF_GUEST_MASK)) ||
        !(env->hflags2 & HF2_GIF_MASK) || env->a20_mask != -1 ||
        (env->cr[0] & CR0_EM_MASK) ||
        (env->cr[4] & ~ENGINE_CR4) || (env->xcr0 & ~ENGINE_XCR0)) {
        return false;
    }
    /* The debugger's, and those of the guest in DR7 */
    if (!QTAILQ_EMPTY(&cs->breakpoints) || !QTAILQ_EMPTY(&cs->watchpoints) ||
        cpu_single_stepping(cs)) {
        return false;
    }
#ifdef CONFIG_PLUGIN
    if (!bitmap_empty(cs->plugin_state->event_mask, QEMU_PLUGIN_EV_MAX)) {
        return false;
    }
#endif
    if ((flags & TF_MASK) || (env->hflags2 & HF2_NMI_MASK)) {
        *short_stay = true;
        return false;
    }
    if ((flags & HF_CPL_MASK) == 3 && !hvdbt_fpu_supported(env->mxcsr)) {
        /* It would come back for each instruction of SSE. */
        *short_stay = true;
        return false;
    }
    if (!(flags & HF_CS64_MASK)) {
        const SegmentCache *code = &env->segs[R_CS], *stack = &env->segs[R_SS];
        int cpl = flags & HF_CPL_MASK;

        *short_stay = true;
        if (!(flags & HF_CS32_MASK) || !(flags & HF_SS32_MASK) || cpl != 3) {
            return false;
        }
        if (code->base || code->limit != 0xffffffff || stack->base ||
            stack->limit != 0xffffffff || (stack->flags & DESC_E_MASK) ||
            hvdbt_segments_bad(hvdbt_seg_bad(env), cpl)) {
            return false;
        }
    } else if ((flags & HF_CPL_MASK) != 0 && (flags & HF_CPL_MASK) != 3) {
        *short_stay = true;
        return false;
    }
    return true;
}

static bool hvdbt_want_engine(CPUState *cs, vaddr pc, uint32_t flags)
{
    HvCpu *cpu = hvdbt_cpu(cs);
    bool short_stay;

    if (hv.dead || qatomic_read(&hv.dirty_log)) {
        return false;
    }
    if (!cpu->vcpu || cpu->until_kernel) {
        /*
         * An application processor comes here from real mode, and waits until
         * the first one has made the VM.
         */
        if ((int64_t)pc >= 0 || (cs->cpu_index && !hv.created)) {
            return false;
        }
    }
    if (!hvdbt_accepts(cs, flags, &short_stay)) {
        if (hv.active && !hvdbt_smp() && !short_stay) {
            /* Nobody is in the engine, so TCG can work as usual. */
            hv.active = false;
        }
        return false;
    }
    cpu->until_kernel = false;
    return true;
}

static uint32_t hvdbt_select_cflags(CPUState *cs, vaddr pc, uint32_t flags,
                                    uint32_t cflags, bool exact, bool *handoff)
{
    HvCpu *cpu = hvdbt_cpu(cs);
    unsigned count = cflags & CF_COUNT_MASK;

    if (!qatomic_read(&hv.active)) {
        return cflags;
    }
    hvdbt_writes_done(cpu);
    if (!exact) {
        if (hvdbt_want_engine(cs, pc, flags)) {
            *handoff = true;
            return cflags;
        }
        if (!hv.active) {
            return cflags;
        }
    }
    return (cflags & ~CF_COUNT_MASK) | CF_HANDOFF_GUARD | CF_NO_GOTO_TB |
           CF_NO_GOTO_PTR | (count ?: GUARDED_TB_INSNS);
}

static void hvdbt_left_tcg(CPUState *cs)
{
    hvdbt_writes_done(hvdbt_cpu(cs));
}

static void hvdbt_completed_tb(CPUState *cs, unsigned instructions)
{
    HvCpu *cpu = hvdbt_cpu(cs);

    cpu->tcg_insns += MIN(instructions, UINT_MAX - cpu->tcg_insns);
}

/* Lets TCG run the instruction the engine could not. */
static void hvdbt_fall_back(CPUState *cs)
{
    CPUX86State *env = cpu_env(cs);
    uint32_t vector = hvdbt_vcpu_state(hvdbt_cpu(cs)->vcpu)->injecting - 1;

    trace_hvdbt_fallback(cs->cpu_index, env->eip,
                         hvdbt_vcpu_detail(hvdbt_cpu(cs)->vcpu));
    if (vector < 256) {
        cs->exception_index = EXCP_HARDIRQ | vector;
        return;
    }
    /* No interrupt can come before it, as for other exact TBs. */
    cs->cflags_next_tb = (cs->tcg_cflags & ~CF_COUNT_MASK) | CF_NOIRQ | 1;
}

static void hvdbt_run(CPUState *cs)
{
    static __thread bool qos_set;
    HvCpu *cpu = hvdbt_cpu(cs);
    HvdbtExit result = HVDBT_EXIT_BOUNDARY;
    bool run;

    if (!qos_set) {
        /*
         * vCPUs wait for each other's locks. On an efficiency core, where the
         * default QoS can put them, one that holds a lock stops all others.
         */
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        qos_set = true;
    }
    if (hv.dead || hv.dirty_log) {
        return;
    }
    if (!cpu->vcpu && !hvdbt_create(cs)) {
        hv.dead = true;
        async_safe_run_on_cpu(cs, hvdbt_give_up, RUN_ON_CPU_NULL);
        return;
    }
    if (!hv.active) {
        if (hv.map_stale) {
            hvdbt_update_map();
            hvdbt_forget_all();
        }
        /* Nobody has counted what TCG did, which may have been an INVLPG. */
        cpu->tcg_insns = UINT_MAX;
        /*
         * From now on TCG has to compare its TBs with the guest's code, so
         * drop those which it does not do that for. This happens when the
         * thread gets back to its loop, and then the vCPU comes here again.
         */
        qatomic_store_release(&hv.tracking, true);
        qatomic_store_release(&hv.active, true);
        trace_hvdbt_start();
        queue_tb_flush(cs);
        return;
    }
    hvdbt_protect_ram(cpu);

    /*
     * Pairs with hvdbt_kick(): either it sees this, or we see the request.
     * The loop of TCG handles all of these.
     */
    qatomic_set_mb(&cpu->in_engine, true);
    if (!cpu_can_run(cs) || !cpu_work_list_empty(cs) ||
        cpu_test_interrupt(cs, OTHER_INTERRUPTS)) {
        qatomic_set(&cpu->in_engine, false);
        return;
    }
    hvdbt_put_state(cs);
    trace_hvdbt_enter(cs->cpu_index, cpu_env(cs)->eip);
    /* start_exclusive() waits for this vCPU as for one that runs TBs. */
    bql_unlock();
    cpu_exec_start(cs);
    /*
     * Exclusive work can have been done between the two, which did not wait for
     * this vCPU: hvdbt_forget().  From here on it would have to.
     */
    run = qatomic_read(&hv.active) && !qatomic_read(&hv.dirty_log) && !hv.dead;
    if (run) {
        result = hvdbt_vcpu_run(cpu->vcpu);
    }
    cpu_exec_end(cs);
    bql_lock();
    qatomic_set(&cpu->in_engine, false);
    if (run) {
        hvdbt_get_state(cs);
    }
    if (!runstate_is_running()) {
        cpu_disable_ticks_later();
    }
    if (!run) {
        return;
    }

    switch (result) {
    case HVDBT_EXIT_BOUNDARY:
        cs->halted = hvdbt_vcpu_state(cpu->vcpu)->halted == 1;
        /* The loop of the vCPU thread does what it was stopped for. */
        break;
    case HVDBT_EXIT_FALLBACK:
        hvdbt_fall_back(cs);
        break;
    case HVDBT_EXIT_TRIPLE_FAULT:
        cs->halted = 1;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        break;
    case HVDBT_EXIT_ERROR:
        error_report("hvdbt: vCPU %d: %s", cs->cpu_index,
                     hvdbt_vcpu_error(cpu->vcpu));
        cpu_dump_state(cs, stderr, CPU_DUMP_CODE);
        /* After a reset the guest can still run on TCG. */
        hv.dead = true;
        vm_stop(RUN_STATE_INTERNAL_ERROR);
        break;
    }
}

static void hvdbt_nop(CPUState *cs, run_on_cpu_data data)
{
}

/* A vCPU has to leave the engine for its work. */
static void hvdbt_synchronize_state(CPUState *cs)
{
    if (cs->cpu_index >= 0 && cs->cpu_index < HVDBT_MAX_CPUS &&
        qatomic_read(&hvdbt_cpu(cs)->in_engine) && !qemu_cpu_is_self(cs)) {
        run_on_cpu(cs, hvdbt_nop, RUN_ON_CPU_NULL);
    }
}

static void hvdbt_kick(CPUState *cs)
{
    HvCpu *cpu;

    if (cs->cpu_index < 0 || cs->cpu_index >= HVDBT_MAX_CPUS) {
        return;                         /* it is just being made */
    }
    cpu = hvdbt_cpu(cs);
    if (!qatomic_read(&cpu->in_engine)) {
        return;
    }
    if (cpu_exclusive_pending() || qatomic_read(&cs->stop) ||
        !cpu_work_list_empty(cs)) {
        /* QEMU needs the state, or the vCPU out of the way. */
        hvdbt_vcpu_stop(cpu->vcpu);
    } else {
        hvdbt_vcpu_interrupt(cpu->vcpu);
    }
}

static const TcgHandoffOps hvdbt_ops = {
    .init = hvdbt_init,
    .want_engine = hvdbt_want_engine,
    .select_cflags = hvdbt_select_cflags,
    .completed_tb = hvdbt_completed_tb,
    .left_tcg = hvdbt_left_tcg,
    .synchronize_state = hvdbt_synchronize_state,
    .run = hvdbt_run,
    .kick = hvdbt_kick,
    .note_write = hvdbt_note_write,
    .write_done = hvdbt_write_done,
    .destroy = hvdbt_destroy,
};

static void __attribute__((constructor)) hvdbt_register(void)
{
    tcg_handoff_register(&hvdbt_ops);
}
