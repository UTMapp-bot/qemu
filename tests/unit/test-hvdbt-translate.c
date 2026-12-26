/*
 * Test of the translator of hvdbt: what the rest relies on, for any bytes
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "../../target/i386/tcg/hvdbt/translator.h"

#define NOP         0xd503201f
#define GUARD       0xdeadbeef
#define ROUNDS      30000

static uint32_t code[TR_MAX_WORDS + 64], other_code[TR_MAX_WORDS];
static TrResult result, other_result;

/*
 * Bytes that are more often instructions than others are, and with zeros and
 * ones, which make immediates that AArch64 has, too
 */
static void fill(uint8_t *page)
{
    static const uint8_t frequent[] = {
        0x0f, 0x0f, 0x66, 0xf2, 0xf3, 0xf0, 0xc4, 0xc5, 0x48, 0x41, 0x4c, 0x64,
        0x67, 0x8b, 0x89, 0x83, 0x81, 0xf7, 0xff, 0xa4, 0xab, 0xd8, 0xdd, 0x38,
        0x3a, 0x75, 0xeb, 0xe8, 0xc3, 0x50, 0x5f, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0xff, 0xff,
    };

    for (int i = 0; i < HVDBT_PAGE; i++) {
        page[i] = g_test_rand_bit() ? g_test_rand_int_range(0, 256) :
                  frequent[g_test_rand_int_range(0, ARRAY_SIZE(frequent))];
    }
}

static void translate(TrRequest *request, uint32_t *to, TrResult *tr)
{
    request->code = to;
    tr_translate(request, tr);
}

static void check_block(const TrRequest *request)
{
    const TrResult *tr = &result;

    g_assert_cmpuint(tr->words, <=, TR_MAX_WORDS);
    g_assert_cmphex(code[tr->words], ==, GUARD);
    g_assert_cmphex(code[0], ==, NOP);

    g_assert_cmpuint(tr->entry_count, >, 0);
    g_assert_cmpuint(tr->entry_count, <=, TR_MAX_ENTRIES);
    g_assert_cmpuint(tr->entries[0].word, ==, 0);
    g_assert_cmpuint(tr->entries[0].offset, ==, 0);
    for (uint32_t i = 0; i < tr->entry_count; i++) {
        const InsnEntry *e = &tr->entries[i];

        g_assert_cmpuint(e->word, <, tr->words);
        g_assert_cmpuint(request->offset + e->offset, <, HVDBT_PAGE);
        if (i) {
            g_assert_cmpuint(e->word, >=, e[-1].word);
        }
        if (e->kind == INSN_BULK) {
            /* There is something to go on with. */
            g_assert_cmpuint(i + 1, <, tr->entry_count);
            g_assert_cmpuint(e[1].offset, ==, e->offset);
        }
    }

    g_assert_cmpuint(tr->link_count, <=, TR_MAX_LINKS);
    for (uint32_t i = 0; i < tr->link_count; i++) {
        g_assert_cmpuint(tr->links[i].word + 1, <, tr->words);
        g_assert_cmpuint(tr->links[i].target, <, HVDBT_PAGE);
        g_assert_cmphex(code[tr->links[i].word], ==, INSN_SVC(SVC_LINK));
    }
}

static void test_random(void)
{
    g_autofree uint8_t *first = g_malloc(HVDBT_PAGE);
    g_autofree uint8_t *second = g_malloc(HVDBT_PAGE);
    uint64_t va = PRIV_VA + OFF_CODE;

    for (int round = 0; round < ROUNDS; round++) {
        TrRequest request = {
            .offset = g_test_rand_bit() ? g_test_rand_int_range(0, HVDBT_PAGE) :
                      g_test_rand_int_range(HVDBT_PAGE - 32, HVDBT_PAGE),
            .mode = g_test_rand_int_range(0, 1 << MODE_BITS),
            .page = { first },
            .code_va = va,
            .tzcnt_lzcnt = g_test_rand_bit(),
            .host_afp = g_test_rand_bit(),
        };

        if (round % 16 == 0) {
            fill(first);
            fill(second);
        }
        memset(&result, 0xff, sizeof(result));
        for (int i = 0; i < ARRAY_SIZE(code); i++) {
            code[i] = GUARD;
        }
        translate(&request, code, &result);
        if (!result.words) {
            /* It is one instruction, which goes on in the next page. */
            g_assert_cmpuint(request.offset, >, HVDBT_PAGE - 15);
            request.page[1] = second;
            translate(&request, code, &result);
            g_assert_cmpuint(result.words, >, 0);
            g_assert_cmpuint(result.depends_to, >, HVDBT_PAGE);
        }
        check_block(&request);
        g_assert_cmpuint(result.depends_from, <=, request.offset);
        g_assert_cmpuint(result.depends_to, >, request.offset);

        /* The same bytes give the same code, whatever is around them. */
        for (int i = 0; i < HVDBT_PAGE; i++) {
            if (i < result.depends_from || i >= result.depends_to) {
                first[i] ^= 0x55;
            }
            if (HVDBT_PAGE + i >= result.depends_to) {
                second[i] ^= 0x55;
            }
        }
        translate(&request, other_code, &other_result);
        g_assert_cmpuint(other_result.words, ==, result.words);
        g_assert_cmpmem(other_code, other_result.words * 4,
                        code, result.words * 4);
    }
}

/* One instruction of 15 bytes is the longest that there is. */
static void test_long(void)
{
    uint8_t page[HVDBT_PAGE];
    TrRequest request = { .page = { page }, .code_va = PRIV_VA + OFF_CODE };

    /* mov $0, %ax with prefixes, and then ret */
    memset(page, 0x66, sizeof(page));
    memcpy(page + 11, "\xc7\xc0\x00\x00\xc3", 5);
    translate(&request, code, &result);
    g_assert_cmpuint(result.entry_count, ==, 2);
    g_assert_cmpuint(result.entries[1].offset, ==, 15);

    memset(page, 0x66, sizeof(page));
    memcpy(page + 12, "\xc7\xc0\x00\x00\xc3", 5);
    translate(&request, code, &result);
    g_assert_cmpuint(result.entry_count, ==, 1);
    g_assert_cmphex(code[1], ==, INSN_SVC(SVC_FALLBACK));
}

/* As translated code does it: the code, or 0 */
static uint64_t lookup(const LookupEntry *table, uint64_t rip)
{
    uint32_t index = hvdbt_lookup_index(rip);

    for (uint32_t i = 0; i < LOOKUP_WAYS; i++) {
        if (table[index ^ i].rip == rip) {
            return table[index ^ i].code;
        }
    }
    return 0;
}

/* Addresses that share a place do not push each other out. */
static void test_lookup(void)
{
    g_autofree LookupEntry *table = g_new0(LookupEntry, LOOKUP_ENTRIES);

    for (int kernel = 0; kernel < 2; kernel++) {
        uint64_t rip[LOOKUP_WAYS], base = kernel ? 0xfffff80000000000 : 0;
        uint64_t next = base + 0x1000;

        for (int i = 0; i < LOOKUP_WAYS; i++) {
            while (hvdbt_lookup_index(next) != 0x123) {
                next++;
            }
            rip[i] = next++;
            hvdbt_lookup_set(table, rip[i], 0x123, i + 1);
            for (int k = 0; k <= i; k++) {
                g_assert_cmpuint(lookup(table, rip[k]), ==, k + 1);
            }
        }
        /* An entry in its first place stays there if there is a choice. */
        while (hvdbt_lookup_index(next) != (0x123 ^ 1)) {
            next++;
        }
        hvdbt_lookup_set(table, next, 0x123 ^ 1, 99);
        hvdbt_lookup_set(table, rip[0], 0x123, 100);
        g_assert_cmphex(table[0x123].rip, ==, rip[0]);
        g_assert_cmphex(table[0x123 ^ 1].rip, ==, next);
        memset(table, 0, LOOKUP_ENTRIES * sizeof(*table));
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/hvdbt/lookup", test_lookup);
    g_test_add_func("/hvdbt/translate/random", test_random);
    g_test_add_func("/hvdbt/translate/long", test_long);
    return g_test_run();
}
