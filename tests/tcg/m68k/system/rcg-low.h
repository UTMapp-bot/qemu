/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What the assembler needs to know: where struct rcg_state has its fields. */

#ifndef RCG_LOW_H
#define RCG_LOW_H

#define RCG_SP      60
#define RCG_SR      64
#define RCG_PC      68
#define RCG_VECTOR  72
#define RCG_FAULT   76
#define RCG_SSW     80

#define RCG_VECTOR_TRACE    (9 * 4)

#endif
