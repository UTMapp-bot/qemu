/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * helper_lookup_tb_ptr()'s common case, as data, for a back end that looks
 * up the next TB itself: TCTI's lookup_tb gadget.
 */

#ifndef TCG_LOOKUP_KEY_H
#define TCG_LOOKUP_KEY_H

/*
 * Where a lookup reads env. The target's fields say how its
 * get_tb_cpu_state() makes the state in its common case:
 *
 *   flags    the 32-bit word at flags_ofs, ORed with the 32-bit word at
 *            extra_ofs ANDed with extra_mask
 *   cs_base  the 64-bit word at cs_base_ofs ANDed with cs_base_mask
 *   pc       the 64-bit word at pc_ofs
 *
 * or if pc32 is set, for a guest whose cs_base and pc are 32-bit words:
 *
 *   cs_base  the 32-bit word at cs_base_ofs ANDed with cs_base_mask
 *   pc       the 32-bit word at pc_ofs plus cs_base, modulo 2^32
 *
 * That is the case while flags ANDed with mode_mask is mode, and the 32-bit
 * word at zero_ofs ANDed with zero_mask is 0. pc_ofs is 0 until a target sets
 * them.
 *
 * accel/tcg's fields are CPUState's, relative to env, and the log bits that
 * make helper_lookup_tb_ptr() more than a lookup: a back end that finds a
 * breakpoint or a log bit of log_mask calls the helper.
 *
 * Each field is 64 bits, so that a gadget loads them in pairs.
 */
#define TCG_LOOKUP_NB_OWN 5

typedef struct TCGLookupKey {
    int64_t flags_ofs, extra_ofs;
    uint64_t extra_mask, mode_mask;
    uint64_t mode;
    int64_t zero_ofs;
    uint64_t zero_mask;
    int64_t cs_base_ofs;
    uint64_t cs_base_mask;
    int64_t pc_ofs;

    int64_t cflags_ofs, jc_ofs;
    int64_t bp_ofs;
    const unsigned *loglevel;
    uint64_t log_mask;
    int64_t io_ofs;
    bool pc32;

    /*
     * RCG gadgets of the target for this, which know its fields (see
     * Body.lookup_tb() in rcg.py): the one that takes the place of the lookup
     * and of the rich op before it, whose gadget is after, or for NULL only
     * of the lookup.
     */
    struct {
        const void *after, *gadget;
    } own[TCG_LOOKUP_NB_OWN];
} TCGLookupKey;

extern TCGLookupKey tcg_lookup_key;

/*
 * The jump cache's shape, which accel/tcg checks against its own: 2 to the
 * TCG_LOOKUP_JC_BITS entries of a TB and a pc, 16 bytes each, after an
 * rcu_head; and the guest page size the softmmu hash assumes, which a back
 * end must check.
 */
#define TCG_LOOKUP_JC_BITS      14
#define TCG_LOOKUP_JC_ARRAY_OFS 16
#define TCG_LOOKUP_PAGE_BITS    12

#endif /* TCG_LOOKUP_KEY_H */
