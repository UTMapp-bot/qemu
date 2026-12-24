/*
 * 3dfx Voodoo Graphics (SST-1) and Voodoo2 emulation
 *
 * These are PCI cards that only do 3D.  The monitor cable runs from the VGA
 * card through the Voodoo, which either passes the VGA picture through or
 * shows its own.  Here the Voodoo borrows the console of the VGA card while
 * it drives the monitor.
 *
 * Register, texture and frame buffer writes go into a queue.  A thread takes
 * them out, keeps the state of the card and sets up triangles for the raster
 * threads (voodoo_raster.c).  Reads that depend on the result wait for these
 * threads.  All waits are bounded: if the guest has queued more work than can
 * be done in a reasonable time, the queue is dropped.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The behaviour of the registers is based on the Voodoo model of MAME,
 * Copyright Aaron Giles, which is distributed under the BSD-3-Clause license
 * (see voodoo_raster.c for its text).
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "migration/vmstate.h"
#include "trace.h"
#include "voodoo_int.h"

#define VOODOO_BAR_SIZE     (16 * MiB)
#define DEFAULT_FRAME_NS    (NANOSECONDS_PER_SECOND / 60)

/* Kind of a queued write, in the upper bits of VoodooCmd::addr */
#define CMD_REG             (0u << 30)
#define CMD_LFB             (1u << 30)
#define CMD_TEXTURE         (2u << 30)
#define CMD_CMDFIFO         (3u << 30)
#define CMD_KIND            (3u << 30)
/* Which halves of the word a CMD_LFB writes */
#define CMD_LFB_LOW         BIT(28)
#define CMD_LFB_HIGH        BIT(29)

/* Limits for voodoo_wait() */
#define WAIT_SWAP_MS        50
#define WAIT_ABORT_MS       1000
#define FIFO_SPIN           4000
#define STATUS_WAIT_NS      (50 * SCALE_US)

uint32_t voodoo_y_origin(const VoodooState *s)
{
    return extract32(s->reg[R_FBI_INIT3], 22, 10);
}

uint32_t voodoo_draw_buffer(const VoodooState *s, unsigned select)
{
    switch (select) {
    case 0:
        return s->rgb_offset[s->front];
    case 1:
        return s->rgb_offset[s->back];
    default:
        return VOODOO_NO_BUFFER;
    }
}

/* Call this after the pixels were written */
void voodoo_front_changed(VoodooState *s)
{
    if (!qatomic_read(&s->disp_dirty)) {
        qatomic_set(&s->disp_dirty, true);
    }
}

/* Video timing.  A frame starts with the vertical blank. */

static int64_t voodoo_frame(const VoodooState *s, int64_t now)
{
    return now / qatomic_read(&s->frame_ns);
}

/* The line that is being displayed, 0 during the vertical blank */
static uint32_t voodoo_scanline(const VoodooState *s, uint32_t *column)
{
    int64_t frame_ns = qatomic_read(&s->frame_ns);
    uint32_t total = qatomic_read(&s->total_lines);
    uint32_t blank = qatomic_read(&s->blank_lines);
    int64_t pos = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % frame_ns * total;

    if (column) {
        *column = pos % frame_ns * 1024 / frame_ns;
    }
    return pos / frame_ns < blank ? 0 : pos / frame_ns;
}

static uint64_t voodoo_pixel_clock(const VoodooState *s)
{
    uint8_t ctrl = s->dac_pll[0xe][0];
    const uint8_t *pll = s->dac_pll[ctrl & BIT(5) ? ctrl & 7 : 0];
    uint32_t m = (pll[0] & 0x7f) + 2;
    uint32_t n = (pll[1] & 0x1f) + 2;
    uint64_t hz = 14318180ull * m / n >> extract32(pll[1], 5, 2);

    /* Two clocks per pixel in this mode */
    return s->reg[R_FBI_INIT1] & INIT1_24BPP ? hz / 2 : hz;
}

/*
 * Look up one component in the color table, which has 33 entries: the
 * hardware interpolates between them.
 */
static uint32_t voodoo_clut_lookup(const VoodooState *s, unsigned value,
                                   int shift)
{
    unsigned index = value >> 3, frac = value & 7;
    uint32_t lo = extract32(s->clut[index], shift, 8);
    uint32_t hi = extract32(s->clut[index + 1], shift, 8);

    /* Drivers write 0 to the last entry and mean 256 */
    if (index == 31 && hi < lo) {
        hi += 256;
    }
    return MIN((lo * (8 - frac) + hi * frac) / 8, 255) << shift;
}

/* Recalculate what depends on the video timing registers */
static void voodoo_update_video(VoodooState *s)
{
    int hbits = s->is_v2 ? 9 : 8, dbits = s->is_v2 ? 11 : 10;
    int vbits = s->is_v2 ? 13 : 12;
    uint32_t hsync = s->reg[R_HSYNC], vsync = s->reg[R_VSYNC];
    uint32_t dim = s->reg[R_VIDEO_DIMENSIONS];
    uint32_t htotal = extract32(hsync, 0, hbits) + 1 +
                      extract32(hsync, 16, dbits) + 1;
    uint32_t vtotal = extract32(vsync, 0, vbits) + extract32(vsync, 16, vbits);
    /* Some programs write the width, others the width - 1 */
    uint32_t width = (extract32(dim, 0, dbits) + 1) & ~1;
    uint32_t height = extract32(dim, 16, dbits);
    uint32_t lines = height;
    int64_t frame_ns = DEFAULT_FRAME_NS;
    int i;

    if (s->is_v2 && (s->reg[R_FBI_INIT5] & BIT(21))) {
        lines *= 2;
    }
    if (vtotal > 1 && htotal > 1) {
        uint64_t clock = voodoo_pixel_clock(s);
        uint64_t rate = clock / htotal / vtotal;

        if (rate >= 40 && rate <= 200) {
            frame_ns = muldiv64((uint64_t)htotal * vtotal,
                                NANOSECONDS_PER_SECOND, clock);
        }
    }
    if (vtotal < 2) {
        vtotal = 525;
    }
    qatomic_set(&s->frame_ns, frame_ns);
    qatomic_set(&s->total_lines, vtotal);
    qatomic_set(&s->blank_lines, vtotal > lines ? vtotal - lines : 1);

    qemu_mutex_lock(&s->disp_lock);
    s->scanout.offset = s->rgb_offset[s->front];
    s->scanout.row_pixels = s->row_pixels;
    s->scanout.width = MIN(width, s->row_pixels);
    s->scanout.height = MIN(height, VOODOO_MAX_LINES);
    s->scanout.blank = s->reg[R_FBI_INIT1] &
                       (INIT1_VIDEO_RESET | INIT1_SOFTWARE_BLANK);

    for (i = 0; i < 32; i++) {
        s->scanout.r[i] = voodoo_clut_lookup(s, i << 3 | i >> 2, 16);
        s->scanout.b[i] = voodoo_clut_lookup(s, i << 3 | i >> 2, 0);
    }
    for (i = 0; i < 64; i++) {
        s->scanout.g[i] = voodoo_clut_lookup(s, i << 2 | i >> 4, 8);
    }
    qemu_mutex_unlock(&s->disp_lock);
    voodoo_front_changed(s);
}

static void voodoo_clut_write(VoodooState *s, uint32_t data)
{
    unsigned index = extract32(data, 24, 6);

    /* The table cannot be written while the video unit is in reset */
    if (index <= 32 && !(s->reg[R_FBI_INIT1] & INIT1_VIDEO_RESET)) {
        s->clut[index] = extract32(data, 0, 24);
        voodoo_update_video(s);
    }
}

/* Recalculate where the buffers are in the frame buffer memory */
static void voodoo_update_buffers(VoodooState *s)
{
    uint32_t init1 = s->reg[R_FBI_INIT1];
    uint32_t init2 = s->reg[R_FBI_INIT2];
    uint32_t size = extract32(init2, 11, 9) * 2048;
    unsigned layout = init2 & INIT2_TRIPLE_BUFFER ? 1 : 0;

    if (s->is_v2) {
        if (!layout) {
            layout = extract32(s->reg[R_FBI_INIT5], 9, 2);
        }
        s->row_pixels = (extract32(s->reg[R_FBI_INIT6], 30, 1) |
                         extract32(init1, 4, 4) << 1 |
                         extract32(init1, 24, 1) << 5) * 32;
    } else {
        s->row_pixels = extract32(init1, 4, 4) * 64;
    }

    s->rgb_offset[0] = 0;
    s->rgb_offset[1] = size;
    switch (layout) {
    case 1:     /* three color buffers */
        s->rgb_offset[2] = 2 * size;
        s->aux_offset = VOODOO_NO_BUFFER;
        break;
    case 2:     /* three color buffers and an auxiliary buffer */
        s->rgb_offset[2] = 2 * size;
        s->aux_offset = 3 * size;
        break;
    default:    /* two color buffers and an auxiliary buffer */
        s->rgb_offset[2] = VOODOO_NO_BUFFER;
        s->aux_offset = 2 * size;
        break;
    }
    if (s->rgb_offset[2] == VOODOO_NO_BUFFER && s->front == 2) {
        s->front = 0;
    }
    s->back = (s->front + 1) % (s->rgb_offset[2] == VOODOO_NO_BUFFER ? 2 : 3);
    voodoo_update_video(s);
}

static void voodoo_clear_stats(VoodooState *s)
{
    voodoo_raster_collect_stats(s, true);
    s->reg[R_FBI_PIXELS_IN] = 0;
    s->reg[R_FBI_CHROMA_FAIL] = 0;
    s->reg[R_FBI_ZFUNC_FAIL] = 0;
    s->reg[R_FBI_AFUNC_FAIL] = 0;
    s->reg[R_FBI_PIXELS_OUT] = 0;
}

/* FIFO thread: execution of the writes */

/*
 * Wait until frame @target begins.  The virtual clock may stand still, so
 * whoever waits for this thread can set force_swap to end this.
 */
static void voodoo_wait_frame(VoodooState *s, int64_t target)
{
    int64_t when = target * qatomic_read(&s->frame_ns);

    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= when) {
        return;
    }
    timer_mod_ns(s->swap_timer, when);
    qatomic_set(&s->swap_waiting, true);
    qemu_mutex_lock(&s->swap_lock);
    while (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < when &&
           !qatomic_read(&s->force_swap) && !qatomic_read(&s->abort) &&
           !qatomic_read(&s->quit)) {
        qemu_cond_wait(&s->swap_cond, &s->swap_lock);
    }
    qemu_mutex_unlock(&s->swap_lock);
    qatomic_set(&s->swap_waiting, false);
}

static void voodoo_swap_timer(void *opaque)
{
    VoodooState *s = opaque;

    qemu_mutex_lock(&s->swap_lock);
    qemu_cond_broadcast(&s->swap_cond);
    qemu_mutex_unlock(&s->swap_lock);
}

static void voodoo_swap_buffers(VoodooState *s, uint32_t cmd)
{
    unsigned buffers = s->rgb_offset[2] == VOODOO_NO_BUFFER ? 2 : 3;
    int64_t frame;

    voodoo_raster_wait(s);
    if (cmd & BIT(0)) {
        int interval = extract32(cmd, 1, 8);

        /* The last swap is not from the future, unless the timing changed */
        frame = voodoo_frame(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        voodoo_wait_frame(s, MAX(MIN(s->last_swap_frame, frame) + interval,
                                 frame + 1));
    }
    frame = voodoo_frame(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    s->reg[R_FBI_SWAP_HISTORY] = s->reg[R_FBI_SWAP_HISTORY] << 4 |
                                 MIN(MAX(frame - s->last_swap_frame, 0), 15);
    s->last_swap_frame = frame;

    /* Voodoo2: swap without exchanging the buffers */
    if (!(s->is_v2 && (cmd & BIT(9)))) {
        s->front = (s->front + 1) % buffers;
        s->back = (s->front + 1) % buffers;
        qemu_mutex_lock(&s->disp_lock);
        s->scanout.offset = s->rgb_offset[s->front];
        qemu_mutex_unlock(&s->disp_lock);
        voodoo_front_changed(s);
    }
    if (qatomic_read(&s->swaps_queued) != s->swaps_done) {
        qatomic_set(&s->swaps_done, s->swaps_done + 1);
    }
    trace_voodoo_swap(cmd, frame, s->front);
}

/* Fixed point value with @bits fractional bits of an IEEE single */
static int64_t float_to_fixed(uint32_t v, int bits)
{
    union { uint32_t i; float f; } u = { .i = v };

    return voodoo_f2i64(ldexp(u.f, bits));
}

/* The registers for S, T and W; they are wider than 32 bits internally */
static void voodoo_write_coord(VoodooState *s, unsigned chips, unsigned reg,
                               int64_t v)
{
    int i;

    for (i = 0; i < 2; i++) {
        VoodooTexCoords *c = &s->tmu[i].coords;

        if (!(chips & (2 << i))) {
            continue;
        }
        switch (reg) {
        case R_START_S:
            c->s = v;
            break;
        case R_START_T:
            c->t = v;
            break;
        case R_START_W:
            c->w = v;
            break;
        case R_DSDX:
            c->dsdx = v;
            break;
        case R_DTDX:
            c->dtdx = v;
            break;
        case R_DWDX:
            c->dwdx = v;
            break;
        case R_DSDY:
            c->dsdy = v;
            break;
        case R_DTDY:
            c->dtdy = v;
            break;
        case R_DWDY:
            c->dwdy = v;
            break;
        }
    }
    if (chips & 1) {
        switch (reg) {
        case R_START_W:
            s->w = v;
            break;
        case R_DWDX:
            s->dwdx = v;
            break;
        case R_DWDY:
            s->dwdy = v;
            break;
        }
    }
}

/* S, T and W are the last three of the 8 parameters */
static bool is_coord(unsigned reg)
{
    return reg >= R_START_S && reg <= R_DWDY && (reg & 7) >= (R_START_S & 7);
}

static void voodoo_tmu_write(VoodooState *s, unsigned chips, unsigned reg,
                             uint32_t data)
{
    int i;

    for (i = 0; i < s->num_tmus; i++) {
        VoodooTmu *tmu = &s->tmu[i];

        if (!(chips & (2 << i))) {
            continue;
        }
        switch (reg) {
        case R_TEXTURE_MODE:
            tmu->mode = data;
            tmu->tex_dirty = true;
            break;
        case R_TLOD:
            tmu->lod = data;
            tmu->tex_dirty = true;
            break;
        case R_TDETAIL:
            tmu->detail = data;
            tmu->tex_dirty = true;
            break;
        case R_TEX_BASE_ADDR ... R_TEX_BASE_ADDR_3_8:
            tmu->base[reg - R_TEX_BASE_ADDR] = extract32(data, 0, 19);
            tmu->tex_dirty = true;
            break;
        case R_TREX_INIT0:
        case R_TREX_INIT1:
            tmu->init[reg - R_TREX_INIT0] = data;
            break;
        case R_NCC_TABLE ... R_NCC_TABLE_END:
            voodoo_palette_write(tmu, reg - R_NCC_TABLE, data);
            break;
        }
    }
}

/* Execute a write to one of the registers that go through the FIFO */
void voodoo_reg_write(VoodooState *s, unsigned chips, unsigned reg,
                      uint32_t data)
{
    if (reg >= R_TEXTURE_MODE) {
        voodoo_tmu_write(s, chips, reg, data);
        return;
    }
    if (reg >= R_FVERTEX_AX && reg <= R_FDWDY) {
        /* Floating point version of the registers 0x80 bytes further down */
        reg -= 0x80 / 4;
        if (is_coord(reg)) {
            voodoo_write_coord(s, chips, reg, float_to_fixed(data, 32));
            return;
        }
        data = float_to_fixed(data, reg <= R_VERTEX_CY ? 4 : 12);
    } else if (is_coord(reg)) {
        int64_t v = (int32_t)data;

        /* S and T are 14.18, W is 2.30 */
        voodoo_write_coord(s, chips, reg,
                           (reg & 7) == (R_START_W & 7) ? v << 2 : v << 14);
        return;
    }
    if (!(chips & 1)) {
        return;
    }

    switch (reg) {
    case R_VERTEX_AX ... R_DWDY:
    case R_FBZ_COLOR_PATH ... R_CLIP_LOWY_HIGHY:
    case R_FOG_COLOR ... R_CHROMA_KEY:
    case R_STIPPLE ... R_COLOR1:
        s->reg[reg] = data;
        break;
    case R_TRIANGLE_CMD:
    case R_FTRIANGLE_CMD:
        voodoo_draw_triangle(s);
        break;
    case R_NOP_CMD:
        if (data & BIT(0)) {
            voodoo_clear_stats(s);
        }
        if (s->is_v2 && (data & BIT(1))) {
            s->reg[R_FBI_TRIANGLES_OUT] = 0;
        }
        break;
    case R_FASTFILL_CMD:
        voodoo_fastfill(s);
        break;
    case R_SWAPBUFFER_CMD:
        voodoo_swap_buffers(s, data);
        break;
    case R_FOG_TABLE ... R_FOG_TABLE + 31:
        reg = (reg - R_FOG_TABLE) * 2;
        s->fog_delta[reg] = extract32(data, 0, 8);
        s->fog_blend[reg] = extract32(data, 8, 8);
        s->fog_delta[reg + 1] = extract32(data, 16, 8);
        s->fog_blend[reg + 1] = extract32(data, 24, 8);
        break;
    default:
        if (!s->is_v2) {
            break;
        }
        switch (reg) {
        case R_CHROMA_RANGE:
        case R_S_SETUP_MODE ... R_S_VY:
        case R_S_RED ... R_S_T_W1:
        case R_BLT_SRC_BASE ... R_BLT_SRC_XY:
        case R_BLT_ROP ... R_BLT_COLOR:
            s->reg[reg] = data;
            break;
        case R_S_ARGB:
        {
            union { float f; uint32_t i; } u;
            int i;

            for (i = 0; i < 4; i++) {
                static const uint8_t regs[] = {
                    R_S_BLUE, R_S_GREEN, R_S_RED, R_S_ALPHA
                };

                u.f = extract32(data, i * 8, 8);
                s->reg[regs[i]] = u.i;
            }
            break;
        }
        case R_S_DRAW_TRI_CMD:
            voodoo2_draw_triangle(s);
            break;
        case R_S_BEGIN_TRI_CMD:
            voodoo2_begin_triangle(s);
            break;
        case R_CMDFIFO_BUMP:
            s->reg[reg] = data;
            voodoo2_cmdfifo_bump(s, extract32(data, 0, 16));
            break;
        case R_CLUT_DATA:
            /* Drivers write this through the command FIFO */
            voodoo_clut_write(s, data);
            break;
        case R_USER_INTR_CMD:
            qatomic_set(&s->user_irq_tag, extract32(data, 2, 8));
            qemu_bh_schedule(s->user_irq_bh);
            break;
        case R_BLT_DST_XY:
        case R_BLT_SIZE:
        case R_BLT_COMMAND:
            s->reg[reg] = data;
            if (data & BIT(31)) {
                voodoo2_blit_start(s);
            }
            break;
        case R_BLT_DATA:
            voodoo2_blit_data(s, data);
            break;
        }
        break;
    }
}

static void voodoo_execute(VoodooState *s, const VoodooCmd *cmd)
{
    uint32_t mask = 0;

    switch (cmd->addr & CMD_KIND) {
    case CMD_REG:
        voodoo_reg_write(s, extract32(cmd->addr, 8, 4),
                         extract32(cmd->addr, 0, 8), cmd->data);
        break;
    case CMD_LFB:
        if (cmd->addr & CMD_LFB_LOW) {
            mask |= 0xffff;
        }
        if (cmd->addr & CMD_LFB_HIGH) {
            mask |= 0xffff0000;
        }
        voodoo_lfb_write(s, extract32(cmd->addr, 0, 20), cmd->data, mask);
        break;
    case CMD_TEXTURE:
        voodoo_texture_write(s, extract32(cmd->addr, 0, 21), cmd->data);
        break;
    case CMD_CMDFIFO:
        voodoo2_cmdfifo_write(s, extract32(cmd->addr, 0, 18), cmd->data);
        break;
    }
}

static void voodoo_notify_waiter(VoodooState *s)
{
    qemu_mutex_lock(&s->sync_lock);
    qemu_cond_broadcast(&s->sync_cond);
    qemu_mutex_unlock(&s->sync_lock);
}

static void *voodoo_fifo_thread(void *opaque)
{
    VoodooState *s = opaque;
    unsigned spin = 0;

    while (!qatomic_read(&s->quit)) {
        uint32_t tail = s->fifo_tail;

        if (tail != qatomic_load_acquire(&s->fifo_head)) {
            if (likely(!qatomic_read(&s->abort))) {
                voodoo_execute(s, &s->fifo[tail % VOODOO_FIFO_ENTRIES]);
            }
            qatomic_store_release(&s->fifo_tail, tail + 1);
            if (tail % 256 == 0 && qatomic_read(&s->sync_waiting)) {
                voodoo_notify_waiter(s);
            }
            spin = 0;
            continue;
        }

        if (qatomic_read(&s->sync_waiting)) {
            voodoo_raster_wait(s);
            voodoo_notify_waiter(s);
        }
        if (++spin < FIFO_SPIN) {
            cpu_relax();
            continue;
        }
        voodoo_sleep_prepare(&s->fifo_sleeper);
        if (tail == qatomic_load_acquire(&s->fifo_head) &&
            !qatomic_read(&s->sync_waiting) && !qatomic_read(&s->quit)) {
            voodoo_sleep(&s->fifo_sleeper);
        }
        voodoo_sleep_done(&s->fifo_sleeper);
        spin = 0;
    }
    return NULL;
}

/* The producer side.  The caller holds io_lock. */

static uint32_t voodoo_fifo_space(const VoodooState *s)
{
    return VOODOO_FIFO_ENTRIES -
           (s->fifo_head - qatomic_load_acquire(&s->fifo_tail));
}

static bool voodoo_idle(const VoodooState *s)
{
    return s->fifo_head == qatomic_load_acquire(&s->fifo_tail) &&
           voodoo_raster_idle(s);
}

static void voodoo_end_swap_wait(VoodooState *s)
{
    qatomic_set(&s->force_swap, true);
    voodoo_swap_timer(s);
}

/*
 * Wait until the queue is empty and all is drawn, or with @space until there
 * is room for one more write.  First let the FIFO thread wait for the vertical
 * blank if it has to, unless that needs a clock which the caller may block.
 * After that do not wait for swaps any more, and finally drop all work.
 */
static void voodoo_wait(VoodooState *s, bool space)
{
    int64_t start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    unsigned spin;

#define DONE() (space ? voodoo_fifo_space(s) > 0 : voodoo_idle(s))
    for (spin = 0; spin < FIFO_SPIN; spin++) {
        if (DONE()) {
            return;
        }
        cpu_relax();
    }

    qatomic_set(&s->sync_waiting, true);
    voodoo_wake(&s->fifo_sleeper);
    if (bql_locked()) {
        voodoo_end_swap_wait(s);
    }
    qemu_mutex_lock(&s->sync_lock);
    while (!DONE()) {
        int64_t elapsed = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - start;

        if (elapsed >= WAIT_ABORT_MS && !qatomic_read(&s->abort)) {
            trace_voodoo_abort();
            qatomic_set(&s->abort, true);
        }
        if (elapsed >= WAIT_SWAP_MS) {
            voodoo_end_swap_wait(s);
        }
        qemu_cond_timedwait(&s->sync_cond, &s->sync_lock, 10);
    }
    qemu_mutex_unlock(&s->sync_lock);
    qatomic_set(&s->sync_waiting, false);
    qatomic_set(&s->force_swap, false);

    if (qatomic_read(&s->abort)) {
        /* Everything must have seen it before the next command comes */
        while (!voodoo_idle(s)) {
            g_usleep(100);
        }
        qatomic_set(&s->cmdfifo_depth, 0);
        qatomic_set(&s->cmdfifo_holes, 0);
        qatomic_set(&s->swaps_done, s->swaps_queued);
        s->blt_active = false;
        qatomic_set(&s->abort, false);
    }
#undef DONE
}

/* After this the caller owns the state until it releases io_lock */
static void voodoo_sync(VoodooState *s)
{
    voodoo_wait(s, false);
}

static void voodoo_queue(VoodooState *s, uint32_t addr, uint32_t data)
{
    if (unlikely(!voodoo_fifo_space(s))) {
        voodoo_wait(s, true);
    }
    s->fifo[s->fifo_head % VOODOO_FIFO_ENTRIES] = (VoodooCmd) { addr, data };
    qatomic_store_release(&s->fifo_head, s->fifo_head + 1);
    voodoo_wake(&s->fifo_sleeper);
}

/* RAMDAC: an ICS5342, only as far as the clock generator goes */
static void voodoo_dac_write(VoodooState *s, uint32_t data)
{
    unsigned reg = extract32(data, 8, 3);
    unsigned index;

    if (data & BIT(11)) {
        if (reg == 5) {
            index = s->dac_reg[7] & 15;
            s->dac_result = s->dac_pll[index][s->dac_rd_phase];
            if (s->dac_rd_phase) {
                s->dac_reg[7]++;
            }
            s->dac_rd_phase ^= 1;
        } else {
            s->dac_result = s->dac_reg[reg];
        }
        return;
    }
    if (reg == 5) {
        index = s->dac_reg[4] & 15;
        s->dac_pll[index][s->dac_wr_phase] = data;
        if (s->dac_wr_phase) {
            s->dac_reg[4]++;
        }
        s->dac_wr_phase ^= 1;
        voodoo_update_video(s);
        return;
    }
    if (reg == 4) {
        s->dac_wr_phase = 0;
    } else if (reg == 7) {
        s->dac_rd_phase = 0;
    }
    s->dac_reg[reg] = data;
}

static void voodoo_dac_reset(VoodooState *s)
{
    static const struct {
        uint8_t index, m, n;
    } defaults[] = {
        /* Drivers identify the chip by these */
        { 0x1, 0x55, 0x49 }, { 0x7, 0x71, 0x29 }, { 0xb, 0x79, 0x2e },
    };
    int i;

    memset(s->dac_reg, 0, sizeof(s->dac_reg));
    memset(s->dac_pll, 0, sizeof(s->dac_pll));
    for (i = 0; i < ARRAY_SIZE(defaults); i++) {
        s->dac_pll[defaults[i].index][0] = defaults[i].m;
        s->dac_pll[defaults[i].index][1] = defaults[i].n;
    }
    s->dac_wr_phase = s->dac_rd_phase = 0;
    s->dac_result = 0;
}

/* Registers that do not go through the FIFO.  Called after voodoo_sync(). */
static void voodoo_init_write(VoodooState *s, unsigned reg, uint32_t data)
{
    bool hw_init = qatomic_read(&s->init_enable) & INIT_EN_HW_INIT;

    trace_voodoo_init_write(reg * 4, data);
    switch (reg) {
    case R_FBI_INIT5 ... R_FBI_INIT7:
        if (!s->is_v2) {
            break;
        }
        /* fall through */
    case R_FBI_INIT4:
    case R_FBI_INIT0 ... R_FBI_INIT3:
        if (!hw_init) {
            break;
        }
        s->reg[reg] = data;
        if (reg == R_FBI_INIT0) {
            if (data & INIT0_GRAPHICS_RESET) {
                voodoo_clear_stats(s);
                s->reg[R_FBI_TRIANGLES_OUT] = 0;
                qatomic_set(&s->swaps_done, s->swaps_queued);
                qatomic_set(&s->cmdfifo_depth, 0);
                qatomic_set(&s->cmdfifo_holes, 0);
                s->blt_active = false;
                /*
                 * Glide for the Voodoo2 leaves a range enabled after its
                 * tests, and depends on that the reset clears it.
                 */
                s->reg[R_CHROMA_RANGE] = 0;
                s->front = 0;
                voodoo_update_buffers(s);
            }
            qatomic_set(&s->want_display, data & INIT0_VGA_PASS_OFF);
            qemu_bh_schedule(s->disp_bh);
        } else {
            voodoo_update_buffers(s);
        }
        break;
    case R_BACK_PORCH:
    case R_VIDEO_DIMENSIONS:
    case R_HSYNC:
    case R_VSYNC:
        s->reg[reg] = data;
        voodoo_update_video(s);
        break;
    case R_CLUT_DATA:
        voodoo_clut_write(s, data);
        break;
    case R_DAC_DATA:
        voodoo_dac_write(s, data);
        break;
    case R_CMDFIFO_BASE ... R_CMDFIFO_HOLES:
        if (!s->is_v2) {
            break;
        }
        s->reg[reg] = data;
        switch (reg) {
        case R_CMDFIFO_BASE:
            s->cmdfifo_base = extract32(data, 0, 10) << 12;
            s->cmdfifo_end = MIN((extract32(data, 16, 10) + 1) << 12,
                                 s->fb_pixels * 2);
            s->cmdfifo_base = MIN(s->cmdfifo_base, s->cmdfifo_end);
            break;
        case R_CMDFIFO_RDPTR:
            qatomic_set(&s->cmdfifo_rdptr, data / 4);
            break;
        case R_CMDFIFO_AMIN:
            s->cmdfifo_amin = data;
            break;
        case R_CMDFIFO_AMAX:
            s->cmdfifo_amax = data;
            break;
        case R_CMDFIFO_DEPTH:
            qatomic_set(&s->cmdfifo_depth, extract32(data, 0, 16));
            break;
        case R_CMDFIFO_HOLES:
            qatomic_set(&s->cmdfifo_holes, extract32(data, 0, 16));
            break;
        }
        break;
    default:
        break;
    }
}

/* Interrupts (Voodoo2) */

static void voodoo_update_irq(VoodooState *s)
{
    pci_set_irq(&s->pci, !!(s->intr_ctrl & INTR_PIN));
}

static void voodoo_arm_irq_timer(VoodooState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t frame_ns = qatomic_read(&s->frame_ns);
    int64_t start = voodoo_frame(s, now) * frame_ns;
    int64_t blank_ns = frame_ns * qatomic_read(&s->blank_lines) /
                       qatomic_read(&s->total_lines);

    if (!(s->intr_ctrl & (INTR_VSYNC_RISING_EN | INTR_VSYNC_FALLING_EN))) {
        timer_del(s->irq_timer);
        return;
    }
    s->irq_falling = now < start + blank_ns;
    timer_mod_ns(s->irq_timer,
                 start + (s->irq_falling ? blank_ns : frame_ns));
}

static void voodoo_irq_timer(void *opaque)
{
    VoodooState *s = opaque;

    if (s->irq_falling && (s->intr_ctrl & INTR_VSYNC_FALLING_EN)) {
        s->intr_ctrl |= INTR_VSYNC_FALLING | INTR_PIN;
    } else if (!s->irq_falling && (s->intr_ctrl & INTR_VSYNC_RISING_EN)) {
        s->intr_ctrl |= INTR_VSYNC_RISING | INTR_PIN;
    }
    voodoo_update_irq(s);
    voodoo_arm_irq_timer(s);
}

static void voodoo_user_irq_bh(void *opaque)
{
    VoodooState *s = opaque;

    if (s->intr_ctrl & INTR_USER_EN) {
        s->intr_ctrl = deposit32(s->intr_ctrl, INTR_USER_TAG_SHIFT, 8,
                                 qatomic_read(&s->user_irq_tag));
        s->intr_ctrl |= INTR_USER | INTR_PIN;
        voodoo_update_irq(s);
    }
}

static uint32_t voodoo_intr_access(VoodooState *s, bool write, uint32_t data)
{
    bool locked = bql_locked();
    uint32_t ret;

    if (!locked) {
        bql_lock();
    }
    if (write) {
        /* Writing the state bits as 0 clears them; so does bit 31 as 1 */
        s->intr_ctrl = data & ~INTR_PIN;
        voodoo_update_irq(s);
        voodoo_arm_irq_timer(s);
    }
    ret = s->intr_ctrl;
    if (!locked) {
        bql_unlock();
    }
    return ret;
}

/* PCI aperture */

/*
 * The order of the registers 0x000 to 0x0fc in the alternate mapping, in
 * which all values that belong to one parameter are next to each other.
 */
static unsigned voodoo_remap(unsigned reg)
{
    unsigned index = reg & 31;

    if (reg >= 64 || index < 8) {
        return reg;
    }
    index -= 8;
    return (reg & 32) + 8 + index / 3 + (index % 3) * 8;
}

static bool voodoo_busy(const VoodooState *s)
{
    return !voodoo_idle(s) || (s->is_v2 && qatomic_read(&s->cmdfifo_depth));
}

static uint32_t voodoo_status(VoodooState *s)
{
    uint32_t space, swaps, v;
    int64_t end;

    /*
     * Drivers expect that a few register writes are done after a number of
     * reads that takes some microseconds, and take the card for broken
     * otherwise.  The threads may need longer than that to wake up, so give
     * them some time.
     */
    if (voodoo_busy(s) && !qatomic_read(&s->swap_waiting)) {
        end = get_clock() + STATUS_WAIT_NS;
        do {
            cpu_relax();
        } while (voodoo_busy(s) && !qatomic_read(&s->swap_waiting) &&
                 get_clock() < end);
    }

    space = voodoo_fifo_space(s);
    swaps = s->swaps_queued - qatomic_read(&s->swaps_done);
    v = MIN(space, 0x3f);
    if (voodoo_scanline(s, NULL)) {
        v |= BIT(6);            /* not in the vertical retrace */
    }
    if (voodoo_busy(s)) {
        v |= BIT(7) | BIT(9);
        if (!qatomic_read(&s->swap_waiting)) {
            v |= BIT(8);        /* the texture units are busy as well */
        }
    }
    v |= qatomic_read(&s->front) << 10;
    v |= MIN(space, 0xffff) << 12;
    v |= MIN(swaps, 7) << 28;
    return v;
}

static uint32_t voodoo_reg_read(VoodooState *s, unsigned reg)
{
    uint32_t column, v;

    /* First those that work while the FIFO is busy */
    switch (reg) {
    case R_STATUS:
        return voodoo_status(s);
    case R_VRETRACE:
        return voodoo_scanline(s, NULL);
    case R_HV_RETRACE:
        v = voodoo_scanline(s, &column);
        return v | column << 16;
    case R_CMDFIFO_RDPTR:
        return qatomic_read(&s->cmdfifo_rdptr) * 4;
    case R_CMDFIFO_DEPTH:
        return qatomic_read(&s->cmdfifo_depth);
    case R_CMDFIFO_HOLES:
        return qatomic_read(&s->cmdfifo_holes);
    case R_CMDFIFO_BASE:
    case R_CMDFIFO_AMIN:
    case R_CMDFIFO_AMAX:
    case R_FBI_INIT0:
    case R_FBI_INIT3 ... R_VSYNC:
    case R_FBI_INIT4:
    case R_BACK_PORCH:
    case R_VIDEO_DIMENSIONS:
    case R_FBI_INIT5 ... R_FBI_INIT7:
        /* These only change with io_lock held */
        return s->reg[reg];
    case R_FBI_INIT1:
        /* There is no second card for scan line interleaving */
        return s->reg[reg] & (s->is_v2 ? UINT32_MAX : ~INIT1_SLI_DETECT);
    case R_FBI_INIT2:
        return qatomic_read(&s->init_enable) & INIT_EN_REMAP_DAC ?
               s->dac_result : s->reg[reg];
    }

    voodoo_sync(s);
    switch (reg) {
    case R_FBI_PIXELS_IN ... R_FBI_PIXELS_OUT:
        voodoo_raster_collect_stats(s, false);
        return s->reg[reg] & 0xffffff;
    case R_FBZ_COLOR_PATH ... R_CLIP_LOWY_HIGHY:
    case R_STIPPLE ... R_COLOR1:
        return s->reg[reg];
    case R_FBI_SWAP_HISTORY:
    case R_FBI_TRIANGLES_OUT:
    case R_BLT_SRC_BASE ... R_BLT_COMMAND:
        return s->is_v2 ? s->reg[reg] : 0;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "voodoo: read of register 0x%x\n",
                      reg * 4);
        return 0;
    }
}

static uint64_t voodoo_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    VoodooState *s = opaque;
    uint32_t v = UINT32_MAX;

    if (addr < 4 * MiB) {
        unsigned reg = extract32(addr, 2, 8);

        if (s->is_v2 && reg == R_INTR_CTRL) {
            v = voodoo_intr_access(s, false, 0);
        } else {
            QEMU_LOCK_GUARD(&s->io_lock);
            v = voodoo_reg_read(s, reg);
        }
        trace_voodoo_reg_read(reg * 4, v);
    } else if (addr < 8 * MiB) {
        QEMU_LOCK_GUARD(&s->io_lock);
        voodoo_sync(s);
        v = voodoo_lfb_read(s, extract32(addr, 2, 20));
    }
    return extract32(v, (addr & 3) * 8, size * 8);
}

static bool voodoo_reg_is_fifo(const VoodooState *s, unsigned reg)
{
    if (reg >= R_FBI_INIT4 && reg <= R_FBI_INIT7) {
        return false;
    }
    return !(reg >= R_CMDFIFO_BASE && reg <= R_CMDFIFO_HOLES) ||
           reg == R_CMDFIFO_BUMP;
}

static void voodoo_reg_mmio_write(VoodooState *s, hwaddr addr, uint32_t data)
{
    unsigned reg = extract32(addr, 2, 8);
    unsigned chips = extract32(addr, 10, 4);

    QEMU_LOCK_GUARD(&s->io_lock);
    if ((addr & BIT(21)) && (s->reg[R_FBI_INIT7] & INIT7_CMDFIFO_ENABLE)) {
        if (addr & BIT(18)) {
            data = bswap32(data);
        }
        voodoo_queue(s, CMD_CMDFIFO | (addr & 0x3fffc), data);
        return;
    }
    if ((addr & BIT(20)) && (s->reg[R_FBI_INIT0] & INIT0_SWIZZLE_REGS)) {
        data = bswap32(data);
    }
    if ((addr & BIT(21)) && (s->reg[R_FBI_INIT3] & INIT3_REMAP_TRIANGLE)) {
        reg = voodoo_remap(reg);
    }
    trace_voodoo_reg_write(chips, reg * 4, data);

    if (!voodoo_reg_is_fifo(s, reg)) {
        if (!chips || (chips & 1)) {
            voodoo_sync(s);
            voodoo_init_write(s, reg, data);
        }
        return;
    }
    if (reg == R_SWAPBUFFER_CMD) {
        qatomic_set(&s->swaps_queued, s->swaps_queued + 1);
    }
    if ((s->reg[R_FBI_INIT7] & INIT7_CMDFIFO_ENABLE) &&
        reg != R_CMDFIFO_BUMP) {
        return;
    }
    voodoo_queue(s, CMD_REG | (chips ? chips : 0xf) << 8 | reg, data);
}

static void voodoo_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    VoodooState *s = opaque;
    uint32_t data = val;
    uint32_t halves = CMD_LFB_LOW | CMD_LFB_HIGH;

    if (size == 2) {
        halves = addr & 2 ? CMD_LFB_HIGH : CMD_LFB_LOW;
        data <<= (addr & 2) * 8;
    }
    if (addr < 4 * MiB) {
        if (s->is_v2 && extract32(addr, 2, 8) == R_INTR_CTRL &&
            !(addr & BIT(21))) {
            voodoo_intr_access(s, true, data);
        } else {
            voodoo_reg_mmio_write(s, addr, data);
        }
        return;
    }

    QEMU_LOCK_GUARD(&s->io_lock);
    if (addr < 8 * MiB) {
        voodoo_queue(s, CMD_LFB | halves | extract32(addr, 2, 20), data);
    } else {
        voodoo_queue(s, CMD_TEXTURE | extract32(addr, 2, 21), data);
    }
}

static const MemoryRegionOps voodoo_mmio_ops = {
    .read = voodoo_mmio_read,
    .write = voodoo_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 2,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 2,
        .max_access_size = 4,
    },
};

static uint32_t voodoo_config_read(PCIDevice *pci, uint32_t addr, int len)
{
    VoodooState *s = VOODOO_BASE(pci);

    if (s->is_v2 && ranges_overlap(addr, len, VOODOO_PCI_SIPROCESS, 4)) {
        /* The oscillators ran for the whole time and the PCI timer is at 0 */
        pci_set_long(pci->config + VOODOO_PCI_SIPROCESS, 0x1770);
    }
    return pci_default_read_config(pci, addr, len);
}

static void voodoo_config_write(PCIDevice *pci, uint32_t addr, uint32_t val,
                                int len)
{
    VoodooState *s = VOODOO_BASE(pci);

    pci_default_write_config(pci, addr, val, len);
    if (ranges_overlap(addr, len, VOODOO_PCI_INIT_ENABLE, 4)) {
        qatomic_set(&s->init_enable,
                    pci_get_long(pci->config + VOODOO_PCI_INIT_ENABLE));
        trace_voodoo_init_enable(s->init_enable);
    }
}

/* Display */

static void voodoo_gfx_invalidate(void *opaque)
{
    VoodooState *s = opaque;

    s->full_update = true;
}

static bool voodoo_gfx_update(void *opaque)
{
    VoodooState *s = opaque;
    DisplaySurface *surface;
    VoodooScanout so;
    uint32_t x, y;

    /* A bottom half that follows the guest's request sets the console */
    if (!s->con || !qatomic_read(&s->want_display) ||
        !(qatomic_xchg(&s->disp_dirty, false) || s->full_update)) {
        return true;
    }
    s->full_update = false;

    qemu_mutex_lock(&s->disp_lock);
    so = s->scanout;
    qemu_mutex_unlock(&s->disp_lock);
    if (so.width < 16 || so.height < 16) {
        /* No mode yet: keep the size, show nothing */
        so.width = s->surface_width ? s->surface_width : 640;
        so.height = s->surface_height ? s->surface_height : 480;
        so.blank = true;
    }

    surface = qemu_console_surface(s->con);
    if (s->surface_width != so.width || s->surface_height != so.height ||
        !surface || surface_width(surface) != so.width ||
        surface_height(surface) != so.height ||
        surface_bits_per_pixel(surface) != 32) {
        surface = qemu_create_displaysurface(so.width, so.height);
        qemu_console_set_surface(s->con, surface);
        s->surface_width = so.width;
        s->surface_height = so.height;
    }

    for (y = 0; y < so.height; y++) {
        uint32_t *dst = (uint32_t *)((uint8_t *)surface_data(surface) +
                                     y * surface_stride(surface));
        uint64_t pos = so.offset + (uint64_t)y * so.row_pixels;
        const uint16_t *src = s->fb + pos;

        if (so.blank || pos + so.width > s->fb_pixels) {
            memset(dst, 0, so.width * 4);
            continue;
        }
        for (x = 0; x < so.width; x++) {
            uint16_t v = src[x];

            dst[x] = so.r[v >> 11] | so.g[(v >> 5) & 63] | so.b[v & 31];
        }
    }
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps voodoo_gfx_ops = {
    .invalidate = voodoo_gfx_invalidate,
    .gfx_update = voodoo_gfx_update,
};

/* Take the console from the VGA card, or give it back */
static void voodoo_update_display(VoodooState *s)
{
    bool want = qatomic_read(&s->want_display);

    if (want && !s->con) {
        s->con = s->own_con;
        if (!s->con) {
            s->con = qemu_console_lookup_default();
            if (!s->con || !qemu_console_is_graphic(s->con)) {
                warn_report_once("voodoo: there is no VGA card whose monitor "
                                 "can be used");
                s->con = NULL;
                return;
            }
            qemu_graphic_console_get_hwops(s->con, &s->vga_ops,
                                           &s->vga_opaque);
            if (s->vga_ops == &voodoo_gfx_ops) {
                warn_report_once("voodoo: another Voodoo card uses the "
                                 "monitor");
                s->con = NULL;
                return;
            }
            qemu_graphic_console_set_hwops(s->con, &voodoo_gfx_ops, s);
        }
        s->surface_width = s->surface_height = 0;
        s->full_update = true;
        trace_voodoo_display(true);
    } else if (!want && s->con) {
        QemuConsole *con = s->con;
        DisplaySurface *surface;

        /* The VGA card may have nothing to show, so do not leave our picture */
        surface = qemu_create_displaysurface(640, 480);
        memset(surface_data(surface), 0, surface_stride(surface) * 480);
        qemu_console_set_surface(con, surface);
        s->con = NULL;
        if (con != s->own_con) {
            qemu_graphic_console_set_hwops(con, s->vga_ops, s->vga_opaque);
            qemu_console_hw_invalidate(con);
            qemu_console_hw_update(con);
        }
        trace_voodoo_display(false);
    }
}

static void voodoo_display_bh(void *opaque)
{
    voodoo_update_display(opaque);
}

/* Device */

static void voodoo_reset(DeviceState *dev)
{
    VoodooState *s = VOODOO_BASE(dev);
    int i;

    qemu_mutex_lock(&s->io_lock);
    /* What is still queued does not matter any more */
    qatomic_set(&s->abort, true);
    voodoo_wake(&s->fifo_sleeper);
    voodoo_swap_timer(s);
    while (!voodoo_idle(s)) {
        g_usleep(10);
    }
    qatomic_set(&s->abort, false);

    voodoo_clear_stats(s);
    memset(s->reg, 0, sizeof(s->reg));
    s->reg[R_FBI_INIT0] = 0x10 << 6 | BIT(4);
    s->reg[R_FBI_INIT1] = 2 << 20 | INIT1_SOFTWARE_BLANK | INIT1_VIDEO_RESET |
                          BIT(1);
    s->reg[R_FBI_INIT2] = 0x100u << 23 | BIT(6);
    s->reg[R_FBI_INIT3] = 0xf << 17 | 2 << 13;
    s->reg[R_FBI_INIT4] = BIT(0);
    s->w = s->dwdx = s->dwdy = 0;
    for (i = 0; i < 2; i++) {
        VoodooTmu *tmu = &s->tmu[i];

        memset(&tmu->coords, 0, sizeof(tmu->coords));
        memset(tmu->base, 0, sizeof(tmu->base));
        memset(tmu->init, 0, sizeof(tmu->init));
        memset(tmu->ncc, 0, sizeof(tmu->ncc));
        memset(tmu->palette, 0, sizeof(tmu->palette));
        tmu->mode = tmu->lod = tmu->detail = 0;
        tmu->tex_dirty = true;
        tmu->lut_dirty = 0xf;
    }
    memset(s->fog_blend, 0, sizeof(s->fog_blend));
    memset(s->fog_delta, 0, sizeof(s->fog_delta));
    for (i = 0; i < 33; i++) {
        s->clut[i] = MIN(i * 8, 255) * 0x010101;
    }
    memset(s->vert, 0, sizeof(s->vert));
    s->num_verts = 0;
    s->front = 0;
    s->cmdfifo_base = s->cmdfifo_end = 0;
    s->cmdfifo_amin = s->cmdfifo_amax = 0;
    s->cmdfifo_rdptr = s->cmdfifo_depth = s->cmdfifo_holes = 0;
    s->blt_active = false;
    s->last_swap_frame = 0;
    s->swaps_done = s->swaps_queued = 0;
    voodoo_dac_reset(s);
    voodoo_update_buffers(s);

    qatomic_set(&s->init_enable, 0);
    pci_set_long(s->pci.config + VOODOO_PCI_INIT_ENABLE,
                 s->is_v2 ? 0x5000 : 0);
    qatomic_set(&s->want_display, false);
    qemu_mutex_unlock(&s->io_lock);

    s->intr_ctrl = 0;
    timer_del(s->irq_timer);
    voodoo_update_irq(s);
    voodoo_update_display(s);
}

static bool voodoo_pre_save(void *opaque, Error **errp)
{
    VoodooState *s = opaque;

    QEMU_LOCK_GUARD(&s->io_lock);
    voodoo_sync(s);
    voodoo_raster_collect_stats(s, false);
    return true;
}

static bool voodoo_post_load(void *opaque, int version_id, Error **errp)
{
    VoodooState *s = opaque;
    int i;

    if (s->front > 2 || s->dac_wr_phase > 1 || s->dac_rd_phase > 1 ||
        s->cmdfifo_end > s->fb_pixels * 2 ||
        s->cmdfifo_base > s->cmdfifo_end) {
        error_setg(errp, "voodoo: invalid state");
        return false;
    }
    for (i = 0; i < 2; i++) {
        s->tmu[i].tex_dirty = true;
        s->tmu[i].lut_dirty = 0xf;
    }
    s->init_enable = pci_get_long(s->pci.config + VOODOO_PCI_INIT_ENABLE);
    s->swaps_done = s->swaps_queued;
    voodoo_update_buffers(s);
    qatomic_set(&s->want_display, s->reg[R_FBI_INIT0] & INIT0_VGA_PASS_OFF);
    voodoo_arm_irq_timer(s);
    voodoo_update_display(s);
    s->full_update = true;
    return true;
}

static const VMStateDescription vmstate_voodoo_coords = {
    .name = "voodoo/coords",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64(s, VoodooTexCoords),
        VMSTATE_INT64(t, VoodooTexCoords),
        VMSTATE_INT64(w, VoodooTexCoords),
        VMSTATE_INT64(dsdx, VoodooTexCoords),
        VMSTATE_INT64(dtdx, VoodooTexCoords),
        VMSTATE_INT64(dwdx, VoodooTexCoords),
        VMSTATE_INT64(dsdy, VoodooTexCoords),
        VMSTATE_INT64(dtdy, VoodooTexCoords),
        VMSTATE_INT64(dwdy, VoodooTexCoords),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_voodoo_tmu = {
    .name = "voodoo/tmu",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(coords, VoodooTmu, 1, vmstate_voodoo_coords,
                       VoodooTexCoords),
        VMSTATE_UINT32(mode, VoodooTmu),
        VMSTATE_UINT32(lod, VoodooTmu),
        VMSTATE_UINT32(detail, VoodooTmu),
        VMSTATE_UINT32_ARRAY(base, VoodooTmu, 4),
        VMSTATE_UINT32_ARRAY(init, VoodooTmu, 2),
        VMSTATE_UINT32_2DARRAY(ncc, VoodooTmu, 2, 12),
        VMSTATE_UINT32_2DARRAY(palette, VoodooTmu, 2, 256),
        VMSTATE_UINT32_EQUAL(ram_size, VoodooTmu),
        VMSTATE_VBUFFER_UINT32(ram, VoodooTmu, 1, NULL, ram_size),
        VMSTATE_END_OF_LIST()
    }
};

static bool voodoo2_needed(void *opaque)
{
    VoodooState *s = opaque;

    return s->is_v2;
}

static const VMStateDescription vmstate_voodoo2 = {
    .name = "voodoo/voodoo2",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = voodoo2_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(vert_words, VoodooState, VOODOO_VERTEX_WORDS),
        VMSTATE_UINT32(num_verts, VoodooState),
        VMSTATE_UINT32(cmdfifo_base, VoodooState),
        VMSTATE_UINT32(cmdfifo_end, VoodooState),
        VMSTATE_UINT32(cmdfifo_rdptr, VoodooState),
        VMSTATE_UINT32(cmdfifo_amin, VoodooState),
        VMSTATE_UINT32(cmdfifo_amax, VoodooState),
        VMSTATE_UINT32(cmdfifo_depth, VoodooState),
        VMSTATE_UINT32(cmdfifo_holes, VoodooState),
        VMSTATE_UINT32(blt_x, VoodooState),
        VMSTATE_UINT32(blt_y, VoodooState),
        VMSTATE_BOOL(blt_active, VoodooState),
        VMSTATE_UINT32(intr_ctrl, VoodooState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_voodoo = {
    .name = "voodoo",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save_errp = voodoo_pre_save,
    .post_load_errp = voodoo_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(pci, VoodooState),
        VMSTATE_UINT32_ARRAY(reg, VoodooState, 256),
        VMSTATE_INT64(w, VoodooState),
        VMSTATE_INT64(dwdx, VoodooState),
        VMSTATE_INT64(dwdy, VoodooState),
        VMSTATE_UINT32_EQUAL(num_tmus, VoodooState),
        VMSTATE_STRUCT_ARRAY(tmu, VoodooState, 2, 1, vmstate_voodoo_tmu,
                             VoodooTmu),
        VMSTATE_UINT8_ARRAY(fog_blend, VoodooState, 64),
        VMSTATE_UINT8_ARRAY(fog_delta, VoodooState, 64),
        VMSTATE_UINT32_ARRAY(clut, VoodooState, 33),
        VMSTATE_UINT32(front, VoodooState),
        VMSTATE_UINT8_ARRAY(dac_reg, VoodooState, 8),
        VMSTATE_UINT8_2DARRAY(dac_pll, VoodooState, 16, 2),
        VMSTATE_UINT8(dac_wr_phase, VoodooState),
        VMSTATE_UINT8(dac_rd_phase, VoodooState),
        VMSTATE_UINT8(dac_result, VoodooState),
        VMSTATE_INT64(last_swap_frame, VoodooState),
        VMSTATE_UINT32_EQUAL(fb_pixels, VoodooState),
        VMSTATE_VARRAY_UINT32(fb, VoodooState, fb_pixels, 0,
                              vmstate_info_uint16, uint16_t),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_voodoo2,
        NULL
    }
};

static void voodoo_realize(PCIDevice *pci, Error **errp)
{
    VoodooState *s = VOODOO_BASE(pci);
    int i;

    if (s->fb_mb != 1 && s->fb_mb != 2 && s->fb_mb != 4) {
        error_setg(errp, "fbmem must be 1, 2 or 4");
        return;
    }
    if (s->tmu_mb != 1 && s->tmu_mb != 2 && s->tmu_mb != 4) {
        error_setg(errp, "texmem must be 1, 2 or 4");
        return;
    }
    if (s->num_tmus < 1 || s->num_tmus > 2) {
        error_setg(errp, "tmus must be 1 or 2");
        return;
    }
    if (s->num_raster > VOODOO_MAX_RASTER) {
        error_setg(errp, "render-threads must not be more than %d",
                   VOODOO_MAX_RASTER);
        return;
    }
    if (!s->num_raster) {
        s->num_raster = MIN(MAX(g_get_num_processors() / 2, 1), 4);
    }

    s->fb_pixels = s->fb_mb * MiB / 2;
    s->fb = g_new0(uint16_t, s->fb_pixels);
    s->fifo = g_new(VoodooCmd, VOODOO_FIFO_ENTRIES);
    for (i = 0; i < 2; i++) {
        s->tmu[i].ram_size = i < s->num_tmus ? s->tmu_mb * MiB : 0;
        s->tmu[i].ram = g_malloc0(s->tmu[i].ram_size);
        memset(s->tmu[i].lut_slot, -1, sizeof(s->tmu[i].lut_slot));
    }
    qatomic_set(&s->frame_ns, DEFAULT_FRAME_NS);
    s->total_lines = 525;
    s->blank_lines = 45;

    pci->config[PCI_INTERRUPT_PIN] = 1;
    pci_set_long(pci->wmask + VOODOO_PCI_INIT_ENABLE,
                 s->is_v2 ? 0xfff00fff : 0xfff);
    pci_set_long(pci->wmask + VOODOO_PCI_SNOOP0, UINT32_MAX);
    pci_set_long(pci->wmask + VOODOO_PCI_SNOOP1, UINT32_MAX);
    pci_set_long(pci->wmask + VOODOO_PCI_SCRATCH, UINT32_MAX);

    memory_region_init_io(&s->mmio, OBJECT(s), &voodoo_mmio_ops, s,
                          object_get_typename(OBJECT(s)), VOODOO_BAR_SIZE);
    /* The device has its own locks, and a guest writes a lot */
    memory_region_enable_lockless_io(&s->mmio);
    pci_register_bar(pci, 0, PCI_BASE_ADDRESS_MEM_PREFETCH, &s->mmio);

    qemu_mutex_init(&s->io_lock);
    qemu_mutex_init(&s->sync_lock);
    qemu_mutex_init(&s->swap_lock);
    qemu_mutex_init(&s->disp_lock);
    qemu_cond_init(&s->sync_cond);
    qemu_cond_init(&s->swap_cond);
    qemu_event_init(&s->fifo_sleeper.event, false);
    s->swap_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, voodoo_swap_timer, s);
    s->irq_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, voodoo_irq_timer, s);
    s->user_irq_bh = qemu_bh_new(voodoo_user_irq_bh, s);
    s->disp_bh = qemu_bh_new(voodoo_display_bh, s);
    if (!s->vga_pass) {
        s->own_con = qemu_graphic_console_create(DEVICE(pci), 0,
                                                 &voodoo_gfx_ops, s);
    }

    voodoo_raster_start(s);
    qemu_thread_create(&s->fifo_thread, "voodoo-fifo", voodoo_fifo_thread, s,
                       QEMU_THREAD_JOINABLE);
}

static void voodoo_exit(PCIDevice *pci)
{
    VoodooState *s = VOODOO_BASE(pci);
    int i;

    qatomic_set(&s->want_display, false);
    voodoo_update_display(s);
    if (s->own_con) {
        qemu_graphic_console_close(s->own_con);
    }

    qatomic_set(&s->abort, true);
    qatomic_set(&s->quit, true);
    voodoo_wake(&s->fifo_sleeper);
    voodoo_swap_timer(s);
    qemu_thread_join(&s->fifo_thread);
    voodoo_raster_stop(s);

    timer_free(s->swap_timer);
    timer_free(s->irq_timer);
    qemu_bh_delete(s->user_irq_bh);
    qemu_bh_delete(s->disp_bh);
    qemu_event_destroy(&s->fifo_sleeper.event);
    qemu_cond_destroy(&s->sync_cond);
    qemu_cond_destroy(&s->swap_cond);
    qemu_mutex_destroy(&s->io_lock);
    qemu_mutex_destroy(&s->sync_lock);
    qemu_mutex_destroy(&s->swap_lock);
    qemu_mutex_destroy(&s->disp_lock);
    for (i = 0; i < 2; i++) {
        g_free(s->tmu[i].ram);
    }
    g_free(s->fifo);
    g_free(s->fb);
}

static const Property voodoo1_properties[] = {
    DEFINE_PROP_UINT32("fbmem", VoodooState, fb_mb, 2),
    DEFINE_PROP_UINT32("texmem", VoodooState, tmu_mb, 2),
    DEFINE_PROP_UINT32("tmus", VoodooState, num_tmus, 1),
    DEFINE_PROP_UINT32("render-threads", VoodooState, num_raster, 0),
    DEFINE_PROP_BOOL("vga-passthrough", VoodooState, vga_pass, true),
};

static const Property voodoo2_properties[] = {
    DEFINE_PROP_UINT32("fbmem", VoodooState, fb_mb, 4),
    DEFINE_PROP_UINT32("texmem", VoodooState, tmu_mb, 4),
    DEFINE_PROP_UINT32("tmus", VoodooState, num_tmus, 2),
    DEFINE_PROP_UINT32("render-threads", VoodooState, num_raster, 0),
    DEFINE_PROP_BOOL("vga-passthrough", VoodooState, vga_pass, true),
};

static void voodoo2_instance_init(Object *obj)
{
    VOODOO_BASE(obj)->is_v2 = true;
}

static void voodoo_base_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = voodoo_realize;
    k->exit = voodoo_exit;
    k->config_read = voodoo_config_read;
    k->config_write = voodoo_config_write;
    k->vendor_id = PCI_VENDOR_ID_3DFX;
    k->revision = 2;
    dc->vmsd = &vmstate_voodoo;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, voodoo_reset);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static void voodoo1_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->device_id = PCI_DEVICE_ID_3DFX_VOODOO;
    k->class_id = PCI_CLASS_NOT_DEFINED;
    dc->desc = "3dfx Voodoo Graphics";
    device_class_set_props(dc, voodoo1_properties);
}

static void voodoo2_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->device_id = PCI_DEVICE_ID_3DFX_VOODOO2;
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    dc->desc = "3dfx Voodoo2";
    device_class_set_props(dc, voodoo2_properties);
}

static const TypeInfo voodoo_types[] = {
    {
        .name = TYPE_VOODOO_BASE,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(VoodooState),
        .instance_align = __alignof__(VoodooState),
        .class_init = voodoo_base_class_init,
        .abstract = true,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }, {
        .name = TYPE_VOODOO1,
        .parent = TYPE_VOODOO_BASE,
        .class_init = voodoo1_class_init,
    }, {
        .name = TYPE_VOODOO2,
        .parent = TYPE_VOODOO_BASE,
        .instance_init = voodoo2_instance_init,
        .class_init = voodoo2_class_init,
    },
};

DEFINE_TYPES(voodoo_types)
