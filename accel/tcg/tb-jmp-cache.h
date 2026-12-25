/*
 * The per-CPU TranslationBlock jump cache.
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_JMP_CACHE_H
#define ACCEL_TCG_TB_JMP_CACHE_H

#include "qemu/rcu.h"
#include "exec/cpu-common.h"

#ifdef CONFIG_USER_ONLY
#define TB_JMP_CACHE_BITS 12    /* one for each guest thread */
#else
#define TB_JMP_CACHE_BITS 16
#endif
#define TB_JMP_CACHE_SIZE (1 << TB_JMP_CACHE_BITS)

/*
 * Invalidated in parallel; all accesses to 'tb' must be atomic.
 * A valid entry is read/written by a single CPU, therefore there is
 * no need for qatomic_rcu_read() and pc is always consistent with a
 * non-NULL value of 'tb'.  Strictly speaking pc is only needed for
 * CF_PCREL, but it's used always for simplicity.
 *
 * An entry counts only while its 'gen' is that of the cache: a new number
 * there empties the cache at once.  Numbers only go up.
 */
typedef struct CPUJumpCache {
    struct rcu_head rcu;
    uint64_t gen;
    uint64_t last_gen;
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
    qatomic_set(&jc->array[hash].tb, tb);
}

#endif /* ACCEL_TCG_TB_JMP_CACHE_H */
