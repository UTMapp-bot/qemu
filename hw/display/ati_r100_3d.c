/*
 * QEMU ATI Radeon R100 emulation: 3D engine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ati_r100.h"

void ati_3d_init(ATIVGAState *s)
{
}

void ati_3d_exit(ATIVGAState *s)
{
}

void ati_3d_reset(ATIVGAState *s)
{
}

void ati_3d_packet(ATIVGAState *s, uint8_t op, const uint32_t *d,
                   unsigned int n)
{
}

void ati_3d_reg_write(ATIVGAState *s, uint32_t addr, uint32_t data)
{
}

bool ati_3d_busy(ATIVGAState *s)
{
    return false;
}

bool ati_3d_idle(ATIVGAState *s)
{
    return true;
}

void ati_3d_sync(ATIVGAState *s)
{
    ati_r100_finish_flip(s);
}

void ati_3d_sync_range(ATIVGAState *s, uint32_t addr, uint64_t len, bool write)
{
}

void ati_3d_read_frames(ATIVGAState *s)
{
}

void ati_3d_land(ATIVGAState *s)
{
}

void ati_3d_wait_frames(ATIVGAState *s)
{
}

void ati_3d_before_display(ATIVGAState *s)
{
}

void ati_3d_after_display(ATIVGAState *s)
{
}

bool ati_3d_pending(ATIVGAState *s, uint64_t offset, uint64_t len)
{
    return false;
}

void ati_3d_forget_targets(ATIVGAState *s)
{
}

bool ati_3d_fill(ATIVGAState *s, uint32_t addr, unsigned int stride,
                 unsigned int bypp, unsigned int x, unsigned int y,
                 unsigned int w, unsigned int h, uint32_t pixel)
{
    return false;
}
