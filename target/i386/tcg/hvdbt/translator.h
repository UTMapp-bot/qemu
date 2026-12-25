/*
 * hvdbt: the translator, as others see it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * It is a function from bytes and a mode to code, and knows nothing of
 * the VM, not even the address of the x86 code: a block works wherever its
 * page is mapped.  It uses static memory: one thread at a time.
 */
#ifndef HVDBT_TRANSLATOR_H
#define HVDBT_TRANSLATOR_H

#include "abi.h"

#define TR_MAX_INSNS    64
/* More than any block needs */
#define TR_MAX_WORDS    0x4000
#define TR_MAX_ENTRIES  (4 * TR_MAX_INSNS)
#define TR_MAX_LINKS    (2 * TR_MAX_INSNS + 2)

typedef struct TrRequest {
    uint32_t offset;            /* in its page */
    uint32_t mode;              /* MODE_* */
    /* Guest memory of the page, and of the next one or NULL */
    const uint8_t *page[2];
    uint32_t *code;             /* where to write */
    uint64_t code_va;           /* where it will run */
    bool tzcnt_lzcnt;           /* the CPU of the guest has them */
    bool host_afp;              /* the host has FEAT_AFP */
} TrRequest;

/* An SVC_LINK that can become a branch to the block for @target */
typedef struct TrLink {
    uint32_t word;
    uint32_t target;            /* offset in the page */
} TrLink;

typedef struct TrResult {
    /* 0 if the first instruction goes on in a page that was not given */
    uint32_t words;
    uint32_t entry_count;
    uint32_t link_count;
    /* The code depends on these bytes, from the start of the page. */
    uint32_t depends_from, depends_to;
    InsnEntry entries[TR_MAX_ENTRIES];
    TrLink links[TR_MAX_LINKS];
} TrResult;

void tr_translate(const TrRequest *request, TrResult *result);

#endif
