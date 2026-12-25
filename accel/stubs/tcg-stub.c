/*
 * TCG stubs for builds without it
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "accel/tcg/handoff.h"

const TcgHandoffOps *tcg_handoff;
