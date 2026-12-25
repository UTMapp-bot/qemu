/*
 * hvdbt: how blocks call the helper for x87 instructions
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HVDBT_X87_H
#define HVDBT_X87_H

/* Operations: the last three bits of the first byte << 8 | ModRM byte, or */
#define X87_FWAIT       0xffff
#define X87_COMMIT      0x10000     /* FNSTENV, or FNSAVE with X87_FULL */
#define X87_FULL        0x20000
#define X87_SEG_SHIFT   20          /* segment of the memory operand */

/* Image of FNSTENV and others in the scratch page, and its sizes */
#define X87_IMAGE       64
#define X87_ENV_SIZE    28
#define X87_FULL_SIZE   108

#endif
