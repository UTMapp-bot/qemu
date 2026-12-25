/*
 * ATI R300 reference renderer
 *
 * Draws on the CPU, one quad of pixels at a time. It is the renderer of hosts
 * without a supported GPU, and what the tests hold the others against, so it
 * is written to be read rather than to be fast.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "r300.h"

#define SUBPIXEL        16

struct R300Renderer {
    uint8_t *vram;
    uint32_t zpass;
    uint8_t *stage[R300_NUM_TEX];
    unsigned num_stages;
};

/* ---- pixels ---- */

static void store_half(uint8_t *p, float f)
{
    int e;
    uint32_t sign = signbit(f) ? 0x8000 : 0, m;

    f = fabsf(f);
    if (isnan(f)) {
        m = 0x7e00;
    } else if (f >= 65520.0f) {
        m = 0x7c00;
    } else if (f < ldexpf(1, -14)) {
        m = lrintf(ldexpf(f, 24));
    } else {
        f = frexpf(f, &e);
        m = ((e + 14) << 10) + lrintf((f * 2 - 1) * 1024);
    }
    stw_le_p(p, sign | m);
}

/* widths of the channels in a pixel of up to 32 bits, from bit 0 up */
static const uint8_t cb_bits[CBV__MAX][4] = {
    [CBV_8888] = { 8, 8, 8, 8 }, [CBV_565] = { 5, 6, 5 },
    [CBV_1555] = { 5, 5, 5, 1 }, [CBV_4444] = { 4, 4, 4, 4 },
    [CBV_I8] = { 8 }, [CBV_UV88] = { 8, 8 }, [CBV_16] = { 16 },
    [CBV_16_16] = { 16, 16 }, [CBV_16_16_16_16] = { 16, 16, 16, 16 },
};

/* the channel C0 to C3 each of them holds */
static const uint8_t cb_order[CBV__MAX][4] = {
    [CBV_8888] = { 0, 1, 2, 3 }, [CBV_565] = { 0, 1, 2 },
    [CBV_1555] = { 0, 1, 2, 3 }, [CBV_4444] = { 0, 1, 2, 3 },
    [CBV_I8] = { 2 }, [CBV_UV88] = { 2, 0 }, [CBV_16] = { 0 },
    [CBV_16_16] = { 0, 1 }, [CBV_16_16_16_16] = { 0, 1, 2, 3 },
};

static uint64_t load_bits(const uint8_t *p, unsigned bpp)
{
    return bpp == 1 ? *p : bpp == 2 ? lduw_le_p(p) :
           bpp == 4 ? ldl_le_p(p) : ldq_le_p(p);
}

static void store_bits(uint8_t *p, unsigned bpp, uint64_t v)
{
    switch (bpp) {
    case 1:
        *p = v;
        break;
    case 2:
        stw_le_p(p, v);
        break;
    case 4:
        stl_le_p(p, v);
        break;
    default:
        stq_le_p(p, v);
        break;
    }
}

static void cb_load(R300CbView view, const uint8_t *p, float c[4])
{
    uint64_t v;

    c[0] = c[1] = c[2] = 0.0f;
    c[3] = 1.0f;
    if (view == CBV_32F_32F) {
        memcpy(&c[0], p, 4);
        memcpy(&c[2], p + 4, 4);
        return;
    }
    if (r300_cb_is_float(view)) {
        bool wide = view >= CBV_32F;
        unsigned size = wide ? 4 : 2;

        for (int i = 0; i < r300_cb_bpp(view) / size; i++) {
            if (wide) {
                memcpy(&c[i], p + 4 * i, 4);
            } else {
                c[i] = r300_half(lduw_le_p(p + 2 * i));
            }
        }
        return;
    }
    v = load_bits(p, r300_cb_bpp(view));
    for (int i = 0; i < 4 && cb_bits[view][i]; i++) {
        uint32_t max = (1u << cb_bits[view][i]) - 1;

        c[cb_order[view][i]] = (float)(v & max) / max;
        v >>= cb_bits[view][i];
    }
    if (view == CBV_I8) {
        c[0] = c[1] = c[3] = c[2];
    } else if (view == CBV_UV88) {
        c[1] = c[2];
        c[3] = c[0];
    }
}

static void cb_store(R300CbView view, uint8_t *p, const float c[4])
{
    uint64_t v = 0;
    unsigned shift = 0;

    if (view == CBV_32F_32F) {
        memcpy(p, &c[0], 4);
        memcpy(p + 4, &c[2], 4);
        return;
    }
    if (r300_cb_is_float(view)) {
        bool wide = view >= CBV_32F;
        unsigned size = wide ? 4 : 2;

        for (int i = 0; i < r300_cb_bpp(view) / size; i++) {
            if (wide) {
                memcpy(p + 4 * i, &c[i], 4);
            } else {
                store_half(p + 2 * i, c[i]);
            }
        }
        return;
    }
    for (int i = 0; i < 4 && cb_bits[view][i]; i++) {
        uint32_t max = (1u << cb_bits[view][i]) - 1;
        float f = fminf(fmaxf(c[cb_order[view][i]], 0.0f), 1.0f);

        v |= (uint64_t)lrintf(f * max) << shift;
        shift += cb_bits[view][i];
    }
    store_bits(p, r300_cb_bpp(view), v);
}

/* ---- blending; colours are in the order C0 to C3, so alpha is last ---- */

static float blend_factor(unsigned f, int c, const float *s, const float *d,
                          const float *k)
{
    switch (f) {
    case 32:
        return 0.0f;
    case 34:
        return s[c];
    case 35:
        return 1.0f - s[c];
    case 36:
        return d[c];
    case 37:
        return 1.0f - d[c];
    case 38:
        return s[3];
    case 39:
        return 1.0f - s[3];
    case 40:
        return d[3];
    case 41:
        return 1.0f - d[3];
    case 42:
        return c == 3 ? 1.0f : fminf(s[3], 1.0f - d[3]);
    case 43:
        return k[c];
    case 44:
        return 1.0f - k[c];
    case 45:
        return k[3];
    case 46:
        return 1.0f - k[3];
    default:
        return 1.0f;
    }
}

static float blend_combine(unsigned fcn, float s, float sf, float d, float df)
{
    float r;

    switch (fcn & 7) {
    case 4:
        return fminf(s, d);
    case 5:
        return fmaxf(s, d);
    case 0:
    case 1:
        r = s * sf + d * df;
        break;
    case 2:
    case 3:
        r = s * sf - d * df;
        break;
    default:
        r = d * df - s * sf;
        break;
    }
    return fcn & 1 ? r : fminf(fmaxf(r, 0.0f), 1.0f);
}

/* RB3D_CBLEND.DISCARD_SRC_PIXELS */
static bool blend_discard(uint32_t cblend, const float s[4])
{
    bool rgb0 = s[0] == 0 && s[1] == 0 && s[2] == 0;
    bool rgb1 = s[0] == 1 && s[1] == 1 && s[2] == 1;

    switch ((cblend >> 3) & 7) {
    case 1:
        return s[3] == 0;
    case 2:
        return rgb0;
    case 3:
        return rgb0 && s[3] == 0;
    case 4:
        return s[3] == 1;
    case 5:
        return rgb1;
    case 6:
        return rgb1 && s[3] == 1;
    default:
        return false;
    }
}

static void write_color(const R300FsUniforms *u, R300CbView view, uint8_t *p,
                        const float sel[4], uint32_t chanmask)
{
    float s[4], d[4], r[4], k[4];
    bool fp = r300_cb_is_float(view);

    cb_load(view, p, d);
    for (int i = 0; i < 4; i++) {
        s[i] = fp ? sel[i] : fminf(fmaxf(sel[i], 0.0f), 1.0f);
    }
    memcpy(r, s, sizeof(r));
    if ((u->rop & 4) && !fp) {
        uint8_t a[16], b[16];
        unsigned code = (u->rop >> 8) & 0xf;

        cb_store(view, a, s);
        memcpy(b, p, r300_cb_bpp(view));
        for (int i = 0; i < r300_cb_bpp(view); i++) {
            a[i] = (code & 8 ? a[i] & b[i] : 0) |
                   (code & 4 ? a[i] & ~b[i] : 0) |
                   (code & 2 ? ~a[i] & b[i] : 0) |
                   (code & 1 ? ~a[i] & ~b[i] : 0);
        }
        cb_load(view, a, r);
    } else if ((u->cblend & 1) && !fp) {
        if (blend_discard(u->cblend, s)) {
            return;
        }
        /* the constant of the one channel formats is the green one */
        for (int i = 0; i < 4; i++) {
            k[i] = u->blend_color[view == CBV_I8 ? 1 : i];
        }
        for (int i = 0; i < 4; i++) {
            uint32_t bl = i == 3 ? u->ablend : u->cblend;

            r[i] = blend_combine(bl >> 12, s[i],
                                 blend_factor((bl >> 16) & 63, i, s, d, k),
                                 d[i],
                                 blend_factor((bl >> 24) & 63, i, s, d, k));
        }
    }
    for (int i = 0; i < 4; i++) {
        r[i] = (chanmask >> i) & 1 ? r[i] : d[i];
    }
    cb_store(view, p, r);
}

/* ---- depth and stencil ---- */

static bool compare(unsigned func, uint32_t a, uint32_t b)
{
    switch (func & 7) {
    case 0:
        return false;
    case 1:
        return a < b;
    case 2:
        return a <= b;
    case 3:
        return a == b;
    case 4:
        return a >= b;
    case 5:
        return a > b;
    case 6:
        return a != b;
    default:
        return true;
    }
}

static uint32_t stencil_op(unsigned op, uint32_t s, uint32_t ref)
{
    switch (op & 7) {
    case 1:
        return 0;
    case 2:
        return ref;
    case 3:
        return MIN(s + 1, 255);
    case 4:
        return s ? s - 1 : 0;
    case 5:
        return ~s & 0xff;
    case 6:
        return (s + 1) & 0xff;
    case 7:
        return (s - 1) & 0xff;
    default:
        return s;
    }
}

static bool depth_test(const R300FsUniforms *u, uint8_t *p, unsigned bpp,
                       float depth, float offset, bool front)
{
    uint32_t max = bpp == 2 ? 0xffff : 0xffffff;
    uint32_t w = bpp == 2 ? lduw_le_p(p) : ldl_le_p(p);
    uint32_t zold = bpp == 2 ? w : w >> 8, sold = bpp == 2 ? 0 : w & 0xff;
    uint32_t ref = u->zrefmask & 0xff, mask = (u->zrefmask >> 8) & 0xff;
    uint32_t wmask = (u->zrefmask >> 16) & 0xff, z = zold, s = sold, znew;
    uint32_t sf = u->zscntl >> (!front && (u->zcntl & ZB_STENCIL_FRONT_BACK) ?
                                15 : 3);
    bool sten = (u->zcntl & ZB_STENCIL_ENABLE) && bpp == 4, pass = false;
    bool zen = u->zcntl & ZB_Z_ENABLE;
    double zi = rint(fmin(fmax(depth, 0), 1) * max) +
                rint(offset * (double)max);

    if (u->flags & R300_U_ZCLEAR) {
        if (bpp == 2) {
            stw_le_p(p, u->zclear);
        } else {
            stl_le_p(p, u->zclear);
        }
        return true;
    }
    znew = fmin(fmax(zi, 0), max);
    if (sten && !compare(sf, ref & mask, sold & mask)) {
        s = stencil_op(sf >> 3, sold, ref);
    } else if (!zen || compare(u->zscntl, znew, zold)) {
        pass = true;
        if (zen && (u->zcntl & ZB_Z_WRITE_ENABLE)) {
            z = znew;
        }
        if (sten) {
            s = stencil_op(sf >> 6, sold, ref);
        }
    } else if (sten) {
        s = stencil_op(sf >> 9, sold, ref);
    }
    if (bpp == 2) {
        stw_le_p(p, z);
    } else {
        stl_le_p(p, z << 8 | (sold & ~wmask) | (s & wmask));
    }
    return pass;
}

/* ---- fragments ---- */

/* instructions for pixels that one draw may cost, or a few seconds */
#define PS_BUDGET       (256ull << 20)

typedef struct SoftDraw {
    R300Renderer *r;
    const R300Draw *d;
    unsigned nv;                    /* floats per vertex after the position */
    uint64_t budget;                /* see PS_BUDGET */
} SoftDraw;

static void soft_sample(void *opaque, unsigned unit, const float coord[4][4],
                        const float lod_bias[4], float out[4][4])
{
    SoftDraw *sd = opaque;
    const R300Texture *t = &sd->d->tex[unit];

    if (sd->d->fs.unit[unit].dim == R300_DIM_NONE) {
        memset(out, 0, 4 * sizeof(*out));
        return;
    }
    r300_tex_sample(t, t->data ? t->data : sd->r->vram + t->vram_off, coord,
                    lod_bias, out);
}

static bool alpha_test(uint32_t func, float a)
{
    unsigned ref = func & 0xff;
    unsigned alpha = lrintf(a * 255);   /* the test has eight bits */

    if (!(func & (1u << 11))) {
        return true;
    }
    switch ((func >> 8) & 7) {
    case 0:
        return false;
    case 1:
        return alpha < ref;
    case 2:
        return alpha == ref;
    case 3:
        return alpha <= ref;
    case 4:
        return alpha > ref;
    case 5:
        return alpha != ref;
    case 6:
        return alpha >= ref;
    default:
        return true;
    }
}

static float fog_factor(const R300FsUniforms *u, float f)
{
    switch ((u->fog_blend >> 1) & 3) {
    case 0:
        f = 1.0f - f;
        break;
    case 1:
        f = expf(-f);
        break;
    case 2:
        f = expf(-f * f);
        break;
    default:
        return u->fog_color[3];
    }
    return fminf(fmaxf(f, 0.0f), 1.0f);
}

/* attr is { fog, 0, 0, 0 } and the varyings */
static void shade_quad(SoftDraw *sd, int x, int y, unsigned cover,
                       const float z[4], float offset,
                       const float attr[4][1 + R300_MAX_VARYINGS][4],
                       bool front)
{
    const R300Draw *d = sd->d;
    const R300FsUniforms *u = &d->u;
    float vary[4][R300_MAX_VARYINGS][4];
    R300FsResult res[4];

    for (int i = 0; i < 4; i++) {
        memcpy(vary[i], attr[i][1], sizeof(vary[i]));
    }
    r300_fs_run(&d->fs, u->consts, vary, z, soft_sample, sd, res);
    for (int i = 0; i < 4; i++) {
        int px = x + (i & 1), py = y + (i >> 1);
        unsigned clip = 0;

        if (!((cover >> i) & 1) || res[i].kill) {
            continue;
        }
        for (int k = 0; k < 4; k++) {
            const int32_t *r = u->cliprect[k];

            clip |= (px >= r[0] && py >= r[1] && px <= r[2] &&
                     py <= r[3]) << k;
        }
        if (!((u->clip_rule >> clip) & 1)) {
            continue;
        }
        if (u->fog_blend & 1) {
            float f = fog_factor(u, attr[i][0][0]);

            for (int k = 0; k < R300_NUM_TARGETS; k++) {
                for (int c = 0; c < 3; c++) {
                    res[i].color[k][c] = u->fog_color[c] +
                        (res[i].color[k][c] - u->fog_color[c]) * f;
                }
            }
        }
        if (!alpha_test(u->alpha_func,
                        fminf(fmaxf(res[i].color[0][3], 0), 1))) {
            continue;
        }
        if (d->fs.depth_bpp &&
            !depth_test(u, sd->r->vram + d->depth.vram_off +
                        py * d->depth.pitch + px * d->fs.depth_bpp,
                        d->fs.depth_bpp,
                        d->fs.writes_depth ? res[i].depth : z[i], offset,
                        front)) {
            continue;
        }
        sd->r->zpass += !!(u->flags & R300_U_COUNT);
        for (int k = 0; k < d->fs.num_targets; k++) {
            const float *c = res[i].color[d->fs.target_src[k]];
            float sel[4];

            for (int n = 0; n < 4; n++) {
                /* A, R, G, B */
                sel[n] = c[(u->out_sel[k][n] + 3) & 3];
            }
            write_color(u, d->target[k].view, sd->r->vram +
                        d->target[k].vram_off + py * d->target[k].pitch +
                        px * r300_cb_bpp(d->target[k].view), sel,
                        r300_cb_mask(d->target[k].view, u->chanmask));
        }
    }
}

/* ---- triangles ---- */

#define MAX_ATTR    ((3 + R300_MAX_VARYINGS) * 4 + 8)

typedef struct SoftVertex {
    float v[MAX_ATTR];              /* x, y, z, w, fog..., clip distances */
} SoftVertex;

static int64_t edge(const int64_t a[2], const int64_t b[2], int64_t x,
                    int64_t y)
{
    return (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
}

static void raster_triangle(SoftDraw *sd, const SoftVertex *v[3])
{
    const R300Draw *d = sd->d;
    int64_t p[3][2], area;
    float iw[3], z[3], slope, dzdx, dzdy, offset = 0.0f;
    int x0, y0, x1, y1;
    uint64_t cost;
    bool ccw, front;

    for (int i = 0; i < 3; i++) {
        float x, y;

        iw[i] = 1.0f / v[i]->v[3];
        x = (v[i]->v[0] * iw[i] + 1) * (R300_MAX_DIM / 2);
        y = (1 - v[i]->v[1] * iw[i]) * (R300_MAX_DIM / 2);
        z[i] = v[i]->v[2] * iw[i];
        /* clipped to a guard band: see clip_and_draw() */
        p[i][0] = lrintf(x * SUBPIXEL);
        p[i][1] = lrintf(y * SUBPIXEL);
    }
    area = edge(p[0], p[1], p[2][0], p[2][1]);
    if (!area) {
        return;
    }
    ccw = area < 0;                     /* y points down here */
    front = ccw == !(d->cull & 4);
    if ((d->cull >> !front) & 1) {
        return;
    }
    if (area < 0) {
        const SoftVertex *t = v[1];
        float f;

        v[1] = v[2];
        v[2] = t;
        f = iw[1], iw[1] = iw[2], iw[2] = f;
        f = z[1], z[1] = z[2], z[2] = f;
        for (int i = 0; i < 2; i++) {
            int64_t q = p[1][i];

            p[1][i] = p[2][i];
            p[2][i] = q;
        }
        area = -area;
    }
    dzdx = ((z[1] - z[0]) * (p[2][1] - p[0][1]) -
            (z[2] - z[0]) * (p[1][1] - p[0][1])) * SUBPIXEL / area;
    dzdy = ((z[2] - z[0]) * (p[1][0] - p[0][0]) -
            (z[1] - z[0]) * (p[2][0] - p[0][0])) * SUBPIXEL / area;
    slope = fmaxf(fabsf(dzdx), fabsf(dzdy));
    if ((d->u.flags >> !front) & 1) {
        offset = d->u.poly_offset[front ? 0 : 2] * slope +
                 d->u.poly_offset[front ? 1 : 3];
    }

    x0 = MIN(MIN(p[0][0], p[1][0]), p[2][0]) >> 4;
    y0 = MIN(MIN(p[0][1], p[1][1]), p[2][1]) >> 4;
    x1 = MAX(MAX(p[0][0], p[1][0]), p[2][0]) >> 4;
    y1 = MAX(MAX(p[0][1], p[1][1]), p[2][1]) >> 4;
    x0 = MAX(x0, (int)d->scissor[0]) & ~1;
    y0 = MAX(y0, (int)d->scissor[1]) & ~1;
    x1 = MIN(x1, (int)d->scissor[2] - 1);
    y1 = MIN(y1, (int)d->scissor[3] - 1);

    if (x0 > x1 || y0 > y1) {
        return;
    }
    /* the caller waits, so do not start what takes too long */
    cost = (uint64_t)(x1 - x0 + 1) * (y1 - y0 + 1) *
           (8 + d->fs.num_alu + 4 * d->fs.num_tex);
    if (cost > sd->budget) {
        sd->budget = 0;
        return;
    }
    sd->budget -= cost;

    for (int y = y0; y <= y1; y += 2) {
        for (int x = x0; x <= x1; x += 2) {
            float attr[4][1 + R300_MAX_VARYINGS][4] = { 0 }, zq[4];
            unsigned cover = 0;

            for (int i = 0; i < 4; i++) {
                int px = x + (i & 1), py = y + (i >> 1);
                int64_t sx = px * SUBPIXEL + SUBPIXEL / 2;
                int64_t sy = py * SUBPIXEL + SUBPIXEL / 2;
                float b[3], w = 0;
                bool in = px >= d->scissor[0] && px < d->scissor[2] &&
                          py >= d->scissor[1] && py < d->scissor[3];

                for (int k = 0; k < 3; k++) {
                    const int64_t *e0 = p[(k + 1) % 3], *e1 = p[(k + 2) % 3];
                    int64_t e = edge(e0, e1, sx, sy);
                    /* pixels on a top or left edge belong to the triangle */
                    bool tl = e1[1] < e0[1] ||
                              (e1[1] == e0[1] && e1[0] > e0[0]);

                    in &= e > 0 || (e == 0 && tl);
                    b[k] = (float)e / area;
                }
                cover |= in << i;
                zq[i] = b[0] * z[0] + b[1] * z[1] + b[2] * z[2];
                for (int k = 0; k < 3; k++) {
                    b[k] *= iw[k];
                    w += b[k];
                }
                for (int a = 0; a < sd->nv; a++) {
                    attr[i][a / 4][a % 4] = (b[0] * v[0]->v[4 + a] +
                                             b[1] * v[1]->v[4 + a] +
                                             b[2] * v[2]->v[4 + a]) / w;
                }
            }
            if (cover) {
                shade_quad(sd, x, y, cover, zq, offset, attr, front);
            }
        }
    }
}

/* Distance to clip plane n: near, far, w, the guard band, the user's. */
static float clip_dist(const SoftDraw *sd, const SoftVertex *s, int n)
{
    const float *v = s->v;

    switch (n) {
    case 0:
        return v[2];
    case 1:
        return v[3] - v[2];
    case 2:
        return v[3] - 1e-6f;
    case 3:
        return 8 * v[3] + v[0];
    case 4:
        return 8 * v[3] - v[0];
    case 5:
        return 8 * v[3] + v[1];
    case 6:
        return 8 * v[3] - v[1];
    default:
        return v[4 + sd->nv + n - 7];
    }
}

/*
 * A plane adds one vertex to a convex polygon. But the distances to the planes
 * can be anything, and then a plane can add more.
 */
#define CLIP_VERTICES   (3 + 7 + 6)

static void clip_and_draw(SoftDraw *sd, const SoftVertex *tri)
{
    SoftVertex buf[2][CLIP_VERTICES];
    unsigned n = 3, cur = 0, planes = 7;
    unsigned total = 4 + sd->nv;

    if (sd->d->fs.clip_planes) {
        planes += 6;
        total += 8;
    }
    memcpy(buf[0], tri, 3 * sizeof(*tri));
    for (int k = 0; k < planes && n >= 3; k++) {
        SoftVertex *in = buf[cur], *out = buf[!cur];
        unsigned m = 0;

        for (unsigned i = 0; i < n; i++) {
            SoftVertex *a = &in[i], *b = &in[(i + 1) % n];
            float da = clip_dist(sd, a, k), db = clip_dist(sd, b, k);

            if (m + 2 > CLIP_VERTICES) {
                return;                 /* not a polygon any more */
            }
            if (da >= 0) {
                out[m++] = *a;
            }
            if ((da >= 0) != (db >= 0)) {
                float t = da / (da - db);

                for (int j = 0; j < total; j++) {
                    out[m].v[j] = a->v[j] + (b->v[j] - a->v[j]) * t;
                }
                m++;
            }
        }
        n = m;
        cur = !cur;
    }
    for (unsigned i = 2; i < n; i++) {
        const SoftVertex *v[3] = { &buf[cur][0], &buf[cur][i - 1],
                                   &buf[cur][i] };

        raster_triangle(sd, v);
    }
}

/* Draws are finished when they return; what is left are staged texels. */
static void soft_finish(R300Renderer *r)
{
    while (r->num_stages) {
        g_free(r->stage[--r->num_stages]);
    }
}

static void soft_draw(R300Renderer *r, const R300Draw *d)
{
    SoftDraw sd = {
        .r = r, .d = d, .nv = 4 + 4 * d->fs.num_varyings, .budget = PS_BUDGET,
    };
    size_t size = d->stride * 4 * sizeof(float);
    uint32_t i;

    assert(!d->vs && size <= sizeof(SoftVertex));
    for (i = 0; i + 2 < d->num_tri_indices; i += 3) {
        SoftVertex v[3];
        bool finite = true;

        for (int k = 0; k < 3; k++) {
            memcpy(&v[k], d->verts[(size_t)d->indices[i + k] * d->stride],
                   size);
            for (int c = 0; c < 4; c++) {
                finite &= isfinite(v[k].v[c]);
            }
        }
        if (finite) {
            clip_and_draw(&sd, v);
        }
    }
    for (i = d->num_tri_indices;
         i + 1 < d->num_tri_indices + d->num_line_indices; i += 2) {
        /* as a quad one pixel wide, like the host's line rasterizer */
        SoftVertex v[4], t[3];
        float dx, dy, ox, oy;

        for (int k = 0; k < 4; k++) {
            memcpy(&v[k], d->verts[(size_t)d->indices[i + k / 2] * d->stride],
                   size);
        }
        if (!(v[0].v[3] > 0) || !(v[2].v[3] > 0)) {
            continue;
        }
        dx = v[2].v[0] / v[2].v[3] - v[0].v[0] / v[0].v[3];
        dy = v[2].v[1] / v[2].v[3] - v[0].v[1] / v[0].v[3];
        ox = fabsf(dx) >= fabsf(dy) ? 0 : 1.0f / R300_MAX_DIM;
        oy = fabsf(dx) >= fabsf(dy) ? 1.0f / R300_MAX_DIM : 0;
        if (!isfinite(dx) || !isfinite(dy)) {
            continue;
        }
        for (int k = 0; k < 4; k++) {
            float s = (k == 0 || k == 3 ? -1 : 1) * v[k].v[3];

            v[k].v[0] += ox * s;
            v[k].v[1] += oy * s;
        }
        t[0] = v[0], t[1] = v[1], t[2] = v[2];
        clip_and_draw(&sd, t);
        t[1] = v[2], t[2] = v[3];
        clip_and_draw(&sd, t);
    }
    soft_finish(r);
}

static R300Renderer *soft_create(uint8_t *vram, size_t size, Error **errp)
{
    R300Renderer *r = g_new0(R300Renderer, 1);

    r->vram = vram;
    return r;
}

static void soft_destroy(R300Renderer *r)
{
    soft_finish(r);
    g_free(r);
}

static uint8_t *soft_stage(R300Renderer *r, size_t len, void **handle)
{
    uint8_t *p = g_try_malloc(len);

    *handle = NULL;
    if (p && r->num_stages < ARRAY_SIZE(r->stage)) {
        r->stage[r->num_stages++] = p;
        return p;
    }
    g_free(p);
    return NULL;
}

static uint32_t soft_zpass(R300Renderer *r, uint32_t reset_to)
{
    uint32_t v = r->zpass;

    r->zpass = reset_to;
    return v;
}

const R300RendererOps r300_soft_ops = {
    .name = "software",
    .create = soft_create,
    .destroy = soft_destroy,
    .stage = soft_stage,
    .draw = soft_draw,
    .finish = soft_finish,
    .zpass = soft_zpass,
};
