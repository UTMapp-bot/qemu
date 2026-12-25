/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * For a target's translator: putting one RCG gadget in place of the TCG ops
 * of an instruction. docs/devel/tcg-rcg.rst has the whole picture.
 *
 * The translator describes the instruction in an RCGInsn: the value of each
 * operand word, by its name, and the globals that the gadget reads and
 * writes. rcg_gen() then emits the gadget, which the generator's table
 * (rcg-table.c.inc) lists with the words it takes. Include that table after
 * this header, and both only where TCG_HAVE_RCG is defined.
 */

#ifndef TCG_RCG_INSN_H
#define TCG_RCG_INSN_H

#include "tcg/tcg-op-common.h"
#include "exec/memopidx.h"
#include "tcti-gadget-defs.h"
#include "trace/trace-accel_tcg.h"

/* The most operand words a gadget takes: rcg.WORD_REGS in rcg.py. */
#define RCG_MAX_WORDS 8
/* The 16 bytes after those that some gadgets take: rcg.Gadget.has_table. */
#define RCG_TABLE_WORDS 2
/* The most globals an instruction reads, or writes. */
#define RCG_MAX_TEMPS 16

/*
 * The names of the operand words, RCG_W_*, which the generator's table
 * continues. RCG_W_NARROW is part of the name of those which always fit in
 * 32 bits with their sign. Every target has the MemOpIdx of an access to
 * guest memory, and where env has the CPUTLBDescFast of its MMU index.
 */
enum {
    RCG_W_END,
    RCG_W_NARROW = 0x80,
    RCG_W_OI = 1 | RCG_W_NARROW,
    RCG_W_TLB = 2 | RCG_W_NARROW,
    RCG_NB_WORD_NAMES = 32,
};

/*
 * What a gadget does to guest memory, and whether the next one in its array
 * is its twin that keeps the guest's memory order by itself. RCG_PURE is
 * TCG_RICH_PURE.
 */
enum {
    RCG_LOAD = 1,
    RCG_STORE = 2,
    RCG_HAS_ORDERED = 4,
    RCG_PURE = 8,
};

/*
 * A gadget; for one that branches, the one that also jumps; the words it
 * takes, in order and ending with RCG_W_END if there are fewer than
 * RCG_MAX_WORDS; and what it does to memory. For a gadget that joins two
 * instructions, the last two are those of the second.
 */
typedef struct RCGGadget {
    const void *gadget;
    const void *jumps;
    uint8_t words[RCG_MAX_WORDS];
    uint8_t access;
} RCGGadget;

/* An instruction for a gadget. Zero it, fill it in, and rcg_gen() it. */
typedef struct RCGInsn {
    uint64_t value[RCG_NB_WORD_NAMES];
    TCGTemp *outs[RCG_MAX_TEMPS], *ins[RCG_MAX_TEMPS];
    uint64_t table[RCG_TABLE_WORDS];
    uint8_t nb_outs, nb_ins;
    bool has_table;
    /* Which of value are set: a bit for each name. */
    uint32_t set;
    /* It may raise an exception other than for its access to memory. */
    bool raises;
} RCGInsn;

/*
 * Offsets from env of 8 bytes that are always 0, for a register that reads
 * as zero, and of 8 bytes that nothing reads, for one that ignores writes.
 */
#define RCG_ZERO_OFS ((intptr_t)offsetof(CPUState, neg.rcg_zero) -          \
                      (intptr_t)sizeof(CPUState))
#define RCG_SINK_OFS ((intptr_t)offsetof(CPUState, neg.rcg_sink) -          \
                      (intptr_t)sizeof(CPUState))

/*
 * Whether gadgets can be used at all for the instructions being translated:
 * their TLB lookups are built for 4 KiB pages, and plugins, which want to see
 * each access to memory, instrument the ops that a gadget replaces.
 */
static inline bool rcg_usable(bool plugin_enabled)
{
    return tcg_rcg_active() && !plugin_enabled &&
           TARGET_PAGE_BITS == TCTI_TLB_PAGE_BITS;
}

static inline void rcg_note(TCGTemp **list, uint8_t *n, TCGTemp *ts)
{
    for (unsigned i = 0; i < *n; i++) {
        if (list[i] == ts) {
            return;
        }
    }
    g_assert(*n < RCG_MAX_TEMPS);
    list[(*n)++] = ts;
}

/* The gadget reads the global @ts. */
static inline void rcg_in(RCGInsn *r, TCGTemp *ts)
{
    rcg_note(r->ins, &r->nb_ins, ts);
}

/*
 * The gadget writes all of the global @ts. If it writes only a part, or not
 * always, it needs rcg_in() too, as it keeps the rest.
 */
static inline void rcg_out(RCGInsn *r, TCGTemp *ts)
{
    rcg_note(r->outs, &r->nb_outs, ts);
}

/* Sets the operand word @name. */
static inline void rcg_word(RCGInsn *r, unsigned name, uint64_t value)
{
    r->value[name & ~RCG_W_NARROW] = value;
    r->set |= 1u << (name & ~RCG_W_NARROW);
}

/* Where env has the global @ts. */
static inline intptr_t rcg_env_ofs(TCGTemp *ts)
{
    tcg_debug_assert(ts->kind == TEMP_GLOBAL && ts->mem_allocated &&
                     ts->mem_base == tcgv_ptr_temp(tcg_env));
    return ts->mem_offset;
}

/* Sets @name to the env offset of the global @ts, which the gadget reads. */
static inline void rcg_word_in(RCGInsn *r, unsigned name, TCGTemp *ts)
{
    rcg_word(r, name, rcg_env_ofs(ts));
    rcg_in(r, ts);
}

/* The same for one that it writes. */
static inline void rcg_word_out(RCGInsn *r, unsigned name, TCGTemp *ts)
{
    rcg_word(r, name, rcg_env_ofs(ts));
    rcg_out(r, ts);
}

/* Sets the words of an access to guest memory. */
static inline void rcg_word_mem(RCGInsn *r, MemOp memop, int mmu_idx)
{
    rcg_word(r, RCG_W_OI, make_memop_idx(memop, mmu_idx));
    rcg_word(r, RCG_W_TLB, TCTI_TLB_FAST_OFS(mmu_idx));
}

/*
 * Emits the barriers that TCG would before the accesses of @g, and returns
 * @g, or emits none and returns its ordered twin: see tcg_gen_rich_mo(). Call
 * it only once it is certain that the gadget is used.
 */
static inline const RCGGadget *rcg_order(const RCGGadget *g)
{
    TCGBar bar = 0;

    bar |= g->access & RCG_LOAD ? TCG_MO_LD_LD | TCG_MO_ST_LD : 0;
    bar |= g->access & RCG_STORE ? TCG_MO_LD_ST | TCG_MO_ST_ST : 0;
    if (bar && tcg_gen_rich_mo(bar)) {
        g_assert(g->access & RCG_HAS_ORDERED);
        g++;
    }
    return g;
}

/*
 * Puts the words of @g in @out as they go in the stream, which must match
 * Gadget.stream() in rcg.py, and returns how many stream words there are. If
 * @g accesses guest memory, the narrow words come first, two to a stream word
 * with the first in the low half, then each of the others, then the MemOpIdx.
 */
static inline unsigned rcg_pack_words(const RCGGadget *g, const RCGInsn *r,
                                      uint64_t *out)
{
    bool pack = g->access & (RCG_LOAD | RCG_STORE), odd = false;
    unsigned nb = 0;

    for (int i = 0; i < RCG_MAX_WORDS && g->words[i] != RCG_W_END; i++) {
        unsigned name = g->words[i] & ~RCG_W_NARROW;
        bool narrow = g->words[i] & RCG_W_NARROW;

        g_assert(r->set & (1u << name));
        if (pack && (!narrow || g->words[i] == RCG_W_OI)) {
            continue;
        }
        tcg_debug_assert(!narrow ||
                         (int32_t)r->value[name] == (int64_t)r->value[name]);
        if (odd) {
            out[nb - 1] = deposit64(out[nb - 1], 32, 32, r->value[name]);
        } else {
            out[nb++] = r->value[name];
        }
        odd = pack && !odd;
    }
    for (int i = 0;
         pack && i < RCG_MAX_WORDS && g->words[i] != RCG_W_END; i++) {
        if (!(g->words[i] & RCG_W_NARROW)) {
            out[nb++] = r->value[g->words[i]];
        }
    }
    if (pack) {
        out[nb++] = r->value[RCG_W_OI & ~RCG_W_NARROW];
    }
    if (r->has_table) {
        memcpy(&out[nb], r->table, sizeof(r->table));
        nb += RCG_TABLE_WORDS;
    }
    return nb;
}

/* Emits @g, which rcg_order() returned, for the instruction @r at @pc. */
static inline void rcg_gen_ordered(const RCGGadget *g, const RCGInsn *r,
                                   vaddr pc)
{
    uint64_t words[RCG_MAX_WORDS + RCG_TABLE_WORDS];
    unsigned nb = rcg_pack_words(g, r, words);

    unsigned flags = 0;

    if (g->access & RCG_PURE) {
        flags = TCG_RICH_PURE;
    } else if ((g->access & (RCG_LOAD | RCG_STORE)) || r->raises) {
        flags = TCG_RICH_MAY_FAULT;
    }
    tcg_gen_rich(g->gadget, words, nb, flags,
                 (TCGTemp **)r->outs, r->nb_outs,
                 (TCGTemp **)r->ins, r->nb_ins);
    trace_rcg_insn(pc, g->gadget);
}

/*
 * Emits the gadget @g for the instruction @r at @pc, with the barriers it
 * needs before it.
 */
static inline void rcg_gen(const RCGGadget *g, const RCGInsn *r, vaddr pc)
{
    rcg_gen_ordered(rcg_order(g), r, pc);
}

/*
 * Emits the gadget @g, which branches to @label if its condition holds, for
 * the instruction @r at @pc. @start is RCG_JUMPS_START.
 */
static inline void rcg_gen_br(const RCGGadget *g, const RCGInsn *r,
                              TCGLabel *label, RCGJumpsStart start, vaddr pc)
{
    uint64_t words[RCG_MAX_WORDS + RCG_TABLE_WORDS];
    unsigned nb = rcg_pack_words(g, r, words);
    RCGBranch br = { .label = label, .jumps = g->jumps, .start = start };

    g_assert(!g->access && !r->raises);
    tcg_gen_rich_br(g->gadget, words, nb, &br,
                    (TCGTemp **)r->outs, r->nb_outs,
                    (TCGTemp **)r->ins, r->nb_ins);
    trace_rcg_insn(pc, g->gadget);
}

/*
 * The rich op of the instruction before the one that starts at @insn_start,
 * if a gadget for both can take its place, else NULL: nothing but discards is
 * between them, and no op has been emitted for this instruction yet. Its
 * gadget is tcg_rich_gadget(). See tcg_gen_rich_join().
 */
static inline TCGOp *rcg_prev_op(TCGOp *insn_start)
{
    TCGOp *op = insn_start;

    if (tcg_last_op() != insn_start) {
        return NULL;
    }
    do {
        op = QTAILQ_PREV(op, link);
    } while (op && op->opc == INDEX_op_discard);
    return tcg_rich_gadget(op) ? op : NULL;
}

/*
 * Emits the gadget @g, which joins the instruction of @prev (rcg_prev_op())
 * and @r, the one after it at @pc, in place of the gadget of @prev. @r has
 * only what is the second's. It must not be able to fault.
 */
static inline void rcg_gen_join(TCGOp *prev, const RCGGadget *g,
                                const RCGInsn *r, vaddr pc)
{
    uint64_t words[RCG_MAX_WORDS];
    unsigned nb = rcg_pack_words(g, r, words);

    g_assert(!g->access && !r->raises && !r->has_table);
    tcg_gen_rich_join(prev, g->gadget, words, nb,
                      (TCGTemp **)r->outs, r->nb_outs,
                      (TCGTemp **)r->ins, r->nb_ins);
    trace_rcg_insn(pc, g->gadget);
}

/* Two gadgets, and the one that does what both do: see Pair in rcg.py. */
typedef struct RCGPair {
    const void *first, *second, *both;
} RCGPair;

static inline guint rcg_pair_hash(gconstpointer p)
{
    const RCGPair *pair = p;

    return ((uintptr_t)pair->first >> 2) * 31 + ((uintptr_t)pair->second >> 2);
}

static inline gboolean rcg_pair_equal(gconstpointer a, gconstpointer b)
{
    const RCGPair *x = a, *y = b;

    return x->first == y->first && x->second == y->second;
}

/* What rcg_gen_pair() finds the @nb pairs of @table, rcg_pairs[], in. */
static inline GHashTable *rcg_pairs_init(const RCGPair *table, unsigned nb)
{
    GHashTable *pairs = g_hash_table_new(rcg_pair_hash, rcg_pair_equal);

    for (unsigned i = 0; i < nb; i++) {
        g_hash_table_add(pairs, (gpointer)&table[i]);
    }
    return pairs;
}

/*
 * As rcg_gen_ordered(), for the instruction that starts at @insn_start. If
 * one of @pairs is the gadget before it and @g, that takes the place of both.
 */
static inline void rcg_gen_pair(GHashTable *pairs, TCGOp *insn_start,
                                const RCGGadget *g, const RCGInsn *r, vaddr pc)
{
    TCGOp *prev = rcg_prev_op(insn_start);
    const RCGPair *pair = NULL;

    if (prev) {
        RCGPair key = { tcg_rich_gadget(prev), g->gadget };

        pair = g_hash_table_lookup(pairs, &key);
    }
    if (pair) {
        uint64_t words[RCG_MAX_WORDS];
        unsigned nb = rcg_pack_words(g, r, words);

        g_assert(!r->raises && !r->has_table);
        tcg_gen_rich_pair(prev, insn_start, pair->both, words, nb,
                          g->access & (RCG_LOAD | RCG_STORE)
                          ? TCG_RICH_MAY_FAULT : 0,
                          (TCGTemp **)r->outs, r->nb_outs,
                          (TCGTemp **)r->ins, r->nb_ins);
        trace_rcg_insn(pc, pair->both);
    } else {
        rcg_gen_ordered(g, r, pc);
    }
}

/* The same if the second instruction branches, as for rcg_gen_br(). */
static inline void rcg_gen_br_join(TCGOp *prev, const RCGGadget *g,
                                   const RCGInsn *r, TCGLabel *label,
                                   RCGJumpsStart start, vaddr pc)
{
    uint64_t words[RCG_MAX_WORDS];
    unsigned nb = rcg_pack_words(g, r, words);
    RCGBranch br = { .label = label, .jumps = g->jumps, .start = start };

    g_assert(!g->access && !r->raises && !r->has_table);
    tcg_gen_rich_br_join(prev, g->gadget, words, nb, &br,
                         (TCGTemp **)r->outs, r->nb_outs,
                         (TCGTemp **)r->ins, r->nb_ins);
    trace_rcg_insn(pc, g->gadget);
}

#endif /* TCG_RCG_INSN_H */
