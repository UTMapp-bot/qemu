/*
 * ATI R300 textures: registers, memory layout, texel formats, filtering
 *
 * Tiling is not modelled: the texture units, the render backends, the 2D
 * engine and the surface registers all treat tiled surfaces as linear ones of
 * the same pitch, so everyone agrees on where a texel is. The alignment that
 * tiling asks for does shape the layout of mipmaps, though.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/units.h"
#include "r300.h"

/* no texture of a card with 256 MiB is larger */
#define TEX_MAX_BYTES   (512 * MiB)

unsigned r300_tex_bpp(unsigned format, bool *block)
{
    *block = false;
    switch (format) {
    case TXF_X8:
    case TXF_Y4X4:
    case TXF_Z3Y3X2:
        return 1;
    case TXF_X16:
    case TXF_Y8X8:
    case TXF_Z5Y6X5:
    case TXF_Z6Y5X5:
    case TXF_W4Z4Y4X4:
    case TXF_W1Z5Y5X5:
    case TXF_CXV8U8:
    case TXF_VYUY422:
    case TXF_YVYU422:
    case TXF_16_MPEG:
    case TXF_16F:
        return 2;
    case TXF_Y16X16:
    case TXF_Z11Y11X10:
    case TXF_Z10Y11X11:
    case TXF_W8Z8Y8X8:
    case TXF_W2Z10Y10X10:
    case TXF_AVYU444:
    case TXF_16_16_MPEG:
    case TXF_16F_16F:
    case TXF_32F:
        return 4;
    case TXF_W16Z16Y16X16:
    case TXF_16F_16F_16F_16F:
    case TXF_32F_32F:
        return 8;
    case TXF_32F_32F_32F_32F:
        return 16;
    case TXF_DXT1:
        *block = true;
        return 8;
    case TXF_DXT3:
    case TXF_DXT5:
        *block = true;
        return 16;
    default:
        return 0;
    }
}

static bool tex_layout(R300Texture *t, uint32_t txo, bool macro_switch,
                       uint32_t pitch0)
{
    /* texels a tile is wide and high, by log2 of the bytes per texel */
    static const uint8_t micro_align[5][2] = {
        { 8, 4 }, { 8, 2 }, { 4, 2 }, { 2, 2 }, { 2, 1 },
    };
    static const uint16_t macro_align[2][5][2] = {
        { { 256, 8 }, { 128, 8 }, { 64, 8 }, { 32, 8 }, { 16, 8 } },
        { { 64, 32 }, { 64, 16 }, { 32, 16 }, { 16, 16 }, { 16, 8 } },
    };
    bool block, macro = txo & 4;
    unsigned micro = (txo >> 3) & 3;
    unsigned bpp = r300_tex_bpp(t->format, &block);
    unsigned l2 = ctz32(bpp);
    bool pot = t->levels > 1 || t->dim;
    uint64_t off = 0;

    for (unsigned l = 0; l < t->levels; l++) {
        uint32_t w = r300_minify(t->width, l), h = r300_minify(t->height, l);
        uint32_t aw = MAX(32 / bpp, 1), ah = 1, pitch;

        if (pot) {
            h = pow2ceil(h);
        }
        if (block) {
            w = DIV_ROUND_UP(w, 4);
            h = DIV_ROUND_UP(h, 4);
        } else {
            unsigned mw = macro_align[micro != 0][l2][0];
            unsigned mh = macro_align[micro != 0][l2][1];

            if (macro && (macro_switch ? w >= mw && h >= mh
                                       : w > mw && h > mh)) {
                aw = mw;
                ah = mh;
            } else if (micro == 2 && bpp == 2) {
                aw = ah = 4;
            } else if (micro) {
                aw = micro_align[l2][0];
                ah = micro_align[l2][1];
            }
        }
        pitch = l == 0 && pitch0 ? pitch0 : ROUND_UP(w, aw) * bpp;
        t->level_off[l] = off;
        t->level_pitch[l] = pitch;
        t->level_slice[l] = pitch * ROUND_UP(h, ah);
        off += (uint64_t)t->level_slice[l] * r300_tex_slices(t, l);
        if (off > TEX_MAX_BYTES) {
            return false;
        }
    }
    t->size = off;
    return true;
}

static float unorm(uint32_t v, unsigned shift, unsigned bits, bool is_signed)
{
    uint32_t mask = (1u << bits) - 1, x = (v >> shift) & mask;

    if (is_signed) {
        int32_t s = (int32_t)(x << (32 - bits)) >> (32 - bits);

        return fmaxf((float)s / (mask >> 1), -1.0f);
    }
    return (float)x / mask;
}

static float f32(uint32_t v)
{
    union { uint32_t u; float f; } x = { .u = v };

    return x.f;
}

/* BT.601, video range */
static void yuv_to_rgb(float y, float u, float v, float c[4])
{
    y = 1.164f * (y - 16 / 255.0f);
    u -= 128 / 255.0f;
    v -= 128 / 255.0f;
    c[0] = y + 1.596f * v;
    c[1] = y - 0.813f * v - 0.391f * u;
    c[2] = y + 2.018f * u;
    for (int i = 0; i < 3; i++) {
        c[i] = fminf(fmaxf(c[i], 0.0f), 1.0f);
    }
}

/*
 * A texel of up to 32 bits (or the pixel pair of a 4:2:2 format, whose odd
 * pixel is asked for with odd) to X, Y, Z, W. Also decodes border colours.
 */
static void tex_unpack(const R300Texture *t, uint32_t v, bool odd, float c[4])
{
    /* bits of X, Y, Z, W, from the least significant one up */
    static const uint8_t bits[][4] = {
        [TXF_X8] = { 8 }, [TXF_X16] = { 16 }, [TXF_Y4X4] = { 4, 4 },
        [TXF_Y8X8] = { 8, 8 }, [TXF_Y16X16] = { 16, 16 },
        [TXF_Z3Y3X2] = { 2, 3, 3 }, [TXF_Z5Y6X5] = { 5, 6, 5 },
        [TXF_Z6Y5X5] = { 5, 5, 6 }, [TXF_Z11Y11X10] = { 10, 11, 11 },
        [TXF_Z10Y11X11] = { 11, 11, 10 }, [TXF_W4Z4Y4X4] = { 4, 4, 4, 4 },
        [TXF_W1Z5Y5X5] = { 5, 5, 5, 1 }, [TXF_W8Z8Y8X8] = { 8, 8, 8, 8 },
        [TXF_W2Z10Y10X10] = { 10, 10, 10, 2 }, [TXF_CXV8U8] = { 8, 8 },
        [TXF_AVYU444] = { 8, 8, 8, 8 }, [TXF_16_MPEG] = { 16 },
        [TXF_16_16_MPEG] = { 16, 16 },
    };
    unsigned shift = 0, sgn = t->is_signed;

    c[0] = c[1] = c[2] = 0.0f;
    c[3] = 1.0f;
    switch (t->format) {
    case TXF_16F_16F:
        c[1] = r300_half(v >> 16);
        /* fall through */
    case TXF_16F:
        c[0] = r300_half(v & 0xffff);
        return;
    case TXF_32F:
        c[0] = f32(v);
        return;
    case TXF_VYUY422:       /* V Y1 U Y0, from the most significant byte */
        c[0] = unorm(v, 8, 8, false);
        c[1] = unorm(v, odd ? 16 : 0, 8, false);
        c[2] = unorm(v, 24, 8, false);
        break;
    case TXF_YVYU422:       /* Y1 V Y0 U */
        c[0] = unorm(v, 0, 8, false);
        c[1] = unorm(v, odd ? 24 : 8, 8, false);
        c[2] = unorm(v, 16, 8, false);
        break;
    case TXF_CXV8U8:
    case TXF_16_MPEG:
    case TXF_16_16_MPEG:
        sgn = 3;
        /* fall through */
    default:
        for (int i = 0; i < 4; i++) {
            unsigned n = bits[t->format][i];

            if (n) {
                c[i] = unorm(v, shift, n, (sgn >> i) & 1 && n > 1);
                shift += n;
            }
        }
        break;
    }
    if (t->format == TXF_CXV8U8) {
        c[2] = sqrtf(fmaxf(1.0f - c[0] * c[0] - c[1] * c[1], 0.0f));
    }
    if (t->yuv) {
        yuv_to_rgb(c[1], c[0], c[2], c);
    }
    if (t->gamma) {
        for (int i = 0; i < 3; i++) {
            c[i] = c[i] <= 0.04045f ? c[i] / 12.92f
                                    : powf((c[i] + 0.055f) / 1.055f, 2.4f);
        }
    }
}

static void dxt_texel(const uint8_t *b, unsigned format, unsigned x,
                      unsigned y, float c[4])
{
    unsigned n = y * 4 + x, a = 255, code;
    const uint8_t *p = format == TXF_DXT1 ? b : b + 8;
    uint32_t c0 = lduw_le_p(p), c1 = lduw_le_p(p + 2);
    bool opaque = format != TXF_DXT1 || c0 > c1;
    float k0[3], k1[3];

    if (format == TXF_DXT3) {
        a = ((b[n / 2] >> (n % 2 * 4)) & 0xf) * 17;
    } else if (format == TXF_DXT5) {
        code = (ldq_le_p(b) >> (16 + 3 * n)) & 7;
        if (code < 2) {
            a = b[code];
        } else if (b[0] > b[1]) {
            a = ((8 - code) * b[0] + (code - 1) * b[1]) / 7;
        } else if (code < 6) {
            a = ((6 - code) * b[0] + (code - 1) * b[1]) / 5;
        } else {
            a = code == 6 ? 0 : 255;
        }
    }
    k0[0] = unorm(c0, 11, 5, false);
    k0[1] = unorm(c0, 5, 6, false);
    k0[2] = unorm(c0, 0, 5, false);
    k1[0] = unorm(c1, 11, 5, false);
    k1[1] = unorm(c1, 5, 6, false);
    k1[2] = unorm(c1, 0, 5, false);
    code = (ldl_le_p(p + 4) >> (2 * n)) & 3;
    for (int i = 0; i < 3; i++) {
        switch (code) {
        case 0:
            c[i] = k0[i];
            break;
        case 1:
            c[i] = k1[i];
            break;
        case 2:
            c[i] = opaque ? (2 * k0[i] + k1[i]) / 3 : (k0[i] + k1[i]) / 2;
            break;
        default:
            c[i] = opaque ? (k0[i] + 2 * k1[i]) / 3 : 0;
            break;
        }
    }
    c[3] = !opaque && code == 3 ? 0.0f : a / 255.0f;
}

static void tex_texel(const R300Texture *t, const uint8_t *face,
                      unsigned level, uint32_t x, uint32_t y, float c[4])
{
    const uint8_t *row;

    switch (t->format) {
    case TXF_DXT1:
    case TXF_DXT3:
    case TXF_DXT5:
        row = face + (y / 4) * t->level_pitch[level];
        dxt_texel(row + (x / 4) * (t->format == TXF_DXT1 ? 8 : 16),
                  t->format, x % 4, y % 4, c);
        return;
    }
    row = face + y * t->level_pitch[level];
    switch (t->format) {
    case TXF_W16Z16Y16X16:
        for (int i = 0; i < 4; i++) {
            c[i] = unorm(lduw_le_p(row + x * 8 + i * 2), 0, 16,
                         (t->is_signed >> i) & 1);
        }
        return;
    case TXF_16F_16F_16F_16F:
        for (int i = 0; i < 4; i++) {
            c[i] = r300_half(lduw_le_p(row + x * 8 + i * 2));
        }
        return;
    case TXF_32F_32F:
        c[0] = f32(ldl_le_p(row + x * 8));
        c[1] = f32(ldl_le_p(row + x * 8 + 4));
        c[2] = 0.0f;
        c[3] = 1.0f;
        return;
    case TXF_32F_32F_32F_32F:
        for (int i = 0; i < 4; i++) {
            c[i] = f32(ldl_le_p(row + x * 16 + i * 4));
        }
        return;
    case TXF_VYUY422:
    case TXF_YVYU422:
        /* the pitch is a whole number of pairs: see r300_tex_setup() */
        tex_unpack(t, ldl_le_p(row + (x & ~1u) * 2), x & 1, c);
        return;
    case TXF_X8:
    case TXF_Y4X4:
    case TXF_Z3Y3X2:
        tex_unpack(t, row[x], false, c);
        return;
    case TXF_Y16X16:
    case TXF_Z11Y11X10:
    case TXF_Z10Y11X11:
    case TXF_W8Z8Y8X8:
    case TXF_W2Z10Y10X10:
    case TXF_AVYU444:
    case TXF_16_16_MPEG:
    case TXF_16F_16F:
    case TXF_32F:
        tex_unpack(t, ldl_le_p(row + x * 4), false, c);
        return;
    default:
        tex_unpack(t, lduw_le_p(row + x * 2), false, c);
        return;
    }
}

void r300_tex_decode_row(const R300Texture *t, const uint8_t *src,
                         unsigned level, uint32_t y, uint32_t w,
                         float (*out)[4])
{
    for (uint32_t x = 0; x < w; x++) {
        tex_texel(t, src, level, x, y, out[x]);
    }
}

bool r300_tex_setup(const R300State *st, unsigned unit, R300Texture *t)
{
    uint32_t filter0 = r300_reg(st, R_TX_FILTER0_0 + 4 * unit);
    uint32_t filter1 = r300_reg(st, R_TX_FILTER1_0 + 4 * unit);
    uint32_t format0 = r300_reg(st, R_TX_FORMAT0_0 + 4 * unit);
    uint32_t format1 = r300_reg(st, R_TX_FORMAT1_0 + 4 * unit);
    uint32_t format2 = r300_reg(st, R_TX_FORMAT2_0 + 4 * unit);
    uint32_t offset = r300_reg(st, R_TX_OFFSET_0 + 4 * unit);
    uint32_t border = r300_reg(st, R_TX_BORDER_COLOR_0 + 4 * unit);
    unsigned bpp, sgn = TXF1_SIGNED(format1), chain;
    uint32_t pitch = 0;
    bool block;

    memset(t, 0, sizeof(*t));
    t->format = TXF1_FORMAT(format1);
    bpp = r300_tex_bpp(t->format, &block);
    if (!bpp || TXF1_COORD_TYPE(format1) > 2) {
        return false;
    }
    t->addr = offset & ~0x1fu;
    t->dim = TXF1_COORD_TYPE(format1);
    t->width = (format0 & 0x7ff) + 1;
    t->height = ((format0 >> 11) & 0x7ff) + 1;
    t->depth = t->dim == 1 ? 1u << MIN((format0 >> 22) & 0xf, 11) : 1;
    /* the register has W, Z, Y, X from bit 0 up */
    t->is_signed = (sgn >> 3 & 1) | (sgn >> 1 & 2) | (sgn << 1 & 4) |
                   (sgn << 3 & 8);
    t->gamma = format1 & TXF1_GAMMA;
    t->yuv = (format1 & TXF1_YUV_TO_RGB) &&
             (t->format == TXF_AVYU444 || t->format == TXF_VYUY422 ||
              t->format == TXF_YVYU422);

    chain = 32 - clz32(MAX(MAX(t->width, t->height), t->depth));
    t->levels = MIN(MIN(((format0 >> 26) & 0xf) + 1, chain), R300_MAX_LEVELS);

    t->wrap[0] = filter0 & 7;
    t->wrap[1] = (filter0 >> 3) & 7;
    t->wrap[2] = (filter0 >> 6) & 7;
    t->mag = (filter0 >> 9) & 3;
    t->min = (filter0 >> 11) & 3;
    t->mip = (filter0 >> 13) & 3;
    t->max_level = MIN((filter0 >> 17) & 0xf, t->levels - 1);
    t->aniso = MIN((filter0 >> 21) & 7, 4);
    t->lod_bias = sextract32(filter1, 3, 10) / 32.0f;
    if (t->format >= TXF_16F) {
        /* the chip does not filter these */
        t->mag = MIN(t->mag, 1);
        t->min = MIN(t->min, 1);
        t->mip = MIN(t->mip, 1);
    }

    if (format0 & TX_PITCH_EN) {
        pitch = (format2 & 0x3fff) + 1;
        pitch = block ? DIV_ROUND_UP(pitch, 4) * bpp : pitch * bpp;
        /* a row may not end within a pixel pair */
        pitch = ROUND_UP(pitch, t->format == TXF_VYUY422 ||
                                t->format == TXF_YVYU422 ? 4 : 1);
        /* rows that overlap are fine, rows that run past the end are not */
        if (pitch < (block ? DIV_ROUND_UP(t->width, 4) : t->width) * bpp) {
            return false;
        }
    }
    if (!tex_layout(t, offset, filter1 & (1u << 22), pitch)) {
        return false;
    }

    if (block) {
        /* B8G8R8A8 whatever the block holds */
        for (int i = 0; i < 4; i++) {
            t->border[i] = unorm(border, i == 3 ? 24 : 16 - 8 * i, 8, false);
        }
    } else if (bpp <= 4) {
        tex_unpack(t, border, false, t->border);
    } else {
        for (int i = 0; i < 4; i++) {
            t->border[i] = unorm(border, 8 * i, 8, false);
        }
    }
    t->bound = true;
    return true;
}

/* ---- the reference sampler ---- */

static bool tex_wrap(int *p, int n, unsigned mode, bool linear)
{
    int x = *p;

    switch (mode) {
    case 0:                             /* repeat */
        *p = x & (n - 1);
        if (!is_power_of_2(n)) {
            *p = ((x % n) + n) % n;
        }
        return true;
    case 1:                             /* mirrored repeat */
        x = ((x % (2 * n)) + 2 * n) % (2 * n);
        *p = x < n ? x : 2 * n - 1 - x;
        return true;
    case 7:                             /* mirror once, then the border */
        x = x < 0 ? -1 - x : x;
        *p = x;
        return x < n;
    case 6:                             /* border */
        return x >= 0 && x < n;
    case 4:                             /* the old GL_CLAMP and its mirror */
    case 5:
        if (linear) {
            return x >= 0 && x < n;     /* the coordinate has been clamped */
        }
        if (mode == 4) {
            *p = MIN(MAX(x, 0), n - 1);
            return true;
        }
        /* fall through */
    case 3:                             /* mirror once */
        x = x < 0 ? -1 - x : x;
        /* fall through */
    default:                            /* clamp to the edge */
        *p = MIN(MAX(x, 0), n - 1);
        return true;
    }
}

static void tex_fetch(const R300Texture *t, const uint8_t *base, unsigned l,
                      int x, int y, int z, bool cube, bool linear, float c[4])
{
    int w = r300_minify(t->width, l), h = r300_minify(t->height, l);

    if (!tex_wrap(&x, w, cube ? 2 : t->wrap[0], linear) ||
        !tex_wrap(&y, h, cube ? 2 : t->wrap[1], linear) ||
        (!cube && !tex_wrap(&z, r300_tex_slices(t, l), t->wrap[2],
                            linear))) {
        memcpy(c, t->border, sizeof(t->border));
        return;
    }
    tex_texel(t, base + t->level_off[l] + (uint64_t)z * t->level_slice[l],
              l, x, y, c);
}

/* A coordinate in texels as an integer that arithmetic cannot overflow. */
static int tex_int(float f)
{
    return f > 1e6f ? 1000000 : f > -1e6f ? (int)f : -1000000;
}

/* What the old GL_CLAMP does before filtering. */
static float tex_clamp(float f, unsigned mode)
{
    return mode == 4 ? fminf(fmaxf(f, 0), 1) :
           mode == 5 ? fminf(fabsf(f), 1) : f;
}

static void tex_level(const R300Texture *t, const uint8_t *base, unsigned l,
                      const float p[3], int face, bool linear, float out[4])
{
    bool cube = t->dim == 2, volume = t->dim == 1;
    bool gl_clamp = linear && !cube;
    float s = tex_clamp(p[0], gl_clamp ? t->wrap[0] : 0) *
              r300_minify(t->width, l);
    float v = tex_clamp(p[1], gl_clamp ? t->wrap[1] : 0) *
              r300_minify(t->height, l);
    float r = volume ? tex_clamp(p[2], gl_clamp ? t->wrap[2] : 0) *
                       r300_minify(t->depth, l) : 0.0f;
    float fx, fy, fz;
    int x, y, z;

    if (!linear) {
        tex_fetch(t, base, l, tex_int(floorf(s)), tex_int(floorf(v)),
                  cube ? face : volume ? tex_int(floorf(r)) : 0, cube, false,
                  out);
        return;
    }
    s -= 0.5f;
    v -= 0.5f;
    r -= volume ? 0.5f : 0.0f;
    x = tex_int(floorf(s));
    y = tex_int(floorf(v));
    z = cube ? face : volume ? tex_int(floorf(r)) : 0;
    fx = s - floorf(s);
    fy = v - floorf(v);
    fz = r - floorf(r);
    memset(out, 0, 4 * sizeof(*out));
    for (int i = 0; i < (volume ? 8 : 4); i++) {
        float k = (i & 1 ? fx : 1 - fx) * (i & 2 ? fy : 1 - fy);
        float c[4];

        if (volume) {
            k *= i & 4 ? fz : 1 - fz;
        }
        tex_fetch(t, base, l, x + (i & 1), y + (i >> 1 & 1), z + (i >> 2),
                  cube, true, c);
        for (int j = 0; j < 4; j++) {
            out[j] += k * c[j];
        }
    }
}

static int tex_cube_face(const float c[4], float p[3])
{
    float ax = fabsf(c[0]), ay = fabsf(c[1]), az = fabsf(c[2]);
    float sc, tc, ma;
    int face;

    if (ax >= ay && ax >= az) {
        face = c[0] >= 0 ? 0 : 1;
        ma = ax;
        sc = c[0] >= 0 ? -c[2] : c[2];
        tc = -c[1];
    } else if (ay >= az) {
        face = c[1] >= 0 ? 2 : 3;
        ma = ay;
        sc = c[0];
        tc = c[1] >= 0 ? c[2] : -c[2];
    } else {
        face = c[2] >= 0 ? 4 : 5;
        ma = az;
        sc = c[2] >= 0 ? c[0] : -c[0];
        tc = -c[1];
    }
    ma = fmaxf(ma, 1e-20f);
    p[0] = (sc / ma + 1) / 2;
    p[1] = (tc / ma + 1) / 2;
    p[2] = 0;
    return face;
}

void r300_tex_sample(const R300Texture *t, const uint8_t *base,
                     const float coord[4][4], const float lod_bias[4],
                     float out[4][4])
{
    float p[4][3], rho[2] = { 0 }, lambda;
    int face[4] = { 0 };

    for (int i = 0; i < 4; i++) {
        if (t->dim == 2) {
            face[i] = tex_cube_face(coord[i], p[i]);
        } else {
            memcpy(p[i], coord[i], sizeof(p[i]));
        }
    }
    for (int i = 0; i < (t->dim == 1 ? 3 : 2); i++) {
        float n = i == 0 ? t->width : i == 1 ? t->height : t->depth;
        float dx = (p[1][i] - p[0][i]) * n, dy = (p[2][i] - p[0][i]) * n;

        rho[0] += dx * dx;
        rho[1] += dy * dy;
    }
    lambda = 0.5f * log2f(fmaxf(fmaxf(rho[0], rho[1]), 1e-16f));

    for (int i = 0; i < 4; i++) {
        float lod = lambda + t->lod_bias + lod_bias[i];
        bool linear = (lod > 0 ? t->min : t->mag) >= 2;
        unsigned l0;

        lod = fminf(fmaxf(lod, t->max_level), t->levels - 1);
        if (t->mip == 0) {
            tex_level(t, base, t->max_level, p[i], face[i], linear, out[i]);
        } else if (t->mip == 1) {
            tex_level(t, base, (unsigned)(lod + 0.5f), p[i], face[i], linear,
                      out[i]);
        } else {
            float c[4], f = lod - floorf(lod);

            l0 = lod;
            tex_level(t, base, l0, p[i], face[i], linear, out[i]);
            if (f > 0) {
                tex_level(t, base, l0 + 1, p[i], face[i], linear, c);
                for (int j = 0; j < 4; j++) {
                    out[i][j] += f * (c[j] - out[i][j]);
                }
            }
        }
    }
}
