/*
 * hvdbt: the virtual machine
 *
 * Based on Virtual Intel Mac (https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon)
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * Makes the VM and its vCPUs, runs them, answers the calls of the monitor, and
 * has the translated code: the code cache, and the tables which describe it.
 *
 * The VM can read those but not write them.  What is needed here is in memory
 * of QEMU (vm.blocks and vm.frame_blocks), and arguments of calls are checked.
 */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bitops.h"
#include "qemu/guest-random.h"
#include "qemu/host-utils.h"
#include "qemu/lockable.h"
#include "qemu/thread.h"
#include "qemu/units.h"
#include <Hypervisor/Hypervisor.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include "abi.h"
#include "host.h"
#include "translator.h"

#define HIGH_RAM            (4 * GiB)
#define PAGE_SIZE_2M        (2 * MiB)

#define CODE_WORDS          (CODE_BYTES / 4)
#define FIRST_WORD          (STUBS_BYTES / 4)
#define INSN_NOP            0xd503201f

#define TICKS_TO_NS(t)      ((t) * 125 / 3)
#define NS_TO_TICKS(n)      ((n) * 3 / 125)

/* A block of code.  Links have the index of a block, plus 1. */
typedef struct Block {
    uint32_t offset;            /* in the page */
    uint32_t frame[2];
    uint32_t next[2];           /* others with code of these frames */
    uint32_t code, words;       /* from OFF_CODE */
    uint16_t depends_from, depends_to; /* bytes, from the first page on */
    uint32_t hash;              /* where it is in the table */
    uint8_t mode;
    bool dead;
} Block;

/*
 * A branch that waits for a block for its target, in the same page.  Also the
 * start of a block that was dropped: there may be branches to it.
 */
typedef struct Link {
    uint32_t target;            /* offset in the page */
    uint32_t word;
    uint32_t next;              /* of this frame, plus 1 */
} Link;
#define LINKS_MAX           BLOCKS_MAX

#define FRAME_DROPS_MAX     16

struct HvdbtVcpu {
    uint32_t index;
    HvdbtOps ops;
    void *opaque;
    hv_vcpu_t hv;
    hv_vcpu_exit_t *exit;
    HvdbtCpu *cpu;
    uint8_t *pages;
    bool started;
    uint64_t sleep_ticks;
    uint64_t detail;
    char *error;
    /* Set by any thread */
    bool kicked, stop, memory_changed;
    QemuMutex halt_lock;
    QemuCond halt_cond;
    bool woken, halting;
    /* Only for the thread of the vCPU: how long to wait without sleeping */
    uint64_t halt_poll;
};

static struct {
    HvdbtConfig config;
    uint8_t *priv;
    uint64_t priv_ipa;
    uint64_t ram_top;
    bool large_ipa, has_afp;
    bool unmapping;             /* in hvdbt_unmap_direct() */
    bool failed;                /* a vCPU can not go on */
    /* Memory of a device, see hvdbt_map_direct() */
    QemuMutex direct_lock;
    struct {
        uint64_t gpa, size;     /* size 0: not in use */
        bool written;
    } direct[4];
    uint64_t vtimer_offset;
    uint64_t sleep_ticks;       /* the last that a vCPU has seen */

    /* Protects vcpus, inside and resetting */
    QemuMutex lock;
    QemuCond cond;
    HvdbtVcpu *vcpus[HVDBT_MAX_CPUS];
    unsigned inside;            /* vCPUs which may use the code cache */
    bool resetting;

    /* Protects all that follows */
    QemuMutex code_lock;
    Block *blocks;
    uint32_t *frame_blocks;     /* a list for each frame */
    Link *links;
    uint32_t *frame_links;      /* the same */
    uint8_t *frame_drops;       /* how often it had to be done, up to a limit */
    uint32_t translating[2];    /* frames, plus 1, without the lock */
    uint32_t block_count, insn_count, link_count, code_used;
} vm;

extern const uint8_t hvdbt_monitor_image[], hvdbt_runtime_image[];

static BlockEntry *block_table(void)
{
    return (BlockEntry *)(vm.priv + OFF_BLOCKS);
}

static HashEntry *hash_table(void)
{
    return (HashEntry *)(vm.priv + OFF_HASH);
}

static uint32_t *code_at(uint32_t word)
{
    return (uint32_t *)(vm.priv + OFF_CODE) + word;
}

static uint64_t code_va(uint32_t word)
{
    return PRIV_VA + OFF_CODE + word * 4ULL;
}

/* RAM of the guest, or NULL.  @frame is from the VM. */
static uint8_t *ram_frame(uint32_t frame)
{
    uint64_t gpa = (uint64_t)frame << 12;
    uint64_t low = vm.config.ram_below_4g ?: vm.config.ram_size;

    if (gpa < low) {
        return (uint8_t *)vm.config.ram + gpa;
    }
    if (vm.config.ram_below_4g && gpa >= HIGH_RAM &&
        gpa - HIGH_RAM < vm.config.ram_size - low) {
        return (uint8_t *)vm.config.ram + low + (gpa - HIGH_RAM);
    }
    return NULL;
}

/* ---- Waking vCPUs ---- */

/* Any thread: makes the vCPU come here from the VM, or from CALL_HALT. */
static void vcpu_kick(HvdbtVcpu *v)
{
    bool halting;

    qatomic_store_release(&v->kicked, true);
    qemu_mutex_lock(&v->halt_lock);
    qatomic_store_release(&v->woken, true);
    halting = v->halting;
    if (halting) {
        qemu_cond_signal(&v->halt_cond);
    }
    qemu_mutex_unlock(&v->halt_lock);
    if (!halting) {
        /* If it is not in hv_vcpu_run() it returns at once the next time. */
        hv_vcpus_exit(&v->hv, 1);
    }
}

void hvdbt_vcpu_stop(HvdbtVcpu *v)
{
    qatomic_store_release(&v->stop, true);
    vcpu_kick(v);
}

void hvdbt_vcpu_interrupt(HvdbtVcpu *v)
{
    vcpu_kick(v);
}

/* ---- Code cache ---- */

/* Other vCPUs may execute it.  Arm allows this for SVC, B and NOP. */
static void patch_word(uint32_t word, uint32_t insn)
{
    uint32_t *p = code_at(word);

    qatomic_set(p, insn);
    sys_icache_invalidate(p, 4);
}

/* Finds a block that is not dead. */
static Block *block_get(uint32_t offset, uint32_t frame0, uint32_t frame1,
                        uint32_t mode)
{
    uint64_t key = hvdbt_key(frame0, frame1, mode);
    const HashEntry *hash = hash_table();

    for (uint32_t i = hvdbt_hash(offset, key); hash[i].code;
         i = (i + 1) & (HASH_SIZE - 1)) {
        if (hash[i].offset == offset && hash[i].key == key &&
            hash[i].code != HASH_DEAD) {
            return &vm.blocks[hash[i].block];
        }
    }
    return NULL;
}

/* The block with a word of code */
static const Block *block_at(uint32_t word)
{
    uint32_t low = 0, high = vm.block_count;

    while (low < high) {
        uint32_t mid = low + (high - low) / 2;

        if (vm.blocks[mid].code > word) {
            high = mid;
        } else {
            low = mid + 1;
        }
    }
    return low ? &vm.blocks[low - 1] : NULL;
}

static uint32_t insn_branch(uint32_t site, const Block *to)
{
    return 0x14000000 | ((to->code - site) & 0x3ffffff);
}

static void link_add(const Block *from, uint32_t word, uint32_t target)
{
    uint32_t *head = &vm.frame_links[from->frame[0]];

    vm.links[vm.link_count++] = (Link) {
        .target = target,
        .word = word,
        .next = *head,
    };
    *head = vm.link_count;
}

/* Points the branches that wait for a new block to it. */
static void block_link_waiting(const Block *to)
{
    uint32_t *p = &vm.frame_links[to->frame[0]];

    while (*p) {
        Link *link = &vm.links[*p - 1];
        const Block *from = block_at(link->word);
        bool start = link->word == from->code;

        if (from->dead && !start) {
            *p = link->next;
        } else if (link->target == to->offset && from->mode == to->mode) {
            patch_word(link->word, insn_branch(link->word, to));
            *p = link->next;
        } else {
            p = &link->next;
        }
    }
}

static uint32_t block_next(const Block *b, uint32_t frame)
{
    return b->next[b->frame[0] != frame];
}

static void block_unlist(uint32_t frame, uint32_t number)
{
    uint32_t *p = &vm.frame_blocks[frame];

    while (*p != number) {
        Block *b = &vm.blocks[*p - 1];

        p = &b->next[b->frame[0] != frame];
    }
    *p = block_next(&vm.blocks[number - 1], frame);
}

static bool block_depends(const Block *b, uint32_t frame, uint32_t from,
                          uint32_t to)
{
    return (b->frame[0] == frame &&
            b->depends_from < to && b->depends_to > from) ||
           (b->frame[1] == frame && b->depends_to > 4096 + from);
}

/*
 * Drops the code that depends on some bytes of a frame.  The caller has the
 * lock.
 */
static void frame_drop(uint32_t frame, uint32_t from, uint32_t to)
{
    uint32_t number, next;

    for (number = vm.frame_blocks[frame]; number; number = next) {
        Block *b = &vm.blocks[number - 1];

        next = block_next(b, frame);
        if (!block_depends(b, frame, from, to)) {
            continue;
        }
        block_unlist(b->frame[0], number);
        if (b->frame[1] != NO_FRAME && b->frame[1] != b->frame[0]) {
            block_unlist(b->frame[1], number);
        }
        b->dead = true;
        qatomic_store_release(&hash_table()[b->hash].code, HASH_DEAD);
        patch_word(b->code, INSN_SVC(SVC_DEAD));
        if (b->frame[1] == NO_FRAME && vm.link_count < LINKS_MAX) {
            link_add(b, b->code, b->offset);
        }
    }
}

/*
 * The guest writes to a frame with code.  Mostly it is no longer code, so all
 * of it is dropped, and the guest can write.  But where that happens again and
 * again there is code and data in it.  There TCG does the writes, which calls
 * hvdbt_written(), and other code of the frame can stay.
 */
static uint32_t call_write_code(uint32_t frame)
{
    uint32_t result = 0;

    qemu_mutex_lock(&vm.code_lock);
    if (vm.frame_blocks[frame]) {
        if (vm.frame_drops[frame] == FRAME_DROPS_MAX) {
            result = WRITE_BY_TCG;
        } else {
            vm.frame_drops[frame]++;
            frame_drop(frame, 0, 4096);
        }
    }
    qemu_mutex_unlock(&vm.code_lock);
    return result;
}

bool hvdbt_written(uint64_t gpa, uint64_t size)
{
    uint64_t end = MIN(gpa + size, vm.ram_top);
    bool any = false;

    if (!qatomic_load_acquire(&vm.priv)) {
        return false;
    }
    /* Pairs with code_translate(): it sees the write, or this the block. */
    smp_mb();
    for (uint64_t at = gpa & ~0xfffULL; at < end; at += 4 * KiB) {
        uint32_t frame = at >> 12;
        /* In this order: a block is published before this is cleared. */
        bool now = qatomic_load_acquire(&vm.translating[0]) == frame + 1 ||
                   qatomic_load_acquire(&vm.translating[1]) == frame + 1;

        if (now || qatomic_read(&vm.frame_blocks[frame])) {
            qemu_mutex_lock(&vm.code_lock);
            frame_drop(frame, at < gpa ? gpa - at : 0,
                       MIN(end - at, 4 * KiB));
            qemu_mutex_unlock(&vm.code_lock);
            any = true;
        }
    }
    return any;
}

static bool code_full(void)
{
    return vm.code_used + TR_MAX_WORDS > CODE_WORDS ||
           vm.block_count + 1 >= BLOCKS_MAX ||
           vm.block_count >= HASH_SIZE / 2 ||
           vm.insn_count + TR_MAX_ENTRIES > INSNS_MAX ||
           vm.link_count + TR_MAX_LINKS > LINKS_MAX * 3 / 4;
}

/* Nobody is in the cache. */
static void code_clear(void)
{
    uint32_t bytes = (vm.code_used - FIRST_WORD) * 4;

    memset(code_at(FIRST_WORD), 0, bytes);
    sys_icache_invalidate(code_at(FIRST_WORD), bytes);
    for (uint32_t i = 0; i < vm.block_count; i++) {
        Block *b = &vm.blocks[i];

        memset(&hash_table()[b->hash], 0, sizeof(HashEntry));
        vm.frame_blocks[b->frame[0]] = 0;
        vm.frame_drops[b->frame[0]] = 0;
        vm.frame_links[b->frame[0]] = 0;
        if (b->frame[1] != NO_FRAME) {
            vm.frame_blocks[b->frame[1]] = 0;
            vm.frame_drops[b->frame[1]] = 0;
        }
    }
    memset(block_table(), 0, vm.block_count * sizeof(BlockEntry));
    vm.block_count = vm.insn_count = vm.link_count = 0;
    vm.code_used = FIRST_WORD;
    for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
        if (vm.vcpus[i]) {
            vm.vcpus[i]->cpu->code_reset = 1;
        }
    }
}

static void gate_enter(void)
{
    qemu_mutex_lock(&vm.lock);
    while (vm.resetting) {
        qemu_cond_wait(&vm.cond, &vm.lock);
    }
    vm.inside++;
    qemu_mutex_unlock(&vm.lock);
}

static void gate_leave(void)
{
    qemu_mutex_lock(&vm.lock);
    vm.inside--;
    qemu_cond_broadcast(&vm.cond);
    qemu_mutex_unlock(&vm.lock);
}

/*
 * Empties the cache, in a call which allows it: this vCPU keeps no address of
 * code, and the others are brought to a point where they do not either.
 */
static void code_reset(HvdbtVcpu *v)
{
    qemu_mutex_lock(&vm.lock);
    if (vm.resetting) {
        /* Another vCPU was faster. */
        vm.inside--;
        qemu_cond_broadcast(&vm.cond);
        while (vm.resetting) {
            qemu_cond_wait(&vm.cond, &vm.lock);
        }
        vm.inside++;
        qemu_mutex_unlock(&vm.lock);
        return;
    }
    vm.resetting = true;
    while (vm.inside > 1) {
        for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
            if (vm.vcpus[i] && vm.vcpus[i] != v) {
                hvdbt_vcpu_stop(vm.vcpus[i]);
            }
        }
        qemu_cond_timedwait(&vm.cond, &vm.lock, 1);
    }
    qemu_mutex_lock(&vm.code_lock);
    if (code_full()) {
        code_clear();
    }
    qemu_mutex_unlock(&vm.code_lock);
    vm.resetting = false;
    qemu_cond_broadcast(&vm.cond);
    qemu_mutex_unlock(&vm.lock);
}

static void block_publish(Block *b, const TrResult *tr)
{
    uint32_t number = vm.block_count + 1;
    BlockEntry *entry = &block_table()[number - 1];
    uint64_t key = hvdbt_key(b->frame[0], b->frame[1], b->mode);
    HashEntry *hash;

    memcpy((InsnEntry *)(vm.priv + OFF_INSNS) + vm.insn_count, tr->entries,
           tr->entry_count * sizeof(InsnEntry));
    entry->offset = b->offset;
    entry->code = b->code;
    entry->insns = vm.insn_count;
    entry->insn_count = tr->entry_count;
    entry->depends_from = tr->depends_from;
    entry->depends_to = tr->depends_to;
    entry->frame[0] = b->frame[0];
    entry->frame[1] = b->frame[1];
    qatomic_store_release(&entry->words, tr->words);
    vm.insn_count += tr->entry_count;
    vm.block_count++;

    for (int i = 0; i < 2; i++) {
        /* A page can be followed by itself. */
        if (b->frame[i] != NO_FRAME && !(i && b->frame[1] == b->frame[0])) {
            b->next[i] = vm.frame_blocks[b->frame[i]];
            qatomic_set(&vm.frame_blocks[b->frame[i]], number);
        }
    }

    b->hash = hvdbt_hash(b->offset, key);
    while (hash_table()[b->hash].code) {
        b->hash = (b->hash + 1) & (HASH_SIZE - 1);
    }
    hash = &hash_table()[b->hash];
    hash->offset = b->offset;
    hash->key = key;
    hash->block = number - 1;
    qatomic_store_release(&hash->code, code_va(b->code));
}

/* Returns the address of the block, or 0 if it needs the second frame. */
static uint64_t code_translate(uint32_t offset, uint32_t mode, uint32_t frame0,
                               uint32_t frame1)
{
    static TrResult tr;
    TrRequest req = {
        .offset = offset,
        .mode = mode,
        .page = { ram_frame(frame0),
                  frame1 == NO_FRAME ? NULL : ram_frame(frame1) },
        .tzcnt_lzcnt = vm.config.tzcnt_lzcnt,
        .host_afp = vm.has_afp,
    };
    Block *b = block_get(offset, frame0, frame1, mode);

    if (b) {
        return code_va(b->code);
    }
    req.code = code_at(vm.code_used);
    req.code_va = code_va(vm.code_used);

    qatomic_set(&vm.translating[0], frame0 + 1);
    qatomic_set(&vm.translating[1], frame1 == NO_FRAME ? 0 : frame1 + 1);
    /* Pairs with hvdbt_written() */
    smp_mb();
    tr_translate(&req, &tr);
    if (tr.words) {
        b = &vm.blocks[vm.block_count];
        *b = (Block) {
            .offset = offset,
            .mode = mode,
            .frame = { frame0, frame1 },
            .code = vm.code_used,
            .words = tr.words,
            .depends_from = tr.depends_from,
            .depends_to = tr.depends_to,
        };
        for (uint32_t i = 0; i < tr.link_count; i++) {
            uint32_t word = b->code + tr.links[i].word;
            const Block *to = tr.links[i].target == offset &&
                              frame1 == NO_FRAME ? b :
                              block_get(tr.links[i].target, frame0, NO_FRAME,
                                        mode);

            if (to) {
                *code_at(word) = insn_branch(word, to);
            } else {
                link_add(b, word, tr.links[i].target);
            }
        }
        sys_icache_invalidate(req.code, tr.words * 4);
        block_publish(b, &tr);
        vm.code_used += tr.words;
        if (frame1 == NO_FRAME) {
            block_link_waiting(b);
        }
    }
    /* A write from now on finds the block. */
    qatomic_store_release(&vm.translating[0], 0);
    qatomic_store_release(&vm.translating[1], 0);
    return tr.words ? req.code_va : 0;
}

static bool call_translate(HvdbtVcpu *v, uint64_t *arg)
{
    uint32_t offset = arg[0] & 0xfff;
    uint64_t result;
    uint32_t mode = arg[1] & ((1 << MODE_BITS) - 1);
    uint32_t frame0 = MIN(arg[2], NO_FRAME), frame1 = MIN(arg[3], NO_FRAME);

    if (!ram_frame(frame0) || (frame1 != NO_FRAME && !ram_frame(frame1))) {
        return false;
    }
    for (;;) {
        qemu_mutex_lock(&vm.code_lock);
        if (!code_full()) {
            break;
        }
        qemu_mutex_unlock(&vm.code_lock);
        code_reset(v);
    }
    result = code_translate(offset, mode, frame0, frame1);
    qemu_mutex_unlock(&vm.code_lock);
    v->cpu->call[0] = result;
    return true;
}

void hvdbt_forget_all(void)
{
    if (!vm.priv) {
        return;
    }
    qemu_mutex_lock(&vm.lock);
    qemu_mutex_lock(&vm.code_lock);
    code_clear();
    qemu_mutex_unlock(&vm.code_lock);
    for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
        if (vm.vcpus[i]) {
            vm.vcpus[i]->cpu->memory_changed = 1;
        }
    }
    qemu_mutex_unlock(&vm.lock);
}

/* ---- Guest memory ---- */

/* Of the frames which are all in there */
static void frame_flags_set(uint64_t gpa, uint64_t size, uint8_t flags)
{
    uint64_t first = DIV_ROUND_UP(gpa, 4 * KiB);
    uint64_t end = MIN(gpa + size, vm.ram_top) / (4 * KiB);

    if (first < end) {
        memset(vm.priv + OFF_FRAME_FLAGS + first, flags, end - first);
    }
}

void hvdbt_map_reset(void)
{
    uint8_t *flags = vm.priv + OFF_FRAME_FLAGS;

    /* Memory of devices stays as it is: see hvdbt_map_direct(). */
    for (uint64_t frame = 0; frame < vm.ram_top >> 12; frame++) {
        if (!(flags[frame] & FRAME_DEVICE)) {
            flags[frame] = 0;
        }
    }
}

void hvdbt_map_ram(uint64_t gpa, uint64_t size, bool readonly)
{
    frame_flags_set(gpa, size, FRAME_RAM | (readonly ? FRAME_READONLY : 0));
}

bool hvdbt_map_direct(uint64_t gpa, void *host, uint64_t size)
{
    int i = 0;

    if (!vm.priv || gpa + size > vm.ram_top) {
        return false;
    }
    QEMU_LOCK_GUARD(&vm.direct_lock);
    while (i < ARRAY_SIZE(vm.direct) && vm.direct[i].size) {
        i++;
    }
    if (i == ARRAY_SIZE(vm.direct) ||
        hv_vm_map(host, gpa, size, HV_MEMORY_READ | HV_MEMORY_WRITE) !=
        HV_SUCCESS) {
        return false;
    }
    vm.direct[i].gpa = gpa;
    vm.direct[i].size = size;
    vm.direct[i].written = true;
    frame_flags_set(gpa, size, FRAME_RAM | FRAME_DEVICE);
    return true;
}

/*
 * The first write after hvdbt_direct_written() faults in stage 2.  False if
 * this is not what it was.
 */
static bool direct_write_fault(uint64_t gpa)
{
    QEMU_LOCK_GUARD(&vm.direct_lock);
    for (int i = 0; i < ARRAY_SIZE(vm.direct); i++) {
        if (gpa - vm.direct[i].gpa < vm.direct[i].size) {
            if (!vm.direct[i].written &&
                hv_vm_protect(vm.direct[i].gpa, vm.direct[i].size,
                              HV_MEMORY_READ | HV_MEMORY_WRITE) != HV_SUCCESS) {
                return false;
            }
            vm.direct[i].written = true;
            return true;
        }
    }
    return false;
}

bool hvdbt_direct_written(uint64_t gpa)
{
    if (!qatomic_load_acquire(&vm.priv)) {
        return false;
    }
    QEMU_LOCK_GUARD(&vm.direct_lock);
    for (int i = 0; i < ARRAY_SIZE(vm.direct); i++) {
        if (vm.direct[i].size && vm.direct[i].gpa == gpa &&
            vm.direct[i].written) {
            /* If this fails it counts as written the next time, too. */
            vm.direct[i].written =
                hv_vm_protect(gpa, vm.direct[i].size, HV_MEMORY_READ) !=
                HV_SUCCESS;
            return true;
        }
    }
    return false;
}

static void vcpus_kick(bool memory_changed)
{
    QEMU_LOCK_GUARD(&vm.lock);
    for (int i = 0; i < HVDBT_MAX_CPUS; i++) {
        if (vm.vcpus[i]) {
            if (memory_changed) {
                qatomic_store_release(&vm.vcpus[i]->memory_changed, true);
            }
            vcpu_kick(vm.vcpus[i]);
        }
    }
}

/*
 * Shadow page tables may still point there.  An access of EL0 faults in stage 2
 * then, and is done again after the vCPU has dropped them.  The monitor never
 * accesses such memory.
 */
void hvdbt_unmap_direct(uint64_t gpa)
{
    uint64_t size = 0;

    if (!vm.priv) {
        return;
    }
    qatomic_set_mb(&vm.unmapping, true);
    WITH_QEMU_LOCK_GUARD(&vm.direct_lock) {
        for (int i = 0; i < ARRAY_SIZE(vm.direct) && !size; i++) {
            if (vm.direct[i].gpa == gpa) {
                size = vm.direct[i].size;
                vm.direct[i].size = 0;
            }
        }
        if (size) {
            frame_flags_set(gpa, size, 0);
            hv_vm_unmap(gpa, size);
        }
    }
    if (size) {
        vcpus_kick(true);
    }
    qatomic_store_release(&vm.unmapping, false);
}

/* ---- Making the VM ---- */

#define PTE_TABLE           3ULL
#define PTE_BLOCK           (1ULL | 3ULL << 8 | 1ULL << 10)
#define PTE_EL1_RO          (2ULL << 6)
#define PTE_EL0_RO          (3ULL << 6)
#define PTE_PXN             (1ULL << 53)
#define PTE_UXN             (1ULL << 54)

/* What each part of the engine's memory is, at EL1 and EL0 and in stage 2 */
static const struct {
    uint64_t start, end;
    uint64_t pte;
    hv_memory_flags_t flags;
} areas[] = {
    { OFF_TEXT, OFF_TABLES, PTE_EL1_RO | PTE_UXN,
      HV_MEMORY_READ | HV_MEMORY_EXEC },
    { OFF_TABLES, OFF_DATA, PTE_EL1_RO | PTE_UXN | PTE_PXN, HV_MEMORY_READ },
    { OFF_DATA, OFF_CONFIG, PTE_UXN | PTE_PXN,
      HV_MEMORY_READ | HV_MEMORY_WRITE },
    { OFF_CONFIG, OFF_CONST, PTE_EL1_RO | PTE_UXN | PTE_PXN, HV_MEMORY_READ },
    { OFF_CONST, OFF_CPUS, PTE_EL0_RO | PTE_UXN | PTE_PXN, HV_MEMORY_READ },
    { OFF_CPUS, OFF_FRAME_FLAGS, PTE_UXN | PTE_PXN,
      HV_MEMORY_READ | HV_MEMORY_WRITE },
    { OFF_FRAME_FLAGS, OFF_LEAF_META, PTE_EL1_RO | PTE_UXN | PTE_PXN,
      HV_MEMORY_READ },
    { OFF_LEAF_META, OFF_BLOCKS, PTE_UXN | PTE_PXN,
      HV_MEMORY_READ | HV_MEMORY_WRITE },
    { OFF_BLOCKS, OFF_CODE, PTE_EL1_RO | PTE_UXN | PTE_PXN, HV_MEMORY_READ },
    /* EL0 can execute this and not read it. */
    { OFF_CODE, OFF_END, PTE_EL1_RO | PTE_PXN,
      HV_MEMORY_READ | HV_MEMORY_EXEC },
};

/* Copies the segments of a program that was linked for PRIV_VA. */
static void image_load(const uint8_t *image, uint64_t text)
{
    const struct mach_header_64 *header = (const void *)image;
    const uint8_t *p = image + sizeof(*header);

    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct segment_command_64 *seg = (const void *)p;

        if (seg->cmd == LC_SEGMENT_64 && seg->filesize &&
            strcmp(seg->segname, SEG_LINKEDIT)) {
            if (!strcmp(seg->segname, SEG_TEXT)) {
                /* The addresses in meson.build are those in abi.h. */
                g_assert(seg->vmaddr == text);
            }
            memcpy(vm.priv + (seg->vmaddr - PRIV_VA), image + seg->fileoff,
                   seg->filesize);
        }
        p += seg->cmdsize;
    }
}

static uint64_t *new_table(uint32_t *count, uint64_t *ipa)
{
    uint64_t offset = OFF_TABLES + (*count)++ * 4096;

    *ipa = (vm.priv_ipa + offset) | PTE_TABLE;
    return (uint64_t *)(vm.priv + offset);
}

/* Page tables for EL1.  The monitor puts them into all roots. */
static void make_tables(void)
{
    MonitorConfig *config = (MonitorConfig *)(vm.priv + OFF_CONFIG);
    uint32_t count = 0;
    uint64_t entry, *priv_l1, *priv_l2[PRIV_SIZE / GiB], *ram_l1;

    priv_l1 = new_table(&count, &entry);
    config->priv_entry = entry;
    for (int i = 0; i < ARRAY_SIZE(priv_l2); i++) {
        priv_l2[i] = new_table(&count, &entry);
        priv_l1[i] = entry;
    }
    for (int i = 0; i < ARRAY_SIZE(areas); i++) {
        for (uint64_t at = areas[i].start; at < areas[i].end;
             at += PAGE_SIZE_2M) {
            priv_l2[at / GiB][at % GiB / PAGE_SIZE_2M] =
                (vm.priv_ipa + at) | PTE_BLOCK | areas[i].pte;
        }
    }
    ram_l1 = new_table(&count, &entry);
    config->ram_entry = entry;
    for (uint64_t gpa = 0; gpa < vm.ram_top; gpa += GiB) {
        ram_l1[gpa / GiB] = gpa | PTE_BLOCK | PTE_UXN | PTE_PXN;
    }
    config->priv_ipa = vm.priv_ipa;
    config->ram_top = vm.ram_top;
    config->phys_mask = MAKE_64BIT_MASK(0, vm.config.phys_bits) & ~0xfffULL;
    config->max_cpus = vm.config.max_cpus;
    config->intel = vm.config.intel;
}

bool hvdbt_supported(const char **why)
{
    mach_timebase_info_data_t scale;
    int hv = 0;
    size_t size = sizeof(hv);
    uint64_t hz;

    if (__builtin_available(macOS 15.0, *)) {
        if (sysctlbyname("kern.hv_support", &hv, &size, NULL, 0) || !hv) {
            *why = "this Mac can not run virtual machines";
            return false;
        }
    } else {
        *why = "x86 memory ordering for a virtual machine needs macOS 15";
        return false;
    }
    /*
     * Translated code reads the counter itself.  An M3 or later has one of
     * 1 GHz, and macOS only gives a process with the entitlement for virtual
     * machines the slower one, although the time base is the same for all.
     */
    mach_timebase_info(&scale);
    asm volatile("mrs %0, cntfrq_el0" : "=r" (hz));
    if (scale.numer != 125 || scale.denom != 3 || hz != 24000000) {
        *why = "the clock of this Mac does not run at 24 MHz";
        return false;
    }
    return true;
}

static hv_return_t vm_create(void)
{
    hv_return_t ret = HV_UNSUPPORTED;

    if (__builtin_available(macOS 15.0, *)) {
        hv_vm_config_t config = hv_vm_config_create();
        uint32_t max_ipa = 0;

        ret = HV_SUCCESS;
        if (vm.large_ipa) {
            hv_vm_config_get_max_ipa_size(&max_ipa);
            ret = max_ipa < 40 ? HV_UNSUPPORTED :
                                 hv_vm_config_set_ipa_size(config, 40);
        }
        if (ret == HV_SUCCESS) {
            ret = hv_vm_create(config);
        }
        os_release(config);
    }
    return ret;
}

static hv_return_t vm_map_all(void)
{
    const hv_memory_flags_t rw = HV_MEMORY_READ | HV_MEMORY_WRITE;
    uint64_t low = vm.config.ram_below_4g ?: vm.config.ram_size;
    uint64_t high = vm.config.ram_size - low;
    hv_return_t ret;

    ret = hv_vm_map(vm.config.ram, 0, low, rw);
    if (ret == HV_SUCCESS && high) {
        ret = hv_vm_map((uint8_t *)vm.config.ram + low, HIGH_RAM, high, rw);
    }
    for (int i = 0; ret == HV_SUCCESS && i < ARRAY_SIZE(areas); i++) {
        ret = hv_vm_map(vm.priv + areas[i].start, vm.priv_ipa + areas[i].start,
                        areas[i].end - areas[i].start, areas[i].flags);
    }
    return ret;
}

static bool vm_init(const HvdbtConfig *config, char **error)
{
    uint64_t high = config->ram_below_4g ?
                    config->ram_size - config->ram_below_4g : 0;
    uint64_t blocks_size = BLOCKS_MAX * sizeof(Block);
    uint64_t links_size = LINKS_MAX * sizeof(Link);
    uint64_t frames_size, size;
    uint8_t *priv;
    hv_return_t ret;

    vm.config = *config;
    /* Memory of devices is below 4 GB. */
    vm.ram_top = MAX(high ? HIGH_RAM + high : config->ram_size, HIGH_RAM);
    vm.large_ipa = vm.ram_top > PRIV_IPA;
    vm.priv_ipa = vm.large_ipa ? PRIV_IPA_LARGE : PRIV_IPA;
    if (vm.ram_top > MAX_RAM_TOP) {
        *error = g_strdup("too much memory");
        return false;
    }
    frames_size = (vm.ram_top >> 12) * sizeof(uint32_t);
    size = PRIV_SIZE + blocks_size + links_size + 3 * frames_size;
    /* Most of it is never touched. */
    priv = mmap(NULL, size,
                PROT_READ | PROT_WRITE,
                MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (priv == MAP_FAILED) {
        *error = g_strdup_printf("no address space: %s", strerror(errno));
        return false;
    }
    ret = vm_create();
    if (ret != HV_SUCCESS) {
        *error = g_strdup_printf("could not create a virtual machine: 0x%x%s",
                                 (unsigned)ret, ret == HV_DENIED ?
                                 " (is the com.apple.security.hypervisor "
                                 "entitlement missing?)" : "");
        munmap(priv, size);
        return false;
    }
    qemu_mutex_init(&vm.lock);
    qemu_cond_init(&vm.cond);
    qemu_mutex_init(&vm.code_lock);
    qemu_mutex_init(&vm.direct_lock);
    vm.blocks = (Block *)(priv + PRIV_SIZE);
    vm.links = (Link *)(priv + PRIV_SIZE + blocks_size);
    vm.frame_blocks = (uint32_t *)(priv + size - 3 * frames_size);
    vm.frame_links = (uint32_t *)(priv + size - 2 * frames_size);
    vm.frame_drops = priv + size - frames_size;
    /* From now on hvdbt_written() uses all of this. */
    qatomic_store_release(&vm.priv, priv);
    image_load(hvdbt_monitor_image, PRIV_VA + OFF_TEXT);
    image_load(hvdbt_runtime_image, PRIV_VA + OFF_STUBS);
    sys_icache_invalidate(vm.priv, OFF_TABLES);
    sys_icache_invalidate(code_at(0), STUBS_BYTES);
    vm.code_used = FIRST_WORD;
    make_tables();
    ret = vm_map_all();
    if (ret != HV_SUCCESS) {
        *error = g_strdup_printf("could not map memory: 0x%x", (unsigned)ret);
        hv_vm_destroy();
        munmap(priv, size);
        vm.priv = NULL;
        return false;
    }
    return true;
}

/* ---- vCPUs ---- */

static uint64_t monitor_cpu_va(const HvdbtVcpu *v)
{
    return PRIV_VA + OFF_CPUS + v->index * CPU_SLOT;
}

static hv_return_t vcpu_create(HvdbtVcpu *v)
{
    uint64_t actlr = 0, mmfr1 = 0;
    hv_return_t ret;

    ret = hv_vcpu_create(&v->hv, &v->exit, NULL);
    if (ret != HV_SUCCESS) {
        return ret;
    }
    if (__builtin_available(macOS 15.0, *)) {
        /* Bit 1 of ACTLR_EL1 gives the vCPU the memory ordering of x86. */
        ret = hv_vcpu_get_sys_reg(v->hv, HV_SYS_REG_ACTLR_EL1, &actlr);
        ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_ACTLR_EL1, actlr | 2);
        ret |= hv_vcpu_get_sys_reg(v->hv, HV_SYS_REG_ACTLR_EL1, &actlr);
    }
    if (!(actlr & 2)) {
        ret = HV_UNSUPPORTED;
    }
    /* FEAT_AFP: ID_AA64MMFR1_EL1.AFP */
    ret |= hv_vcpu_get_sys_reg(v->hv, HV_SYS_REG_ID_AA64MMFR1_EL1, &mmfr1);
    vm.has_afp = mmfr1 >> 44 & 15;
    ((MonitorConfig *)(vm.priv + OFF_CONFIG))->host_afp = vm.has_afp;

    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_MAIR_EL1, 0xff);
    /* 48-bit VA for both halves, 4 KB granule, 16-bit ASIDs from TTBR0 */
    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_TCR_EL1,
                               16 | 16 << 16 | 3 << 12 | 1 << 10 | 1 << 8 |
                               3 << 28 | 1 << 26 | 1 << 24 | 2ULL << 30 |
                               (vm.large_ipa ? 2ULL : 1ULL) << 32 |
                               1ULL << 36);
    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_VBAR_EL1,
                               PRIV_VA + OFF_TEXT);
    /* MMU, caches, unaligned atomics within 16 bytes, RES1 */
    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_SCTLR_EL1,
                               0x30d00800 | 1 | 1 << 2 | 1 << 12 | 1 << 6);
    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_CPACR_EL1, 3 << 20);
    ret |= hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_TPIDR_EL1, monitor_cpu_va(v));
    /* All see the same time. */
    if (!vm.vcpus[0]) {
        ret |= hv_vcpu_get_vtimer_offset(v->hv, &vm.vtimer_offset);
    } else {
        ret |= hv_vcpu_set_vtimer_offset(v->hv, vm.vtimer_offset);
    }
    ret |= hv_vcpu_set_vtimer_mask(v->hv, true);
    if (ret != HV_SUCCESS) {
        hv_vcpu_destroy(v->hv);
    }
    return ret;
}

/* A root for the first instructions of the monitor, which makes its own */
static uint64_t boot_root(const HvdbtVcpu *v)
{
    const MonitorConfig *config = (const void *)(vm.priv + OFF_CONFIG);
    uint64_t offset = OFF_TABLES + MiB + v->index * 4096;
    uint64_t *root = (uint64_t *)(vm.priv + offset);

    root[PRIV_VA >> 39] = config->priv_entry;
    root[RAM_VA >> 39] = config->ram_entry;
    return vm.priv_ipa + offset;
}

HvdbtVcpu *hvdbt_vcpu_new(uint32_t index, const HvdbtConfig *config,
                          const HvdbtOps *ops, void *opaque, char **error)
{
    HvdbtVcpu *v;
    hv_return_t ret;

    assert(index < config->max_cpus && config->max_cpus <= HVDBT_MAX_CPUS);
    if (!vm.priv && !vm_init(config, error)) {
        return NULL;
    }
    v = g_new0(HvdbtVcpu, 1);
    v->index = index;
    v->ops = *ops;
    v->opaque = opaque;
    v->cpu = (HvdbtCpu *)(vm.priv + OFF_CPUS + index * CPU_SLOT);
    v->pages = vm.priv + OFF_PAGES + index * PAGES_SLOT;
    qemu_mutex_init(&v->halt_lock);
    qemu_cond_init(&v->halt_cond);
    ret = vcpu_create(v);
    if (ret != HV_SUCCESS) {
        *error = g_strdup_printf("could not create vCPU %u: 0x%x", index,
                                 (unsigned)ret);
        g_free(v);
        return NULL;
    }
    v->cpu->index = index;
    /* What an earlier vCPU with this index has left in the monitor */
    v->cpu->memory_changed = 1;
    v->cpu->code_reset = 1;
    v->cpu->fresh = 1;
    qemu_mutex_lock(&vm.lock);
    vm.vcpus[index] = v;
    qemu_mutex_unlock(&vm.lock);
    return v;
}

void hvdbt_vcpu_free(HvdbtVcpu *v)
{
    qemu_mutex_lock(&vm.lock);
    vm.vcpus[v->index] = NULL;
    qemu_mutex_unlock(&vm.lock);
    hv_vcpu_destroy(v->hv);
    qemu_mutex_destroy(&v->halt_lock);
    qemu_cond_destroy(&v->halt_cond);
    g_free(v->error);
    g_free(v);
}

/* ---- State ---- */

HvdbtCpu *hvdbt_vcpu_state(HvdbtVcpu *v)
{
    return v->cpu;
}

CpuPage *hvdbt_vcpu_cpu_page(HvdbtVcpu *v)
{
    return (CpuPage *)(v->pages + WINDOW_CPU);
}

KernelPage *hvdbt_vcpu_kernel_page(HvdbtVcpu *v)
{
    return (KernelPage *)(v->pages + WINDOW_KERNEL);
}

ClockPage *hvdbt_vcpu_clock_page(HvdbtVcpu *v)
{
    return (ClockPage *)(v->pages + WINDOW_CLOCK);
}

void hvdbt_vcpu_get_vectors(HvdbtVcpu *v, HvdbtVectors *to)
{
    memcpy(to->high, hvdbt_vcpu_cpu_page(v)->ymm_hi, sizeof(to->high));
    for (int i = 0; i < 16 + YMM_PINNED; i++) {
        hv_simd_fp_uchar16_t q;

        hv_vcpu_get_simd_fp_reg(v->hv, HV_SIMD_FP_REG_Q0 + i, &q);
        memcpy(i < 16 ? to->low[i] : to->high[i - 16], &q, 16);
    }
}

void hvdbt_vcpu_set_vectors(HvdbtVcpu *v, const HvdbtVectors *from)
{
    memcpy(hvdbt_vcpu_cpu_page(v)->ymm_hi, from->high, sizeof(from->high));
    for (int i = 0; i < 16 + YMM_PINNED; i++) {
        hv_simd_fp_uchar16_t q;

        memcpy(&q, i < 16 ? from->low[i] : from->high[i - 16], 16);
        hv_vcpu_set_simd_fp_reg(v->hv, HV_SIMD_FP_REG_Q0 + i, q);
    }
}

/*
 * How long the host has slept since it was started.  The virtual counter stops
 * for that time, and the clock of QEMU's TSC does not.
 */
static uint64_t host_sleep_ticks(void)
{
    uint64_t best = UINT64_MAX;

    for (int i = 0; i < 100; i++) {
        uint64_t before = mach_absolute_time();
        uint64_t slept = mach_continuous_time() - before;

        best = MIN(best, slept);
        if (mach_absolute_time() == before) {
            /* All within one tick: this is exact. */
            return slept;
        }
    }
    return best;
}

/* 1 ms; less is only what passes between the two readings. */
#define SLEEP_TICKS_MIN ((int64_t)NS_TO_TICKS(1000000))

static void update_clock(HvdbtVcpu *v)
{
    v->sleep_ticks = host_sleep_ticks();
    if ((int64_t)(v->sleep_ticks - qatomic_read(&vm.sleep_ticks)) >
        SLEEP_TICKS_MIN) {
        /* The first one to see it: the others have to come here, too. */
        qatomic_set(&vm.sleep_ticks, v->sleep_ticks);
        vcpus_kick(false);
    }
    hvdbt_vcpu_clock_page(v)->counter_offset = vm.vtimer_offset +
                                               v->sleep_ticks;
}

void hvdbt_vcpu_set_tsc_offset(HvdbtVcpu *v, uint64_t offset)
{
    update_clock(v);
    hvdbt_vcpu_clock_page(v)->tsc_offset = offset;
}

/* ---- Running ---- */

/* What a call of the monitor leads to; the values of HvdbtExit are others. */
#define KEEP_RUNNING (-1)

static int G_GNUC_PRINTF(2, 3) fail(HvdbtVcpu *v, const char *fmt, ...)
{
    va_list ap;

    g_free(v->error);
    va_start(ap, fmt);
    v->error = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    return HVDBT_EXIT_ERROR;
}

bool hvdbt_fpu_supported(uint32_t mxcsr)
{
    return hvdbt_mxcsr_supported(vm.has_afp, mxcsr);
}

const char *hvdbt_vcpu_error(HvdbtVcpu *v)
{
    return v->error;
}

uint64_t hvdbt_vcpu_detail(HvdbtVcpu *v)
{
    return v->detail;
}

static uint32_t irq_state(HvdbtVcpu *v)
{
    uint32_t state = 0;

    if (qatomic_load_acquire(&v->stop)) {
        state |= IRQ_STOP;
    }
    if (qatomic_xchg(&v->memory_changed, false)) {
        state |= IRQ_MEMORY;
    }
    return state;
}

/*
 * To sleep and be woken by another thread takes longer than what a vCPU often
 * waits for, which is the answer of another one.  So wait for a moment first,
 * but only if that would have been long enough the last time.
 */
#define HALT_POLL_MAX   NS_TO_TICKS(100000)

static void halt_wait(HvdbtVcpu *v)
{
    uint64_t start = mach_absolute_time(), now = start;
    bool earlier = qatomic_load_acquire(&v->woken);

    while (now - start < v->halt_poll && !qatomic_load_acquire(&v->woken)) {
        for (int i = 0; i < 16; i++) {
            cpu_relax();
        }
        now = mach_absolute_time();
    }
    qemu_mutex_lock(&v->halt_lock);
    while (!v->woken) {
        qemu_cond_wait(&v->halt_cond, &v->halt_lock);
    }
    qatomic_set(&v->woken, false);
    qemu_mutex_unlock(&v->halt_lock);
    if (!earlier) {
        v->halt_poll = mach_absolute_time() - start < HALT_POLL_MAX ?
                       HALT_POLL_MAX : 0;
    }
}

static void halt_set(HvdbtVcpu *v, bool halting)
{
    QEMU_LOCK_GUARD(&v->halt_lock);
    v->halting = halting;
}

static void call_halt(HvdbtVcpu *v)
{
    uint32_t state = 0;

    /* It keeps nothing from the code cache while it sleeps. */
    gate_leave();
    halt_set(v, true);
    do {
        halt_wait(v);
        v->ops.interrupt(v->opaque, false, &state);
    } while (!(state & (IRQ_WAITING | IRQ_STOP)) &&
             !qatomic_load_acquire(&v->stop) &&
             !qatomic_load_acquire(&v->memory_changed));
    halt_set(v, false);
    gate_enter();
}

static bool access_size_valid(uint64_t size, unsigned max)
{
    return size && size <= max && is_power_of_2(size);
}

static int call_exit(HvdbtVcpu *v, const uint64_t *arg)
{
    v->detail = arg[1];
    switch (arg[0]) {
    case EXIT_BOUNDARY:
        return HVDBT_EXIT_BOUNDARY;
    case EXIT_FALLBACK:
        return HVDBT_EXIT_FALLBACK;
    case EXIT_TRIPLE_FAULT:
        return HVDBT_EXIT_TRIPLE_FAULT;
    default:
        return fail(v, "monitor stopped at 0x%" PRIx64 ", esr 0x%" PRIx64
                    ", far 0x%" PRIx64, arg[1], arg[2], arg[3]);
    }
}

static int monitor_call(HvdbtVcpu *v, uint64_t number)
{
    HvdbtCpu *cpu = v->cpu;
    uint64_t arg[ARRAY_SIZE(cpu->call)];

    memcpy(arg, cpu->call, sizeof(arg));
    switch (number) {
    case CALL_TRANSLATE:
        if (!call_translate(v, arg)) {
            return fail(v, "no code in frame 0x%" PRIx64, arg[2]);
        }
        break;
    case CALL_WRITE_CODE:
        if (arg[0] >= vm.ram_top >> 12) {
            return fail(v, "bad frame 0x%" PRIx64, arg[0]);
        }
        cpu->call[0] = call_write_code(arg[0]);
        break;
    case CALL_WRITTEN:
        hvdbt_written(arg[0], MIN(arg[1], 4096));
        break;
    case CALL_MMIO:
        if (!access_size_valid(arg[1], 8)) {
            return fail(v, "bad access size");
        }
        if (arg[2]) {
            v->ops.mmio_write(v->opaque, arg[0], arg[1], arg[3]);
        } else {
            cpu->call[0] = v->ops.mmio_read(v->opaque, arg[0], arg[1]);
        }
        break;
    case CALL_PORT:
        if (!access_size_valid(arg[1], 4)) {
            return fail(v, "bad access size");
        }
        if (arg[2]) {
            v->ops.port_write(v->opaque, arg[0], arg[1], arg[3]);
        } else {
            cpu->call[0] = v->ops.port_read(v->opaque, arg[0], arg[1]);
        }
        break;
    case CALL_CPUID: {
        uint32_t out[4];

        v->ops.cpuid(v->opaque, arg[0], arg[1], arg[2], arg[3], out);
        for (int i = 0; i < 4; i++) {
            cpu->call[i] = out[i];
        }
        break;
    }
    case CALL_IRQ: {
        uint32_t state = 0;
        int vector;

        qatomic_set(&v->kicked, false);
        /* Pairs with vcpu_kick(): what comes later is another kick. */
        smp_mb();
        vector = v->ops.interrupt(v->opaque, arg[0], &state);

        cpu->call[0] = vector + 1;
        cpu->call[1] = state | irq_state(v);
        break;
    }
    case CALL_HALT:
        call_halt(v);
        break;
    case CALL_RANDOM: {
        uint64_t random;

        qemu_guest_getrandom_nofail(&random, sizeof(random));
        cpu->call[0] = random;
        break;
    }
    case CALL_APIC_READ: {
        uint64_t value = 0;

        cpu->call[1] = v->ops.apic_read(v->opaque, arg[0], &value);
        cpu->call[0] = value;
        break;
    }
    case CALL_APIC_WRITE:
        cpu->call[0] = v->ops.apic_write(v->opaque, arg[0], arg[1]);
        break;
    case CALL_YIELD:
        if (qatomic_read(&vm.failed)) {
            /* It may be the one with the lock that this one waits for. */
            return fail(v, "another vCPU has failed");
        }
        sched_yield();
        break;
    case CALL_EXIT:
        return call_exit(v, arg);
    default:
        return fail(v, "unknown call %" PRIu64, number);
    }
    return KEEP_RUNNING;
}

static int run_loop(HvdbtVcpu *v)
{
    for (;;) {
        uint64_t syndrome = 0, number = 0;
        hv_return_t ret;

        if (qatomic_read(&v->kicked)) {
            /*
             * The monitor asks what it is for.  Until it does this is needed
             * each time: hv_vcpu_run() forgets it, and EL0 may not have run
             * for long enough to take the interrupt.
             */
            hv_vcpu_set_pending_interrupt(v->hv, HV_INTERRUPT_TYPE_IRQ, true);
        }
        ret = hv_vcpu_run(v->hv);
        if (ret != HV_SUCCESS) {
            return fail(v, "hv_vcpu_run: 0x%x", (unsigned)ret);
        }
        if ((int64_t)(mach_continuous_time() - mach_absolute_time() -
                      v->sleep_ticks) > SLEEP_TICKS_MIN) {
            update_clock(v);
        }

        switch (v->exit->reason) {
        case HV_EXIT_REASON_EXCEPTION:
            syndrome = v->exit->exception.syndrome;
            if (syndrome >> 26 == 0x16) {               /* HVC */
                int result;

                hv_vcpu_get_reg(v->hv, HV_REG_X0, &number);
                result = monitor_call(v, number);
                if (result != KEEP_RUNNING) {
                    return result;
                }
            } else if (syndrome >> 26 == 0x24 && (syndrome & 0x3c) == 0x0c &&
                       direct_write_fault(
                           v->exit->exception.physical_address)) {
                /* It is writable now. */
            } else if (syndrome >> 26 == 0x24 &&
                       (qatomic_load_acquire(&vm.unmapping) ||
                        qatomic_read(&v->memory_changed))) {
                /* hvdbt_unmap_direct() */
                qatomic_set(&v->kicked, true);
            } else {
                return fail(v, "unexpected exit: esr 0x%" PRIx64 " va 0x%"
                            PRIx64 " pa 0x%" PRIx64, syndrome,
                            v->exit->exception.virtual_address,
                            v->exit->exception.physical_address);
            }
            break;
        case HV_EXIT_REASON_CANCELED:
            qatomic_set(&v->kicked, true);
            break;
        default:
            return fail(v, "unexpected exit reason %u", v->exit->reason);
        }
    }
}

HvdbtExit hvdbt_vcpu_run(HvdbtVcpu *v)
{
    int result;

    if (!v->started) {
        uint64_t root = boot_root(v);

        v->started = true;
        hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_TTBR0_EL1, root);
        hv_vcpu_set_sys_reg(v->hv, HV_SYS_REG_TTBR1_EL1, root);
        /* monitor_restart() is behind the vectors. */
        hv_vcpu_set_reg(v->hv, HV_REG_PC, PRIV_VA + OFF_TEXT + 0x800);
        hv_vcpu_set_reg(v->hv, HV_REG_CPSR, 0x3c5);
    }
    gate_enter();
    result = run_loop(v);
    if (result == HVDBT_EXIT_ERROR) {
        qatomic_set(&vm.failed, true);
    }
    gate_leave();
    qatomic_set(&v->stop, false);
    return result;
}
