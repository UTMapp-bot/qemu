/*
 * 3dfx Voodoo Graphics (SST-1) and Voodoo2 emulation: rasterizer
 *
 * Software implementation of the texture units (TREX), the pixel pipeline
 * (FBI) and the linear frame buffer.  Triangles are queued to a few threads,
 * each of which draws the lines it owns, in order: that needs no locking of
 * the frame buffer.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The arithmetic of the pipeline is based on the Voodoo model of MAME:
 *
 * license:BSD-3-Clause
 * copyright-holders:Aaron Giles
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS
 * IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
 * NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "qemu/memalign.h"
#include "voodoo_int.h"

/* Which stages a primitive needs; each combination has its own span loop */
#define FEAT_TEX0   BIT(0)
#define FEAT_TEX1   BIT(1)
#define FEAT_BLEND  BIT(2)
#define FEAT_FOG    BIT(3)
#define FEAT_TESTS  BIT(4)      /* stipple, chroma key, alpha mask and test */
#define FEAT_COUNT  BIT(5)

/* How long to poll for more work before going to sleep */
#define RASTER_SPIN 2000

static const uint8_t dither_4x4[4][4] = {
    {  0,  8,  2, 10 },
    { 12,  4, 14,  6 },
    {  3, 11,  1,  9 },
    { 15,  7, 13,  5 },
};

static const uint8_t dither_2x2[4][4] = {
    {  8, 10,  8, 10 },
    { 11,  9, 11,  9 },
    {  8, 10,  8, 10 },
    { 11,  9, 11,  9 },
};

/* 256 * log2(1 + i / 128) */
static const uint8_t log2_table[128] = {
      0,   2,   5,   8,  11,  14,  16,  19,  22,  25,  27,  30,  33,  35,  38,
     40,  43,  46,  48,  51,  53,  56,  58,  61,  63,  65,  68,  70,  73,  75,
     77,  80,  82,  84,  87,  89,  91,  93,  96,  98, 100, 102, 104, 106, 109,
    111, 113, 115, 117, 119, 121, 123, 125, 127, 129, 132, 134, 136, 138, 140,
    141, 143, 145, 147, 149, 151, 153, 155, 157, 159, 161, 162, 164, 166, 168,
    170, 172, 173, 175, 177, 179, 181, 182, 184, 186, 188, 189, 191, 193, 194,
    196, 198, 200, 201, 203, 205, 206, 208, 209, 211, 213, 214, 216, 218, 219,
    221, 222, 224, 225, 227, 229, 230, 232, 233, 235, 236, 238, 239, 241, 242,
    244, 245, 247, 248, 250, 251, 253, 254,
};

/* Vector helpers */

static inline VoodooVec vec_splat(int32_t v)
{
    return (VoodooVec) { v, v, v, v };
}

static inline VoodooVec vec_from_argb(uint32_t c)
{
    return (VoodooVec) {
        extract32(c, 0, 8), extract32(c, 8, 8),
        extract32(c, 16, 8), extract32(c, 24, 8)
    };
}

static inline uint32_t vec_to_argb(VoodooVec v)
{
    return (v[V_A] & 0xff) << 24 | (v[V_R] & 0xff) << 16 |
           (v[V_G] & 0xff) << 8 | (v[V_B] & 0xff);
}

static inline VoodooVec vec_clamp_u8(VoodooVec v)
{
    VoodooVec max = vec_splat(255);
    VoodooVec big;

    v &= ~(v < 0);
    big = v > max;
    return (v & ~big) | (max & big);
}

/* Texel formats */

static inline uint32_t expand_565(uint32_t v)
{
    uint32_t r = extract32(v, 11, 5);
    uint32_t g = extract32(v, 5, 6);
    uint32_t b = extract32(v, 0, 5);

    return 0xff000000 | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 |
           (b << 3 | b >> 2);
}

static inline uint32_t expand_1555(uint32_t v)
{
    uint32_t r = extract32(v, 10, 5);
    uint32_t g = extract32(v, 5, 5);
    uint32_t b = extract32(v, 0, 5);

    return (v & 0x8000 ? 0xff000000 : 0) | (r << 3 | r >> 2) << 16 |
           (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
}

static inline uint32_t expand_4444(uint32_t v)
{
    return (extract32(v, 12, 4) << 24 | extract32(v, 8, 4) << 16 |
            extract32(v, 4, 4) << 8 | extract32(v, 0, 4)) * 0x11;
}

static uint32_t fixed_luts[4][256];

enum {
    LUT_RGB332,
    LUT_ALPHA8,
    LUT_INTENSITY8,
    LUT_AI44,
};

static void init_fixed_luts(void)
{
    int i;

    for (i = 0; i < 256; i++) {
        uint32_t r = extract32(i, 5, 3);
        uint32_t g = extract32(i, 2, 3);
        uint32_t b = extract32(i, 0, 2);

        fixed_luts[LUT_RGB332][i] = 0xff000000 |
            (r << 5 | r << 2 | r >> 1) << 16 |
            (g << 5 | g << 2 | g >> 1) << 8 | (b * 0x55);
        fixed_luts[LUT_ALPHA8][i] = i * 0x01010101u;
        fixed_luts[LUT_INTENSITY8][i] = 0xff000000 | i * 0x010101u;
        fixed_luts[LUT_AI44][i] = (extract32(i, 4, 4) << 24 |
                                   extract32(i, 0, 4) * 0x010101u) * 0x11;
    }
}

static inline uint32_t fetch_texel(const VoodooTexture *tex, uint32_t base,
                                   uint32_t index)
{
    uint32_t v;

    if (tex->format < 8) {
        return tex->lut[tex->ram[(base + index) & tex->ram_mask]];
    }

    v = lduw_le_p(tex->ram + ((base + index * 2) & tex->ram_mask & ~1));
    switch (tex->format) {
    case 10:
        return expand_565(v);
    case 11:
        return expand_1555(v);
    case 12:
        return expand_4444(v);
    default:
        /* 8 bit alpha and one of the 8 bit formats */
        return (v & 0xff00) << 16 | (tex->lut[v & 0xff] & 0xffffff);
    }
}

/* log2 as 24.8 number of a value with @frac_bits fractional bits */
static inline int32_t fast_log2(double value, int frac_bits)
{
    union { double d; uint64_t i; } u = { .d = value };
    uint32_t bits;

    if (unlikely(!(value >= 0))) {
        return 0;
    }
    /* The exponent and the upper 7 bits of the mantissa */
    bits = u.i >> 45;
    return ((int32_t)(bits >> 7) - 1023 - frac_bits) * 256 +
           log2_table[bits & 127];
}

static int32_t compute_lod_base(const VoodooTexCoords *c)
{
    double dsdx = c->dsdx, dtdx = c->dtdx, dsdy = c->dsdy, dtdy = c->dtdy;
    double x = dsdx * dsdx + dtdx * dtdx;
    double y = dsdy * dsdy + dtdy * dtdy;

    /* The squares have 64 fractional bits; halve for the square root */
    return fast_log2(MAX(x, y), 64) / 2;
}

static inline QEMU_ALWAYS_INLINE
VoodooVec combine_factor(const VoodooCombine *c, VoodooVec other,
                         VoodooVec local, VoodooVec sel4, VoodooVec sel5)
{
    VoodooVec f;
    int32_t a;

    switch (c->rgb_factor) {
    case 1:
        f = local;
        break;
    case 2:
        f = vec_splat(other[V_A]);
        break;
    case 3:
        f = vec_splat(local[V_A]);
        break;
    case 4:
        f = sel4;
        break;
    case 5:
        f = sel5;
        break;
    default:
        f = vec_splat(0);
        break;
    }
    switch (c->a_factor) {
    case 1:
    case 3:
        a = local[V_A];
        break;
    case 2:
        a = other[V_A];
        break;
    case 4:
        a = sel4[V_A];
        break;
    case 5:
        a = sel5[V_A];
        break;
    default:
        a = 0;
        break;
    }
    f[V_A] = a;
    return f;
}

static inline QEMU_ALWAYS_INLINE
VoodooVec combine(const VoodooCombine *c, VoodooVec other, VoodooVec local,
                  VoodooVec factor, VoodooVec reverse)
{
    VoodooVec v = (other & c->other_mask) - (local & c->sub_mask);

    v = (v * ((factor ^ reverse) + 1)) >> 8;
    v += (local & c->add_local) + (vec_splat(local[V_A]) & c->add_alpha);
    return vec_clamp_u8(v) ^ c->invert;
}

/*
 * Compute the texel of one TMU: address generation, filtering and the
 * combine unit.  @other is the output of the TMU upstream.
 */
static inline QEMU_ALWAYS_INLINE
VoodooVec texture_pixel(const VoodooPrim *p, const VoodooTexture *tex,
                        double s, double t, double w, int32_t lod,
                        int dither, VoodooVec other)
{
    const uint32_t mode = tex->mode;
    VoodooVec local, detail_v, factor, reverse;
    uint32_t base;
    int32_t is, it, smax, tmax, detail;
    int ilod;

    if (mode & TEX_PERSPECTIVE) {
        /* S, T and W all have 32 fractional bits, the result gets 8 */
        double recip = 256.0 / w;

        is = voodoo_f2i32(s * recip);
        it = voodoo_f2i32(t * recip);
        lod -= fast_log2(w, 32);
    } else {
        is = voodoo_f2i32(s * (1.0 / (1 << 24)));
        it = voodoo_f2i32(t * (1.0 / (1 << 24)));
    }
    if ((mode & TEX_CLAMP_NEG_W) && w < 0) {
        is = it = 0;
    }

    lod += tex->lod_bias;
    if (mode & TEX_LOD_DITHER) {
        lod += dither << 4;
    }
    lod = MIN(MAX(lod, tex->lod_min), tex->lod_max);

    /* Take the next smaller level if this TMU does not have this one */
    ilod = MIN(MAX(lod >> 8, 0), 8);
    if (!(tex->lod_mask & (1 << ilod)) && ilod < 8) {
        ilod++;
    }
    base = tex->lod_offset[ilod];
    smax = tex->w_mask >> ilod;
    tmax = tex->h_mask >> ilod;

    if (!(mode & (lod == tex->lod_min ? TEX_MAG_FILTER : TEX_MIN_FILTER))) {
        is >>= ilod + 8;
        it >>= ilod + 8;
        if (mode & TEX_CLAMP_S) {
            is = MIN(MAX(is, 0), smax);
        }
        if (mode & TEX_CLAMP_T) {
            it = MIN(MAX(it, 0), tmax);
        }
        is &= smax;
        it &= tmax;
        local = vec_from_argb(fetch_texel(tex, base, it * (smax + 1) + is));
    } else {
        int32_t is1, it1, sfrac, tfrac;
        VoodooVec t00, t01, t10, t11;

        /* The center of a texel is at (0.5, 0.5) */
        is = (is >> ilod) - 0x80;
        it = (it >> ilod) - 0x80;
        sfrac = is & p->bilinear_mask;
        tfrac = it & p->bilinear_mask;
        is >>= 8;
        it >>= 8;
        is1 = is + 1;
        it1 = it + 1;
        if (mode & TEX_CLAMP_S) {
            if (is < 0) {
                is = is1 = 0;
            } else if (is >= smax) {
                is = is1 = smax;
            }
        }
        if (mode & TEX_CLAMP_T) {
            if (it < 0) {
                it = it1 = 0;
            } else if (it >= tmax) {
                it = it1 = tmax;
            }
        }
        is &= smax;
        is1 &= smax;
        it = (it & tmax) * (smax + 1);
        it1 = (it1 & tmax) * (smax + 1);

        t00 = vec_from_argb(fetch_texel(tex, base, it + is));
        t01 = vec_from_argb(fetch_texel(tex, base, it + is1));
        t10 = vec_from_argb(fetch_texel(tex, base, it1 + is));
        t11 = vec_from_argb(fetch_texel(tex, base, it1 + is1));
        t00 = t00 * (256 - sfrac) + t01 * sfrac;
        t10 = t10 * (256 - sfrac) + t11 * sfrac;
        local = (t00 * (256 - tfrac) + t10 * tfrac) >> 16;
    }

    detail = 0;
    if (tex->detail_bias > lod) {
        detail = ((tex->detail_bias - lod) << tex->detail_scale) >> 8;
        detail = MIN(detail, tex->detail_max);
    }
    detail_v = vec_splat(detail);
    factor = combine_factor(&tex->combine, other, local, detail_v,
                            vec_splat(lod & 0xff));

    /* Trilinear filtering blends in the opposite direction at odd levels */
    reverse = tex->combine.reverse;
    if ((mode & TEX_TRILINEAR) && (ilod & 1)) {
        reverse ^= 0xff;
    }
    return combine(&tex->combine, other, local, factor, reverse);
}

/*
 * The 4.12 floating point format of the W buffer and the fog table index: the
 * smaller W, the larger the result.  @mantissa has 13 bits with the leading 1.
 */
static inline int32_t make_wfloat(int exp, uint32_t mantissa)
{
    return MIN((exp << 12 | (~mantissa & 0xfff)) + 1, 0xffff);
}

static inline int32_t w_to_float(int64_t w)
{
    int exp = clz64(w) - 16;

    if (exp < 0) {
        return 0;
    }
    if (exp >= 16) {
        return 0xffff;
    }
    return make_wfloat(exp, w >> (35 - exp));
}

static inline int32_t z_to_float(int32_t z)
{
    int exp;

    if (z & 0xf0000000) {
        return 0;
    }
    if (!(z & 0x0ffff000)) {
        return 0xffff;
    }
    exp = clz32(z) - 4;
    return make_wfloat(exp, z >> (15 - exp));
}

static inline int32_t clamp_z(int32_t z, uint32_t color_path)
{
    uint32_t v;

    if (color_path & CP_RGBZW_CLAMP) {
        return MIN(MAX(z >> 12, 0), 0xffff);
    }
    v = (uint32_t)z >> 12;
    if (v == 0xfffff) {
        return 0;
    }
    if (v == 0x10000) {
        return 0xffff;
    }
    return v & 0xffff;
}

static inline int32_t clamp_w(int64_t w, uint32_t color_path)
{
    uint32_t v;

    if (color_path & CP_RGBZW_CLAMP) {
        return MIN(MAX((int32_t)(w >> 48), 0), 0xff);
    }
    v = (uint64_t)w >> 48;
    if (v == 0xffff) {
        return 0;
    }
    if (v == 0x100) {
        return 0xff;
    }
    return v & 0xff;
}

static inline VoodooVec clamp_color(VoodooVec iter, uint32_t color_path)
{
    VoodooVec v = iter >> 20;
    VoodooVec wrapped, one;

    if (color_path & CP_RGBZW_CLAMP) {
        return vec_clamp_u8(v);
    }
    v &= 0xfff;
    wrapped = v == 0xfff;
    one = v == 0x100;
    return ((v & ~wrapped) | one) & 0xff;
}

static inline bool compare(unsigned func, int32_t a, int32_t b)
{
    switch (func) {
    case 0:
        return false;
    case 1:
        return a < b;
    case 2:
        return a == b;
    case 3:
        return a <= b;
    case 4:
        return a > b;
    case 5:
        return a != b;
    case 6:
        return a >= b;
    default:
        return true;
    }
}

/* Returns true if the color matches the key, that is, is not drawn */
static bool chroma_key_match(const VoodooPrim *p, VoodooVec color)
{
    uint32_t range = p->chroma_range;
    bool in[3];
    int i;

    if (!extract32(range, 28, 1)) {
        return ((vec_to_argb(color) ^ p->chroma_key) & 0xffffff) == 0;
    }
    for (i = 0; i < 3; i++) {
        int32_t v = color[i] & 0xff;

        in[i] = v >= extract32(p->chroma_key, i * 8, 8) &&
                v <= extract32(range, i * 8, 8);
        in[i] ^= extract32(range, 24 + i, 1);
    }
    if (extract32(range, 27, 1)) {
        return in[0] || in[1] || in[2];
    }
    return in[0] && in[1] && in[2];
}

static inline uint32_t dither_rb(uint32_t v, uint32_t d)
{
    return ((v << 1) - (v >> 4) + (v >> 7) + d) >> 4;
}

static inline uint32_t dither_g(uint32_t v, uint32_t d)
{
    return ((v << 2) - (v >> 4) + (v >> 6) + d) >> 4;
}

static inline uint16_t pack_565(uint32_t r, uint32_t g, uint32_t b,
                                uint32_t fbz_mode, int x, int y)
{
    uint32_t d;

    if (!(fbz_mode & FBZ_DITHER)) {
        return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
    }
    d = fbz_mode & FBZ_DITHER_2X2 ? dither_2x2[y & 3][x & 3] :
                                    dither_4x4[y & 3][x & 3];
    return dither_rb(r, d) << 11 | dither_g(g, d) << 5 | dither_rb(b, d);
}

uint16_t voodoo_dither_pixel(uint32_t rgb, uint32_t fbz_mode, int x, int y)
{
    return pack_565(extract32(rgb, 16, 8), extract32(rgb, 8, 8),
                    extract32(rgb, 0, 8), fbz_mode, x, y);
}

static inline QEMU_ALWAYS_INLINE
VoodooVec apply_fog(const VoodooPrim *p, VoodooVec color, int32_t wfloat,
                    int32_t iter_a, int32_t z, int64_t w, int dither)
{
    const uint32_t mode = p->fog_mode;
    VoodooVec fog = p->fog_color;
    int32_t blend = 0;

    if (mode & FOG_CONSTANT) {
        if (!(mode & FOG_MULT)) {
            fog += color;
        }
    } else {
        if (mode & FOG_ADD) {
            fog = vec_splat(0);
        }
        if (!(mode & FOG_MULT)) {
            fog -= color;
        }
        switch (FOG_SOURCE(mode)) {
        case 0:
        {
            int32_t depth = wfloat;
            int32_t delta, adjust;

            if (p->fbz_mode & FBZ_DEPTH_BIAS) {
                depth = MIN(MAX(depth + (int16_t)p->za_color, 0), 0xffff);
            }
            delta = p->fog_delta[depth >> 10];
            adjust = (delta & p->fog_delta_mask) * ((depth >> 2) & 0xff);
            if ((mode & FOG_ZONES) && (delta & 2)) {
                adjust = -adjust;
            }
            adjust >>= 6;
            if (mode & FOG_DITHER) {
                adjust += dither;
            }
            blend = p->fog_blend[depth >> 10] + (adjust >> 4);
            break;
        }
        case 1:
            blend = iter_a;
            break;
        case 2:
            blend = clamp_z(z, p->color_path) >> 8;
            break;
        case 3:
            blend = clamp_w(w, p->color_path);
            break;
        }
        fog = (fog * (blend + 1)) >> 8;
        if (!(mode & FOG_MULT)) {
            fog += color;
        }
    }
    fog = vec_clamp_u8(fog);
    fog[V_A] = color[V_A];
    return fog;
}

static inline QEMU_ALWAYS_INLINE
VoodooVec blend_scale(unsigned func, VoodooVec other, int32_t sa, int32_t da)
{
    switch (func) {
    case 1:
        return vec_splat(sa + 1);
    case 2:
        return other + 1;
    case 3:
        return vec_splat(da + 1);
    case 4:
        return vec_splat(256);
    case 5:
        return vec_splat(256 - sa);
    case 6:
        return 256 - other;
    case 7:
        return vec_splat(256 - da);
    default:
        return vec_splat(0);
    }
}

static inline QEMU_ALWAYS_INLINE
VoodooVec apply_blend(const VoodooPrim *p, VoodooVec color, VoodooVec prefog,
                      uint16_t dest, uint16_t aux, int x, int y)
{
    const uint32_t mode = p->alpha_mode;
    VoodooVec dst = vec_from_argb(expand_565(dest));
    VoodooVec src_scale, dst_scale;
    int32_t sa = color[V_A];
    int32_t da = 0xff;

    if (p->fbz_mode & FBZ_ALPHA_PLANES) {
        da = aux & 0xff;
        dst[V_A] = da;
    }
    if ((p->fbz_mode & (FBZ_DITHER_SUBTRACT | FBZ_DITHER)) ==
        (FBZ_DITHER_SUBTRACT | FBZ_DITHER)) {
        int d = p->fbz_mode & FBZ_DITHER_2X2 ? dither_2x2[y & 3][x & 3] :
                                               dither_4x4[y & 3][x & 3];

        d = (15 - d) >> 1;
        dst += (VoodooVec) { d, d >> 1, d, 0 };
    }

    if (ALPHA_SRC_RGB(mode) == 15) {
        src_scale = vec_splat(MIN(sa, 256 - da) + 1);
    } else {
        src_scale = blend_scale(ALPHA_SRC_RGB(mode), dst, sa, da);
    }
    if (ALPHA_DST_RGB(mode) == 15) {
        dst_scale = prefog + 1;
    } else {
        dst_scale = blend_scale(ALPHA_DST_RGB(mode), color, sa, da);
    }
    src_scale[V_A] = ALPHA_SRC_A(mode) == 4 ? 256 : 0;
    dst_scale[V_A] = ALPHA_DST_A(mode) == 4 ? 256 : 0;
    return vec_clamp_u8((color * src_scale + dst * dst_scale) >> 8);
}

/* The end of the pipeline: alpha test, fog, blending, write */
static inline QEMU_ALWAYS_INLINE
void finish_pixel(const VoodooPrim *p, VoodooStats *stats,
                  const unsigned features, uint16_t *dest, uint16_t *aux,
                  VoodooVec color, int32_t depth, int32_t wfloat,
                  int32_t iter_a, int32_t z, int64_t w, int x, int y)
{
    const uint32_t fbz = p->fbz_mode;
    VoodooVec prefog;

    if ((features & FEAT_TESTS) && (p->alpha_mode & ALPHA_TEST) &&
        !compare(ALPHA_FUNC(p->alpha_mode), color[V_A],
                 ALPHA_REF(p->alpha_mode))) {
        stats->afunc_fail++;
        return;
    }
    prefog = color;
    if (features & FEAT_FOG) {
        color = apply_fog(p, color, wfloat, iter_a, z, w,
                          dither_4x4[y & 3][x & 3]);
    }
    if (features & FEAT_BLEND) {
        color = apply_blend(p, color, prefog, *dest, aux ? *aux : 0, x, y);
    }
    if (fbz & FBZ_RGB_WRITE) {
        *dest = pack_565(color[V_R], color[V_G], color[V_B], fbz, x, y);
    }
    if (fbz & FBZ_AUX_WRITE) {
        *aux = fbz & FBZ_ALPHA_PLANES ? color[V_A] : depth;
    }
    stats->pixels_out++;
}

/*
 * Draw pixels [@x, @end) of a line.  @dest and @aux point to pixel 0 of it;
 * @aux is only valid if fbz_mode uses it.
 */
static inline QEMU_ALWAYS_INLINE
void draw_span(const VoodooPrim *p, VoodooStats *stats, uint16_t *dest,
               uint16_t *aux, int line, int y, int x, int end,
               const unsigned features)
{
    const uint32_t fbz = p->fbz_mode;
    const uint32_t cp = p->color_path;
    const VoodooTexCoords *c0 = &p->coords[0];
    const VoodooTexCoords *c1 = &p->coords[1];
    const bool use_aux = fbz & (FBZ_AUX_WRITE | FBZ_ALPHA_PLANES);
    int dx = x - p->ax;
    int dy = y - p->ay;
    VoodooVec iter = (VoodooVec) {
        p->b + dy * p->dbdy + dx * p->dbdx,
        p->g + dy * p->dgdy + dx * p->dgdx,
        p->r + dy * p->drdy + dx * p->drdx,
        p->a + dy * p->dady + dx * p->dadx,
    } << 8;
    VoodooVec iter_step = (VoodooVec) {
        p->dbdx, p->dgdx, p->drdx, p->dadx
    } << 8;
    int32_t z = p->z + dy * p->dzdy + dx * p->dzdx;
    int64_t w = (p->w + dy * p->dwdy + dx * p->dwdx) << 16;
    int64_t w_step = p->dwdx << 16;
    double s0 = 0, t0 = 0, w0 = 0, s1 = 0, t1 = 0, w1 = 0;
    uint32_t stipple = p->stipple;

    if (features & FEAT_TEX0) {
        s0 = c0->s + dy * c0->dsdy + dx * c0->dsdx;
        t0 = c0->t + dy * c0->dtdy + dx * c0->dtdx;
        w0 = c0->w + dy * c0->dwdy + dx * c0->dwdx;
    }
    if (features & FEAT_TEX1) {
        s1 = c1->s + dy * c1->dsdy + dx * c1->dsdx;
        t1 = c1->t + dy * c1->dtdy + dx * c1->dtdx;
        w1 = c1->w + dy * c1->dwdy + dx * c1->dwdx;
    }
    stats->pixels_in += end - x;

    for (; x < end; x++) {
        int32_t wfloat = 0, depth;
        VoodooVec color, texel, other, local, factor;

        if ((features & FEAT_TESTS) && (fbz & FBZ_STIPPLE)) {
            if (fbz & FBZ_STIPPLE_PATTERN) {
                if (!extract32(p->stipple, (line & 3) << 3 | (~x & 7), 1)) {
                    goto next;
                }
            } else {
                stipple = ror32(stipple, 1);
                if (!(stipple & BIT(31))) {
                    goto next;
                }
            }
        }

        if ((fbz & FBZ_WBUFFER) || (features & FEAT_FOG)) {
            wfloat = w_to_float(w);
        }
        if (!(fbz & FBZ_WBUFFER)) {
            depth = clamp_z(z, cp);
        } else if (fbz & FBZ_DEPTH_FLOAT) {
            depth = z_to_float(z);
        } else {
            depth = wfloat;
        }
        if (fbz & FBZ_DEPTH_BIAS) {
            depth = MIN(MAX(depth + (int16_t)p->za_color, 0), 0xffff);
        }
        if (fbz & FBZ_DEPTH_TEST) {
            int32_t source = fbz & FBZ_DEPTH_SOURCE ?
                             (uint16_t)p->za_color : depth;

            if (!compare(FBZ_DEPTH_FUNC(fbz), source, aux[x])) {
                stats->zfunc_fail++;
                goto next;
            }
        }

        texel = vec_splat(0);
        if (features & FEAT_TEX1) {
            texel = texture_pixel(p, &p->tex[1], s1, t1, w1, p->lod_base[1],
                                  dither_4x4[line & 3][x & 3], texel);
        }
        if (features & FEAT_TEX0) {
            if (unlikely(p->tmu_config)) {
                texel = vec_from_argb(p->tmu_config);
            } else {
                texel = texture_pixel(p, &p->tex[0], s0, t0, w0,
                                      p->lod_base[0],
                                      dither_4x4[line & 3][x & 3], texel);
            }
        }

        color = clamp_color(iter, cp);
        switch (CP_RGB_SELECT(cp)) {
        case 0:
            other = color;
            break;
        case 1:
            other = texel;
            break;
        case 2:
            other = p->color1;
            break;
        default:
            other = vec_splat(0);
            break;
        }
        if ((features & FEAT_TESTS) && (fbz & FBZ_CHROMAKEY) &&
            chroma_key_match(p, other)) {
            stats->chroma_fail++;
            goto next;
        }
        switch (CP_A_SELECT(cp)) {
        case 0:
            other[V_A] = color[V_A];
            break;
        case 1:
            other[V_A] = texel[V_A];
            break;
        case 2:
            other[V_A] = p->color1[V_A];
            break;
        default:
            other[V_A] = 0;
            break;
        }
        if ((features & FEAT_TESTS) && (fbz & FBZ_ALPHA_MASK) &&
            !(other[V_A] & 1)) {
            stats->afunc_fail++;
            goto next;
        }

        if (cp & CP_LOCAL_OVERRIDE) {
            local = texel[V_A] & 0x80 ? p->color0 : color;
        } else {
            local = cp & CP_LOCAL_SELECT ? p->color0 : color;
        }
        switch (CP_A_LOCAL_SELECT(cp)) {
        case 0:
            local[V_A] = color[V_A];
            break;
        case 1:
            local[V_A] = p->color0[V_A];
            break;
        case 2:
            local[V_A] = clamp_z(z, cp) >> 8;
            break;
        case 3:
            local[V_A] = clamp_w(w, cp);
            break;
        }

        factor = combine_factor(&p->combine, other, local,
                                vec_splat(texel[V_A]), texel);
        finish_pixel(p, stats, features, dest + x, use_aux ? aux + x : NULL,
                     combine(&p->combine, other, local, factor,
                             p->combine.reverse),
                     depth, wfloat, color[V_A], z, w, x, line);
next:
        iter += iter_step;
        z += p->dzdx;
        w += w_step;
        if (features & FEAT_TEX0) {
            s0 += c0->dsdx;
            t0 += c0->dtdx;
            w0 += c0->dwdx;
        }
        if (features & FEAT_TEX1) {
            s1 += c1->dsdx;
            t1 += c1->dtdx;
            w1 += c1->dwdx;
        }
    }
}

typedef void VoodooSpanFn(const VoodooPrim *p, VoodooStats *stats,
                          uint16_t *dest, uint16_t *aux, int line, int y,
                          int x, int end);

#define SPAN(n)                                                         \
    static void draw_span_##n(const VoodooPrim *p, VoodooStats *stats,  \
                              uint16_t *dest, uint16_t *aux,            \
                              int line, int y, int x, int end)          \
    {                                                                   \
        draw_span(p, stats, dest, aux, line, y, x, end, n);             \
    }

SPAN(0)  SPAN(1)  SPAN(2)  SPAN(3)  SPAN(4)  SPAN(5)  SPAN(6)  SPAN(7)
SPAN(8)  SPAN(9)  SPAN(10) SPAN(11) SPAN(12) SPAN(13) SPAN(14) SPAN(15)
SPAN(16) SPAN(17) SPAN(18) SPAN(19) SPAN(20) SPAN(21) SPAN(22) SPAN(23)
SPAN(24) SPAN(25) SPAN(26) SPAN(27) SPAN(28) SPAN(29) SPAN(30) SPAN(31)

static VoodooSpanFn * const span_fns[FEAT_COUNT] = {
    draw_span_0,  draw_span_1,  draw_span_2,  draw_span_3,
    draw_span_4,  draw_span_5,  draw_span_6,  draw_span_7,
    draw_span_8,  draw_span_9,  draw_span_10, draw_span_11,
    draw_span_12, draw_span_13, draw_span_14, draw_span_15,
    draw_span_16, draw_span_17, draw_span_18, draw_span_19,
    draw_span_20, draw_span_21, draw_span_22, draw_span_23,
    draw_span_24, draw_span_25, draw_span_26, draw_span_27,
    draw_span_28, draw_span_29, draw_span_30, draw_span_31,
};

/*
 * First pixel whose center is not left of the edge from vertex @a to @b on
 * line @y: ceil(x - 0.5), exactly.  The edge is not horizontal, @b is below.
 */
static int edge_x(const VoodooPrim *p, int a, int b, int y)
{
    int64_t dy = p->vy[b] - p->vy[a];
    int64_t num = (int64_t)(p->vx[a] - 8) * dy +
                  (int64_t)(y * 16 + 8 - p->vy[a]) * (p->vx[b] - p->vx[a]);
    int64_t den = dy * 16;

    return num >= 0 ? (num + den - 1) / den : -(-num / den);
}

static void draw_line(VoodooState *s, const VoodooPrim *p, VoodooStats *stats,
                      int line)
{
    uint32_t row = line * p->row_pixels;
    uint32_t limit = p->row_pixels;
    uint32_t dest = p->dest + row;
    uint32_t aux = 0;
    int start, end;

    /* Never leave the line or the frame buffer, whatever the registers say */
    if (dest >= s->fb_pixels) {
        return;
    }
    limit = MIN(limit, s->fb_pixels - dest);
    if (p->aux != VOODOO_NO_BUFFER) {
        aux = p->aux + row;
        if (aux >= s->fb_pixels) {
            return;
        }
        limit = MIN(limit, s->fb_pixels - aux);
    }

    if (p->type == VOODOO_PRIM_FILL) {
        int x;

        end = MIN(p->clip_right, (int)limit);
        if (p->fbz_mode & FBZ_RGB_WRITE) {
            const uint16_t *pattern = p->fill_color[line & 3];

            for (x = p->clip_left; x < end; x++) {
                s->fb[dest + x] = pattern[x & 3];
            }
            stats->pixels_out += MAX(end - p->clip_left, 0);
        }
        if (p->fbz_mode & FBZ_AUX_WRITE) {
            for (x = p->clip_left; x < end; x++) {
                s->fb[aux + x] = p->fill_aux;
            }
        }
    } else {
        int y = p->fbz_mode & FBZ_Y_ORIGIN ? p->y_origin - line : line;

        start = edge_x(p, 0, 2, y);
        end = y * 16 + 8 < p->vy[1] ? edge_x(p, 0, 1, y) : edge_x(p, 1, 2, y);
        if (start > end) {
            int tmp = start;

            start = end;
            end = tmp;
        }
        start = MAX(start, p->clip_left);
        end = MIN(end, MIN(p->clip_right, (int)limit));
        if (start < end) {
            span_fns[p->features](p, stats, s->fb + dest, s->fb + aux, line,
                                  y, start, end);
        }
    }
}

static void *voodoo_raster_thread(void *opaque)
{
    VoodooRaster *r = opaque;
    VoodooState *s = r->s;
    uint64_t done = r->done;
    unsigned spin = 0;

    while (true) {
        const VoodooPrim *p;
        int line;

        if (done == qatomic_load_acquire(&s->prim_head)) {
            if (++spin < RASTER_SPIN) {
                cpu_relax();
                continue;
            }
            voodoo_sleep_prepare(&r->sleeper);
            if (done == qatomic_load_acquire(&s->prim_head)) {
                if (qatomic_read(&s->quit)) {
                    break;
                }
                voodoo_sleep(&r->sleeper);
            }
            voodoo_sleep_done(&r->sleeper);
        }
        spin = 0;
        if (done == qatomic_load_acquire(&s->prim_head)) {
            continue;
        }

        p = &s->prims[done % VOODOO_PRIMS];
        line = p->line_start;
        line += (r->index + s->num_raster - line % s->num_raster) %
                s->num_raster;
        for (; line < p->line_end; line += s->num_raster) {
            if (unlikely(qatomic_read(&s->abort))) {
                break;
            }
            draw_line(s, p, &r->stats, line);
        }
        if (p->to_front) {
            voodoo_front_changed(s);
        }
        qatomic_store_release(&r->done, ++done);
        voodoo_wake(&s->raster_waiter);
    }
    return NULL;
}

/* True if all threads have finished the primitives before number @prim */
static bool raster_passed(const VoodooState *s, uint64_t prim)
{
    unsigned i;

    for (i = 0; i < s->num_raster; i++) {
        if (qatomic_load_acquire(&s->raster[i].done) < prim) {
            return false;
        }
    }
    return true;
}

bool voodoo_raster_idle(const VoodooState *s)
{
    return raster_passed(s, qatomic_read(&s->prim_head));
}

static void raster_wait_for(VoodooState *s, uint64_t prim)
{
    unsigned spin;

    for (spin = 0; spin < RASTER_SPIN; spin++) {
        if (raster_passed(s, prim)) {
            return;
        }
        cpu_relax();
    }
    do {
        voodoo_sleep_prepare(&s->raster_waiter);
        if (!raster_passed(s, prim)) {
            voodoo_sleep(&s->raster_waiter);
        }
        voodoo_sleep_done(&s->raster_waiter);
    } while (!raster_passed(s, prim));
}

void voodoo_raster_wait(VoodooState *s)
{
    raster_wait_for(s, s->prim_head);
}

void voodoo_raster_start(VoodooState *s)
{
    static gsize once;
    unsigned i;

    if (g_once_init_enter(&once)) {
        init_fixed_luts();
        g_once_init_leave(&once, 1);
    }

    s->prims = qemu_memalign(64, sizeof(VoodooPrim) * VOODOO_PRIMS);
    s->luts = g_malloc0(sizeof(*s->luts) * VOODOO_LUTS);
    qemu_event_init(&s->raster_waiter.event, false);
    for (i = 0; i < s->num_raster; i++) {
        VoodooRaster *r = &s->raster[i];

        r->s = s;
        r->index = i;
        r->done = s->prim_head;
        qemu_event_init(&r->sleeper.event, false);
        qemu_thread_create(&r->thread, "voodoo-raster", voodoo_raster_thread,
                           r, QEMU_THREAD_JOINABLE);
    }
}

/* The caller has set s->quit */
void voodoo_raster_stop(VoodooState *s)
{
    unsigned i;

    for (i = 0; i < s->num_raster; i++) {
        voodoo_wake(&s->raster[i].sleeper);
        qemu_thread_join(&s->raster[i].thread);
        qemu_event_destroy(&s->raster[i].sleeper.event);
    }
    qemu_event_destroy(&s->raster_waiter.event);
    qemu_vfree(s->prims);
    g_free(s->luts);
}

void voodoo_raster_collect_stats(VoodooState *s, bool discard)
{
    unsigned i;

    voodoo_raster_wait(s);
    for (i = 0; i < s->num_raster; i++) {
        VoodooStats *st = &s->raster[i].stats;

        if (!discard) {
            s->reg[R_FBI_PIXELS_IN] += st->pixels_in;
            s->reg[R_FBI_CHROMA_FAIL] += st->chroma_fail;
            s->reg[R_FBI_ZFUNC_FAIL] += st->zfunc_fail;
            s->reg[R_FBI_AFUNC_FAIL] += st->afunc_fail;
            s->reg[R_FBI_PIXELS_OUT] += st->pixels_out;
        }
        memset(st, 0, sizeof(*st));
    }
}

/* Primitive setup, in the FIFO thread */

static VoodooPrim *prim_alloc(VoodooState *s)
{
    if (s->prim_head >= VOODOO_PRIMS) {
        raster_wait_for(s, s->prim_head - VOODOO_PRIMS + 1);
    }
    return &s->prims[s->prim_head % VOODOO_PRIMS];
}

static void prim_submit(VoodooState *s)
{
    unsigned i;

    qatomic_store_release(&s->prim_head, s->prim_head + 1);
    for (i = 0; i < s->num_raster; i++) {
        voodoo_wake(&s->raster[i].sleeper);
    }
}

static void setup_combine(VoodooCombine *c, uint32_t bits)
{
#define MASK(bit)   ((bits & BIT(bit)) ? -1 : 0)
#define VEC(rgb, a) ((VoodooVec) { rgb, rgb, rgb, a })
    c->other_mask = VEC(~MASK(0), ~MASK(9));
    c->sub_mask = VEC(MASK(1), MASK(10));
    c->rgb_factor = extract32(bits, 2, 3);
    c->reverse = VEC(~MASK(5) & 0xff, ~MASK(14) & 0xff);
    c->add_local = VEC(extract32(bits, 6, 2) == 1 ? -1 : 0,
                       extract32(bits, 15, 2) ? -1 : 0);
    c->add_alpha = VEC(extract32(bits, 6, 2) == 2 ? -1 : 0, 0);
    c->invert = VEC(MASK(8) & 0xff, MASK(17) & 0xff);
    c->a_factor = extract32(bits, 11, 3);
#undef VEC
#undef MASK
}

/* The combine unit does nothing but pass on what comes from upstream */
#define COMBINE_IS_PASS(bits)   ((bits) == 0)

static bool combine_uses_other(uint32_t bits)
{
    return !(bits & BIT(0)) || !(bits & BIT(9)) ||
           extract32(bits, 2, 3) == 2 || extract32(bits, 11, 3) == 2;
}

static uint32_t *lut_alloc(VoodooState *s, VoodooTmu *tmu, int table)
{
    unsigned slot, i;
    bool in_use;

    do {
        slot = s->lut_next++ % VOODOO_LUTS;
        in_use = false;
        for (i = 0; i < 4; i++) {
            in_use |= s->tmu[0].lut_slot[i] == slot ||
                      s->tmu[1].lut_slot[i] == slot;
        }
    } while (in_use);

    raster_wait_for(s, s->lut_used[slot]);
    tmu->lut_slot[table] = slot;
    return s->luts[slot];
}

static void compute_ncc(uint32_t *lut, const uint32_t *ncc)
{
    int i;

    for (i = 0; i < 256; i++) {
        int32_t y = extract32(ncc[extract32(i, 6, 2)],
                              extract32(i, 4, 2) * 8, 8);
        uint32_t iv = ncc[4 + extract32(i, 2, 2)];
        uint32_t qv = ncc[8 + extract32(i, 0, 2)];
        int32_t r = y + sextract32(iv, 18, 9) + sextract32(qv, 18, 9);
        int32_t g = y + sextract32(iv, 9, 9) + sextract32(qv, 9, 9);
        int32_t b = y + sextract32(iv, 0, 9) + sextract32(qv, 0, 9);

        lut[i] = 0xff000000 | MIN(MAX(r, 0), 255) << 16 |
                 MIN(MAX(g, 0), 255) << 8 | MIN(MAX(b, 0), 255);
    }
}

/* Select the lookup table for the 8 bit formats; copy it if it changed */
static void update_lut(VoodooState *s, VoodooTmu *tmu)
{
    int format = TEX_FORMAT(tmu->mode);
    int table;

    switch (format) {
    case 0:
    case 8:
        tmu->tex.lut = fixed_luts[LUT_RGB332];
        return;
    case 2:
        tmu->tex.lut = fixed_luts[LUT_ALPHA8];
        return;
    case 3:
    case 13:
        tmu->tex.lut = fixed_luts[LUT_INTENSITY8];
        return;
    case 4:
        tmu->tex.lut = fixed_luts[LUT_AI44];
        return;
    case 1:
    case 9:
        table = tmu->mode & TEX_NCC_SELECT ? 3 : 2;
        break;
    case 6:
        table = 1;
        break;
    default:
        table = 0;
        break;
    }

    if ((tmu->lut_dirty & (1 << table)) || tmu->lut_slot[table] < 0) {
        uint32_t *lut = lut_alloc(s, tmu, table);

        if (table < 2) {
            memcpy(lut, tmu->palette[table], sizeof(tmu->palette[table]));
        } else {
            compute_ncc(lut, tmu->ncc[table - 2]);
        }
        tmu->lut_dirty &= ~(1 << table);
    }
    tmu->tex.lut = s->luts[tmu->lut_slot[table]];
}

/* Bring the derived texture state of a TMU up to date */
static VoodooTexture *update_texture(VoodooTmu *tmu)
{
    VoodooTexture *tex = &tmu->tex;
    uint32_t lod = tmu->lod;
    uint32_t base = tmu->base[0] << 3;
    int bpp_shift = TEX_FORMAT(tmu->mode) >> 3;
    int aspect = extract32(lod, 21, 2);
    bool multi_base;
    int i;

    if (!tmu->tex_dirty) {
        return tex;
    }
    tmu->tex_dirty = false;

    setup_combine(&tex->combine, tmu->mode >> TEX_COMBINE_SHIFT);
    tex->ram = tmu->ram;
    tex->ram_mask = tmu->ram_size - 1;
    tex->mode = tmu->mode;
    tex->format = TEX_FORMAT(tmu->mode);
    tex->lod_min = extract32(lod, 0, 6) << 6;
    tex->lod_max = extract32(lod, 6, 6) << 6;
    tex->lod_bias = sextract32(lod, 12, 6) << 6;
    tex->detail_max = extract32(tmu->detail, 0, 8);
    tex->detail_bias = sextract32(tmu->detail, 8, 6) << 8;
    tex->detail_scale = extract32(tmu->detail, 14, 3);

    tex->lod_mask = 0x1ff;
    if (lod & TLOD_TSPLIT) {
        tex->lod_mask = lod & TLOD_ODD ? 0x0aa : 0x155;
    }
    tex->w_mask = lod & TLOD_S_IS_WIDER ? 0xff : 0xff >> aspect;
    tex->h_mask = lod & TLOD_S_IS_WIDER ? 0xff >> aspect : 0xff;

    /* Some drivers set all of the upper bits without meaning this mode */
    multi_base = (lod & TLOD_MULTI_BASE) && !extract32(lod, 28, 4);

    tex->lod_offset[0] = base & tex->ram_mask;
    for (i = 1; i <= 8; i++) {
        if (multi_base && i <= 3) {
            base = tmu->base[i] << 3;
        } else if (tex->lod_mask & (1 << (i - 1))) {
            uint32_t size = ((tex->w_mask >> (i - 1)) + 1) *
                            ((tex->h_mask >> (i - 1)) + 1);

            base += MAX(size, 4) << bpp_shift;
        }
        tex->lod_offset[i] = base & tex->ram_mask;
    }
    return tex;
}

void voodoo_palette_write(VoodooTmu *tmu, unsigned index, uint32_t data)
{
    unsigned entry = index % 12;

    /* The I and Q entries of table 0 are the window to the palettes */
    if ((data & BIT(31)) && index >= 4 && index < 12) {
        unsigned color = extract32(data, 24, 7) << 1 | (index & 1);
        uint32_t a = extract32(data, 18, 6);
        uint32_t r = extract32(data, 12, 6);
        uint32_t g = extract32(data, 6, 6);
        uint32_t b = extract32(data, 0, 6);

        tmu->palette[0][color] = 0xff000000 | data;
        tmu->palette[1][color] = (a << 2 | a >> 4) << 24 |
                                 (r << 2 | r >> 4) << 16 |
                                 (g << 2 | g >> 4) << 8 | (b << 2 | b >> 4);
        tmu->lut_dirty |= 3;
        return;
    }
    tmu->ncc[index / 12][entry] = data;
    tmu->lut_dirty |= 4 << (index / 12);
}

/*
 * Fill in the state that is common to triangles and pixels written through
 * the linear frame buffer.
 */
static void setup_pixel_state(VoodooState *s, VoodooPrim *p)
{
    uint32_t cp = s->reg[R_FBZ_COLOR_PATH];

    p->row_pixels = s->row_pixels;
    p->y_origin = voodoo_y_origin(s);
    p->color_path = cp;
    p->fbz_mode = s->reg[R_FBZ_MODE];
    p->alpha_mode = s->reg[R_ALPHA_MODE];
    p->fog_mode = s->reg[R_FOG_MODE];
    p->chroma_key = s->reg[R_CHROMA_KEY];
    p->chroma_range = s->reg[R_CHROMA_RANGE];
    p->za_color = s->reg[R_ZA_COLOR];
    p->stipple = s->reg[R_STIPPLE];
    p->fog_color = vec_from_argb(s->reg[R_FOG_COLOR]);
    p->fog_delta_mask = s->is_v2 ? 0xfc : 0xff;
    p->bilinear_mask = s->is_v2 ? 0xff : 0xf0;

    p->features = 0;
    if (p->alpha_mode & ALPHA_BLEND) {
        p->features |= FEAT_BLEND;
    }
    if (p->fog_mode & FOG_ENABLE) {
        p->features |= FEAT_FOG;
        memcpy(p->fog_blend, s->fog_blend, sizeof(p->fog_blend));
        memcpy(p->fog_delta, s->fog_delta, sizeof(p->fog_delta));
    }
    if ((p->fbz_mode & (FBZ_STIPPLE | FBZ_CHROMAKEY | FBZ_ALPHA_MASK)) ||
        (p->alpha_mode & ALPHA_TEST)) {
        p->features |= FEAT_TESTS;
    }

    if (s->aux_offset == VOODOO_NO_BUFFER) {
        p->fbz_mode &= ~(FBZ_DEPTH_TEST | FBZ_AUX_WRITE | FBZ_ALPHA_PLANES);
    }
    p->aux = p->fbz_mode & (FBZ_DEPTH_TEST | FBZ_AUX_WRITE | FBZ_ALPHA_PLANES) ?
             s->aux_offset : VOODOO_NO_BUFFER;

    p->clip_left = 0;
    p->clip_right = s->row_pixels;
    p->line_start = -VOODOO_MAX_Y;
    p->line_end = VOODOO_MAX_Y;
}

/* The clip window applies to Y before it is flipped by the Y origin */
static void setup_clip(VoodooState *s, VoodooPrim *p)
{
    uint32_t lr = s->reg[R_CLIP_LEFT_RIGHT];
    uint32_t lh = s->reg[R_CLIP_LOWY_HIGHY];
    int bits = s->is_v2 ? 12 : 10;

    p->clip_left = extract32(lr, 16, bits);
    p->clip_right = extract32(lr, 0, bits);
    p->line_start = extract32(lh, 16, bits);
    p->line_end = extract32(lh, 0, bits);
}

/*
 * Convert the range from Y coordinates to lines in the buffer.  Returns false
 * if there is nothing left to draw.
 */
static bool setup_lines(VoodooPrim *p)
{
    if (p->fbz_mode & FBZ_Y_ORIGIN) {
        int first = p->line_start;

        p->line_start = p->y_origin - p->line_end + 1;
        p->line_end = p->y_origin - first + 1;
    }
    p->line_start = MAX(p->line_start, 0);
    p->line_end = MIN(p->line_end, VOODOO_MAX_LINES);
    return p->line_start < p->line_end && p->clip_left < p->clip_right;
}

static void setup_textures(VoodooState *s, VoodooPrim *p)
{
    uint32_t cp = p->color_path;
    uint32_t bits = cp >> CP_COMBINE_SHIFT;
    uint32_t tc[2];
    bool on[2];
    int i;

    p->tmu_config = 0;
    if (!(cp & CP_TEXTURE_ENABLE) ||
        (s->reg[R_FBI_INIT3] & INIT3_DISABLE_TMUS) ||
        !(CP_RGB_SELECT(cp) == 1 || CP_A_SELECT(cp) == 1 ||
          (cp & CP_LOCAL_OVERRIDE) || extract32(bits, 2, 3) >= 4 ||
          extract32(bits, 11, 3) == 4)) {
        return;
    }

    for (i = 0; i < 2; i++) {
        tc[i] = extract32(s->tmu[i].mode, TEX_COMBINE_SHIFT, 18);
        on[i] = i < s->num_tmus && extract32(s->tmu[i].lod, 0, 6) < 32;
    }

    if (s->tmu[0].init[1] & TREX_SEND_CONFIG) {
        /* The first TMU sends the revision and the number of TMUs instead */
        if (s->is_v2 && TREX_CONFIG_SELECT(s->tmu[0].init[1]) == 5) {
            p->tmu_config = s->num_tmus > 1 ? 0x101 : 0x001;
        } else {
            p->tmu_config = 0x11;
            if (s->num_tmus > 1) {
                p->tmu_config |= 0xc0;
            }
            if (s->is_v2) {
                p->tmu_config |= 0x800;
            }
        }
        p->features |= FEAT_TEX0;
        return;
    }

    if (on[0] && !combine_uses_other(tc[0])) {
        on[1] = false;
    }
    if (on[0] && COMBINE_IS_PASS(tc[0])) {
        on[0] = false;
    }
    for (i = 0; i < 2; i++) {
        if (on[i]) {
            VoodooTmu *tmu = &s->tmu[i];

            update_texture(tmu);
            update_lut(s, tmu);
            p->tex[i] = tmu->tex;
            p->coords[i] = tmu->coords;
            p->lod_base[i] = compute_lod_base(&tmu->coords);
            p->features |= FEAT_TEX0 << i;
        }
    }
}

/* Lookup tables the primitive refers to must not be reused before it is done */
static void mark_luts(VoodooState *s)
{
    int i, j;

    for (i = 0; i < 2; i++) {
        for (j = 0; j < 4; j++) {
            if (s->tmu[i].lut_slot[j] >= 0) {
                s->lut_used[s->tmu[i].lut_slot[j]] = s->prim_head + 1;
            }
        }
    }
}

static inline int32_t sext24(uint32_t v)
{
    return sextract32(v, 0, 24);
}

static void subpixel_adjust(VoodooState *s, int dx, int dy)
{
    static const struct {
        uint8_t start, ddx, ddy;
    } params[] = {
        { R_START_R, R_DRDX, R_DRDY },
        { R_START_G, R_DGDX, R_DGDY },
        { R_START_B, R_DBDX, R_DBDY },
        { R_START_A, R_DADX, R_DADY },
    };
    int i;

    /* The hardware changes the registers, too */
    for (i = 0; i < ARRAY_SIZE(params); i++) {
        s->reg[params[i].start] = sext24(s->reg[params[i].start]) +
            ((dy * sext24(s->reg[params[i].ddy]) +
              dx * sext24(s->reg[params[i].ddx])) >> 4);
    }
    s->reg[R_START_Z] += (dy * (int32_t)s->reg[R_DZDY] +
                          dx * (int32_t)s->reg[R_DZDX]) >> 4;
    s->w += (dy * s->dwdy + dx * s->dwdx) >> 4;
    for (i = 0; i < s->num_tmus; i++) {
        VoodooTexCoords *c = &s->tmu[i].coords;

        c->w += (dy * c->dwdy + dx * c->dwdx) >> 4;
        c->s += (dy * c->dsdy + dx * c->dsdx) >> 4;
        c->t += (dy * c->dtdy + dx * c->dtdx) >> 4;
    }
}

void voodoo_draw_triangle(VoodooState *s)
{
    unsigned buffer = FBZ_DRAW_BUFFER(s->reg[R_FBZ_MODE]);
    uint32_t dest = voodoo_draw_buffer(s, buffer);
    int32_t ax = (int16_t)s->reg[R_VERTEX_AX];
    int32_t ay = (int16_t)s->reg[R_VERTEX_AY];
    VoodooPrim *p;
    int i, j;

    s->reg[R_FBI_TRIANGLES_OUT]++;
    if (s->reg[R_FBZ_COLOR_PATH] & CP_SUBPIXEL_ADJUST) {
        subpixel_adjust(s, 8 - (ax & 15), 8 - (ay & 15));
    }
    if (dest == VOODOO_NO_BUFFER || !s->row_pixels) {
        return;
    }

    p = prim_alloc(s);
    p->type = VOODOO_PRIM_TRIANGLE;
    p->dest = dest;
    p->to_front = buffer == 0;
    setup_pixel_state(s, p);
    if (p->fbz_mode & FBZ_CLIPPING) {
        setup_clip(s, p);
    }

    p->vx[0] = ax;
    p->vy[0] = ay;
    p->vx[1] = (int16_t)s->reg[R_VERTEX_BX];
    p->vy[1] = (int16_t)s->reg[R_VERTEX_BY];
    p->vx[2] = (int16_t)s->reg[R_VERTEX_CX];
    p->vy[2] = (int16_t)s->reg[R_VERTEX_CY];
    for (i = 0; i < 2; i++) {
        for (j = 0; j < 2 - i; j++) {
            if (p->vy[j + 1] < p->vy[j]) {
                int32_t x = p->vx[j], y = p->vy[j];

                p->vx[j] = p->vx[j + 1];
                p->vy[j] = p->vy[j + 1];
                p->vx[j + 1] = x;
                p->vy[j + 1] = y;
            }
        }
    }

    /* Lines whose center is between the first and the last vertex */
    p->line_start = MAX(p->line_start, (p->vy[0] + 7) >> 4);
    p->line_end = MIN(p->line_end, (p->vy[2] + 7) >> 4);
    if (!setup_lines(p)) {
        return;
    }

    p->ax = ax >> 4;
    p->ay = ay >> 4;
    p->r = sext24(s->reg[R_START_R]);
    p->g = sext24(s->reg[R_START_G]);
    p->b = sext24(s->reg[R_START_B]);
    p->a = sext24(s->reg[R_START_A]);
    p->z = s->reg[R_START_Z];
    p->drdx = sext24(s->reg[R_DRDX]);
    p->dgdx = sext24(s->reg[R_DGDX]);
    p->dbdx = sext24(s->reg[R_DBDX]);
    p->dadx = sext24(s->reg[R_DADX]);
    p->dzdx = s->reg[R_DZDX];
    p->drdy = sext24(s->reg[R_DRDY]);
    p->dgdy = sext24(s->reg[R_DGDY]);
    p->dbdy = sext24(s->reg[R_DBDY]);
    p->dady = sext24(s->reg[R_DADY]);
    p->dzdy = s->reg[R_DZDY];
    p->w = s->w;
    p->dwdx = s->dwdx;
    p->dwdy = s->dwdy;
    p->color0 = vec_from_argb(s->reg[R_COLOR0]);
    p->color1 = vec_from_argb(s->reg[R_COLOR1]);

    setup_combine(&p->combine, p->color_path >> CP_COMBINE_SHIFT);
    if (p->combine.a_factor > 4) {
        p->combine.a_factor = 0;
    }
    if (p->combine.rgb_factor > 5) {
        p->combine.rgb_factor = 0;
    }
    setup_textures(s, p);
    mark_luts(s);
    prim_submit(s);
}

void voodoo_fastfill(VoodooState *s)
{
    uint32_t mode = s->reg[R_FBZ_MODE];
    uint32_t dest = voodoo_draw_buffer(s, FBZ_DRAW_BUFFER(mode));
    uint32_t za = s->reg[R_ZA_COLOR];
    VoodooPrim *p;
    int x, y;

    if (dest == VOODOO_NO_BUFFER || !s->row_pixels) {
        return;
    }
    p = prim_alloc(s);
    p->type = VOODOO_PRIM_FILL;
    p->dest = dest;
    p->to_front = FBZ_DRAW_BUFFER(mode) == 0;
    setup_pixel_state(s, p);
    setup_clip(s, p);
    if (!(p->fbz_mode & FBZ_AUX_WRITE)) {
        p->aux = VOODOO_NO_BUFFER;
    }
    p->fill_aux = mode & FBZ_ALPHA_PLANES ? za >> 24 : za;
    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            p->fill_color[y][x] = voodoo_dither_pixel(s->reg[R_COLOR1], mode,
                                                      x, y);
        }
    }
    if (setup_lines(p)) {
        prim_submit(s);
    }
}

/* Texture download: @offset counts 32 bit words */
void voodoo_texture_write(VoodooState *s, uint32_t offset, uint32_t data)
{
    unsigned index = extract32(offset, 19, 2);
    unsigned level = extract32(offset, 15, 4);
    uint32_t t = extract32(offset, 7, 8);
    VoodooTexture *tex;
    VoodooTmu *tmu;
    uint32_t sx, addr, row_bytes;
    int bpp_shift;

    if (index >= s->num_tmus || level > 8) {
        return;
    }
    tmu = &s->tmu[index];
    tex = update_texture(tmu);

    if (tmu->lod & TLOD_DATA_SWIZZLE) {
        data = bswap32(data);
    }
    if (tmu->lod & TLOD_DATA_SWAP) {
        data = ror32(data, 16);
    }

    bpp_shift = TEX_FORMAT(tmu->mode) >> 3;
    /* This mode of the first TMU applies to all of them */
    sx = (s->tmu[0].mode & TEX_SEQ_8_DOWNLOAD) && !bpp_shift ?
         offset << 2 : offset << 1;
    sx &= 0xff;
    row_bytes = ((tex->w_mask >> level) + 1) << bpp_shift;
    addr = tex->lod_offset[level] + t * row_bytes;

    voodoo_raster_wait(s);
    if (row_bytes >= 4) {
        addr = (addr + (sx << bpp_shift)) & tex->ram_mask & ~3;
        stl_le_p(tmu->ram + addr, data);
    } else {
        /* A word still is one row, but not all of it exists */
        unsigned i;

        for (i = 0; i < row_bytes; i++) {
            tmu->ram[(addr + i) & tex->ram_mask] = data >> (i * 8);
        }
    }
}

/* Linear frame buffer */

enum {
    LFB_RGB   = BIT(0),
    LFB_ALPHA = BIT(1),
    LFB_DEPTH = BIT(2),
};

typedef struct LfbPixel {
    uint32_t color;
    uint16_t depth;
    uint8_t valid;
} LfbPixel;

/* Exchange the components as told by the "RGBA lanes" */
static uint32_t lfb_color(uint32_t v, unsigned format, unsigned lanes)
{
    uint32_t a, r, g, b, tmp;

    switch (format) {
    case 0:     /* 565 */
        if (lanes & 1) {
            v = extract32(v, 0, 5) << 11 | (v & 0x7e0) | extract32(v, 11, 5);
        }
        return expand_565(v);
    case 1:     /* x555 */
    case 2:     /* 1555 */
        if (lanes & 2) {
            v = (v & 1) << 15 | extract32(v, 1, 15);
        }
        if (lanes & 1) {
            v = (v & 0x8000) | extract32(v, 0, 5) << 10 | (v & 0x3e0) |
                extract32(v, 10, 5);
        }
        return expand_1555(v);
    default:    /* 8888 */
        if (lanes & 2) {
            v = rol32(v, 24);
        }
        a = v & 0xff000000;
        r = extract32(v, 16, 8);
        g = v & 0xff00;
        b = extract32(v, 0, 8);
        if (lanes & 1) {
            tmp = r;
            r = b;
            b = tmp;
        }
        return a | r << 16 | g | b;
    }
}

/* Returns the number of pixels in the word, 0 if the format is reserved */
static int lfb_unpack(VoodooState *s, uint32_t data, LfbPixel px[2])
{
    uint32_t mode = s->reg[R_LFB_MODE];
    uint32_t za = s->reg[R_ZA_COLOR];
    unsigned format = LFB_FORMAT(mode);
    unsigned lanes = LFB_LANES(mode);
    int i;

    for (i = 0; i < 2; i++) {
        px[i].depth = za;
        px[i].color = 0;
    }

    switch (format) {
    case 0:
    case 1:
    case 2:
        for (i = 0; i < 2; i++) {
            px[i].color = lfb_color(data >> (i * 16) & 0xffff, format, lanes);
            px[i].valid = format == 2 ? LFB_RGB | LFB_ALPHA : LFB_RGB;
        }
        break;
    case 4:
    case 5:
        px[0].color = lfb_color(data, format, lanes);
        px[0].valid = format == 5 ? LFB_RGB | LFB_ALPHA : LFB_RGB;
        break;
    case 12:
    case 13:
    case 14:
        px[0].color = lfb_color(data & 0xffff, format - 12, lanes);
        px[0].depth = data >> 16;
        px[0].valid = LFB_RGB | LFB_DEPTH | (format == 14 ? LFB_ALPHA : 0);
        break;
    case 15:
        for (i = 0; i < 2; i++) {
            px[i].depth = data >> (i * 16);
            px[i].valid = LFB_DEPTH;
        }
        break;
    default:
        return 0;
    }

    if (!(px[0].valid & LFB_ALPHA)) {
        for (i = 0; i < 2; i++) {
            px[i].color = (px[i].color & 0xffffff) | (za & 0xff000000);
        }
    }
    return format < 4 || format == 15 ? 2 : 1;
}

/* One pixel through the pipeline, starting behind the texture units */
static void lfb_pipeline(VoodooState *s, const VoodooPrim *p,
                         const LfbPixel *px, int x, int y)
{
    VoodooStats *stats = &s->raster[0].stats;
    VoodooVec color = vec_from_argb(px->color);
    uint16_t *d, *aux = NULL;
    uint32_t pos;
    int line;

    line = p->fbz_mode & FBZ_Y_ORIGIN ? p->y_origin - y : y;
    stats->pixels_in++;
    if (x < p->clip_left || x >= MIN(p->clip_right, (int)s->row_pixels) ||
        y < p->line_start || y >= p->line_end || line < 0) {
        return;
    }
    pos = line * s->row_pixels + x;
    if (p->dest + pos >= s->fb_pixels) {
        return;
    }
    d = s->fb + p->dest + pos;
    if (p->aux != VOODOO_NO_BUFFER) {
        if (p->aux + pos >= s->fb_pixels) {
            return;
        }
        aux = s->fb + p->aux + pos;
    }

    if (p->fbz_mode & FBZ_STIPPLE) {
        unsigned bit = p->fbz_mode & FBZ_STIPPLE_PATTERN ?
                       (line & 3) << 3 | (~x & 7) : 0;

        if (!extract32(p->stipple, bit, 1)) {
            return;
        }
    }
    if ((p->fbz_mode & FBZ_DEPTH_TEST) &&
        !compare(FBZ_DEPTH_FUNC(p->fbz_mode),
                 p->fbz_mode & FBZ_DEPTH_SOURCE ? (uint16_t)p->za_color :
                                                 px->depth, *aux)) {
        stats->zfunc_fail++;
        return;
    }
    if ((p->fbz_mode & FBZ_CHROMAKEY) && chroma_key_match(p, color)) {
        stats->chroma_fail++;
        return;
    }
    if ((p->fbz_mode & FBZ_ALPHA_MASK) && !(color[V_A] & 1)) {
        stats->afunc_fail++;
        return;
    }
    finish_pixel(p, stats, p->features, d, aux, color, px->depth, px->depth,
                 color[V_A], px->depth << 12,
                 s->reg[R_LFB_MODE] & LFB_W_SELECT ?
                 (int64_t)(p->za_color & 0xffff) << 48 >> 16 :
                 (int64_t)px->depth << 32,
                 x, line);
}

/* @offset counts 32 bit words, @mask has the bits that are written */
void voodoo_lfb_write(VoodooState *s, uint32_t offset, uint32_t data,
                      uint32_t mask)
{
    uint32_t mode = s->reg[R_LFB_MODE];
    uint32_t dest = voodoo_draw_buffer(s, LFB_WRITE_BUFFER(mode));
    LfbPixel px[2] = {};
    VoodooPrim p;
    int count, i, x, y;

    if (mode & LFB_BYTE_SWIZZLE_WRITE) {
        data = bswap32(data);
        mask = bswap32(mask);
    }
    if (mode & LFB_WORD_SWAP_WRITE) {
        data = ror32(data, 16);
        mask = ror32(mask, 16);
    }
    count = lfb_unpack(s, data, px);
    if (!count || dest == VOODOO_NO_BUFFER) {
        return;
    }
    if (count == 2) {
        offset <<= 1;
        for (i = 0; i < 2; i++) {
            if (!(mask & (0xffffu << (i * 16)))) {
                px[i].valid = 0;
            }
        }
    } else {
        if (!(mask & 0xffff)) {
            px[0].valid &= LFB_DEPTH;
        }
        if (!(mask & 0xffff0000)) {
            px[0].valid &= ~LFB_DEPTH;
        }
    }
    x = extract32(offset, 0, VOODOO_LFB_ROW_BITS);
    y = extract32(offset, VOODOO_LFB_ROW_BITS, 10);

    voodoo_raster_wait(s);
    if (mode & LFB_PIPELINE) {
        setup_pixel_state(s, &p);
        if (p.fbz_mode & FBZ_CLIPPING) {
            setup_clip(s, &p);
        }
        p.dest = dest;
    }
    for (i = 0; i < count; i++, x++) {
        uint32_t pos;
        int line;

        if (!px[i].valid) {
            continue;
        }
        if (mode & LFB_PIPELINE) {
            lfb_pipeline(s, &p, &px[i], x, y);
            continue;
        }

        line = mode & LFB_Y_ORIGIN ? (int)voodoo_y_origin(s) - y : y;
        if (line < 0) {
            continue;
        }
        pos = line * s->row_pixels + x;
        if ((px[i].valid & LFB_RGB) && dest + pos < s->fb_pixels) {
            s->fb[dest + pos] = voodoo_dither_pixel(px[i].color,
                                                    s->reg[R_FBZ_MODE],
                                                    x, line);
        }
        if (s->aux_offset != VOODOO_NO_BUFFER &&
            s->aux_offset + pos < s->fb_pixels) {
            if (s->reg[R_FBZ_MODE] & FBZ_ALPHA_PLANES) {
                if (px[i].valid & LFB_ALPHA) {
                    s->fb[s->aux_offset + pos] = px[i].color >> 24;
                }
            } else if (px[i].valid & LFB_DEPTH) {
                s->fb[s->aux_offset + pos] = px[i].depth;
            }
        }
        s->raster[0].stats.pixels_out++;
    }
    if (LFB_WRITE_BUFFER(mode) == 0) {
        voodoo_front_changed(s);
    }
}

uint32_t voodoo_lfb_read(VoodooState *s, uint32_t offset)
{
    uint32_t mode = s->reg[R_LFB_MODE];
    int x = extract32(offset << 1, 0, VOODOO_LFB_ROW_BITS);
    int y = extract32(offset << 1, VOODOO_LFB_ROW_BITS, 10);
    uint32_t base, pos, data;

    switch (LFB_READ_BUFFER(mode)) {
    case 0:
        base = s->rgb_offset[s->front];
        break;
    case 1:
        base = s->rgb_offset[s->back];
        break;
    case 2:
        base = s->aux_offset;
        break;
    default:
        base = VOODOO_NO_BUFFER;
        break;
    }
    if (mode & LFB_Y_ORIGIN) {
        y = (int)voodoo_y_origin(s) - y;
    }
    if (base == VOODOO_NO_BUFFER || y < 0) {
        return UINT32_MAX;
    }
    pos = base + y * s->row_pixels + x;
    if (pos + 1 >= s->fb_pixels) {
        return UINT32_MAX;
    }

    data = s->fb[pos] | (uint32_t)s->fb[pos + 1] << 16;
    if (mode & LFB_WORD_SWAP_READ) {
        data = ror32(data, 16);
    }
    if (mode & LFB_BYTE_SWIZZLE_READ) {
        data = bswap32(data);
    }
    return data;
}
