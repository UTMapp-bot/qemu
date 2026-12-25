/*
 * The per-CPU TranslationBlock jump cache.
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef ACCEL_TCG_TB_JMP_CACHE_H
#define ACCEL_TCG_TB_JMP_CACHE_H

#include "qemu/host-utils.h"
#include "qemu/rcu.h"
#include "exec/cpu-common.h"
#include "exec/translation-block.h"

/*
 * A lookup that has to go to the hash table costs TCTI more than native code,
 * and it has a gadget that looks in both ways (include/tcg/lookup-key.h).
 */
#ifdef CONFIG_TCG_THREADED_INTERPRETER
#define TB_JMP_CACHE_BITS 14
#define TB_JMP_CACHE_WAYS 2
#else
#define TB_JMP_CACHE_BITS 12
#define TB_JMP_CACHE_WAYS 1
#endif
#define TB_JMP_CACHE_SIZE (1 << TB_JMP_CACHE_BITS)

/*
 * Invalidated in parallel; all accesses to 'tb' must be atomic.
 * A valid entry is read/written by a single CPU, therefore there is
 * no need for qatomic_rcu_read() and pc is always consistent with a
 * non-NULL value of 'tb'.  Strictly speaking pc is only needed for
 * CF_PCREL, but it's used always for simplicity.
 *
 * With two ways, a pc's TB is in entry tb_jmp_cache_hash_func(pc), or in its
 * partner, that index ^ 1, which is in the same page's group. Hot
 * indirect-jump targets otherwise evict each other.
 */
typedef struct CPUJumpCache {
    struct rcu_head rcu;
    struct {
        TranslationBlock *tb;
        vaddr pc;
    } array[TB_JMP_CACHE_SIZE];
    /*
     * A bit for each TB_JMP_CACHE_GROUP entries, set if any may be in use: most
     * are not when the cache is flushed, which some guests do for every change
     * of address space. Only the CPU itself inserts and flushes, or others
     * while it does not run.
     */
#define TB_JMP_CACHE_GROUP 128
    uint64_t used[DIV_ROUND_UP(TB_JMP_CACHE_SIZE / TB_JMP_CACHE_GROUP, 64)];
} CPUJumpCache;

/* Whether entry @h holds a TB that has since been invalidated. */
static inline bool tb_jmp_cache_stale(CPUJumpCache *jc, uint32_t h)
{
    TranslationBlock *tb = qatomic_read(&jc->array[h].tb);

    return tb && (qatomic_read(&tb->cflags) & CF_INVALID);
}

/*
 * Add @tb for @pc at @h, the pair's first way: over an invalidated TB, which
 * a CF_PCREL invalidation leaves in place; else into a free way; else into
 * the first after moving its entry to the second, so that two hot TBs
 * sharing the pair both stay.
 */
static inline void tb_jmp_cache_insert(CPUJumpCache *jc, uint32_t h,
                                       vaddr pc, TranslationBlock *tb)
{
    if (TB_JMP_CACHE_WAYS == 1 || tb_jmp_cache_stale(jc, h)) {
        /* Replace it. */
    } else if (tb_jmp_cache_stale(jc, h ^ 1)) {
        h ^= 1;
    } else if (qatomic_read(&jc->array[h].tb) &&
               !qatomic_read(&jc->array[h ^ 1].tb)) {
        h ^= 1;
    } else if (qatomic_read(&jc->array[h].tb)) {
        jc->array[h ^ 1].pc = jc->array[h].pc;
        qatomic_set(&jc->array[h ^ 1].tb, qatomic_read(&jc->array[h].tb));
    }
    /* Both ways are in the same group. */
    jc->used[h / TB_JMP_CACHE_GROUP / 64] |=
        1ull << (h / TB_JMP_CACHE_GROUP % 64);
    jc->array[h].pc = pc;
    qatomic_set(&jc->array[h].tb, tb);
}

/*
 * Remove what is for a pc that equals one of the @len bytes from @addr on in
 * the bits of @mask.
 */
static inline void tb_jmp_cache_clear_range(CPUJumpCache *jc, vaddr addr,
                                            vaddr len, vaddr mask)
{
    for (int w = 0; w < ARRAY_SIZE(jc->used); w++) {
        for (uint64_t used = jc->used[w]; used; used &= used - 1) {
            int first = (w * 64 + ctz64(used)) * TB_JMP_CACHE_GROUP;

            for (int i = first; i < first + TB_JMP_CACHE_GROUP; i++) {
                if (((jc->array[i].pc - addr) & mask) < len) {
                    qatomic_set(&jc->array[i].tb, NULL);
                }
            }
        }
    }
}

/* Remove everything. */
static inline void tb_jmp_cache_clear(CPUJumpCache *jc)
{
    for (int w = 0; w < ARRAY_SIZE(jc->used); w++) {
        for (uint64_t used = jc->used[w]; used; used &= used - 1) {
            int first = (w * 64 + ctz64(used)) * TB_JMP_CACHE_GROUP;

            for (int i = 0; i < TB_JMP_CACHE_GROUP; i++) {
                qatomic_set(&jc->array[first + i].tb, NULL);
            }
        }
        jc->used[w] = 0;
    }
}

#endif /* ACCEL_TCG_TB_JMP_CACHE_H */
