/*
 * hvdbt: finding translated code
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * See "Translated code" in docs/devel/tcg-hvdbt.rst.  Addresses in the code
 * cache are only kept in lookup tables, return stacks and s.elr, and all of
 * these are dropped in code_reset(), or marked with CHECK_EMPTY and dropped in
 * mmu_activate().
 */
#include "monitor.h"

#define block_table ((const BlockEntry *)PRIV(OFF_BLOCKS))
#define insn_table  ((const InsnEntry *)PRIV(OFF_INSNS))
#define hash_table  ((const HashEntry *)PRIV(OFF_HASH))
#define CODE_VA     (PRIV_VA + OFF_CODE)
#define STUBS_VA    (PRIV_VA + OFF_STUBS)

/* ---- From code to x86 instructions ---- */

/* The block table has unused entries at its end, with @words 0. */
static const BlockEntry *block_find(uint64_t pc)
{
    uint32_t word, low = 0, high = BLOCKS_MAX;
    FoundBlock *found;

    if (pc - CODE_VA >= CODE_BYTES || (pc & 3)) {
        return NULL;
    }
    word = (pc - CODE_VA) / 4;
    /* The same instructions of the kernel come here all the time. */
    found = &cpu->found[word % FOUND_BLOCKS];
    if (word && found->word == word) {
        return &block_table[found->block];
    }
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        const BlockEntry *b = &block_table[mid];

        if (!__atomic_load_n(&b->words, __ATOMIC_ACQUIRE) || b->code > word) {
            high = mid;
        } else {
            low = mid + 1;
        }
    }
    if (!low ||
        word - block_table[low - 1].code >= block_table[low - 1].words) {
        return NULL;
    }
    *found = (FoundBlock) { word, low - 1 };
    return &block_table[low - 1];
}

/* A stub or helper is called with BL, and part of the instruction there. */
static uint64_t pc_in_block(void)
{
    return cpu->pc - STUBS_VA < STUBS_BYTES ? cpu->s.x[R_LR] - 4 : cpu->pc;
}

const BlockEntry *block_here(void)
{
    return block_find(pc_in_block());
}

static const InsnEntry *insn_find(const BlockEntry *b, uint64_t pc)
{
    const InsnEntry *first = &insn_table[b->insns];
    uint32_t word = (pc - CODE_VA) / 4 - b->code;
    uint32_t low = 0, high = b->insn_count;

    while (high - low > 1) {
        uint32_t mid = low + (high - low) / 2;

        if (first[mid].word > word) {
            high = mid;
        } else {
            low = mid;
        }
    }
    return &first[low];
}

static uint64_t page_address(int64_t offset)
{
    uint64_t rip = (cpu->s.x[R_PAGE] & ~0xfffULL) + offset;

    return cpu->s.compat ? (uint32_t)rip : rip;
}

/*
 * The x86 instruction that is being executed.  If EL0 has jumped to somewhere
 * else any address will do, it only confuses itself.
 */
uint64_t rip_here(void)
{
    const BlockEntry *b = block_here();

    return b ? page_address(b->offset + insn_find(b, pc_in_block())->offset) :
               cpu->last_rip;
}

/* Requests which need it have the next address in the word after the SVC. */
uint64_t rip_next(void)
{
    return page_address(*(const int32_t *)(cpu->pc + 4));
}

uint32_t insn_kind(void)
{
    const BlockEntry *b = block_here();

    return b ? insn_find(b, pc_in_block())->kind : INSN_NORMAL;
}

/* Whether a load or store of the instruction is to the stack segment */
bool insn_uses_stack(bool store)
{
    uint32_t kind = insn_kind();

    return kind == INSN_STACK ||
           kind == (store ? INSN_STACK_STORE : INSN_STACK_LOAD);
}

/* A string instruction goes on with single elements, if it did several. */
bool insn_leave_bulk(void)
{
    const BlockEntry *b = block_here();
    const InsnEntry *insn;

    if (!b) {
        return false;
    }
    insn = insn_find(b, pc_in_block());
    if (insn->kind != INSN_BULK) {
        return false;
    }
    cpu->s.elr = CODE_VA + (b->code + insn[1].word) * 4ULL;
    return true;
}

/* Whether an x86 instruction begins at @pc */
bool boundary_find(uint64_t pc, uint64_t *rip)
{
    const BlockEntry *b = block_find(pc);
    const InsnEntry *insn;

    if (!b) {
        return false;
    }
    insn = insn_find(b, pc);
    *rip = page_address(b->offset + insn->offset);
    return (pc - CODE_VA) / 4 == b->code + insn->word;
}

/* ---- Lookup tables ---- */

/* The return stack, and the scratch page which goes with it */
static void map_clear_stack(CodeMap *map)
{
    clear_page(map_memory(map, WINDOW_RSTACK));
    clear_page(map_memory(map, WINDOW_SCRATCH));
    map->rstack = HVDBT_WINDOW + RSTACK_EMPTY;
    if (map == cpu->map) {
        cpu->s.x[R_RS] = map->rstack;
    }
}

/*
 * 64 and 32-bit code of a program share a map.  The lookup table tells them
 * apart, see LOOKUP_COMPAT, and the return stack is only for one of them.
 */
void map_mode_check(CodeMap *map)
{
    if (map->compat != cpu->s.compat) {
        map->compat = cpu->s.compat;
        map_clear_stack(map);
    }
}

/*
 * If this is the current map the page that EL0 is in is not on its list any
 * more.  What EL0 puts on the return stack from there on would be forgotten by
 * the next INVLPG.  So it must not go on in the middle of a block: the caller,
 * or its caller, ends with go_to().
 */
void map_clear(CodeMap *map)
{
    if (map->ready) {
        memset(map_memory(map, WINDOW_LOOKUP), 0, LOOKUP_ENTRIES * 16);
        memset(map->find, 0, sizeof(map->find));
        map_clear_stack(map);
    }
    map->count = map->local_count = map->large_count = 0;
    map->check = CHECK_NOTHING;
}

void map_need_check(CodeMap *map, uint8_t what)
{
    if (map->check < what) {
        map->check = what;
    }
}

/*
 * Whether a page is still executable, in the same frame, and global or not.
 * @w: the upper levels of the page tables, from mmu_walk_upper()
 */
static bool page_same(uint64_t page, uint32_t frame, const Walk *w)
{
    bool user = w->user, exec = w->exec, global = w->global;
    uint64_t va = page & ~1ULL;
    uint64_t gpa = (w->gpa & ~0x1fffffULL) | (va & 0x1fffff);

    if (!w->level) {
        uint64_t e = READ_ONCE(((uint64_t *)RAM(w->entry_gpa))[va >> 12 & 511]);

        if ((e & (X_P | X_A)) != (X_P | X_A)) {
            return false;
        }
        user &= !!(e & X_U);
        exec &= !(e & X_NX);
        global = (e & X_G) && (cpu->s.cr4 & CR4_PGE);
        /* With reserved bits set it is no frame. */
        gpa = e & X_ADDR;
    }
    return gpa >> 12 == frame && exec && global == (page & 1) &&
           (cpu->s.cpl == 3 ? user : !user || !(cpu->s.cr4 & CR4_SMEP));
}

/*
 * A guest that invalidates one address of a large page means all of the page.
 * So each page of the map that was part of a large one when it was last looked
 * up in the guest's tables has that one in here.
 */
static void map_add_large(CodeMap *map, uint64_t va, uint32_t level)
{
    uint64_t size = 1ULL << (12 + 9 * level), first = va & -size;

    for (uint32_t i = 0; i < map->large_count && i < MAP_LARGE; i++) {
        if (map->large[i] == (first | level)) {
            return;
        }
    }
    if (!map->large_count || first < map->large_first) {
        map->large_first = first;
    }
    if (!map->large_count || first + size - 1 > map->large_last) {
        map->large_last = first + size - 1;
    }
    if (map->large_count < MAP_LARGE) {
        map->large[map->large_count] = first | level;
    }
    if (map->large_count <= MAP_LARGE) {
        map->large_count++;
    }
}

/*
 * The map is that of the current space.  Its entries stay if all pages that can
 * have been invalidated are as they were.  They can be part of a large page
 * now, or of none any more, and the next INVLPG is for that.
 */
void map_check(CodeMap *map)
{
    uint8_t what = map->check;
    uint64_t region = ~0ULL;
    bool ok = false, listed;
    Walk w;

    map->check = CHECK_NOTHING;
    if (what == CHECK_EMPTY) {
        map_clear(map);
        return;
    }
    if (cpu->s.cpl == 3) {
        /* This may be another process.  Leave it nothing to look at. */
        map_clear_stack(map);
    }
    if (what == CHECK_LOCAL && !map->local_count) {
        return;
    }
    if (what == CHECK_ALL) {
        map->large_count = 0;
    }
    listed = what == CHECK_LOCAL && map->local_count <= MAP_LOCAL;
    for (uint32_t n = 0; n < (listed ? map->local_count : map->count); n++) {
        uint32_t i = listed ? map->local[n] : n;

        if (what == CHECK_LOCAL && (map->page[i] & 1)) {
            continue;
        }
        if (map->page[i] >> 21 != region) {
            region = map->page[i] >> 21;
            ok = mmu_walk_upper(map->page[i], &w);
            if (ok && w.level) {
                map_add_large(map, map->page[i], w.level);
            }
        }
        if (!ok || !page_same(map->page[i], map->frame[i], &w)) {
            map_clear(map);
            return;
        }
    }
}

static uint32_t map_slot(const CodeMap *map, uint64_t va)
{
    uint32_t i = (uint32_t)((va >> 12) * 0x9e3779b1) >> 21;

    while (map->find[i] && (map->page[map->find[i] - 1] & ~1ULL) != va) {
        i = (i + 1) % (2 * MAP_PAGES);
    }
    return i;
}

static bool map_has(const CodeMap *map, uint64_t va)
{
    if (map->find[map_slot(map, va)]) {
        return true;
    }
    if (!map->large_count || va < map->large_first || va > map->large_last) {
        return false;
    }
    if (map->large_count > MAP_LARGE) {
        return true;
    }
    for (uint32_t i = 0; i < map->large_count; i++) {
        uint32_t shift = 12 + 9 * (map->large[i] & 3);

        if (map->large[i] >> shift == va >> shift) {
            return true;
        }
    }
    return false;
}

void map_flush_page(CodeMap *map, uint64_t va)
{
    if (map->ready && map_has(map, va & ~0xfffULL)) {
        /* The map may be that of the other privilege level: check later. */
        map_need_check(map, CHECK_ALL);
        if (map == cpu->map) {
            map_check(map);
        }
    }
}

/* @w: from a walk that has set A */
static void map_add_page(CodeMap *map, uint64_t va, const Walk *w)
{
    uint32_t slot, frame = w->gpa >> 12;

    va &= ~0xfffULL;
    slot = map_slot(map, va);
    if (map->find[slot]) {
        uint32_t i = map->find[slot] - 1;

        if (map->frame[i] == frame && map->page[i] == (va | w->global)) {
            if (w->level) {
                map_add_large(map, va, w->level);
            }
            return;
        }
        /* Remapped, and the guest has not told us or not yet. */
        map_clear(map);
        slot = map_slot(map, va);
    }
    if (map->count == MAP_PAGES) {
        map_clear(map);
        slot = map_slot(map, va);
    }
    if (w->level) {
        map_add_large(map, va, w->level);
    }
    cpu->global_private |= w->global && !cpu->space->shares_kernel;
    map->page[map->count] = va | w->global;
    map->frame[map->count] = frame;
    if (!w->global) {
        if (map->local_count < MAP_LOCAL) {
            map->local[map->local_count] = map->count;
        }
        map->local_count++;
    }
    map->find[slot] = ++map->count;
}

/* ---- All blocks ---- */

static uint32_t mode_bits(void)
{
    uint64_t cr4 = cpu->s.cr4;
    uint32_t mode = 0;

    mode |= cpu->s.cpl == 3 ? MODE_USER : 0;
    mode |= cpu->s.compat ? MODE_COMPAT : 0;
    mode |= (cr4 & CR4_OSXSAVE) && (cpu->s.xcr0 & 6) == 6 ? MODE_AVX : 0;
    mode |= (cr4 & CR4_TSD) && cpu->s.cpl ? MODE_TSD : 0;
    mode |= cr4 & CR4_FSGSBASE ? MODE_FSGSBASE : 0;
    return mode;
}

static uint64_t block_lookup(uint64_t rip, uint64_t key)
{
    uint32_t offset = rip & 0xfff;

    for (uint32_t i = hvdbt_hash(offset, key);; i = (i + 1) & (HASH_SIZE - 1)) {
        uint64_t code = __atomic_load_n(&hash_table[i].code, __ATOMIC_ACQUIRE);

        if (!code) {
            return 0;
        }
        if (hash_table[i].offset == offset && hash_table[i].key == key &&
            code != HASH_DEAD) {
            return code;
        }
    }
}

/* What EL0 would find.  0 if there is none, or a block that was dropped. */
static uint64_t lookup_get(const CodeMap *map, uint64_t tag, uint32_t index)
{
    const LookupEntry *entry =
        (const LookupEntry *)map_memory(map, WINDOW_LOOKUP);

    for (uint32_t i = 0; i < LOOKUP_WAYS; i++) {
        uint64_t code = entry[index ^ i].code;

        if (entry[index ^ i].rip == tag && code) {
            return READ_ONCE(*(const uint32_t *)code) == INSN_NOP ? code : 0;
        }
    }
    return 0;
}

static void lookup_set(const CodeMap *map, uint64_t tag, uint32_t index,
                       uint64_t code)
{
    hvdbt_lookup_set((LookupEntry *)map_memory(map, WINDOW_LOOKUP), tag, index,
                     code);
}

/*
 * Finds the code for @rip, or has it made, and lets EL0 go on there.  False if
 * this raised an exception, which has set another address to go to, or if there
 * is more to do: then the caller looks for interrupts and tries again.
 */
bool code_goto(uint64_t rip)
{
    uint32_t access = PF_I | (cpu->s.cpl == 3 ? PF_U : 0);
    uint32_t mode = mode_bits();
    uint32_t frame[2] = { 0, NO_FRAME };
    uint64_t next_page = (rip | 0xfff) + 1, code;
    CodeMap *map = cpu->map;
    uint64_t tag;
    uint32_t index;
    Walk w[2];

    if (cpu->s.compat) {
        rip = (uint32_t)rip;
        next_page = (uint32_t)next_page;
    }
    cpu->last_rip = rip;
    index = hvdbt_lookup_index(rip);
    tag = rip | (cpu->s.compat ? LOOKUP_COMPAT : 0);
    code = lookup_get(map, tag, index);
    if (code) {
        goto out;
    }
    if (!canonical(rip)) {
        raise_error(EXC_GP, 0, rip);
        return false;
    }
    w[0] = mmu_walk(rip, access, true);
    if (!w[0].ok) {
        raise_pf(rip, w[0].error, rip);
        return false;
    }
    if (!frame_is_ram(w[0].gpa)) {
        fall_back(rip, w[0].gpa);
    }
    frame[0] = w[0].gpa >> 12;

    code = block_lookup(rip, hvdbt_key(frame[0], NO_FRAME, mode));
    if (!code && (rip & 0xfff) > HVDBT_PAGE - 15 && canonical(next_page)) {
        /* It may be an instruction which goes on in the next page. */
        w[1] = mmu_walk(next_page, access, false);
        if (w[1].ok && frame_is_ram(w[1].gpa)) {
            code = block_lookup(rip,
                                hvdbt_key(frame[0], w[1].gpa >> 12, mode));
            if (code) {
                frame[1] = w[1].gpa >> 12;
                /* It is, so this page is accessed, too. */
                w[1] = mmu_walk(next_page, access, true);
                if (!w[1].ok || w[1].gpa >> 12 != frame[1]) {
                    return false;               /* It has just changed. */
                }
            }
        }
    }
    if (!code) {
        /*
         * If the first instruction goes on in the next page the translator
         * needs that one.  It says so with an address of 0.
         */
        for (int i = 0; i < 2 && !code; i++) {
            if (i) {
                if (!canonical(next_page)) {
                    fall_back(rip, 0);
                }
                w[1] = mmu_walk(next_page, access, true);
                if (!w[1].ok) {
                    raise_pf(next_page, w[1].error, rip);
                    return false;
                }
                if (!frame_is_ram(w[1].gpa)) {
                    fall_back(rip, w[1].gpa);
                }
                frame[1] = w[1].gpa >> 12;
                code = block_lookup(rip, hvdbt_key(frame[0], frame[1], mode));
                if (code) {
                    break;
                }
                if (!frame_pin(frame[1])) {
                    return false;
                }
            }
            if (!frame_pin(frame[0])) {
                if (i) {
                    frame_unpin(frame[1]);
                }
                return false;
            }
            cpu->s.call[0] = rip & 0xfff;
            cpu->s.call[1] = mode;
            cpu->s.call[2] = frame[0];
            cpu->s.call[3] = frame[1];
            /* The host may empty the code cache in this call. */
            cpu->at_boundary = true;
            cpu->rip = rip;
            monitor_call(CALL_TRANSLATE);
            code = cpu->s.call[0];
            frame_unpin(frame[0]);
            if (i) {
                frame_unpin(frame[1]);
            }
            if (cpu->s.code_reset) {
                code_reset();
            }
        }
        if (!code) {
            /* The bytes have changed in between. */
            return false;
        }
    }

    map_add_page(map, rip, &w[0]);
    if (frame[1] != NO_FRAME) {
        map_add_page(map, next_page, &w[1]);
        /* That may have emptied the map. */
        map_add_page(map, rip, &w[0]);
    }
    lookup_set(map, tag, index, code);
out:
    cpu->s.elr = code;
    cpu->s.x[R_PAGE] = rip & ~0xfffULL;
    cpu->at_boundary = false;
    return true;
}

/* The host has emptied the code cache.  Other maps are for mmu_activate(). */
void code_reset(void)
{
    cpu->s.code_reset = 0;
    memset(cpu->found, 0, sizeof(cpu->found));
    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        map_need_check(space_map(&p->user), CHECK_EMPTY);
        map_need_check(space_map(&p->kernel), CHECK_EMPTY);
    }
    if (cpu->map) {
        map_clear(cpu->map);
    }
}

/*
 * The lookup tables have blocks for one set of the mode bits that come from
 * control registers.
 */
void code_config_check(void)
{
    uint32_t mode = mode_bits() & ~(MODE_USER | MODE_COMPAT | MODE_TSD);
    uint64_t bits = mode | (cpu->s.cr4 & CR4_TSD) << 32;

    if (cpu->code_config != bits) {
        cpu->code_config = bits;
        code_reset();
    }
}

/* ---- Requests from blocks ---- */

/* A jump to another block in the same page which does not exist yet */
void code_link(void)
{
    go_to(rip_next());
}

void code_miss(void)
{
    go_to(cpu->s.x[R_S0]);
}

void code_dead(void)
{
    const BlockEntry *b = block_find(cpu->pc);

    go_to(b ? page_address(b->offset) : cpu->last_rip);
}
