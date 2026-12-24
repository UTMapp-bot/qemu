/*
 * 3dfx Voodoo2 emulation: what the Voodoo2 has in addition to the Voodoo
 * Graphics, that is, the triangle setup engine, the command FIFO in frame
 * buffer memory and the blitter
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The setup engine and the command FIFO are based on the Voodoo model of
 * MAME, Copyright Aaron Giles, which is distributed under the BSD-3-Clause
 * license (see voodoo_raster.c for its text).
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "trace.h"
#include "voodoo_int.h"

/* Triangle setup */

static float reg_float(const VoodooState *s, unsigned reg)
{
    union { uint32_t i; float f; } u = { .i = s->reg[reg] };

    return u.f;
}

static void load_vertex(VoodooState *s, VoodooVertex *v)
{
    v->x = reg_float(s, R_S_VX);
    v->y = reg_float(s, R_S_VY);
    v->r = reg_float(s, R_S_RED);
    v->g = reg_float(s, R_S_GREEN);
    v->b = reg_float(s, R_S_BLUE);
    v->a = reg_float(s, R_S_ALPHA);
    v->z = reg_float(s, R_S_VZ);
    v->wb = reg_float(s, R_S_WB);
    v->w0 = reg_float(s, R_S_WTMU0);
    v->s0 = reg_float(s, R_S_S_W0);
    v->t0 = reg_float(s, R_S_T_W0);
    v->w1 = reg_float(s, R_S_WTMU1);
    v->s1 = reg_float(s, R_S_S_W1);
    v->t1 = reg_float(s, R_S_T_W1);
}

typedef struct Gradients {
    /* differences of X and Y, already divided by the area */
    double x01, x02, y01, y02;
} Gradients;

/* Value at the first vertex and the changes per pixel in X and Y */
static void setup_param(const Gradients *g, double scale, double v0, double v1,
                        double v2, double out[3])
{
    double d1 = (v0 - v1) * scale;
    double d2 = (v0 - v2) * scale;

    out[0] = v0 * scale;
    out[1] = d1 * g->y02 - d2 * g->y01;
    out[2] = d2 * g->x01 - d1 * g->x02;
}

static void setup_reg_param(VoodooState *s, const Gradients *g, float v0,
                            float v1, float v2, int start, int ddx, int ddy)
{
    double out[3];

    setup_param(g, 4096.0, v0, v1, v2, out);
    s->reg[start] = voodoo_f2i32(out[0]);
    s->reg[ddx] = voodoo_f2i32(out[1]);
    s->reg[ddy] = voodoo_f2i32(out[2]);
}

static void setup_w(VoodooState *s, const Gradients *g, double v0, double v1,
                    double v2, bool fbi, int first_tmu)
{
    double out[3];
    int64_t w, dwdx, dwdy;
    int i;

    setup_param(g, 4294967296.0, v0, v1, v2, out);
    w = voodoo_f2i64(out[0]);
    dwdx = voodoo_f2i64(out[1]);
    dwdy = voodoo_f2i64(out[2]);
    if (fbi) {
        s->w = w;
        s->dwdx = dwdx;
        s->dwdy = dwdy;
    }
    for (i = first_tmu; i < 2; i++) {
        s->tmu[i].coords.w = w;
        s->tmu[i].coords.dwdx = dwdx;
        s->tmu[i].coords.dwdy = dwdy;
    }
}

static void setup_st(VoodooState *s, const Gradients *g, const double sv[3],
                     const double tv[3], int first_tmu)
{
    double so[3], to[3];
    int i;

    setup_param(g, 4294967296.0, sv[0], sv[1], sv[2], so);
    setup_param(g, 4294967296.0, tv[0], tv[1], tv[2], to);
    for (i = first_tmu; i < 2; i++) {
        VoodooTexCoords *c = &s->tmu[i].coords;

        c->s = voodoo_f2i64(so[0]);
        c->dsdx = voodoo_f2i64(so[1]);
        c->dsdy = voodoo_f2i64(so[2]);
        c->t = voodoo_f2i64(to[0]);
        c->dtdx = voodoo_f2i64(to[1]);
        c->dtdy = voodoo_f2i64(to[2]);
    }
}

static void setup_and_draw(VoodooState *s)
{
    const VoodooVertex *v = s->vert;
    uint32_t mode = s->reg[R_S_SETUP_MODE];
    double x01 = (double)v[0].x - v[1].x;
    double x02 = (double)v[0].x - v[2].x;
    double y01 = (double)v[0].y - v[1].y;
    double y02 = (double)v[0].y - v[2].y;
    double area = x01 * y02 - x02 * y01;
    Gradients g;
    int i;

    if (mode & BIT(17)) {
        /* Culling; every other triangle of a strip has the other sign */
        bool sign = extract32(mode, 18, 1);

        if (!(mode & BIT(16)) && !(mode & BIT(19))) {
            sign ^= (s->num_verts - 3) & 1;
        }
        if ((area < 0) == sign) {
            return;
        }
    }

    for (i = 0; i < 3; i++) {
        s->reg[R_VERTEX_AX + i * 2] =
            (uint16_t)voodoo_f2i32((double)v[i].x * 16.0);
        s->reg[R_VERTEX_AY + i * 2] =
            (uint16_t)voodoo_f2i32((double)v[i].y * 16.0);
    }

    g.x01 = x01 / area;
    g.x02 = x02 / area;
    g.y01 = y01 / area;
    g.y02 = y02 / area;

    if (mode & BIT(0)) {
        setup_reg_param(s, &g, v[0].r, v[1].r, v[2].r,
                        R_START_R, R_DRDX, R_DRDY);
        setup_reg_param(s, &g, v[0].g, v[1].g, v[2].g,
                        R_START_G, R_DGDX, R_DGDY);
        setup_reg_param(s, &g, v[0].b, v[1].b, v[2].b,
                        R_START_B, R_DBDX, R_DBDY);
    }
    if (mode & BIT(1)) {
        setup_reg_param(s, &g, v[0].a, v[1].a, v[2].a,
                        R_START_A, R_DADX, R_DADY);
    }
    if (mode & BIT(2)) {
        setup_reg_param(s, &g, v[0].z, v[1].z, v[2].z,
                        R_START_Z, R_DZDX, R_DZDY);
    }
    if (mode & BIT(3)) {
        setup_w(s, &g, v[0].wb, v[1].wb, v[2].wb, true, 0);
    }
    if (mode & BIT(4)) {
        setup_w(s, &g, v[0].w0, v[1].w0, v[2].w0, false, 0);
    }
    if (mode & BIT(5)) {
        setup_st(s, &g, (const double[]) { v[0].s0, v[1].s0, v[2].s0 },
                 (const double[]) { v[0].t0, v[1].t0, v[2].t0 }, 0);
    }
    if (mode & BIT(6)) {
        setup_w(s, &g, v[0].w1, v[1].w1, v[2].w1, false, 1);
    }
    if (mode & BIT(7)) {
        setup_st(s, &g, (const double[]) { v[0].s1, v[1].s1, v[2].s1 },
                 (const double[]) { v[0].t1, v[1].t1, v[2].t1 }, 1);
    }
    voodoo_draw_triangle(s);
}

static void start_strip(VoodooState *s, const VoodooVertex *v)
{
    s->vert[0] = s->vert[1] = s->vert[2] = *v;
    s->num_verts = 1;
}

static void add_vertex(VoodooState *s, const VoodooVertex *v)
{
    /* A fan keeps the first vertex, a strip the last two */
    if (!(s->reg[R_S_SETUP_MODE] & BIT(16))) {
        s->vert[0] = s->vert[1];
    }
    s->vert[1] = s->vert[2];
    s->vert[2] = *v;
    if (++s->num_verts >= 3) {
        setup_and_draw(s);
    }
}

void voodoo2_begin_triangle(VoodooState *s)
{
    VoodooVertex v;

    load_vertex(s, &v);
    start_strip(s, &v);
}

void voodoo2_draw_triangle(VoodooState *s)
{
    VoodooVertex v;

    load_vertex(s, &v);
    add_vertex(s, &v);
}

/* Command FIFO */

static uint32_t cmdfifo_peek(const VoodooState *s)
{
    uint32_t pos = (s->cmdfifo_rdptr * 2) & (s->fb_pixels - 1);

    return s->fb[pos] | (uint32_t)s->fb[pos + 1] << 16;
}

static uint32_t cmdfifo_next(VoodooState *s)
{
    uint32_t data = cmdfifo_peek(s);

    qatomic_set(&s->cmdfifo_rdptr, s->cmdfifo_rdptr + 1);
    qatomic_set(&s->cmdfifo_depth, s->cmdfifo_depth - 1);
    return data;
}

static float cmdfifo_next_float(VoodooState *s)
{
    union { uint32_t i; float f; } u = { .i = cmdfifo_next(s) };

    return u.f;
}

static void cmdfifo_skip(VoodooState *s, unsigned words)
{
    qatomic_set(&s->cmdfifo_rdptr, s->cmdfifo_rdptr + words);
    qatomic_set(&s->cmdfifo_depth, s->cmdfifo_depth - words);
}

/* Length of the packet that starts with @cmd, including the header */
static uint32_t packet_words(uint32_t cmd)
{
    uint32_t n;

    switch (extract32(cmd, 0, 3)) {
    case 0:
        return extract32(cmd, 3, 3) == 4 ? 2 : 1;
    case 1:
        return 1 + extract32(cmd, 16, 16);
    case 2:
        return 1 + ctpop32(extract32(cmd, 3, 29));
    case 3:
        n = 2;
        if (cmd & BIT(28)) {
            n += extract32(cmd, 10, 2) != 0;
        } else {
            n += 3 * extract32(cmd, 10, 1) + extract32(cmd, 11, 1);
        }
        n += ctpop32(extract32(cmd, 12, 3)) + 2 * extract32(cmd, 15, 1);
        n += extract32(cmd, 16, 1) + 2 * extract32(cmd, 17, 1);
        return 1 + n * extract32(cmd, 6, 4) + extract32(cmd, 29, 3);
    case 4:
        return 1 + ctpop32(extract32(cmd, 15, 14)) + extract32(cmd, 29, 3);
    case 5:
        return 2 + extract32(cmd, 3, 19);
    default:
        return 1;
    }
}

static void cmdfifo_reg_write(VoodooState *s, uint32_t target, uint32_t data)
{
    unsigned chips = extract32(target, 8, 4);
    unsigned reg = extract32(target, 0, 8);

    /*
     * The registers that control the FIFO and the video timing are not
     * reachable from here, only the color table is.
     */
    if (reg >= R_CMDFIFO_BASE && reg <= R_FBI_INIT7 && reg != R_CLUT_DATA) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "voodoo2: register 0x%x in the command FIFO\n", reg * 4);
        return;
    }
    trace_voodoo2_cmdfifo_reg(chips, reg * 4, data);
    /*
     * swapbufferCMD does not count as pending here: drivers also write it to
     * the register directly, which does nothing but count while the command
     * FIFO is enabled.
     */
    voodoo_reg_write(s, chips ? chips : 0xf, reg, data);
}

static void packet_vertices(VoodooState *s, uint32_t cmd)
{
    unsigned count = extract32(cmd, 6, 4);
    unsigned op = extract32(cmd, 3, 3);
    VoodooVertex v = {};
    unsigned i;

    s->reg[R_S_SETUP_MODE] = extract32(cmd, 10, 8) |
                             extract32(cmd, 22, 4) << 16;
    for (i = 0; i < count; i++) {
        v.x = cmdfifo_next_float(s);
        v.y = cmdfifo_next_float(s);
        if (cmd & BIT(28)) {
            if (extract32(cmd, 10, 2)) {
                uint32_t argb = cmdfifo_next(s);

                if (cmd & BIT(10)) {
                    v.r = extract32(argb, 16, 8);
                    v.g = extract32(argb, 8, 8);
                    v.b = extract32(argb, 0, 8);
                }
                if (cmd & BIT(11)) {
                    v.a = extract32(argb, 24, 8);
                }
            }
        } else {
            if (cmd & BIT(10)) {
                v.r = cmdfifo_next_float(s);
                v.g = cmdfifo_next_float(s);
                v.b = cmdfifo_next_float(s);
            }
            if (cmd & BIT(11)) {
                v.a = cmdfifo_next_float(s);
            }
        }
        if (cmd & BIT(12)) {
            v.z = cmdfifo_next_float(s);
        }
        if (cmd & BIT(13)) {
            v.wb = v.w0 = v.w1 = cmdfifo_next_float(s);
        }
        if (cmd & BIT(14)) {
            v.w0 = v.w1 = cmdfifo_next_float(s);
        }
        if (cmd & BIT(15)) {
            v.s0 = v.s1 = cmdfifo_next_float(s);
            v.t0 = v.t1 = cmdfifo_next_float(s);
        }
        if (cmd & BIT(16)) {
            v.w1 = cmdfifo_next_float(s);
        }
        if (cmd & BIT(17)) {
            v.s1 = cmdfifo_next_float(s);
            v.t1 = cmdfifo_next_float(s);
        }

        if ((op == 1 && i == 0) || (op == 0 && i % 3 == 0)) {
            start_strip(s, &v);
        } else {
            add_vertex(s, &v);
        }
    }
    cmdfifo_skip(s, extract32(cmd, 29, 3));
}

static void packet_memory(VoodooState *s, uint32_t cmd)
{
    unsigned count = extract32(cmd, 3, 19);
    uint32_t target = extract32(cmdfifo_next(s), 2, 23);

    switch (extract32(cmd, 30, 2)) {
    case 0:     /* linear access to the frame buffer memory */
        voodoo_raster_wait(s);
        for (; count; count--, target++) {
            uint32_t data = cmdfifo_next(s);
            uint32_t pos = (target * 2) & (s->fb_pixels - 1);

            s->fb[pos] = data;
            s->fb[pos + 1] = data >> 16;
        }
        voodoo_front_changed(s);
        break;
    case 2:
        for (; count && !qatomic_read(&s->abort); count--, target++) {
            voodoo_lfb_write(s, extract32(target, 0, 20), cmdfifo_next(s),
                             UINT32_MAX);
        }
        break;
    case 3:
        for (; count && !qatomic_read(&s->abort); count--, target++) {
            voodoo_texture_write(s, extract32(target, 0, 21), cmdfifo_next(s));
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "voodoo2: planar YUV in the command FIFO\n");
        cmdfifo_skip(s, count);
        break;
    }
}

static void cmdfifo_execute(VoodooState *s, uint32_t cmd)
{
    uint32_t target = extract32(cmd, 3, 12);
    unsigned count, i;

    trace_voodoo2_cmdfifo_packet(s->cmdfifo_rdptr * 4, cmd);
    cmdfifo_skip(s, 1);
    switch (extract32(cmd, 0, 3)) {
    case 0:
        switch (extract32(cmd, 3, 3)) {
        case 0:
            break;
        case 3:
            qatomic_set(&s->cmdfifo_rdptr, extract32(cmd, 6, 23));
            break;
        case 4:
            cmdfifo_skip(s, 1);
            /* fall through */
        default:
            qemu_log_mask(LOG_UNIMP, "voodoo2: command FIFO jump 0x%08x\n",
                          cmd);
            break;
        }
        break;
    case 1:
        count = extract32(cmd, 16, 16);
        for (; count && !qatomic_read(&s->abort); count--) {
            cmdfifo_reg_write(s, target, cmdfifo_next(s));
            target += extract32(cmd, 15, 1);
        }
        break;
    case 2:
        for (i = 0; i < 29; i++) {
            if (extract32(cmd, 3 + i, 1)) {
                cmdfifo_reg_write(s, 0x100 | (R_BLT_SRC_BASE + i),
                                  cmdfifo_next(s));
            }
        }
        break;
    case 3:
        packet_vertices(s, cmd);
        break;
    case 4:
        for (i = 0; i < 14; i++) {
            if (extract32(cmd, 15 + i, 1)) {
                cmdfifo_reg_write(s, target + i, cmdfifo_next(s));
            }
        }
        cmdfifo_skip(s, extract32(cmd, 29, 3));
        break;
    case 5:
        packet_memory(s, cmd);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "voodoo2: unknown command FIFO packet 0x%08x\n", cmd);
        break;
    }
}

static void cmdfifo_run(VoodooState *s)
{
    while (s->cmdfifo_depth && !qatomic_read(&s->abort)) {
        /*
         * Read the header only once: a guest can have triangles drawn over
         * the FIFO while this looks at it.
         */
        uint32_t cmd = cmdfifo_peek(s);

        if (s->cmdfifo_depth < packet_words(cmd)) {
            break;
        }
        cmdfifo_execute(s, cmd);
    }
}

/* There cannot be more in the FIFO than fits */
static void cmdfifo_set_depth(VoodooState *s, uint64_t depth)
{
    qatomic_set(&s->cmdfifo_depth,
                MIN(depth, (s->cmdfifo_end - s->cmdfifo_base) / 4));
}

/* The CPU tells how much it has written, if the FIFO does not count itself */
void voodoo2_cmdfifo_bump(VoodooState *s, uint32_t words)
{
    cmdfifo_set_depth(s, (uint64_t)s->cmdfifo_depth + words);
    cmdfifo_run(s);
}

/*
 * The CPU writes a word to the FIFO.  Writes may arrive out of order: the
 * "holes" are the words that are missing below the highest address.
 */
void voodoo2_cmdfifo_write(VoodooState *s, uint32_t offset, uint32_t data)
{
    uint32_t addr = s->cmdfifo_base + offset;
    uint32_t depth = s->cmdfifo_depth;

    if (addr < s->cmdfifo_end && addr / 2 + 1 < s->fb_pixels) {
        s->fb[addr / 2] = data;
        s->fb[addr / 2 + 1] = data >> 16;
    }

    if (!(s->reg[R_FBI_INIT7] & INIT7_CMDFIFO_NO_HOLES)) {
        if (s->cmdfifo_holes == 0 && addr == s->cmdfifo_amin + 4) {
            s->cmdfifo_amin = s->cmdfifo_amax = addr;
            depth++;
        } else if (addr < s->cmdfifo_amin) {
            /* The FIFO wrapped */
            qatomic_set(&s->cmdfifo_holes, s->cmdfifo_holes + offset / 4);
            s->cmdfifo_amin = s->cmdfifo_base;
            s->cmdfifo_amax = addr;
            depth++;
        } else if (addr < s->cmdfifo_amax) {
            qatomic_set(&s->cmdfifo_holes, s->cmdfifo_holes - 1);
            if (s->cmdfifo_holes == 0) {
                depth += (s->cmdfifo_amax - s->cmdfifo_amin) / 4;
                s->cmdfifo_amin = s->cmdfifo_amax;
            }
        } else {
            qatomic_set(&s->cmdfifo_holes, s->cmdfifo_holes +
                        (addr - s->cmdfifo_amax) / 4 - 1);
            s->cmdfifo_amax = addr;
        }
    }
    cmdfifo_set_depth(s, depth);
    cmdfifo_run(s);
}

/* Blitter */

typedef struct Blitter {
    uint32_t command;
    uint32_t src_base, dst_base;    /* in pixels */
    uint32_t src_stride, dst_stride;
    int dst_x, dst_y;
    int width, height;
    int x_dir, y_dir;
} Blitter;

static uint32_t blit_base(uint32_t base, bool tiled)
{
    return tiled ? extract32(base, 0, 10) * 2048 :
                   extract32(base, 0, 22) / 2;
}

static uint32_t blit_stride(uint32_t stride, bool tiled)
{
    /* Tiled memory is laid out linearly here, a tile is 32 pixels wide */
    return tiled ? extract32(stride, 0, 6) * 32 :
                   (extract32(stride, 0, 12) & ~7) / 2;
}

static void blit_setup(const VoodooState *s, Blitter *b)
{
    uint32_t size = s->reg[R_BLT_SIZE];
    int w = sextract32(size, 0, 12);
    int h = sextract32(size, 16, 12);

    b->command = s->reg[R_BLT_COMMAND];
    b->src_base = blit_base(s->reg[R_BLT_SRC_BASE], b->command & BIT(14));
    b->dst_base = blit_base(s->reg[R_BLT_DST_BASE], b->command & BIT(15));
    b->src_stride = blit_stride(s->reg[R_BLT_XY_STRIDES],
                                b->command & BIT(14));
    b->dst_stride = blit_stride(s->reg[R_BLT_XY_STRIDES] >> 16,
                                b->command & BIT(15));
    b->dst_x = extract32(s->reg[R_BLT_DST_XY], 0, 11);
    b->dst_y = extract32(s->reg[R_BLT_DST_XY], 16, 11);
    b->x_dir = w < 0 ? -1 : 1;
    b->y_dir = h < 0 ? -1 : 1;
    b->width = ABS(w) + 1;
    b->height = ABS(h) + 1;
}

static bool in_color_range(uint32_t range, uint16_t pixel)
{
    uint32_t r = extract32(pixel, 11, 5);
    uint32_t g = extract32(pixel, 5, 6);
    uint32_t b = extract32(pixel, 0, 5);

    return r >= extract32(range, 11, 5) && r <= extract32(range, 27, 5) &&
           g >= extract32(range, 5, 6) && g <= extract32(range, 21, 6) &&
           b >= extract32(range, 0, 5) && b <= extract32(range, 16, 5);
}

/* Bit n of @rop is the result for source bit n >> 1, destination bit n & 1 */
static uint16_t apply_rop(unsigned rop, uint16_t src, uint16_t dst)
{
    return (rop & 1 ? ~src & ~dst : 0) | (rop & 2 ? ~src & dst : 0) |
           (rop & 4 ? src & ~dst : 0) | (rop & 8 ? src & dst : 0);
}

static void blit_pixel(VoodooState *s, const Blitter *b, int x, int y,
                       uint16_t src)
{
    uint32_t pos = b->dst_base + y * b->dst_stride + x;
    unsigned rop = 0;

    if (b->command & BIT(16)) {
        uint32_t cx = s->reg[R_BLT_CLIP_X], cy = s->reg[R_BLT_CLIP_Y];

        if (x < (int)extract32(cx, 16, 12) || x >= (int)extract32(cx, 0, 12) ||
            y < (int)extract32(cy, 16, 12) || y >= (int)extract32(cy, 0, 12)) {
            return;
        }
    }
    if (x < 0 || y < 0 || pos >= s->fb_pixels) {
        return;
    }
    if ((b->command & BIT(10)) &&
        in_color_range(s->reg[R_BLT_SRC_CHROMA], src)) {
        rop |= 2;
    }
    if ((b->command & BIT(12)) &&
        in_color_range(s->reg[R_BLT_DST_CHROMA], s->fb[pos])) {
        rop |= 1;
    }
    s->fb[pos] = apply_rop(extract32(s->reg[R_BLT_ROP], rop * 4, 4), src,
                           s->fb[pos]);
}

static void blit_copy(VoodooState *s, const Blitter *b)
{
    int src_x = extract32(s->reg[R_BLT_SRC_XY], 0, 11);
    int src_y = extract32(s->reg[R_BLT_SRC_XY], 16, 11);
    int x, y;

    for (y = 0; y < b->height && !qatomic_read(&s->abort); y++) {
        for (x = 0; x < b->width; x++) {
            int sx = src_x + x * b->x_dir;
            int sy = src_y + y * b->y_dir;
            uint32_t pos = b->src_base + sy * b->src_stride + sx;
            uint16_t src = 0;

            if (sx >= 0 && sy >= 0 && pos < s->fb_pixels) {
                src = s->fb[pos];
            }
            blit_pixel(s, b, b->dst_x + x * b->x_dir, b->dst_y + y * b->y_dir,
                       src);
        }
    }
}

static void blit_fill(VoodooState *s, const Blitter *b)
{
    int x, y;

    for (y = 0; y < b->height && !qatomic_read(&s->abort); y++) {
        for (x = 0; x < b->width; x++) {
            blit_pixel(s, b, b->dst_x + x * b->x_dir, b->dst_y + y * b->y_dir,
                       s->reg[R_BLT_COLOR]);
        }
    }
}

/*
 * The SGRAM fill works on pages of 4 KiB in units of 8 bytes.  A page is two
 * tiles of 32x32 pixels side by side, so a part of a page is a number of lines
 * and not of consecutive pixels.  Drivers use that to clear the last lines of
 * a buffer whose height is not a multiple of 32.
 */
static void blit_fast_fill(VoodooState *s, const Blitter *b)
{
    const uint32_t buffers[] = {
        s->rgb_offset[0], s->rgb_offset[1], s->rgb_offset[2], s->aux_offset
    };
    uint32_t page = extract32(s->reg[R_BLT_DST_XY], 16, 10);
    uint32_t start = extract32(s->reg[R_BLT_DST_XY], 0, 9);
    uint32_t end = MIN(start + b->width, 512);
    uint32_t columns = s->row_pixels / 32;
    int y;

    for (y = 0; y < b->height; y++, page++) {
        uint32_t base = 0, unit;
        bool tiled = false;
        int i;

        /* The buffers follow each other, and all have the same size */
        for (i = 0; i < ARRAY_SIZE(buffers); i++) {
            if (buffers[i] != VOODOO_NO_BUFFER &&
                page * 2048 >= buffers[i] &&
                page * 2048 < buffers[i] + s->rgb_offset[1]) {
                base = buffers[i];
                tiled = columns != 0;
            }
        }
        for (unit = start; unit < end; unit++) {
            uint32_t pos = page * 2048 + unit * 4;

            if (tiled) {
                uint32_t tile = (page - base / 2048) * 2 +
                                extract32(unit, 3, 1);
                uint32_t line = tile / columns * 32 + unit / 16;

                pos = base + line * s->row_pixels + tile % columns * 32 +
                      extract32(unit, 0, 3) * 4;
            }
            if (pos + 4 > s->fb_pixels) {
                continue;
            }
            for (i = 0; i < 4; i++) {
                s->fb[pos + i] = s->reg[R_BLT_COLOR];
            }
        }
    }
}

void voodoo2_blit_start(VoodooState *s)
{
    Blitter b;

    blit_setup(s, &b);
    voodoo_raster_wait(s);
    s->blt_active = false;
    switch (extract32(b.command, 0, 3)) {
    case 0:
        blit_copy(s, &b);
        break;
    case 1:
        /* The pixels arrive through bltData */
        s->blt_active = true;
        s->blt_x = s->blt_y = 0;
        break;
    case 2:
        blit_fill(s, &b);
        break;
    case 3:
        blit_fast_fill(s, &b);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "voodoo2: unknown blit 0x%08x\n",
                      b.command);
        break;
    }
    voodoo_front_changed(s);
}

static void blit_data_pixel(VoodooState *s, const Blitter *b, uint16_t src)
{
    blit_pixel(s, b, b->dst_x + (int)s->blt_x * b->x_dir,
               b->dst_y + (int)s->blt_y * b->y_dir, src);
    s->blt_x++;
}

void voodoo2_blit_data(VoodooState *s, uint32_t data)
{
    uint32_t color = s->reg[R_BLT_COLOR];
    unsigned lanes, format;
    Blitter b;
    int i;

    if (!s->blt_active) {
        return;
    }
    blit_setup(s, &b);
    voodoo_raster_wait(s);
    if (b.command & BIT(8)) {
        data = bswap32(data);
    }
    if (b.command & BIT(9)) {
        data = ror32(data, 16);
    }
    lanes = extract32(b.command, 6, 2);
    format = extract32(b.command, 3, 3);

    switch (format) {
    case 0:
    case 1:
        for (i = 0; i < 32 && s->blt_x < b.width; i++) {
            /* The leftmost pixel is the most significant bit of a byte */
            blit_data_pixel(s, &b, data & BIT(i ^ 7) ? color : color >> 16);
        }
        break;
    case 2:
        for (i = 0; i < 2 && s->blt_x < b.width; i++, data >>= 16) {
            uint16_t v = data;

            if (lanes & 1) {
                v = extract32(v, 0, 5) << 11 | (v & 0x7e0) |
                    extract32(v, 11, 5);
            }
            blit_data_pixel(s, &b, v);
        }
        break;
    default:
    {
        static const uint32_t dither[] = {
            0, FBZ_DITHER | FBZ_DITHER_2X2, FBZ_DITHER
        };

        if (lanes & 2) {
            data >>= 8;
        }
        if (lanes & 1) {
            data = bswap32(data) >> 8;
        }
        blit_data_pixel(s, &b,
                        voodoo_dither_pixel(data, dither[MIN(format, 5) - 3],
                                            b.dst_x + (int)s->blt_x * b.x_dir,
                                            b.dst_y + (int)s->blt_y * b.y_dir));
        break;
    }
    }

    if (s->blt_x >= b.width) {
        s->blt_x = 0;
        if (++s->blt_y >= b.height) {
            s->blt_active = false;
        }
    }
    voodoo_front_changed(s);
}
