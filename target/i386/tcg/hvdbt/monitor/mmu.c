/*
 * hvdbt: shadow page tables
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * See "Shadow page tables" and "Writes to code" in docs/devel/tcg-hvdbt.rst.
 *
 * All tables of a vCPU are used and changed by this vCPU only, except that
 * frame_pin() takes the write permission from entries of any vCPU.
 *
 * Epochs: each flush and each check of a leaf table takes the next number
 * from cpu->epoch.  A leaf table can be linked into a tree if it was checked
 * after the last flush of the tree.  Otherwise it has to be checked first.
 *
 * A leaf table that is in no tree keeps its entries.  No walk can reach them,
 * but they are on the lists of their frames, and are good again if the table is
 * checked.  Its memory is used for another one by and by, see leaf_alloc().
 *
 * EL1 runs with interrupts masked.  So nothing here may take time that depends
 * on what the guest has done before: work without a small limit is done in
 * parts, see frame_pin().
 */
#include "monitor.h"

/* AArch64 page table entries */
#define A_VALID         1ULL
#define A_TABLE         2ULL
#define A_PAGE          2ULL
#define A_EL0           (1ULL << 6)
#define A_RO            (1ULL << 7)
#define A_SH            (3ULL << 8)
#define A_AF            (1ULL << 10)
#define A_NG            (1ULL << 11)
#define A_CONT          (1ULL << 52)
#define A_PXN           (1ULL << 53)
#define A_UXN           (1ULL << 54)
#define A_LISTED        (1ULL << 55)    /* ours: on the list of its frame */
#define A_ADDR          0x0000fffffffff000ULL
#define A_LEAF          (A_VALID | A_PAGE | A_EL0 | A_SH | A_AF | A_NG | \
                         A_PXN | A_UXN)

/* Bits of a leaf's key below the address */
#define KEY_LARGE       1       /* the address is that of a 2 MB page */
#define KEY_USER        2       /* for a user space */
#define KEY_WRITE       4       /* writes are allowed by the upper levels */
#define KEY_GLOBAL      8       /* in the tree for global pages */
#define KEY_SUPERVISOR  16      /* upper levels are for the supervisor */
#define KEY_DIRTY       32      /* D of the large page is set */
#define KEY_WP          64      /* CR0.WP was set */
#define KEY_ALL_GLOBAL  128     /* the large page is global */
#define KEY_1GB         256     /* it is a part of a 1 GB page */

typedef struct LeafMeta {
    uint64_t key;
    uint64_t va;
    uint64_t cr3;               /* the address space, or 0, see leaf_owner() */
    uint64_t checked;           /* epoch */
    uint64_t valid[8];          /* entries in use */
    uint32_t hash_next;
    uint32_t pairs;             /* a bit for each that may have it in a tree */
    bool writable;              /* there can be entries on lists of frames */
    bool used;                  /* since leaf_alloc() has looked at it */
} LeafMeta;
_Static_assert(sizeof(LeafMeta) * LEAF_PAGES <= OFF_LEAF_POOL - OFF_LEAF_META,
               "LeafMeta");
_Static_assert(SPACE_PAIRS <= 32, "LeafMeta.pairs");

#define leaf_meta   ((LeafMeta *)PRIV(OFF_LEAF_META))
#define rmap_next   ((uint32_t *)PRIV(OFF_RMAP_NEXT))
#define rmap_prev   ((uint32_t *)PRIV(OFF_RMAP_PREV))
#define frames      ((uint64_t *)PRIV(OFF_FRAMES))
#define frame_flags ((const uint8_t *)PRIV(OFF_FRAME_FLAGS))

/*
 * Frame words.  The list has indices of leaf entries, plus 1.  rmap_prev[] of
 * the first one has no meaning, and is not written: almost all lists have one
 * entry, and then this memory is never touched.
 */
#define F_HEAD          0x7fffffffULL
#define F_LOCK          (1ULL << 31)
#define F_CODE          (1ULL << 32)
#define F_PIN           (1ULL << 33)
#define F_PINS          (0xffULL << 33) /* two for each vCPU at most */
#define F_GEN_SHIFT     41
#define F_GEN           (1ULL << F_GEN_SHIFT)

bool canonical(uint64_t va)
{
    return (uint64_t)((int64_t)(va << 16) >> 16) == va &&
           ((va >> 47 & 1) == (va >> 63));
}

static uint64_t to_ipa(const void *p)
{
    return config->priv_ipa + ((uint64_t)p - PRIV_VA);
}

static void *from_ipa(uint64_t ipa)
{
    return PRIV(ipa - config->priv_ipa);
}

/* What EL0 can access: also memory of devices, which can vanish */
static bool frame_is_mapped(uint64_t gpa)
{
    return gpa < config->ram_top && (frame_flags[gpa >> 12] & FRAME_RAM);
}

/* What the monitor and the translator can access */
bool frame_is_ram(uint64_t gpa)
{
    return frame_is_mapped(gpa) && !(frame_flags[gpa >> 12] & FRAME_DEVICE);
}

static bool frame_is_writable(uint64_t gpa)
{
    return !(frame_flags[gpa >> 12] & FRAME_READONLY);
}

/* ---- TLB ---- */

static void tlbi_page(uint64_t va)
{
    asm volatile("tlbi vaae1is, %0" :: "r" (va >> 12 & 0xfffffffffffULL));
}

static void tlbi_all(void)
{
    dsb_ishst();
    asm volatile("tlbi vmalle1is");
    dsb_ish();
}

/* ---- Frame words ---- */

static uint64_t frame_lock(uint32_t frame)
{
    uint64_t *word = &frames[frame];

    for (uint32_t tries = 1;; tries++) {
        uint64_t old = __atomic_fetch_or(word, F_LOCK, __ATOMIC_ACQUIRE);

        if (!(old & F_LOCK)) {
            return old;
        }
        while (READ_ONCE(*word) & F_LOCK) {
            asm volatile("yield");
            if (!(++tries & 0xfff)) {
                /* The host has taken the core from the other vCPU. */
                monitor_call(CALL_YIELD);
            }
        }
    }
}

static void frame_unlock(uint32_t frame, uint64_t word)
{
    __atomic_store_n(&frames[frame], word & ~F_LOCK, __ATOMIC_RELEASE);
}

static uint64_t *leaf_entry(uint32_t index)
{
    return (uint64_t *)PRIV(OFF_LEAF_POOL) + index;
}

static bool leaf_entry_writable(uint64_t e)
{
    return (e & A_VALID) && !(e & A_RO);
}

/* How many entries frame_pin() changes at a time: some 20 us */
#define PIN_ENTRIES     256

/*
 * Marks a frame as one with code: when this returns true nobody can write to it
 * without a fault, and all writes from before that can be seen.
 *
 * False: there are more entries.  Those that were changed stay so, and with
 * F_CODE set there are no new ones.  The caller looks for interrupts, and tries
 * again.
 */
bool frame_pin(uint32_t frame)
{
    uint64_t word = frame_lock(frame);
    uint32_t first = word & F_HEAD, i = first, n;

    word |= F_CODE;
    for (n = 0; i && n < PIN_ENTRIES; n++, i = rmap_next[i - 1]) {
        uint64_t *e = leaf_entry(i - 1);

        WRITE_ONCE(*e, *e | A_RO);
    }
    /* The next vCPU to come here only sees what is left. */
    word = (word & ~F_HEAD) | i;
    if (first) {
        dsb_ishst();
        for (i = first; n; n--) {
            uint64_t *e = leaf_entry(i - 1);
            uint32_t next = rmap_next[i - 1];

            tlbi_page(leaf_meta[(i - 1) / 512].va +
                      (uint64_t)((i - 1) % 512) * HVDBT_PAGE);
            /* From here on its vCPU can use the entry for another page. */
            __atomic_store_n(e, *e & ~A_LISTED, __ATOMIC_RELEASE);
            i = next;
        }
    }
    dsb_ish();
    if (word & F_HEAD) {
        frame_unlock(frame, word);
        return false;
    }
    frame_unlock(frame, word + F_PIN);
    return true;
}

void frame_unpin(uint32_t frame)
{
    uint64_t word = frame_lock(frame);

    frame_unlock(frame, word - F_PIN + F_GEN);
}

/*
 * Drops the code of a frame.  True if writes can be allowed now.  If not
 * another vCPU translates it at this moment, or there is code and data.
 */
static bool frame_drop_code(uint32_t frame)
{
    uint64_t before = __atomic_load_n(&frames[frame], __ATOMIC_ACQUIRE);
    uint64_t word;
    bool ok;

    cpu->s.call[0] = frame;
    monitor_call(CALL_WRITE_CODE);
    if (cpu->s.call[0] == WRITE_BY_TCG) {
        return false;
    }
    word = frame_lock(frame);
    ok = !(word & F_PINS) && !((word ^ before) >> F_GEN_SHIFT);
    if (ok) {
        word &= ~F_CODE;
    }
    frame_unlock(frame, word);
    return ok;
}

/* After the monitor has written to guest memory */
static void frame_written(uint64_t gpa, uint32_t size)
{
    smp_mb();
    if (READ_ONCE(frames[gpa >> 12]) & F_CODE) {
        cpu->s.call[0] = gpa;
        cpu->s.call[1] = size;
        monitor_call(CALL_WRITTEN);
    }
}

/* ---- Leaf tables ---- */

static void rmap_add(uint32_t index, uint64_t *word)
{
    uint32_t head = *word & F_HEAD;

    rmap_next[index] = head;
    if (head) {
        rmap_prev[head - 1] = index + 1;
    }
    *word = (*word & ~F_HEAD) | (index + 1);
}

static void rmap_remove(uint32_t index, uint64_t *word)
{
    uint32_t next = rmap_next[index], prev;

    if ((*word & F_HEAD) == index + 1) {
        *word = (*word & ~F_HEAD) | next;
        return;
    }
    prev = rmap_prev[index];
    if (!prev || rmap_next[prev - 1] != index + 1) {
        bug(__LINE__);
    }
    rmap_next[prev - 1] = next;
    if (next) {
        rmap_prev[next - 1] = prev;
    }
}

/* The caller invalidates the TLB. */
static void entry_remove(uint32_t index)
{
    uint64_t *p = leaf_entry(index), e = __atomic_load_n(p, __ATOMIC_ACQUIRE);

    if (e & A_LISTED) {
        uint32_t frame = (e & A_ADDR) >> 12;
        uint64_t word = frame_lock(frame);

        /* frame_pin() can have been faster. */
        if (READ_ONCE(*p) & A_LISTED) {
            rmap_remove(index, &word);
        }
        WRITE_ONCE(*p, 0);
        frame_unlock(frame, word);
    } else {
        WRITE_ONCE(*p, 0);
    }
    leaf_meta[index / 512].valid[index % 512 / 64] &= ~(1ULL << index % 64);
}

/* False if there is code in the way of a writable entry. */
static bool entry_set(uint32_t index, uint64_t gpa, bool write)
{
    LeafMeta *leaf = &leaf_meta[index / 512];
    uint64_t *p = leaf_entry(index), old = READ_ONCE(*p);
    uint64_t e = (gpa & A_ADDR) | A_LEAF;
    uint32_t frame = gpa >> 12;
    uint64_t word;

    if (old) {
        if ((old & A_ADDR) == (gpa & A_ADDR) &&
            (!write || leaf_entry_writable(old))) {
            return true;
        }
        entry_remove(index);
        dsb_ishst();
        tlbi_page(leaf->va + (uint64_t)(index % 512) * HVDBT_PAGE);
        dsb_ish();
    }
    if (write) {
        word = frame_lock(frame);
        if (word & F_CODE) {
            frame_unlock(frame, word);
            return false;
        }
        rmap_add(index, &word);
        WRITE_ONCE(*p, e | A_LISTED);
        leaf->writable = true;
        frame_unlock(frame, word);
    } else {
        WRITE_ONCE(*p, e | A_RO);
    }
    leaf->valid[index % 512 / 64] |= 1ULL << index % 64;
    return true;
}

/* Lists of tables.  The first half of the area is for the linker. */
#define table_link  ((uint32_t *)PRIV(OFF_DATA + MB(1)))
/* Lists of leaf tables with the same hash.  Each vCPU has a part of this. */
#define leaf_hash   ((uint32_t *)PRIV(OFF_DATA + MB(1) + MB(1) / 2))
_Static_assert(TABLE_PAGES * 4 <= MB(1) / 2 && LEAF_PAGES * 4 <= MB(1) / 2,
               "lists");

static uint32_t *leaf_bucket(uint64_t key, uint64_t va)
{
    uint64_t h = (key ^ va >> 9) * 0x9e3779b97f4a7c15ULL;

    return &leaf_hash[cpu->leaf_first + (h >> (64 - cpu->leaf_hash_bits))];
}

static uint64_t reserved_bits(int level, uint64_t e)
{
    uint64_t bits = X_ADDR & ~config->phys_mask;

    if (!(cpu->s.efer & EFER_NXE)) {
        bits |= X_NX;
    }
    if (level == 3) {
        bits |= X_PS;
    } else if (level && (e & X_PS)) {
        bits |= ((1ULL << (12 + 9 * level)) - 1) & ~0x1fffULL;
    }
    return bits;
}

/* Whether a shadow entry allows no more than the guest's does now */
static bool entry_matches(uint64_t e, uint64_t x, uint64_t key)
{
    if ((x & (X_P | X_A)) != (X_P | X_A) ||
        (x & reserved_bits(0, x)) || (x & X_ADDR) != (e & A_ADDR)) {
        return false;
    }
    if ((key & KEY_USER) && !(x & X_U)) {
        return false;
    }
    if (leaf_entry_writable(e) &&
        (!(x & X_D) || (!(x & X_W) && (key & (KEY_USER | KEY_WP))))) {
        return false;
    }
    return !(key & KEY_GLOBAL) || ((x & X_G) && (cpu->s.cr4 & CR4_PGE));
}

/* Removes what is not true any more. */
static void leaf_check(uint32_t n)
{
    LeafMeta *leaf = &leaf_meta[n];
    bool removed = false;

    leaf->checked = ++cpu->epoch;
    leaf->used = true;
    /*
     * For a large page all is in the key, but if it is not global the shared
     * tree may only have it until the next change of the address space.
     */
    bool large = leaf->key & KEY_LARGE;
    const uint64_t *guest = RAM(leaf->key & X_ADDR);

    if (large && (!(leaf->key & KEY_GLOBAL) || (leaf->key & KEY_ALL_GLOBAL))) {
        return;
    }

    for (int w = 0; w < 8; w++) {
        for (uint64_t bits = leaf->valid[w]; bits; bits &= bits - 1) {
            int slot = w * 64 + __builtin_ctzll(bits);
            uint32_t index = n * 512 + slot;

            if (large || !entry_matches(READ_ONCE(*leaf_entry(index)),
                                        READ_ONCE(guest[slot]), leaf->key)) {
                entry_remove(index);
                removed = true;
                dsb_ishst();
                tlbi_page(leaf->va + (uint64_t)slot * HVDBT_PAGE);
            }
        }
    }
    if (removed) {
        dsb_ish();
    }
}

/* ---- Trees ---- */

static uint64_t *root_of(const Space *space, bool high)
{
    if (high && space->shares_kernel) {
        return PRIV(cpu->kernel_root);
    }
    return (uint64_t *)PRIV(OFF_ROOTS) + (space->root * 2 + high) * 512;
}

static void root_clear(uint64_t *root, bool high)
{
    /* Entries 256 and up of the low one are the monitor's. */
    memset(root + (high ? 256 : 0), 0, 256 * 8);
}

/* 0 if there is none */
static uint32_t table_alloc(TableList *owner)
{
    uint32_t n = cpu->table_free;

    if (n) {
        cpu->table_free = table_link[n - 1];
    } else if (cpu->table_next < cpu->table_count) {
        n = cpu->table_first + cpu->table_next++ + 1;
    } else {
        return 0;
    }
    clear_page(PRIV(OFF_TABLE_POOL + (uint64_t)(n - 1) * HVDBT_PAGE));
    table_link[n - 1] = owner->first;
    if (!owner->first) {
        owner->last = n;
    }
    owner->first = n;
    return n;
}

static void tables_free(TableList *owner)
{
    if (owner->first) {
        table_link[owner->last - 1] = cpu->table_free;
        cpu->table_free = owner->first;
        owner->first = 0;
    }
}

/* The caller makes sure that the old ASID is not used again. */
static void space_flush(Space *space)
{
    space->flushed = ++cpu->epoch;
    space->asid = 0;
    space->stale = false;
    space->has_1gb = false;
    space->linked_count = 0;
    if (space->tables.first) {
        root_clear(root_of(space, false), false);
        if (!space->shares_kernel) {
            root_clear(root_of(space, true), true);
        }
        tables_free(&space->tables);
    }
}

/* Also all that is in the tree for global pages */
static void kernel_tree_flush(void)
{
    cpu->kernel_flushed = ++cpu->epoch;
    cpu->kernel_has_1gb = false;
    cpu->local_count = 0;
    for (int i = 0; i < SPACE_PAIRS; i++) {
        cpu->pairs[i].kernel.asid = 0;
    }
    root_clear(PRIV(cpu->kernel_root), true);
    tables_free(&cpu->kernel_tables);
}

static void leaf_hash_clear(void)
{
    cpu->leaf_next = cpu->leaf_hand = 0;
    memset(&leaf_hash[cpu->leaf_first], 0,
           sizeof(uint32_t) << cpu->leaf_hash_bits);
}

/* Drops all shadow tables of this vCPU, so that their memory can be reused. */
static void tables_reset(void)
{
    for (int i = 0; i < SPACE_PAIRS; i++) {
        space_flush(&cpu->pairs[i].user);
        space_flush(&cpu->pairs[i].kernel);
    }
    kernel_tree_flush();
    leaf_hash_clear();
    /* The current roots are empty, so nothing comes back. */
    tlbi_all();
}

/* Makes an empty one.  The table is in no tree. */
static LeafMeta *leaf_init(uint32_t n)
{
    LeafMeta *leaf = &leaf_meta[n];

    for (int w = 0; leaf->writable && w < 8; w++) {
        for (uint64_t bits = leaf->valid[w]; bits; bits &= bits - 1) {
            entry_remove(n * 512 + w * 64 + __builtin_ctzll(bits));
        }
    }
    memset(leaf, 0, sizeof(*leaf));
    clear_page(leaf_entry(n * 512));
    return leaf;
}

static bool cr3_has_pair(uint64_t cr3)
{
    for (int i = 0; i < SPACE_PAIRS; i++) {
        if (cpu->pairs[i].cr3 == cr3) {
            return true;
        }
    }
    return false;
}

/*
 * With PCIDs a page table of the guest can get from one address space into
 * another without a flush for either: the entries of the first one are not
 * valid in the second.  So they do not share a leaf table.  0: all can, as the
 * content follows from the key, or they are flushed before each use.
 */
static uint64_t leaf_owner(uint64_t key)
{
    if ((key & (KEY_LARGE | KEY_GLOBAL)) || !(cpu->s.cr4 & CR4_PCIDE)) {
        return 0;
    }
    return cpu->pair->cr3;
}

static uint32_t leaf_number(uint64_t table_entry)
{
    return ((uint64_t)from_ipa(table_entry & A_ADDR) -
            (PRIV_VA + OFF_LEAF_POOL)) / HVDBT_PAGE;
}

/* Where a tree can have the leaf table for @va, or NULL */
static uint64_t *leaf_slot(uint64_t *root, uint64_t va)
{
    uint64_t *table = root, e;

    for (int shift = 39; shift > 21; shift -= 9) {
        e = READ_ONCE(table[va >> shift & 511]);
        if (!(e & A_VALID)) {
            return NULL;
        }
        table = from_ipa(e & A_ADDR);
    }
    return &table[va >> 21 & 511];
}

static bool tree_has_leaf(uint64_t *root, uint32_t n)
{
    const uint64_t *slot = leaf_slot(root, leaf_meta[n].va);

    return slot && (*slot & A_VALID) && leaf_number(*slot) == n;
}

/* A leaf table is only ever at one place of a tree: that for its address. */
static bool leaf_is_linked(uint32_t n)
{
    LeafMeta *leaf = &leaf_meta[n];
    bool high = leaf->va >> 63;

    if (leaf->key & KEY_GLOBAL) {
        return tree_has_leaf(PRIV(cpu->kernel_root), n);
    }
    while (leaf->pairs) {
        const SpacePair *p = &cpu->pairs[__builtin_ctz(leaf->pairs)];

        if (tree_has_leaf(root_of(leaf->key & KEY_USER ? &p->user : &p->kernel,
                                  high), n)) {
            return true;
        }
        leaf->pairs &= leaf->pairs - 1;
    }
    return false;
}

static void leaf_unhash(uint32_t n)
{
    uint32_t *p = leaf_bucket(leaf_meta[n].key, leaf_meta[n].va);

    while (*p != n + 1) {
        p = &leaf_meta[*p - 1].hash_next;
    }
    *p = leaf_meta[n].hash_next;
}

/* How many tables leaf_alloc() looks at */
#define LEAF_LOOKS      32

/*
 * Memory for a leaf table.  Those of a process that has ended are in no tree,
 * but nobody says that they are not needed any more.  So when there are
 * leaf_enough of them this goes round, and takes one that is in no tree and was
 * not used since the last time.  If the guest really uses more there can be
 * leaf_count, and after that all of them are dropped.
 *
 * What the TLB has of the table is under ASIDs that were given up when it was
 * taken out of its trees.
 */
static int64_t leaf_alloc(void)
{
    for (int i = 0; cpu->leaf_next >= cpu->leaf_enough && i < LEAF_LOOKS; i++) {
        uint32_t n = cpu->leaf_first + cpu->leaf_hand;
        LeafMeta *leaf = &leaf_meta[n];

        cpu->leaf_hand = (cpu->leaf_hand + 1) % cpu->leaf_next;
        if (leaf->used) {
            leaf->used = false;
        } else if (!leaf_is_linked(n)) {
            leaf_unhash(n);
            return n;
        }
    }
    if (cpu->leaf_next == cpu->leaf_count) {
        return -1;
    }
    return cpu->leaf_first + cpu->leaf_next++;
}

/* Finds or makes the leaf table of @va.  -1 if there is no memory. */
static int64_t leaf_get(uint64_t key, uint64_t va, uint64_t flushed)
{
    uint32_t *bucket = leaf_bucket(key, va), n;
    uint64_t cr3 = leaf_owner(key);
    LeafMeta *leaf;
    int64_t new;

    for (n = *bucket; n; n = leaf->hash_next) {
        leaf = &leaf_meta[n - 1];
        if (leaf->key == key && leaf->va == va) {
            if (leaf->cr3 != cr3) {
                if (cr3_has_pair(leaf->cr3)) {
                    continue;
                }
                /* Of an address space whose trees are gone */
                leaf->cr3 = cr3;
                leaf_check(n - 1);
            } else if (leaf->checked < flushed) {
                leaf_check(n - 1);
            }
            leaf->used = true;
            return n - 1;
        }
    }
    new = leaf_alloc();
    if (new < 0) {
        return -1;
    }
    n = new;
    leaf = leaf_init(n);
    leaf->used = true;
    leaf->key = key;
    leaf->va = va;
    leaf->cr3 = cr3;
    leaf->checked = ++cpu->epoch;
    /* leaf_alloc() can have changed the list. */
    leaf->hash_next = *bucket;
    *bucket = n + 1;
    return n;
}

/* What a leaf table is a copy of, and what it can be used for */
static uint64_t leaf_key(const Space *space, bool shared, const Walk *w)
{
    uint64_t key;

    if (w->level) {
        key = (w->gpa & ~0x1fffffULL) | KEY_LARGE | (w->write ? KEY_WRITE : 0) |
              (w->user ? 0 : KEY_SUPERVISOR);
        /* Entries depend on D and G of the large page. */
        key |= (w->level == 2 ? KEY_1GB : 0) |
               (w->dirty ? KEY_DIRTY : 0) |
               (shared && w->global ? KEY_ALL_GLOBAL : 0);
    } else {
        key = (w->entry_gpa & ~0xfffULL) | (w->upper_write ? KEY_WRITE : 0) |
              (w->upper_user ? 0 : KEY_SUPERVISOR);
    }
    return key | (space == &cpu->pair->user ? KEY_USER : 0) |
           (shared ? KEY_GLOBAL : 0) |
           /* WP decides what entries of supervisor pages allow. */
           (cpu->s.cr0 & CR0_WP ? KEY_WP : 0);
}

/*
 * Takes a leaf table out of a tree.  What the TLB has of it is under the old
 * ASIDs, which are given up.  The current space needs mmu_activate().  The
 * table does not see what is invalidated from now on, and is checked before it
 * is used again.
 */
static void leaf_unlink(Space *space, bool shared, uint64_t *slot)
{
    uint32_t n = leaf_number(*slot);

    WRITE_ONCE(*slot, 0);
    leaf_meta[n].checked = 0;
    if (shared) {
        for (int i = 0; i < SPACE_PAIRS; i++) {
            cpu->pairs[i].kernel.asid = 0;
        }
        return;
    }
    space->asid = 0;
    for (uint32_t i = 0; i < space->linked_count && i < SPACE_LEAVES; i++) {
        if (space->linked[i].leaf == n) {
            if (space->linked_count <= SPACE_LEAVES) {
                space->linked[i] = space->linked[--space->linked_count];
            }
            break;
        }
    }
}

/*
 * The index of the shadow entry for @va in the current space.  Adds the
 * tables on the way.  -1 if there is no memory.
 */
static int64_t shadow_entry(uint64_t va, const Walk *w)
{
    Space *space = cpu->space;
    bool high = va >> 63, shared = high && space->shares_kernel;
    uint64_t *table = root_of(space, high);
    TableList *owner = shared ? &cpu->kernel_tables : &space->tables;
    uint64_t flushed = shared ? cpu->kernel_flushed :
                       space->flushed > cpu->global_flushed ? space->flushed :
                       cpu->global_flushed;
    uint64_t region = va & ~0x1fffffULL, key, e;
    int64_t leaf;

    for (int shift = 39; shift > 21; shift -= 9) {
        uint64_t *slot = &table[va >> shift & 511];

        if (!(*slot & A_VALID)) {
            uint32_t n = table_alloc(owner);

            if (!n) {
                return -1;
            }
            /* The table is empty before a walker can see it. */
            dsb_ishst();
            WRITE_ONCE(*slot, to_ipa(PRIV(OFF_TABLE_POOL + (uint64_t)(n - 1) *
                                          HVDBT_PAGE)) | A_VALID | A_TABLE);
        }
        table = from_ipa(*slot & A_ADDR);
    }
    table += va >> 21 & 511;

    key = leaf_key(space, shared, w);
    e = READ_ONCE(*table);
    if (e & A_VALID) {
        uint32_t n = leaf_number(e);

        if (leaf_meta[n].key == key && leaf_meta[n].va == region) {
            return n * 512 + (va >> 12 & 511);
        }
        /* The guest has another page table here now. */
        leaf_unlink(space, shared, table);
    }
    leaf = leaf_get(key, region, flushed);
    if (leaf < 0) {
        return -1;
    }
    dsb_ishst();
    WRITE_ONCE(*table, to_ipa(leaf_entry(leaf * 512)) | A_VALID | A_TABLE);
    if (!shared) {
        leaf_meta[leaf].pairs |= 1u << (cpu->pair - cpu->pairs);
        if (space->linked_count < SPACE_LEAVES) {
            space->linked[space->linked_count] = (LinkedLeaf) { region, leaf };
        }
        space->linked_count++;
    }
    if (key & KEY_1GB) {
        *(shared ? &cpu->kernel_has_1gb : &space->has_1gb) = true;
    }
    return leaf * 512 + (va >> 12 & 511);
}

/* ---- Page tables of the guest ---- */

/*
 * Walks the tables of the guest for an access with the rights and the
 * purpose in @access (PF_W, PF_U, PF_I).  @set_accessed: it takes place.
 */
Walk mmu_walk(uint64_t va, uint32_t access, bool set_accessed)
{
    Walk w;
    uint64_t table, e, *p;

again:
    w = (Walk) { .user = true, .write = true, .exec = true,
                 .upper_user = true, .upper_write = true,
                 .error = access & (PF_W | PF_U) };
    if ((access & PF_I) && (cpu->s.efer & EFER_NXE || cpu->s.cr4 & CR4_SMEP)) {
        w.error |= PF_I;
    }
    table = cpu->s.cr3 & X_ADDR;
    for (int level = 3;; level--) {
        uint64_t at = table + (va >> (12 + 9 * level) & 511) * 8;

        if (!frame_is_ram(at)) {
            /* TCG knows what a device or nothing returns. */
            fall_back(cpu->at_boundary ? cpu->rip : rip_here(), at);
        }
        p = RAM(at);
        e = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if (!(e & X_P)) {
            return w;
        }
        if (e & reserved_bits(level, e)) {
            w.error |= PF_P | PF_RSVD;
            return w;
        }
        w.user &= !!(e & X_U);
        w.write &= !!(e & X_W);
        w.exec &= !(e & X_NX);
        if (!level || (e & X_PS)) {
            uint64_t want = X_A | (access & PF_W ? X_D : 0);
            uint64_t mask = (1ULL << (12 + 9 * level)) - 1;

            w.error |= PF_P;
            if (((access & PF_U) && !w.user) ||
                ((access & PF_W) && !w.write &&
                 ((access & PF_U) || (cpu->s.cr0 & CR0_WP))) ||
                ((access & PF_I) &&
                 (!w.exec || (!(access & PF_U) && w.user &&
                              (cpu->s.cr4 & CR4_SMEP))))) {
                return w;
            }
            if (set_accessed && (e & want) != want) {
                if (!frame_is_writable(at)) {
                    fall_back(cpu->at_boundary ? cpu->rip : rip_here(), at);
                }
                if (!__atomic_compare_exchange_n(p, &e, e | want, false,
                                                 __ATOMIC_ACQ_REL,
                                                 __ATOMIC_RELAXED)) {
                    goto again;
                }
                e |= want;
                frame_written(at, 8);
            }
            w.ok = true;
            w.level = level;
            w.entry = e;
            w.entry_gpa = at;
            w.dirty = e & X_D;
            w.global = (e & X_G) && (cpu->s.cr4 & CR4_PGE);
            w.gpa = (e & X_ADDR & config->phys_mask & ~mask) | (va & mask);
            return w;
        }
        w.upper_user = w.user;
        w.upper_write = w.write;
        if (set_accessed && !(e & X_A)) {
            if (!frame_is_writable(at)) {
                fall_back(cpu->at_boundary ? cpu->rip : rip_here(), at);
            }
            if (!__atomic_compare_exchange_n(p, &e, e | X_A, false,
                                             __ATOMIC_ACQ_REL,
                                             __ATOMIC_RELAXED)) {
                goto again;
            }
            frame_written(at, 8);
        }
        table = e & X_ADDR & config->phys_mask;
    }
}

/*
 * The upper levels of the tables only, without a change to them.  @w is for a
 * large page as from mmu_walk(), and if there is none has the gpa of the last
 * table in entry_gpa.  False if there is no table, or A is not set.
 */
bool mmu_walk_upper(uint64_t va, Walk *w)
{
    uint64_t table = cpu->s.cr3 & X_ADDR;

    *w = (Walk) { .user = true, .write = true, .exec = true };
    for (int level = 3; level; level--) {
        uint64_t at = table + (va >> (12 + 9 * level) & 511) * 8, e;

        if (!frame_is_ram(at)) {
            return false;
        }
        e = READ_ONCE(*(uint64_t *)RAM(at));
        if ((e & (X_P | X_A)) != (X_P | X_A) || (e & reserved_bits(level, e))) {
            return false;
        }
        w->user &= !!(e & X_U);
        w->write &= !!(e & X_W);
        w->exec &= !(e & X_NX);
        table = e & X_ADDR & config->phys_mask;
        if (e & X_PS) {
            uint64_t mask = (1ULL << (12 + 9 * level)) - 1;

            w->level = level;
            w->dirty = e & X_D;
            w->global = (e & X_G) && (cpu->s.cr4 & CR4_PGE);
            w->gpa = (table & ~mask) | (va & mask);
            return true;
        }
    }
    w->upper_user = w->user;
    w->upper_write = w->write;
    w->entry_gpa = table;
    return frame_is_ram(table);
}

static bool guest_access(uint64_t va, void *buf, uint32_t n, uint32_t access)
{
    uint64_t gpa[2];
    uint32_t first = HVDBT_PAGE - (va & 0xfff), pages = 1;

    first = first < n ? first : n;
    if (first < n) {
        pages = 2;
    }
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t at = i ? (va | 0xfff) + 1 : va;
        Walk w;

        if (!canonical(at)) {
            return false;
        }
        w = mmu_walk(at, access, true);
        if (!w.ok) {
            return false;
        }
        if (!frame_is_ram(w.gpa) ||
            ((access & PF_W) && !frame_is_writable(w.gpa))) {
            fall_back(cpu->at_boundary ? cpu->rip : rip_here(), w.gpa);
        }
        gpa[i] = w.gpa;
    }
    for (uint32_t i = 0; i < pages; i++) {
        uint32_t done = i ? first : 0, count = i ? n - first : first;

        if (access & PF_W) {
            memcpy(RAM(gpa[i]), (char *)buf + done, count);
            frame_written(gpa[i], count);
        } else {
            memcpy((char *)buf + done, RAM(gpa[i]), count);
        }
    }
    return true;
}

/* At most a page.  @access: PF_U, or 0 for the supervisor */
bool guest_read(uint64_t va, void *to, uint32_t n, uint32_t access)
{
    return guest_access(va, to, n, access);
}

/* Writes nothing if one of the pages is not accessible. */
bool guest_write(uint64_t va, const void *from, uint32_t n, uint32_t access)
{
    return guest_access(va, (void *)from, n, access | PF_W);
}

/* ---- Faults of EL0 ---- */

/* Loads and stores of a general register, which is what drivers use */
static bool mmio_emulate(uint64_t gpa, uint64_t va)
{
    uint32_t insn = *(const uint32_t *)cpu->s.elr;
    uint32_t size = insn >> 30, opc = insn >> 22 & 3, rt = insn & 31;
    uint32_t bits = 8 << size;
    bool imm = (insn & 0x3f000000) == 0x39000000;
    bool reg = (insn & 0x3f200c00) == 0x38200800;
    bool unscaled = (insn & 0x3f200c00) == 0x38000000;
    uint64_t v;

    if (!(imm || reg || unscaled) || (opc == 3 && size >= 2) ||
        (opc == 2 && size == 3) || (va & ((1u << size) - 1))) {
        return false;
    }
    if (opc && rt == 31) {
        /* CLFLUSH, and what else only looks for a fault */
        cpu->s.elr += 4;
        return true;
    }
    cpu->s.call[0] = gpa;
    cpu->s.call[1] = 1 << size;
    cpu->s.call[2] = opc == 0;
    v = rt == 31 ? 0 : cpu->s.x[rt];
    cpu->s.call[3] = bits == 64 ? v : v & ((1ULL << bits) - 1);
    monitor_call(CALL_MMIO);
    cpu->kernel->irq_below_tpr = true;  /* It may have been the APIC. */
    if (opc) {
        v = cpu->s.call[0];
        if (opc >= 2) {
            v = (int64_t)(v << (64 - bits)) >> (64 - bits);
            v = opc == 3 ? (uint32_t)v : v;
        } else if (bits < 64) {
            v &= (1ULL << bits) - 1;
        }
        cpu->s.x[rt] = v;
    }
    cpu->s.elr += 4;
    return true;
}

/* Entries next to one that was needed, if they need no change to the guest */
static void prefill(uint64_t va, const Walk *w, uint32_t index)
{
    const uint64_t *guest = RAM(w->entry_gpa & ~0xfffULL);
    bool user = cpu->space == &cpu->pair->user;
    bool shared = (va >> 63) && cpu->space->shares_kernel;
    uint32_t first = index & ~7u;

    if (shared && !w->global) {
        return;
    }
    for (uint32_t i = first; i < first + 8; i++) {
        uint64_t gpa, x;
        bool write;

        if (i == index || READ_ONCE(*leaf_entry(i))) {
            continue;
        }
        if (w->level) {
            gpa = (w->gpa & ~0x7fffULL) + (i - first) * HVDBT_PAGE;
            write = w->dirty && w->write;
        } else {
            x = READ_ONCE(guest[i % 512]);
            if ((x & (X_P | X_A)) != (X_P | X_A) ||
                (x & reserved_bits(0, x)) || (user && !(x & X_U)) ||
                (shared && !(x & X_G))) {
                continue;
            }
            gpa = x & X_ADDR & config->phys_mask;
            write = w->upper_write && (x & X_W) && (x & X_D);
            cpu->global_private |= (x & X_G) && !shared;
        }
        if (!frame_is_mapped(gpa)) {
            continue;
        }
        write = write && frame_is_writable(gpa);
        if (!entry_set(i, gpa, write)) {
            entry_set(i, gpa, false);
        }
    }
}

/* 16 times in 10 s: the kernel really has many of these pages. */
#define LOCAL_OVERFLOWS     16
#define LOCAL_OVERFLOW_TIME (10 * 24000000ULL)

/* A page of the kernel's half which other address spaces may not have */
static void local_page_add(uint64_t va)
{
    for (uint32_t i = 0; i < cpu->local_count; i++) {
        if (cpu->local_page[i] == va) {
            return;
        }
    }
    if (cpu->local_count == LOCAL_PAGES) {
        uint64_t now = READ_SYSREG(cntvct_el0);

        if (now - cpu->local_overflow_time > LOCAL_OVERFLOW_TIME) {
            cpu->local_overflow_time = now;
            cpu->local_overflows = 0;
        }
        cpu->local_overflows++;
        kernel_tree_flush();
        mmu_activate();
    }
    cpu->local_page[cpu->local_count++] = va;
}

/* LDADD and others, SWP, CAS and CASP */
static bool insn_is_atomic(uint32_t insn)
{
    return (insn & 0x3f200c00) == 0x38200000 ||
           (insn & 0x3fa07c00) == 0x08a07c00 ||
           (insn & 0xbfa07c00) == 0x08207c00;
}

/* A data abort from EL0 */
void mmu_fault(void)
{
    uint64_t va = cpu->s.far;
    uint32_t insn = *(const uint32_t *)cpu->s.elr;
    /* For AArch64 an atomic access can be a read which faults, not for x86. */
    bool write = (cpu->s.esr & (1 << 6)) || insn_is_atomic(insn);
    uint32_t access = (write ? PF_W : 0) | (cpu->s.cpl == 3 ? PF_U : 0);
    const BlockEntry *block;
    int64_t index;
    bool can_write, shared;
    Walk w;

    switch (cpu->s.esr & 0x3f) {
    case 0x04 ... 0x0f:
        /* No translation, access flag or permission */
        break;
    case 0x21:
        /* An atomic access that is not aligned, over more than 16 bytes */
    case 0x35:
        /* Atomic, to a device */
        fall_back(rip_here(), va);
    default:
        bug(cpu->s.elr);
    }
    if (!canonical(va)) {
        /*
         * STP with pre-index, or LDP with post-index: the return stack is full,
         * or was empty before.
         */
        if (((insn & 0xffc003e0) == (0xa9800000 | R_RS << 5) &&
             va - (HVDBT_WINDOW + WINDOW_RSTACK - HVDBT_PAGE) < HVDBT_PAGE) ||
            ((insn & 0xffc003e0) == (0xa8c00000 | R_RS << 5) &&
             va - (HVDBT_WINDOW + WINDOW_RSTACK + HVDBT_PAGE) < HVDBT_PAGE)) {
            cpu->s.x[R_RS] = HVDBT_WINDOW + RSTACK_EMPTY;
            return;
        }
        if (!insn_leave_bulk()) {
            raise_error(insn_uses_stack(write) ? EXC_SS : EXC_GP, 0,
                        rip_here());
        }
        return;
    }
    if (cpu->s.compat && va >> 32) {
        /* It wraps around at 4 GB. */
        fall_back(rip_here(), va);
    }
    w = mmu_walk(va, access, true);
    if (!w.ok) {
        if (!insn_leave_bulk()) {
            raise_pf(va, w.error, rip_here());
        }
        return;
    }
    if (!frame_is_mapped(w.gpa) || (write && !frame_is_writable(w.gpa))) {
        if (!mmio_emulate(w.gpa, va)) {
            fall_back(rip_here(), w.gpa);
        }
        return;
    }

    shared = (va >> 63) && cpu->space->shares_kernel;
    cpu->global_private |= w.global && !shared;
    if (shared && !w.global) {
        local_page_add(va & ~0xfffULL);
    }

    index = shadow_entry(va, &w);
    if (index < 0) {
        mmu_drop_tables();
        return;
    }
    /* Writable at once if the next write would find D set anyway. */
    can_write = w.dirty && (w.write || (!(access & PF_U) &&
                                        !(cpu->s.cr0 & CR0_WP))) &&
                frame_is_writable(w.gpa);
    if (!entry_set(index, w.gpa, can_write)) {
        if (!write) {
            entry_set(index, w.gpa, false);
        } else {
            uint64_t pc = cpu->s.elr;

            block = block_here();
            if (block && (block->frame[0] == w.gpa >> 12 ||
                          block->frame[1] == w.gpa >> 12)) {
                uint64_t offset = va & 0xfff;

                /* With room for the longest access before it */
                if (block->frame[1] != NO_FRAME ||
                    (offset + 64 > block->depends_from &&
                     offset < block->depends_to)) {
                    /* It changes itself.  What follows is another block. */
                    fall_back(rip_here(), va);
                }
            }
            /*
             * TCG does the write if this can not be done, and also if it was
             * done just before: then another vCPU executes the code all the
             * time, and each would keep the other from getting on.
             */
            if ((cpu->code_write_pc == pc && cpu->code_write_va == va) ||
                !frame_drop_code(w.gpa >> 12)) {
                cpu->code_write_pc = 0;
                fall_back(rip_here(), va);
            }
            cpu->code_write_pc = pc;
            cpu->code_write_va = va;
            entry_set(index, w.gpa, true);
        }
    } else {
        prefill(va, &w, index);
    }
    if (!cpu->space->asid) {
        mmu_activate();
    }
}

/* ---- Spaces ---- */

CodeMap *space_map(const Space *space)
{
    /* All kernel spaces that share their upper half share one map. */
    uint64_t n = space->shares_kernel ? cpu->s.index * MAPS_PER_CPU :
                                        space->root;

    return PRIV(OFF_MAPS + n * MAP_SLOT + 0x30000);
}

/*
 * Memory of a map: three page tables, the return stack and the scratch page,
 * the lookup table at 64 KB and the CodeMap at 192 KB.
 */
uint64_t *map_memory(const CodeMap *map, uint64_t window_offset)
{
    uint64_t base = (uint64_t)map - 0x30000;

    switch (window_offset) {
    case WINDOW_RSTACK:
        return (uint64_t *)(base + 0x3000);
    case WINDOW_SCRATCH:
        return (uint64_t *)(base + 0x4000);
    case WINDOW_LOOKUP:
        return (uint64_t *)(base + 0x10000);
    default:
        return (uint64_t *)base;
    }
}

/* The page tables for HVDBT_WINDOW */
static void window_build(CodeMap *map, bool kernel)
{
    const uint64_t page = A_VALID | A_PAGE | A_EL0 | A_SH | A_AF | A_NG |
                          A_PXN | A_UXN;
    uint64_t *l1 = map_memory(map, 0), *l2 = l1 + 512, *l3 = l2 + 512;

    for (int i = 0; i < 3; i++) {
        clear_page(l1 + i * 512);
    }
    l1[HVDBT_WINDOW >> 30 & 511] = to_ipa(l2) | A_VALID | A_TABLE;
    l2[HVDBT_WINDOW >> 21 & 511] = to_ipa(l3) | A_VALID | A_TABLE;
    l3[WINDOW_CPU >> 12] = to_ipa(cpu->page) | page;
    l3[WINDOW_CLOCK >> 12] = to_ipa(cpu->clock) | page | A_RO;
    if (kernel) {
        l3[WINDOW_KERNEL >> 12] = to_ipa(cpu->kernel) | page;
    }
    l3[WINDOW_RSTACK >> 12] = to_ipa(map_memory(map, WINDOW_RSTACK)) | page;
    l3[WINDOW_SCRATCH >> 12] = to_ipa(map_memory(map, WINDOW_SCRATCH)) | page;
    for (int i = 0; i < LOOKUP_ENTRIES * 16 / HVDBT_PAGE; i++) {
        l3[(WINDOW_LOOKUP >> 12) + i] =
            (to_ipa(map_memory(map, WINDOW_LOOKUP)) + i * HVDBT_PAGE) | page |
            A_RO | A_CONT;
    }
    dsb_ishst();
    map->ready = true;
}

static uint32_t asid_new(void)
{
    if (cpu->asid_next == cpu->asid_count) {
        for (int i = 0; i < SPACE_PAIRS; i++) {
            cpu->pairs[i].user.asid = 0;
            cpu->pairs[i].kernel.asid = 0;
        }
        cpu->asid_next = 0;
        /*
         * The current roots are still those of the old number.  Leave them,
         * so that nothing comes in under it after the TLB is empty.
         */
        WRITE_SYSREG(ttbr1_el1, cpu->kernel_root + config->priv_ipa + 4096);
        isb();
        WRITE_SYSREG(ttbr0_el1, cpu->kernel_root + config->priv_ipa + 8192);
        isb();
        tlbi_all();
    }
    return cpu->asid_first + cpu->asid_next++;
}

static SpacePair *pair_get(uint64_t cr3)
{
    SpacePair *best = &cpu->pairs[0];

    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        if (p->cr3 == cr3) {
            return p;
        }
        if (p->used < best->used) {
            best = p;
        }
    }
    best->cr3 = cr3;
    space_flush(&best->user);
    space_flush(&best->kernel);
    map_clear(space_map(&best->user));
    if (!best->kernel.shares_kernel) {
        map_clear(space_map(&best->kernel));
    }
    return best;
}

/*
 * After a flush most of what a space has is still the same.  Compares it with
 * the tables of the guest.  If they lead to the same leaf tables these are
 * checked, and the space keeps its ASID and with it what is in the TLB.
 */
static void space_revalidate(Space *space)
{
    space->stale = false;
    for (uint32_t i = 0; i < space->linked_count; i++) {
        const LinkedLeaf *l = &space->linked[i];
        Walk w;

        if (!mmu_walk_upper(l->va, &w) ||
            leaf_key(space, false, &w) != leaf_meta[l->leaf].key) {
            space_flush(space);
            return;
        }
        if (leaf_meta[l->leaf].checked < space->flushed) {
            leaf_check(l->leaf);
        }
    }
}

/*
 * Makes the space for the current CR3 and CPL the one that EL0 runs in.
 *
 * TTBR0 has the ASID, for both halves.  While it has the one of a user space
 * TTBR1 must not have pages of a kernel, not even for a moment: the core may
 * walk at any time.  So TTBR1 is empty whenever TTBR0 changes.
 */
void mmu_activate(void)
{
    uint64_t empty = config->priv_ipa + cpu->kernel_root + 4096;
    SpacePair *pair = pair_get(cpu->s.cr3);
    Space *space = cpu->s.cpl == 3 ? &pair->user : &pair->kernel;
    CodeMap *map = space_map(space);
    uint64_t *window;
    bool changed = false;

    if (cpu->map != map) {
        if (cpu->map) {
            cpu->map->rstack = cpu->s.x[R_RS];
        }
        cpu->map = map;
        cpu->s.x[R_RS] = map->rstack;
    }
    pair->used = ++cpu->use_count;
    cpu->pair = pair;
    cpu->space = space;
    if (!map->ready) {
        window_build(map, space == &pair->kernel);
        map_clear(map);
    }
    map_mode_check(map);
    window = &root_of(space, false)[HVDBT_WINDOW >> 39];
    if (*window != (to_ipa(map_memory(map, 0)) | A_VALID | A_TABLE)) {
        *window = to_ipa(map_memory(map, 0)) | A_VALID | A_TABLE;
        changed = true;
    }
    if (space->stale) {
        space_revalidate(space);
    }
    if (map->check) {
        map_check(map);
    }
    if (!space->asid) {
        space->asid = asid_new();
        changed = true;
    }
    if (changed) {
        /*
         * Not always, as it waits for all earlier writes of the guest, too.
         * What only adds entries needs none: the next fault finds them.
         */
        dsb_ishst();
    }
    WRITE_SYSREG(ttbr1_el1, empty);
    isb();
    WRITE_SYSREG(ttbr0_el1, to_ipa(root_of(space, false)) |
                            (uint64_t)space->asid << 48);
    isb();
    WRITE_SYSREG(ttbr1_el1, to_ipa(root_of(space, true)));
    /* The return to EL0 synchronizes. */
}

/* With a lot of leaf tables only those that are used are checked again. */
static void space_flush_later(Space *space)
{
    if (space->asid && space->linked_count <= SPACE_LEAVES) {
        space->flushed = ++cpu->epoch;
        space->stale = true;
    } else {
        space_flush(space);
    }
}

static void pair_flush(SpacePair *pair)
{
    space_flush_later(&pair->user);
    space_flush_later(&pair->kernel);
    map_need_check(space_map(&pair->user), CHECK_LOCAL);
    if (!pair->kernel.shares_kernel) {
        map_need_check(space_map(&pair->kernel), CHECK_LOCAL);
    }
}

/* Whether an entry for a page that is not global is right for this CR3 */
static bool local_page_valid(uint64_t va, uint32_t index)
{
    uint64_t key = leaf_meta[index / 512].key;
    Walk w;

    return !(key & KEY_LARGE) && mmu_walk_upper(va, &w) &&
           leaf_key(&cpu->pairs[0].kernel, true, &w) == key &&
           entry_matches(READ_ONCE(*leaf_entry(index)),
                         READ_ONCE(((uint64_t *)RAM(w.entry_gpa))[index % 512]),
                         key & ~KEY_GLOBAL);
}

/*
 * After a change of CR3, or a flush: pages of the kernel's half that are not
 * global.  If there are only a few most of them are the same as before, and it
 * takes less time to look than to have them fault again.
 */
static void local_pages_flush(void)
{
    uint32_t count = cpu->local_count, kept = 0;
    bool any = false;

    for (uint32_t i = 0; i < count; i++) {
        uint64_t va = cpu->local_page[i];
        uint64_t *slot = leaf_slot(PRIV(cpu->kernel_root), va);
        uint32_t index;

        if (!slot || !(*slot & A_VALID)) {
            continue;
        }
        index = leaf_number(*slot) * 512 + (va >> 12 & 511);
        if (!READ_ONCE(*leaf_entry(index))) {
            continue;
        }
        if (count <= LOCAL_PAGES_KEPT && local_page_valid(va, index)) {
            cpu->local_page[kept++] = va;
            continue;
        }
        entry_remove(index);
        dsb_ishst();
        tlbi_page(va);
        any = true;
    }
    if (count) {
        /* Tables which are not linked now can have some, too. */
        cpu->kernel_flushed = ++cpu->epoch;
        cpu->local_count = kept;
    }
    if (any) {
        dsb_ish();
    }
}

static void maps_check_shared(void)
{
    if (cpu->share_kernel) {
        map_need_check(space_map(&cpu->pairs[0].kernel), CHECK_LOCAL);
    }
}

void mmu_write_cr3(uint64_t v)
{
    bool keep = (cpu->s.cr4 & CR4_PCIDE) && (v & CR3_NOFLUSH);
    uint64_t cr3 = v & ~CR3_NOFLUSH;

    bool same = cr3 == cpu->s.cr3;

    cpu->s.cr3 = cr3;
    if (!keep && (cpu->s.cr4 & CR4_PCIDE)) {
        mmu_flush_pcid(cr3 & 0xfff);
    } else if (!keep || !same) {
        local_pages_flush();
        maps_check_shared();
        if (!keep) {
            /* Others are flushed when they get into CR3 again. */
            pair_flush(pair_get(cr3));
        }
    }
    if (cpu->share_kernel && cpu->local_overflows >= LOCAL_OVERFLOWS) {
        /*
         * Not a kernel to share anything: page table isolation.  It gets
         * other lookup tables, so this has to wait for the boundary of an
         * instruction, and it only matters when CR3 changes.
         */
        cpu->share_kernel = false;
        mmu_flush_all();
    }
    mmu_activate();
}

/*
 * All pages of all address spaces.  mmu_activate() has to follow, and as that
 * can empty the current lookup table EL0 has to go on through code_goto(): see
 * map_clear().
 */
void mmu_flush_all(void)
{
    kernel_tree_flush();
    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        space_flush(&p->user);
        space_flush(&p->kernel);
        if (p->kernel.shares_kernel != cpu->share_kernel) {
            p->kernel.shares_kernel = cpu->share_kernel;
            map_clear(space_map(&p->kernel));
        }
        map_need_check(space_map(&p->user), CHECK_ALL);
        map_need_check(space_map(&p->kernel), CHECK_ALL);
    }
    if (!cpu->space || cpu->map != space_map(cpu->space)) {
        cpu->map = NULL;
    }
}

static uint32_t pcid_of(uint64_t cr3)
{
    return cpu->s.cr4 & CR4_PCIDE ? cr3 & 0xfff : 0;
}

/* All but global pages, of one or of all address spaces */
void mmu_flush_pcid(uint32_t pcid)
{
    local_pages_flush();
    maps_check_shared();
    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        if (p->cr3 != ~0ULL && pcid_of(p->cr3) == pcid) {
            pair_flush(p);
        }
    }
}

void mmu_flush_nonglobal(void)
{
    local_pages_flush();
    maps_check_shared();
    for (int i = 0; i < SPACE_PAIRS; i++) {
        pair_flush(&cpu->pairs[i]);
    }
}

/* True if the caller has to invalidate the TLB. */
static bool space_flush_page(Space *space, uint64_t va)
{
    bool shared = (va >> 63) && space->shares_kernel;
    uint64_t *slot = leaf_slot(root_of(space, va >> 63), va), *first;
    uint32_t index;

    if (!slot) {
        return false;
    }
    if (shared ? cpu->kernel_has_1gb : space->has_1gb) {
        first = (uint64_t *)((uint64_t)slot & ~0xfffULL);
        for (int i = 0; i < 512; i++) {
            if ((first[i] & A_VALID) &&
                (leaf_meta[leaf_number(first[i])].key & KEY_1GB)) {
                leaf_unlink(space, shared, &first[i]);
            }
        }
    }
    if (!(*slot & A_VALID)) {
        return false;
    }
    if (leaf_meta[leaf_number(*slot)].key & KEY_LARGE) {
        /* All of the large page */
        leaf_unlink(space, shared, slot);
        return false;
    }
    index = leaf_number(*slot) * 512 + (va >> 12 & 511);
    if (!READ_ONCE(*leaf_entry(index))) {
        return false;
    }
    entry_remove(index);
    return true;
}

static bool pair_flush_page(SpacePair *pair, uint64_t va)
{
    bool any = space_flush_page(&pair->user, va);

    any |= space_flush_page(&pair->kernel, va);
    map_flush_page(space_map(&pair->user), va);
    map_flush_page(space_map(&pair->kernel), va);
    return any;
}

/* INVLPG */
void mmu_flush_page(uint64_t va)
{
    bool any = false;

    if (!canonical(va)) {
        return;
    }
    /* What is not linked now has to be checked before it is again. */
    cpu->kernel_flushed = cpu->global_flushed = ++cpu->epoch;
    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        /*
         * If it may be a global page, others have it, too.  Without PCIDs those
         * are flushed before they are used again.
         */
        if (p == cpu->pair ||
            (p->cr3 != ~0ULL &&
             (cpu->global_private || ((cpu->s.cr4 & CR4_PCIDE) &&
              pcid_of(p->cr3) == pcid_of(cpu->s.cr3))))) {
            any |= pair_flush_page(p, va);
        }
    }
    if (any) {
        dsb_ishst();
        tlbi_page(va);
        dsb_ish();
    }
    if (!cpu->space->asid) {
        mmu_activate();
    }
}

/*
 * A page fault invalidates what there is for its address, as INVLPG does.  Only
 * the current address space has to do it, and leaf tables that are not linked
 * are checked anyway before they are, see leaf_unlink().
 */
void mmu_fault_flush(uint64_t va)
{
    if (canonical(va) && pair_flush_page(cpu->pair, va)) {
        dsb_ishst();
        tlbi_page(va);
        dsb_ish();
    }
    if (!cpu->space->asid) {
        mmu_activate();
    }
}

/* INVPCID for one address.  Other address spaces are rare: flush them. */
void mmu_flush_page_of(uint32_t pcid, uint64_t va)
{
    if (pcid_of(cpu->s.cr3) == pcid) {
        mmu_flush_page(va);
    } else {
        mmu_flush_pcid(pcid);
    }
}

/*
 * A root for TTBR0 without pages of the guest.  It may be the current one, so
 * the entries which the monitor runs with are never taken out.
 */
static void root_init(uint64_t *root)
{
    root_clear(root, false);
    root[HVDBT_WINDOW >> 39] = 0;
    root[PRIV_VA >> 39] = config->priv_entry;
    root[RAM_VA >> 39] = config->ram_entry;
}

/* The map of memory has changed.  That of the code can stay. */
void mmu_drop_tables(void)
{
    tables_reset();
    mmu_activate();
}

/*
 * Leaf tables for one vCPU: twice what it takes to map all memory once, and
 * some for programs which use theirs sparsely.  With the lists these are 6 to
 * 8 KB each.  There are no more than twice as many, and as many of the others.
 */
#define LEAF_ENOUGH(ram)    (2048 + 2 * ((ram) >> 21))

/* Forgets everything. */
void mmu_reset(void)
{
    uint32_t cpus = config->max_cpus, n = cpu->s.index;
    /* 8 bits on M1 to M3, 16 later.  Number 0 is for empty tables. */
    uint32_t asids = READ_SYSREG(id_aa64mmfr0_el1) >> 4 & 15 ? 0xffff : 0xff;
    uint64_t *root;

    if (cpu->leaf_count) {
        tables_reset();
    }
    cpu->asid_count = asids / cpus;
    cpu->asid_first = 1 + n * cpu->asid_count;
    cpu->asid_next = 0;
    cpu->leaf_first = n * (LEAF_PAGES / cpus);
    cpu->leaf_enough = LEAF_ENOUGH(config->ram_top);
    cpu->leaf_count = 2 * cpu->leaf_enough;
    if (cpu->leaf_count > LEAF_PAGES / cpus) {
        cpu->leaf_count = LEAF_PAGES / cpus;
        cpu->leaf_enough = cpu->leaf_count / 2;
    }
    cpu->table_first = n * (TABLE_PAGES / cpus);
    cpu->table_count = cpu->leaf_count < TABLE_PAGES / cpus ?
                       cpu->leaf_count : TABLE_PAGES / cpus;
    cpu->table_next = cpu->table_free = 0;
    cpu->leaf_hash_bits = 31 - __builtin_clz(cpu->leaf_count);
    leaf_hash_clear();
    /* From here on @checked is 0 for a leaf table that has to be checked. */
    cpu->kernel_flushed = ++cpu->epoch;
    cpu->share_kernel = true;
    cpu->local_count = cpu->local_overflows = 0;
    cpu->kernel_has_1gb = cpu->global_private = false;
    cpu->kernel_tables = (TableList) { 0, 0 };

    /* The shared root, an empty one, and one with just the monitor */
    cpu->kernel_root = (uint64_t)PRIV(OFF_CPUS + n * CPU_SLOT + KERNEL_ROOT) -
                       PRIV_VA;
    clear_page(PRIV(cpu->kernel_root));
    clear_page(PRIV(cpu->kernel_root + 4096));
    root_init(PRIV(cpu->kernel_root + 8192));

    for (int i = 0; i < SPACE_PAIRS; i++) {
        SpacePair *p = &cpu->pairs[i];

        memset(p, 0, sizeof(*p));
        p->cr3 = ~0ULL;
        p->user.root = n * MAPS_PER_CPU + 2 * i + 1;
        p->kernel.root = n * MAPS_PER_CPU + 2 * i;
        p->kernel.shares_kernel = true;
        for (int kernel = 0; kernel < 2; kernel++) {
            root = root_of(kernel ? &p->kernel : &p->user, false);
            root_init(root);
            clear_page(root + 512);
        }
        space_map(&p->user)->ready = false;
        p->kernel.shares_kernel = false;
        space_map(&p->kernel)->ready = false;
        p->kernel.shares_kernel = true;
    }
    cpu->map = NULL;
    tlbi_all();
}
