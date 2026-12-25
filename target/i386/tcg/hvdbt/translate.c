/*
 * hvdbt: from x86 instructions to blocks of AArch64 code
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * A block has the instructions from one address up to a jump, a call or a
 * request to the monitor, all in one page.  Conditional jumps out of it do not
 * end it.  It can only be entered at its first word.
 *
 * Rule for all emitters: nothing that the guest can see (registers, NZCV,
 * R_PF, R_AF) changes before the last access to memory of the instruction.
 */
#include "qemu/osdep.h"
#include "translator.h"
#include "translate.h"

uint32_t *tr_cc;
uint32_t tr_mode;
bool tr_has_tzcnt, tr_has_afp;

static const TrRequest *req;
static TrResult *res;
static int insn_total;

/* Conditional jumps out of the block: code for them comes behind it. */
static struct {
    uint32_t *site;
    uint64_t target;
} exits[TR_MAX_INSNS];
static int exit_count;

#define NOP 0xd503201f

/* ---- Guest memory ---- */

/* All addresses of code are relative to the page of the block. */
static bool in_page(uint64_t offset)
{
    return offset < HVDBT_PAGE;
}

int tr_fetch(uint64_t va, uint8_t *out, int n)
{
    int first = MIN(n, HVDBT_PAGE - (int)(va & 0xfff));
    uint64_t page = va >> 12;

    if (page > 1 || !req->page[page]) {
        return 0;
    }
    res->depends_from = MIN(res->depends_from, va);
    res->depends_to = MAX(res->depends_to, va + n);
    memcpy(out, req->page[page] + (va & 0xfff), first);
    if (first < n && !page && req->page[1]) {
        memcpy(out + first, req->page[1], n - first);
        return n;
    }
    return first;
}

/* ---- Pieces of code ---- */

void patch(uint32_t *site)
{
    int64_t words = tr_cc - site;

    if ((*site & 0x7c000000) == 0x14000000) {
        *site |= words & 0x3ffffff;             /* B, BL */
    } else if ((*site & 0x7e000000) == 0x36000000) {
        g_assert(words < 0x2000);
        *site |= (words & 0x3fff) << 5;         /* TBZ, TBNZ */
    } else {
        *site |= (words & 0x7ffff) << 5;        /* B.cond, CBZ, CBNZ */
    }
}

void call_stub(uint32_t offset)
{
    uint64_t at = req->code_va + (tr_cc - req->code) * 4;

    bl_rel((int64_t)(PRIV_VA + OFF_STUBS + offset - at) / 4);
}

void svc_next(uint32_t number, const Insn *in)
{
    svc(number);
    E(in->next);
}

void emit_address(int rd, uint64_t offset)
{
    int64_t d = tr_compat ? (int32_t)offset : (int64_t)offset;

    if (d >= 0 && d < 1 << 24) {
        int rn = R_PAGE;

        if (d >> 12) {
            add_imm_sh(!tr_compat, 0, 0, rd, rn, d >> 12, 1);
            rn = rd;
        }
        if ((d & 0xfff) || rn == R_PAGE) {
            add_imm(!tr_compat, 0, 0, rd, rn, d & 0xfff);
        }
    } else if (d < 0 && d >= -0xfff000) {
        /* Down to the page, and up from there, so that no carry is needed */
        add_imm_sh(!tr_compat, 1, 0, rd, R_PAGE, (-d + 0xfff) >> 12, 1);
        if (d & 0xfff) {
            add_imm(!tr_compat, 0, 0, rd, rd, d & 0xfff);
        }
    } else {
        movimm(rd, tr_compat ? (uint32_t)d : (uint64_t)d);
        add_reg(!tr_compat, 0, 0, rd, R_PAGE, rd, 0);
    }
}

void emit_fallback(void)
{
    svc(SVC_FALLBACK);
}

/* Whether a memory operand is in the stack segment */
static bool operand_on_stack(const Insn *in)
{
    return !in->rm_reg && !in->no_base && !in->seg && !in->riprel &&
           (in->base == 4 || in->base == 5);
}

static uint32_t entry_kind(const Insn *in)
{
    switch (in->op) {
    case OP_PUSH:
    case OP_CALLI:
        /* The operand is loaded, and what is stored goes to the stack. */
        return operand_on_stack(in) ? INSN_STACK : INSN_STACK_STORE;
    case OP_MOV_SEG:
        if (in->pop_seg) {
            return INSN_STACK_LOAD;
        }
        break;
    case OP_POP:
        return operand_on_stack(in) ? INSN_STACK : INSN_STACK_LOAD;
    case OP_PUSHA:
    case OP_PUSHF:
    case OP_POPF:
    case OP_CALL:
    case OP_RET:
    case OP_ENTER:
    case OP_LEAVE:
        return INSN_STACK;
    case OP_SSE:
    case OP_VEX:
        if (in->opc == 0x52 || in->opc == 0x53) {
            return INSN_QUIET;                  /* RSQRTPS and RCPPS */
        }
        break;
    }
    return operand_on_stack(in) ? INSN_STACK : INSN_NORMAL;
}

static void add_entry(const Insn *in, uint32_t kind)
{
    res->entries[res->entry_count++] = (InsnEntry) {
        .word = tr_cc - req->code,
        .offset = in->rip - req->offset,
        .kind = kind,
    };
}

static const Insn *current_insn;

void mark_boundary(uint32_t kind)
{
    if (res->entries[res->entry_count - 1].word != tr_cc - req->code) {
        add_entry(current_insn, kind);
    }
}

/* ---- Ways out of a block ---- */

/* The page of the address in S0 becomes the current one. */
static void emit_set_page(void)
{
    E(0x9274cc00u | S0 << 5 | R_PAGE);          /* and R_PAGE, S0, #~0xfff */
}

/* To the address in S0, through the lookup table.  Behind it is the miss. */
static void emit_lookup(bool call)
{
    E(0x9ac05c00u | S0 << 16 | XZR << 5 | S1);  /* crc32cx S1, wzr, S0 */
    ubfx(0, S1, S1, 0, LOOKUP_BITS);
    add_reg(1, 0, 0, S1, R_LOOKUP, S1, 4);
    E(0xa9400000u | S2 << 10 | S1 << 5 | AD);   /* ldp */
    logic_reg(1, 2, 0, AD, AD, S0);
    if (tr_compat) {
        E(0xd2410000u | AD << 5 | AD);          /* eor AD, AD, #1 << 63 */
    }
    cbz(1, 1, AD, 3);
    emit_set_page();
    if (call) {
        blr(S2);
    } else {
        br(S2);
    }
}

/* The second entry, and then the monitor */
static void emit_miss(void)
{
    uint32_t stub = tr_compat ? STUB_LOOKUP_COMPAT : STUB_LOOKUP;
    uint64_t at = req->code_va + (tr_cc - req->code) * 4;

    b_rel((int64_t)(PRIV_VA + OFF_STUBS + stub - at) / 4);
}

/*
 * Whether a direct branch can go there.  It has to be a block which only
 * depends on this page.
 */
static bool can_link(uint64_t target)
{
    Insn in;

    if (!in_page(target)) {
        return false;
    }
    if (in_page(target + 14)) {
        return true;
    }
    x86_decode(target, &in);
    return !in.fetch_fault && in_page(in.next - 1);
}

/* To a known address */
static void emit_jump(uint64_t target)
{
    if (can_link(target)) {
        TrLink *link = &res->links[res->link_count++];

        link->word = tr_cc - req->code;
        link->target = target;
        svc(SVC_LINK);
        E(target);
        return;
    }
    emit_address(S0, target);
    emit_lookup(false);
    emit_miss();
}

/*
 * The address of the next instruction goes to the stack of the guest, which
 * can fault, and then with the address of the code for it to the return stack.
 * BL and BLR make the core predict the RET.
 */
static void emit_call(const Insn *in)
{
    bool indirect = in->op == OP_CALLI;
    uint32_t *landing, *miss = NULL;

    if (indirect) {
        if (in->rm_reg) {
            mov_reg(1, S3, in->rm);
        } else {
            ldst(1, in->sz, S3, addr_prepare(in, in->sz));
        }
    }
    emit_address(S0, in->next);
    emit_push_reg(tr_compat ? 4 : 8, S0);
    landing = tr_cc;
    adr_words(S1, 0);
    /* stp S0, S1, [RS, #-16]! */
    E(0xa9800000u | ((uint32_t)-2 & 0x7f) << 15 | S1 << 10 | RS << 5 | S0);
    if (indirect) {
        mov_reg(1, S0, S3);
        emit_lookup(true);
        miss = tr_cc - 3;                       /* the CBNZ in there */
    } else {
        miss = tr_cc;
        bl_rel(0);
    }
    /* ADR has the low two bits of the distance, which are 0, elsewhere. */
    *landing |= ((uint32_t)(tr_cc - landing) & 0x7ffff) << 5;
    /* RET has set R_PAGE to the page of the next instruction. */
    if (in_page(in->next)) {
        emit_jump(in->next);
    } else {
        emit_address(S0, in->next - HVDBT_PAGE);
        emit_lookup(false);
        emit_miss();
    }
    if (indirect) {
        *miss &= ~(0x7ffffu << 5);
        patch(miss);
        emit_miss();
    } else {
        patch(miss);
        emit_jump(in->target);
    }
}

static void emit_ret(const Insn *in)
{
    int sz = tr_compat ? 4 : 8;
    uint32_t *miss;

    ldst(1, sz, S0, (Addr) { .base = 4 });
    emit_stack_move(sz + in->imm);
    /* ldp S1, LR, [RS], #16 */
    E(0xa8c00000u | 2 << 15 | LR << 10 | RS << 5 | S1);
    logic_reg(1, 2, 0, S1, S1, S0);
    miss = tr_cc;
    cbz(1, 1, S1, 0);
    emit_set_page();
    ret_reg(LR);
    patch(miss);
    add_imm_sh(1, 0, 0, RS, R_WINDOW, RSTACK_EMPTY >> 12, 1);
    add_imm(1, 0, 0, RS, RS, RSTACK_EMPTY & 0xfff);
    emit_lookup(false);
    emit_miss();
}

/*
 * A branch in the block can go forward, or back to its first word.  Back to
 * another one it would never see that the block has been dropped.
 */
static uint32_t *internal_target(uint64_t target)
{
    return target == req->offset ? req->code : NULL;
}

/* A conditional branch that was just emitted with a distance of 0 */
static void conditional_exit(uint64_t target)
{
    uint32_t *site = tr_cc - 1, *back = internal_target(target);

    if (back) {
        *site |= ((uint32_t)(back - site) & 0x7ffff) << 5;
        return;
    }
    exits[exit_count].site = site;
    exits[exit_count++].target = target;
}

static void emit_jcc(const Insn *in)
{
    int cond = x86_to_arm_cc[in->cc];

    if (cond < 0) {
        emit_parity(S4);
        cbz(in->cc == 10, 0, S4, 0);
    } else {
        b_cond(cond, 0);
    }
    conditional_exit(in->target);
}

/* JCXZ, JECXZ, JRCXZ, LOOP, LOOPE and LOOPNE */
static void emit_jrcxz(const Insn *in)
{
    /* The prefix chooses the size of the count, as it does for addresses. */
    int sf = !in->addr32 && !tr_compat, count = 1;
    uint32_t *over = NULL;

    if (in->addr16) {
        if (in->sub >= 2) {
            add_imm(0, 1, 0, S0, 1, 1);
            bfi(1, 1, S0, 0, 16);
        }
        ubfx(0, S0, 1, 0, 16);
        count = S0;
    } else if (in->sub >= 2) {
        add_imm(sf, 1, 0, 1, 1, 1);
    } else {
        sf = in->sub == 0 && !in->addr32;
    }
    if (in->sub >= 3) {
        over = tr_cc;
        b_cond(in->sub == 3, 0);
    }
    cbz(in->sub >= 2, sf, count, 0);
    conditional_exit(in->target);
    if (over) {
        patch(over);
    }
}

static void emit_control(const Insn *in, int i)
{
    uint32_t *back;

    switch (in->op) {
    case OP_JCC:
        emit_jcc(in);
        break;
    case OP_JRCXZ:
        emit_jrcxz(in);
        break;
    case OP_JMP:
        if (i + 1 < insn_total) {
            break;                              /* the block goes on there */
        }
        back = internal_target(in->target);
        if (back) {
            b_rel(back - tr_cc);
        } else {
            emit_jump(in->target);
        }
        break;
    case OP_JMPI:
        if (in->rm_reg) {
            mov_reg(1, S0, in->rm);
        } else {
            ldst(1, in->sz, S0, addr_prepare(in, in->sz));
        }
        emit_lookup(false);
        emit_miss();
        break;
    case OP_CALL:
    case OP_CALLI:
        emit_call(in);
        break;
    case OP_RET:
        emit_ret(in);
        break;
    }
}

/* ---- Flags ---- */

/* An exception, or TCG, which can do any of these, gets all of them. */
static bool insn_can_leave(const Insn *in)
{
    switch (in->op) {
    case OP_NOP ... OP_CMPXCHG8B:
    case OP_SHIFT ... OP_IMUL:
    case OP_CMOV ... OP_JRCXZ:
    case OP_BT ... OP_STD:
    case OP_FENCE:
    case OP_PREFETCH:
    case OP_BMI:
        return in->memop;
    case OP_JMP:
        return false;
    default:
        return true;
    }
}

static int insn_reads(const Insn *in)
{
    return insn_can_leave(in) ? F_ARITH : in->reads;
}

/*
 * The flags that can be read from @rip on before they are written.  This looks
 * at instructions of this page, which the block depends on anyway.
 */
static int flags_needed_at(uint64_t rip, int depth)
{
    int need = 0, written = 0;

    for (int i = 0; i < 16; i++) {
        Insn in;

        if (!in_page(rip) || !in_page(rip + 15)) {
            break;
        }
        x86_decode(rip, &in);
        need |= insn_reads(&in) & ~written;
        written |= in.writes;
        if ((written & F_ARITH) == F_ARITH) {
            return need;
        }
        if (in.op == OP_JCC && depth) {
            return need | ((flags_needed_at(in.target, depth - 1) |
                            flags_needed_at(in.next, depth - 1)) & ~written);
        }
        if (in.op == OP_JMP) {
            rip = in.target;
            continue;
        }
        if (in.op == OP_JCC || in.op == OP_JRCXZ || insn_is_terminator(&in)) {
            break;
        }
        rip = in.next;
    }
    return need | (F_ARITH & ~written);
}

static void find_live_flags(const Insn *list, int count, uint8_t *live_after)
{
    const Insn *last = &list[count - 1];
    int live = F_ARITH;

    if (last->op == OP_JMP) {
        live = flags_needed_at(last->target, 2);
    } else if (!insn_is_terminator(last)) {
        live = flags_needed_at(last->next, 2);
    }
    for (int i = count - 1; i >= 0; i--) {
        if (list[i].op == OP_JCC || list[i].op == OP_JRCXZ) {
            live |= flags_needed_at(list[i].target, 1);
        }
        live_after[i] = live;
        live = (live & ~list[i].writes) | insn_reads(&list[i]);
    }
}

/* ---- Runs of PUSH or POP ---- */

/*
 * Each of them moves RSP, so a prologue is a long chain of dependencies.  A run
 * uses offsets from RSP and moves it once.  To be exact it is only done if the
 * run is in one page, and begins with the slot of the first instruction: if
 * that one faults nothing has changed, and if not the others can not fault.
 * All of its words belong to the first instruction.  The usual code follows for
 * the other case.
 */
#define RUN_MAX 16

static bool run_push(const Insn *in)
{
    return in->op == OP_PUSH && in->rm_reg && !in->sub && !in->has_imm &&
           in->sz == 8 && in->rm != 4;
}

static bool run_pop(const Insn *in)
{
    return in->op == OP_POP && in->rm_reg && in->sz == 8 && in->rm != 4;
}

static int run_length(const Insn *list, int n)
{
    bool (*member)(const Insn *) = run_pop(list) ? run_pop : run_push;
    int k = 0;

    while (!tr_compat && k < MIN(n, RUN_MAX) && member(&list[k])) {
        k++;
    }
    return k >= 2 ? k : 0;
}

/* Returns the branch over the usual code. */
static uint32_t *emit_run(const Insn *list, int n)
{
    bool pop = list[0].op == OP_POP;
    uint32_t *other_page, *done;

    if (pop) {
        add_imm(1, 0, 0, S0, 4, n * 8 - 1);
        logic_reg(1, 2, 0, S0, S0, 4);
    } else {
        add_imm(1, 1, 0, S0, 4, n * 8);
        add_imm(1, 1, 0, S1, 4, 1);
        logic_reg(1, 2, 0, S0, S0, S1);
    }
    lsr_imm(1, S0, S0, 12);
    other_page = tr_cc;
    cbz(1, 1, S0, 0);
    for (int k = 0; k < n; k++) {
        ldst(pop, 8, list[k].rm,
             (Addr) { .base = 4, .imm = pop ? k * 8 : -(k + 1) * 8 });
    }
    add_imm(1, !pop, 0, 4, 4, n * 8);
    done = tr_cc;
    b_rel(0);
    patch(other_page);
    return done;
}

/* ---- Blocks ---- */

static void emit_insn(const Insn *in, int i, int live)
{
    switch (in->op) {
    case OP_JCC:
    case OP_JRCXZ:
    case OP_JMP:
    case OP_JMPI:
    case OP_CALL:
    case OP_CALLI:
    case OP_RET:
        emit_control(in, i);
        break;
    case OP_BAD:
    case OP_UD:
        /* TCG knows which instructions the CPU of the guest has. */
        emit_fallback();
        break;
    case OP_SSE:
    case OP_LDMXCSR:
    case OP_STMXCSR:
        emit_sse(in, live);
        break;
    case OP_VEX:
        emit_vex(in, live);
        break;
    case OP_X87:
        emit_x87(in);
        break;
    default:
        if (in->op >= OP_SYSTEM_FIRST) {
            emit_system(in);
        } else {
            emit_int(in, live);
        }
        break;
    }
}

/* Decodes the instructions for the block.  0: needs the next page. */
static int find_block(Insn *list)
{
    int count = 0, followed = 0;
    uint64_t pc = req->offset;

    while (count < TR_MAX_INSNS) {
        Insn *in = &list[count];

        x86_decode(pc, in);
        if (in->op == OP_BAD && in->fetch_fault) {
            break;
        }
        if (!in_page(in->next - 1)) {
            /* It is a block alone, and only if there is no other way. */
            if (!count) {
                count = 1;
            }
            break;
        }
        count++;
        if (in->op == OP_JMP && in_page(in->target) &&
            in->target > in->rip && followed < 2 && count < TR_MAX_INSNS) {
            followed++;
            pc = in->target;
            continue;
        }
        if (insn_is_terminator(in) || !in_page(in->next)) {
            break;
        }
        pc = in->next;
    }
    /* A jump that nothing follows has to be done. */
    return count;
}

void tr_translate(const TrRequest *request, TrResult *result)
{
    static Insn list[TR_MAX_INSNS];
    static uint8_t live_after[TR_MAX_INSNS];
    uint32_t *run_done = NULL, *before;
    int count, run_end = -1;
    const Insn *last;

    req = request;
    res = result;
    tr_mode = req->mode;
    tr_has_tzcnt = req->tzcnt_lzcnt;
    tr_has_afp = req->host_afp;
    res->words = res->entry_count = res->link_count = 0;
    res->depends_from = UINT32_MAX;
    res->depends_to = 0;
    exit_count = 0;

    count = find_block(list);
    if (!count) {
        return;
    }
    last = &list[count - 1];
    insn_total = count;
    find_live_flags(list, count, live_after);

    tr_cc = req->code;
    tr_alignment_forget();
    for (int i = 0; i < count; i++) {
        const Insn *in = &list[i];

        current_insn = in;
        if (i == run_end) {
            patch(run_done);
            run_done = NULL;
        }
        add_entry(in, entry_kind(in));
        if (!i) {
            /* Becomes an SVC when the block is dropped. */
            E(NOP);
        }
        if (!tr_alignment_keeps(in)) {
            tr_alignment_forget();
        }
        if (!run_done) {
            int n = run_length(in, count - i);

            if (n) {
                run_done = emit_run(in, n);
                run_end = i + n;
            }
        }
        before = tr_cc;
        emit_insn(in, i, live_after[i]);
        if (tr_cc == before && in->op == OP_SSE) {
            /* It does nothing, but it can be a #NM. */
            emit_check_fpu();
        }
    }
    if (run_done) {
        patch(run_done);
    }
    if (!insn_is_terminator(last) && last->op != OP_JMP) {
        emit_jump(last->next);
    }
    for (int i = 0; i < exit_count; i++) {
        patch(exits[i].site);
        emit_jump(exits[i].target);
    }
    res->words = tr_cc - req->code;
    g_assert(res->words <= TR_MAX_WORDS);
}
