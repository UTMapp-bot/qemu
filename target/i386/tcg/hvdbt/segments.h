/*
 * hvdbt: which segments 32-bit code can have in the engine
 *
 * Copyright (c) 2026 nfzerox
 *
 * SPDX-License-Identifier: MIT
 *
 * Translated code uses ES, CS, SS and DS as if they were flat, and FS and GS
 * by their base alone.  While a register has another segment TCG runs 32-bit
 * code.
 */
#ifndef HVDBT_SEGMENTS_H
#define HVDBT_SEGMENTS_H

#include <stdbool.h>
#include <stdint.h>

/*
 * The bits of a segment register in HvdbtCpu.seg_bad, set if it can not be
 * used: bit n for CPL 3, bit n + 8 for CPL 0.  Bit n + 16 is set if it is only
 * for a higher privilege level than 3, so that IRET has to take it away.
 * @flags is the high word of the descriptor.
 */
static inline uint32_t hvdbt_segment_bad(unsigned seg, uint16_t selector,
                                         uint32_t flags, uint64_t base,
                                         uint32_t limit)
{
    bool null = !(selector & ~3), ok;
    unsigned dpl = flags >> 13 & 3;

    if (null) {
        ok = seg >= 4;
    } else {
        /* Present, not a system segment, data, not for a higher level */
        ok = (flags & 0x9800) == 0x9000 && dpl >= (selector & 3);
        if (seg < 4) {
            /* Flat, and not expand down */
            ok = ok && !base && limit == UINT32_MAX && !(flags & 0x400);
        }
    }
    return (ok && (null || dpl == 3) ? 0 : 1u << seg) |
           (ok ? 0 : 0x100u << seg) |
           (null || dpl == 3 ? 0 : 0x10000u << seg);
}

/* @bad: HvdbtCpu.seg_bad */
static inline bool hvdbt_segments_bad(uint32_t bad, unsigned cpl)
{
    /* ES, DS, FS and GS.  SS and CS are looked at when they are loaded. */
    return (cpl ? bad : bad >> 8) & 0x39;
}

#endif
