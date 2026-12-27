/*
 * Nested virtualization with Hypervisor.framework: keep the guests of the
 * guest away from memory that is gone
 *
 * The framework translates for a nested guest with tables that combine the
 * stage 2 of the guest hypervisor with ours. hv_vm_unmap() does not change
 * them (seen on macOS 15.6 and 27.0), hv_vm_protect() cannot be relied on to
 * do it, and there is no other call for it. They are dropped when the guest
 * hypervisor invalidates its stage 2.
 *
 * So run that instruction ourselves, on a vCPU of our own that does nothing
 * else. It is no CPU of the machine, and the GIC does not know it as it has no
 * MPIDR. No state of the guest has to be borrowed, and it does not matter what
 * the CPUs of the guest are doing. The TLBI is for the inner shareable domain
 * and for all VMIDs, and does not depend on which address the nested guest
 * sees the memory at.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/cacheflush.h"
#include "qemu/error-report.h"
#include "qemu/lockable.h"
#include "qemu/memalign.h"
#include "qemu/thread.h"
#include "system/address-spaces.h"
#include "system/hvf.h"
#include "system/hvf_int.h"
#include "system/memory.h"
#include "system/system.h"
#include "hvf_arm.h"
#include "target/arm/cpu.h"
#include "target/arm/internals.h"
#include "trace.h"

/* The immediate of the SMC that ends the code below */
#define FLUSH_DONE 0x51

/* Runs at EL2 with the MMU off */
static const uint32_t flush_code[] = {
    0xd5033b9f,                         /* dsb ish */
    0xd50c839f,                         /* tlbi alle1is */
    0xd5033b9f,                         /* dsb ish */
    0xd5033fdf,                         /* isb */
    0xd4000003 | FLUSH_DONE << 5,       /* smc #FLUSH_DONE */
};

/* 100 times 100 ms, so that a Mac that was asleep in between does not count */
#define TIMEOUT_STEPS   100
#define TIMEOUT_STEP_MS 100

/* The vCPUs of the machine */
static struct {
    QemuMutex lock;
    QemuCond stopped;
    QemuCond resumed;
    unsigned running;                   /* in hv_vcpu_run() */
    bool stop;
    bool failed;                        /* they must never run again */
} guest;

/* The VM was created with EL2. The machine property may change later. */
static bool active;

/*
 * Protects what follows. Held for a whole flush, and from before a page is
 * made writable, or protected as its dirty state was cleared, until that is
 * recorded here. So whoever has the lock finds a record that agrees with the
 * framework, and no flush under way that it would have to wait for.
 */
static QemuMutex nested_lock;

/* Our own vCPU */
static struct {
    QemuThread thread;
    QemuSemaphore request;
    QemuSemaphore done;
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit;
    void *code;
    hwaddr gpa;
    bool ok;
    bool started;
} flusher;

/* Something was taken away in the current memory transaction */
static bool flush_pending;

/*
 * What the guest may have been able to write to since its dirty state was last
 * cleared, as one range that can be too large. Nothing if start == end.
 */
static hwaddr writable_start, writable_end;

static bool flusher_create_vcpu(void)
{
    hv_return_t ret = hv_vcpu_create(&flusher.vcpu, &flusher.exit, NULL);

    if (ret != HV_SUCCESS) {
        error_report("nested virtualization needs one vCPU more than the "
                     "machine has: %s", hvf_return_string(ret));
        return false;
    }
    if (__builtin_available(macOS 15.0, *)) {
        ret = hv_vcpu_set_sys_reg(flusher.vcpu, HV_SYS_REG_HCR_EL2, HCR_RW);
        if (ret == HV_SUCCESS) {
            /* Only the bits that are RES1 */
            ret = hv_vcpu_set_sys_reg(flusher.vcpu, HV_SYS_REG_SCTLR_EL2,
                                      0x30c50830);
        }
    }
    if (ret != HV_SUCCESS) {
        error_report("hvf: cannot set up the vCPU for nested guests: %s",
                     hvf_return_string(ret));
    }
    return ret == HV_SUCCESS;
}

static bool flusher_run(void)
{
    uint64_t size = hvf_stage2_page_size();
    hv_vcpu_exit_t *exit = flusher.exit;
    hv_return_t ret;

    /* Mapped only while the guest is stopped, so that it never sees it */
    ret = hv_vm_map(flusher.code, flusher.gpa, size,
                    HV_MEMORY_READ | HV_MEMORY_EXEC);
    if (ret != HV_SUCCESS) {
        error_report("hvf: cannot flush nested guests: no page at 0x%" PRIx64
                     ": %s", flusher.gpa, hvf_return_string(ret));
        return false;
    }
    ret = hv_vcpu_set_reg(flusher.vcpu, HV_REG_PC, flusher.gpa);
    if (ret == HV_SUCCESS) {
        ret = hv_vcpu_set_reg(flusher.vcpu, HV_REG_CPSR,
                              PSTATE_DAIF | PSTATE_MODE_EL2h);
    }
    if (ret == HV_SUCCESS) {
        do {
            ret = hv_vcpu_run(flusher.vcpu);
        } while (ret == HV_SUCCESS && exit->reason == HV_EXIT_REASON_CANCELED);
    }
    assert_hvf_ok(hv_vm_unmap(flusher.gpa, size));
    if (ret != HV_SUCCESS) {
        error_report("hvf: cannot flush nested guests: %s",
                     hvf_return_string(ret));
        return false;
    }
    if (exit->reason != HV_EXIT_REASON_EXCEPTION ||
        syn_get_ec(exit->exception.syndrome) != EC_AA64_SMC ||
        (exit->exception.syndrome & 0xffff) != FLUSH_DONE) {
        error_report("hvf: cannot flush nested guests: exit %u, "
                     "syndrome 0x%" PRIx64, exit->reason,
                     (uint64_t)exit->exception.syndrome);
        return false;
    }
    return true;
}

static void *flusher_thread(void *arg)
{
    flusher.ok = flusher_create_vcpu();
    qemu_sem_post(&flusher.done);
    while (flusher.ok) {
        qemu_sem_wait(&flusher.request);
        flusher.ok = flusher_run();
        qemu_sem_post(&flusher.done);
    }
    return NULL;
}

/* When all vCPUs of the machine exist, and none of them has run */
static void flusher_start(Notifier *notifier, void *data)
{
    size_t size = MAX(qemu_real_host_page_size(), hvf_stage2_page_size());

    flusher.code = qemu_memalign(size, size);
    memset(flusher.code, 0, size);
    memcpy(flusher.code, flush_code, sizeof(flush_code));
    flush_idcache_range((uintptr_t)flusher.code, (uintptr_t)flusher.code, size);

    qemu_sem_init(&flusher.request, 0);
    qemu_sem_init(&flusher.done, 0);
    qemu_thread_create(&flusher.thread, "hvf-nested-flush", flusher_thread,
                       NULL, QEMU_THREAD_DETACHED);
    qemu_sem_wait(&flusher.done);
    if (!flusher.ok) {
        exit(EXIT_FAILURE);
    }
    flusher.started = true;
}

typedef struct FreePage {
    uint64_t size;
    hwaddr limit;                       /* what the guest can address */
    hwaddr end;                         /* of the ranges before */
    hwaddr gpa;
} FreePage;

static void free_page_before(FreePage *f, hwaddr start)
{
    start = QEMU_ALIGN_DOWN(MIN(start, f->limit), f->size);
    if (start > f->end && start - f->end >= f->size) {
        /* The last page of the gap: new things are added at the other end */
        f->gpa = start - f->size;
    }
}

static bool free_page_cb(Int128 start, Int128 len, const MemoryRegion *mr,
                         hwaddr offset, void *opaque)
{
    FreePage *f = opaque;

    free_page_before(f, int128_get64(start));
    f->end = int128_getlo(int128_add(start, len));
    /* 0 is the end of the address space */
    return f->end == 0 || f->end >= f->limit;
}

/*
 * A page where the machine has nothing at the moment. Migration gets here
 * without the BQL, but no device can be added then, and the windows for the
 * BARs of PCI devices are not free even where they are empty.
 */
static hwaddr find_free_page(void)
{
    FreePage f = {
        .size = hvf_stage2_page_size(),
        .limit = 1ULL << hvf_arch_get_ipa_bit_size(),
        .gpa = HWADDR_MAX,
    };

    RCU_READ_LOCK_GUARD();
    flatview_for_each_range(address_space_to_flatview(&address_space_memory),
                            free_page_cb, &f);
    if (f.end) {
        free_page_before(&f, f.limit);
    }
    return f.gpa;
}

static void guest_stop(void)
{
    CPUState *cpu;

    qemu_mutex_lock(&guest.lock);
    guest.stop = true;
    for (int i = 0; guest.running; i++) {
        if (i == TIMEOUT_STEPS) {
            /* There is no other way to keep it from running */
            error_report("hvf: a vCPU does not stop, and its nested guests "
                         "could still use memory that was removed: exiting");
            _exit(EXIT_FAILURE);
        }
        /* A vCPU that is only about to run will return at once */
        CPU_FOREACH(cpu) {
            hvf_kick_vcpu_thread(cpu);
        }
        qemu_cond_timedwait(&guest.stopped, &guest.lock, TIMEOUT_STEP_MS);
    }
    qemu_mutex_unlock(&guest.lock);
}

static void guest_resume(bool failed)
{
    qemu_mutex_lock(&guest.lock);
    guest.stop = false;
    guest.failed = failed;
    qemu_cond_broadcast(&guest.resumed);
    qemu_mutex_unlock(&guest.lock);
}

static bool flusher_wait(void)
{
    for (int i = 0; i < TIMEOUT_STEPS; i++) {
        if (qemu_sem_timedwait(&flusher.done, TIMEOUT_STEP_MS) == 0) {
            return flusher.ok;
        }
    }
    error_report("hvf: cannot flush nested guests: no answer");
    return false;
}

/*
 * When this returns, no guest of the guest reaches memory that was unmapped or
 * writes to memory that was write protected before. They are all stopped in
 * the meantime, so that none of them brings an old translation back. If the
 * flush fails, no vCPU enters the guest again.
 *
 * This neither needs nor releases the BQL: memory listeners must not release
 * it, and migration clears the dirty state without it. That is also why this
 * does not use accel_ioctl_inhibit_begin(). Called with the lock.
 */
static void flush_nested_guests(void)
{
    bool ok;

    if (!flusher.started || guest.failed) {
        return;                         /* no vCPU has run, or will run */
    }

    trace_hvf_flush_nested_guests();
    guest_stop();
    flusher.gpa = find_free_page();
    qemu_sem_post(&flusher.request);
    ok = flusher_wait();
    if (!ok) {
        error_report("hvf: the guest is stopped, as its nested guests could "
                     "still use memory that was removed");
    }
    guest_resume(!ok);
}

/*
 * Around hv_vcpu_run(), without the BQL. Waits for the end of a flush. Returns
 * false when the guest must not run any more.
 */
bool hvf_nested_run_begin(void)
{
    QEMU_LOCK_GUARD(&guest.lock);
    while (guest.stop) {
        qemu_cond_wait(&guest.resumed, &guest.lock);
    }
    if (guest.failed) {
        return false;
    }
    guest.running++;
    return true;
}

void hvf_nested_run_end(void)
{
    QEMU_LOCK_GUARD(&guest.lock);
    if (--guest.running == 0 && guest.stop) {
        qemu_cond_signal(&guest.stopped);
    }
}

/* Returns whether anything in the range may have been writable */
static bool writable_del(hwaddr start, uint64_t size)
{
    hwaddr end = start + size;

    if (writable_start == writable_end ||
        end <= writable_start || start >= writable_end) {
        return false;
    }
    if (start <= writable_start) {
        writable_start = MIN(end, writable_end);
    } else if (end >= writable_end) {
        writable_end = start;
    }
    return true;
}

bool hvf_nested_active(void)
{
    return active;
}

void hvf_nested_mem_lock(void)
{
    if (active) {
        qemu_mutex_lock(&nested_lock);
    }
}

void hvf_nested_mem_unlock(void)
{
    if (active) {
        qemu_mutex_unlock(&nested_lock);
    }
}

/*
 * Memory whose dirty state is tracked has become writable. Called with the
 * lock, taken before the protection was changed.
 */
void hvf_nested_mem_writable(hwaddr start, uint64_t size)
{
    if (!active) {
        return;
    }
    if (writable_start == writable_end) {
        writable_start = start;
        writable_end = start + size;
    } else {
        writable_start = MIN(writable_start, start);
        writable_end = MAX(writable_end, start + size);
    }
}

/* The dirty state is not tracked any more. */
void hvf_nested_mem_untracked(hwaddr start, uint64_t size)
{
    if (active) {
        QEMU_LOCK_GUARD(&nested_lock);
        writable_del(start, size);
    }
}

/*
 * The dirty state was cleared, and the memory write protected. Called with the
 * lock, taken before the protection was changed.
 */
void hvf_nested_mem_cleaned(hwaddr start, uint64_t size)
{
    if (!active) {
        return;
    }
    /* Displays do this for each refresh, also when nothing has changed */
    if (writable_del(start, size) || flush_pending) {
        flush_nested_guests();
    }
}

/* In a memory transaction: memory was unmapped, or write protected. */
void hvf_nested_mem_removed(hwaddr start, uint64_t size)
{
    if (active) {
        QEMU_LOCK_GUARD(&nested_lock);
        writable_del(start, size);
        flush_pending = true;
    }
}

/*
 * The end of the memory transaction. What was removed is still allocated: its
 * owner waits for this, and RCU callbacks for the BQL.
 */
void hvf_nested_mem_commit(void)
{
    if (active) {
        QEMU_LOCK_GUARD(&nested_lock);
        if (flush_pending) {
            flush_nested_guests();
            flush_pending = false;
        }
    }
}

void hvf_nested_init(void)
{
    static Notifier notifier = { .notify = flusher_start };

    qemu_mutex_init(&guest.lock);
    qemu_cond_init(&guest.stopped);
    qemu_cond_init(&guest.resumed);
    qemu_mutex_init(&nested_lock);
    active = true;
    qemu_add_machine_init_done_notifier(&notifier);
}
