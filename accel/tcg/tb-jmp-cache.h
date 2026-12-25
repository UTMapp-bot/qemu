/*
 * The per-CPU TranslationBlock jump cache.
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_JMP_CACHE_H
#define ACCEL_TCG_TB_JMP_CACHE_H

#include "qemu/bitmap.h"
#include "qemu/rcu.h"
#include "exec/cpu-common.h"
#include "exec/target_page.h"

#ifdef CONFIG_USER_ONLY
#define TB_JMP_CACHE_BITS 12    /* one for each guest thread */
#else
#define TB_JMP_CACHE_BITS 16
#endif
#define TB_JMP_CACHE_SIZE (1 << TB_JMP_CACHE_BITS)

/*
 * Where the TB jump cache may hold TBs from: a bit for each value of the low
 * bits of a page number.
 */
#define TB_JMP_PAGES_BITS 12
#define TB_JMP_PAGES_SIZE (1 << TB_JMP_PAGES_BITS)

/*
 * Invalidated in parallel; all accesses to 'tb' must be atomic.
 * A valid entry is read/written by a single CPU, therefore there is
 * no need for qatomic_rcu_read() and pc is always consistent with a
 * non-NULL value of 'tb'.  Strictly speaking pc is only needed for
 * CF_PCREL, but it's used always for simplicity.
 *
 * An entry counts only while its 'gen' is that of the cache: a new number
 * there empties the cache at once.  Numbers only go up.
 *
 * With TLB contexts (see tlb_context_switch()), each has its own number and
 * its own 'pages', and so one array serves them all.  Those before 'min_gen'
 * are not valid any more in any context.
 */
typedef struct CPUJumpCache {
    struct rcu_head rcu;
    uint64_t gen;
    uint64_t last_gen;
    uint64_t min_gen;
    DECLARE_BITMAP(pages, TB_JMP_PAGES_SIZE);
    struct {
        TranslationBlock *tb;
        vaddr pc;
        uint64_t gen;
    } array[TB_JMP_CACHE_SIZE];
} CPUJumpCache;

static inline TranslationBlock *tb_jmp_cache_get(CPUJumpCache *jc,
                                                 uint32_t hash, vaddr pc)
{
    TranslationBlock *tb = qatomic_read(&jc->array[hash].tb);

    if (likely(tb && jc->array[hash].pc == pc &&
               jc->array[hash].gen == qatomic_read(&jc->gen))) {
        return tb;
    }
    return NULL;
}

static inline void tb_jmp_cache_set(CPUJumpCache *jc, uint32_t hash,
                                    vaddr pc, TranslationBlock *tb)
{
    jc->array[hash].pc = pc;
    jc->array[hash].gen = qatomic_read(&jc->gen);
    set_bit((pc >> TARGET_PAGE_BITS) % TB_JMP_PAGES_SIZE, jc->pages);
    qatomic_set(&jc->array[hash].tb, tb);
}

#endif /* ACCEL_TCG_TB_JMP_CACHE_H */
