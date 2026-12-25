/*
 * The guest code that a TB with CF_HANDOFF_GUARD was translated from
 *
 * Based on Virtual Intel Mac (https://github.com/nfzerox/VirtualIntelMacOnAppleSilicon)
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ACCEL_TCG_HANDOFF_CODE_H
#define ACCEL_TCG_HANDOFF_CODE_H

#include "exec/translation-block.h"

/*
 * Follows the TranslationBlock. The bytes are recorded as the translator
 * fetches them, since the engine can change the page in the meantime.
 */
typedef struct TcgHandoffCode {
    uint16_t size;              /* how many bytes there is room for */
    uint16_t length;            /* of the TB, once it is complete */
    bool consistent;            /* false: do not run this TB again */
    uint8_t data[];             /* the bytes, and a bitmap of those fetched */
} TcgHandoffCode;

#define TCG_HANDOFF_MAX_INSN 16
#define TCG_HANDOFF_MAX_CODE 4096

static inline unsigned tcg_handoff_code_size(unsigned max_insns)
{
    return MIN(max_insns * TCG_HANDOFF_MAX_INSN, TCG_HANDOFF_MAX_CODE);
}

static inline size_t tcg_handoff_alloc_size(unsigned max_insns)
{
    unsigned size = tcg_handoff_code_size(max_insns);

    return sizeof(TcgHandoffCode) + size + size / 8;
}

static inline TcgHandoffCode *tcg_handoff_code(const TranslationBlock *tb)
{
    return (TcgHandoffCode *)(tb + 1);
}

#endif
