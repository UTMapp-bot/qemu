/*
 * ATI R300 draws: from registers and a draw packet to an R300Draw
 *
 * This is where the guest's numbers are checked. A finished R300Draw only
 * refers to memory that exists: render targets are clipped to video memory,
 * textures carry their size, and indices are below the number of vertices.
 *
 * Based on r300_draw.c of https://github.com/linuxkid473/ppc-osx-vgpu by
 * Bruno Castelló.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/host-utils.h"
#include "r300.h"
#include "r300_us.h"

#define NDC_SCALE       (R300_MAX_DIM / 2.0f)

/* vertex program instructions one draw may execute: 65536 long programs */
#define VS_BUDGET       (16ull << 20)

/* vectors a draw may expand to: 64 MiB */
#define MAX_EMIT        (4u << 20)

typedef float Vec4[4];

/* ---- colour, depth, uniforms ---- */

unsigned r300_cb_bpp(R300CbView v)
{
    static const uint8_t bpp[CBV__MAX] = {
        [CBV_8888] = 4, [CBV_565] = 2, [CBV_1555] = 2, [CBV_4444] = 2,
        [CBV_I8] = 1, [CBV_UV88] = 2, [CBV_16] = 2, [CBV_16_16] = 4,
        [CBV_16_16_16_16] = 8, [CBV_16F] = 2, [CBV_16F_16F] = 4,
        [CBV_16F_16F_16F_16F] = 8, [CBV_32F] = 4, [CBV_32F_32F] = 8,
        [CBV_32F_32F_32F_32F] = 16,
    };

    return bpp[v];
}

bool r300_cb_is_float(R300CbView v)
{
    return v >= CBV_16F;
}

static R300CbView cb_view(uint32_t pitch, uint32_t out_fmt)
{
    unsigned of = out_fmt & 0x1f;

    switch (COLORPITCH_FORMAT(pitch)) {
    case CF_ARGB1555:
        return CBV_1555;
    case CF_RGB565:
        return CBV_565;
    case CF_ARGB4444:
        return CBV_4444;
    case CF_I8:
        return CBV_I8;
    case CF_UV88:
        return of == OF_C_16 ? CBV_16 : of == OF_C_16_FP ? CBV_16F : CBV_UV88;
    case CF_ARGB8888:
        switch (of) {
        case OF_C2_16:
            return CBV_16_16;
        case OF_C2_16_FP:
            return CBV_16F_16F;
        case OF_C_32_FP:
            return CBV_32F;
        default:
            /* also C4_10: the buffer format decides what is stored */
            return CBV_8888;
        }
    case CF_ARGB16161616:
        return of == OF_C4_16_FP ? CBV_16F_16F_16F_16F :
               of == OF_C2_32_FP ? CBV_32F_32F : CBV_16_16_16_16;
    case CF_ARGB32323232:
        return CBV_32F_32F_32F_32F;
    default:
        return CBV_NONE;
    }
}

unsigned r300_cb_format_bpp(uint32_t colorpitch)
{
    return r300_cb_bpp(cb_view(colorpitch, 0));
}

static const char *draw_targets(const R300State *st, const R300DrawEnv *env,
                                uint32_t written, R300Draw *d)
{
    uint32_t tl = r300_reg(st, R_SC_SCISSORS_TL);
    uint32_t br = r300_reg(st, R_SC_SCISSORS_BR);
    unsigned multi = ((r300_reg(st, R_RB3D_CCTL) >> 5) & 3) + 1;
    uint32_t zcntl = r300_reg(st, R_ZB_CNTL), avail;
    unsigned n;

    /* scissors are inclusive, and biased so that they can be negative */
    d->scissor[0] = MAX((tl & 0x1fff), SC_COORD_OFFSET) - SC_COORD_OFFSET;
    d->scissor[1] = MAX(((tl >> 13) & 0x1fff), SC_COORD_OFFSET) -
                    SC_COORD_OFFSET;
    d->scissor[2] = MAX((br & 0x1fff) + 1, SC_COORD_OFFSET) - SC_COORD_OFFSET;
    d->scissor[3] = MAX(((br >> 13) & 0x1fff) + 1, SC_COORD_OFFSET) -
                    SC_COORD_OFFSET;
    d->scissor[2] = MIN(d->scissor[2], R300_MAX_DIM);
    d->scissor[3] = MIN(d->scissor[3], R300_MAX_DIM);

    for (n = 0; n < R300_NUM_TARGETS && d->u.chanmask; n++) {
        uint32_t pitch = r300_reg(st, R_RB3D_COLORPITCH0 + 4 * n);
        uint32_t fmt = r300_reg(st, R_US_OUT_FMT_0 + 4 * n);
        R300Target *t = &d->target[n];

        if (n && n >= multi && (!((written >> n) & 1) ||
                                (fmt & 0x1f) == OF_UNUSED)) {
            break;
        }
        if (n && (fmt & 0x1f) == OF_UNUSED) {
            fmt = r300_reg(st, R_US_OUT_FMT_0);
        }
        t->view = cb_view(pitch, fmt);
        t->pitch = (pitch & 0x3ffe) * r300_cb_bpp(t->view);
        if (!t->pitch ||
            !env->target_to_vram(env->opaque,
                                 r300_reg(st, R_RB3D_COLOROFFSET0 + 4 * n) &
                                 ~0x1fu, &t->vram_off, &avail)) {
            if (n) {
                break;
            }
            return "colour buffer not usable";
        }
        d->scissor[2] = MIN(d->scissor[2], pitch & 0x3ffe);
        d->scissor[3] = MIN(d->scissor[3], avail / t->pitch);
        d->fs.target_view[n] = t->view;
        d->fs.target_src[n] = n < multi && multi > 1 ? 0 : n;
        for (int i = 0; i < 4; i++) {
            d->u.out_sel[n][i] = (fmt >> (8 + 2 * i)) & 3;
        }
    }
    d->fs.num_targets = n;

    if ((zcntl & (ZB_STENCIL_ENABLE | ZB_Z_ENABLE)) ||
        (d->u.flags & R300_U_ZCLEAR)) {
        uint32_t pitch = r300_reg(st, R_ZB_DEPTHPITCH) & 0x3ffc;
        /* 16-bit integer and 13E3 float (treated as integer), or Z24S8 */
        unsigned bpp = (r300_reg(st, R_ZB_FORMAT) & 0xf) < 2 ? 2 : 4;

        d->depth.pitch = pitch * bpp;
        if (!pitch ||
            !env->target_to_vram(env->opaque,
                                 r300_reg(st, R_ZB_DEPTHOFFSET) & ~0x1fu,
                                 &d->depth.vram_off, &avail)) {
            return "depth buffer not usable";
        }
        d->scissor[2] = MIN(d->scissor[2], pitch);
        d->scissor[3] = MIN(d->scissor[3], avail / d->depth.pitch);
        d->fs.depth_bpp = bpp;
    }
    if (d->scissor[0] >= d->scissor[2] || d->scissor[1] >= d->scissor[3]) {
        return "empty scissor";
    }
    if (!n && !d->fs.depth_bpp) {
        return "nothing to write";
    }
    return NULL;
}

/* The fragment program's constants: 1.7.16 floats. */
static float float24(uint32_t v)
{
    union { uint32_t u; float f; } x;
    uint32_t exp = (v >> 16) & 0x7f;

    x.u = (v & 0x800000) << 8;
    if (v & 0x7fffff) {
        x.u |= (exp - 63 + 127) << 23 | (v & 0xffff) << 7;
    }
    return x.f;
}

static void draw_uniforms(const R300State *st, R300FsUniforms *u)
{
    uint32_t bc = r300_reg(st, R_RB3D_BLEND_COLOR);

    for (int i = 0; i < R300_NUM_CONSTS; i++) {
        for (int c = 0; c < 4; c++) {
            u->consts[i][c] = float24(r300_reg(st, R_PFS_PARAM_0_X +
                                                   16 * i + 4 * c));
        }
    }
    for (int i = 0; i < 4; i++) {
        uint32_t tl = r300_reg(st, R_SC_CLIPRECT_TL_0 + 8 * i);
        uint32_t br = r300_reg(st, R_SC_CLIPRECT_TL_0 + 8 * i + 4);

        u->blend_color[i] = ((bc >> (8 * i)) & 0xff) / 255.0f;
        u->cliprect[i][0] = (int)(tl & 0x1fff) - SC_COORD_OFFSET;
        u->cliprect[i][1] = (int)((tl >> 13) & 0x1fff) - SC_COORD_OFFSET;
        u->cliprect[i][2] = (int)(br & 0x1fff) - SC_COORD_OFFSET;
        u->cliprect[i][3] = (int)((br >> 13) & 0x1fff) - SC_COORD_OFFSET;
    }
    for (int i = 0; i < 3; i++) {
        u->fog_color[i] = (r300_reg(st, R_FG_FOG_COLOR_R + 4 * i) & 0x3ff) /
                          1023.0f;
    }
    u->fog_color[3] = (r300_reg(st, R_FG_FOG_FACTOR) & 0x3ff) / 1023.0f;
    u->cblend = r300_reg(st, R_RB3D_CBLEND);
    u->ablend = r300_reg(st, R_RB3D_ABLEND);
    if (!(u->cblend & 2)) {
        u->ablend = u->cblend;          /* no separate alpha function */
    }
    u->chanmask = r300_reg(st, R_RB3D_COLOR_CHANNEL_MASK) & 0xf;
    u->rop = r300_reg(st, R_RB3D_ROPCNTL);
    u->alpha_func = r300_reg(st, R_FG_ALPHA_FUNC);
    u->clip_rule = r300_reg(st, R_SC_CLIP_RULE) & 0xffff;
    u->fog_blend = r300_reg(st, R_FG_FOG_BLEND) & 7;
    u->depth_src = r300_reg(st, R_FG_DEPTH_SRC) & 1;
    u->zcntl = r300_reg(st, R_ZB_CNTL);
    u->zscntl = r300_reg(st, R_ZB_ZSTENCILCNTL);
    u->zrefmask = r300_reg(st, R_ZB_STENCILREFMASK);
    u->flags = r300_reg(st, R_SU_POLY_OFFSET_ENABLE) & 3;
    if (r300_reg(st, R_ZB_BW_CNTL) & ZB_CB_CLEAR) {
        /*
         * the depth unit helps to clear a colour buffer, whatever ZB_CNTL
         * says
         */
        u->flags |= R300_U_ZCLEAR;
        u->zclear = r300_reg(st, R_ZB_DEPTHCLEARVALUE);
    }
    /*
     * The scale multiplies the depth slope per subpixel, a twelfth of a
     * pixel. The offset is in units of 2^-24 of the depth range.
     */
    for (int i = 0; i < 2; i++) {
        uint32_t r = R_SU_POLY_OFFSET_FRONT_SCALE + 8 * i;

        u->poly_offset[2 * i] = r300_regf(st, r) / 12.0f;
        u->poly_offset[2 * i + 1] = r300_regf(st, r + 4) / 16777216.0f;
        if ((r300_reg(st, R_ZB_FORMAT) & 0xf) < 2) {
            /* drivers scale it up by 16 for 16-bit buffers */
            u->poly_offset[2 * i] /= 16.0f;
        }
    }
}

static void draw_textures(const R300State *st, const R300DrawEnv *env,
                          R300Draw *d)
{
    uint32_t enable = r300_reg(st, R_TX_ENABLE), avail;

    for (unsigned k = 0; k < R300_NUM_TEX; k++) {
        R300FsUnit *unit = &d->fs.unit[k];
        R300Texture *t = &d->tex[k];
        uint32_t f1 = r300_reg(st, R_TX_FORMAT1_0 + 4 * k);

        if (!((d->fs.units >> k) & 1)) {
            continue;
        }
        if (!((enable >> k) & 1) || !r300_tex_setup(st, k, t)) {
            /* nothing bound: whatever is read, the result is (0, 0, 0, 1) */
            unit->dim = R300_DIM_NONE;
            memcpy(unit->swizzle, (uint8_t[]) { 4, 4, 4, 5 }, 4);
            continue;
        }
        unit->dim = t->dim;
        for (int i = 0; i < 4; i++) {
            unsigned s = (f1 >> (i == 3 ? 9 : 12 + 3 * i)) & 7;

            /*
             * Compressed texels and converted video come out as R, G, B, A
             * whatever component is selected; only the constants count.
             */
            if (s < 4 && (t->yuv || (t->format >= TXF_DXT1 &&
                                     t->format <= TXF_DXT5))) {
                s = i;
            }
            unit->swizzle[i] = s;
        }
        for (int i = 0; i < (t->dim == 1 ? 3 : t->dim == 2 ? 0 : 2); i++) {
            /* the old GL_CLAMP: a filter at the edge reaches the border */
            bool gl_clamp = (t->wrap[i] & 6) == 4 && t->mag >= 2;
            bool border = t->wrap[i] >= 6 || gl_clamp;

            /* the shader mirrors for all modes that do so once */
            unit->border |= border << i |
                            (t->wrap[i] >= 3 && t->wrap[i] & 1) << (3 + i);
            unit->clamp |= gl_clamp << i;
        }
        if (unit->border & 7) {
            unit->border |= (t->mag >= 2) << 6;
        }
        if (!env->to_vram(env->opaque, t->addr, &t->vram_off, &avail) ||
            avail < t->size) {
            t->vram_off = ~0u;
        }
        memcpy(d->u.border[k], t->border, sizeof(t->border));
        d->u.tex_size[k][0] = t->width;
        d->u.tex_size[k][1] = t->height;
        d->u.tex_size[k][2] = t->depth;
        d->u.tex_size[k][3] = t->lod_bias;
    }
}

/* ---- vertex fetch ---- */

typedef struct Fetch {
    const R300State *st;
    const R300DrawEnv *env;
    const uint32_t *immd;           /* vertices in the packet, or NULL */
    uint32_t immd_dw;
    uint32_t vtx_size;              /* dwords per vertex in the packet */
    unsigned num_arrays;
    struct {
        uint32_t addr, stride;      /* dwords */
        unsigned swap;
    } array[16];
    struct {
        uint8_t type, dst, array;
        uint8_t offset;             /* dwords from the start of the element */
        bool is_signed, normalize;
        uint16_t ext;               /* swizzle and write mask */
    } elem[16];
    unsigned num_elems;
} Fetch;

enum {
    VT_FLOAT_1, VT_FLOAT_2, VT_FLOAT_3, VT_FLOAT_4, VT_BYTE, VT_D3DCOLOR,
    VT_SHORT_2, VT_SHORT_4, VT_VECTOR_3_TTT, VT_VECTOR_3_EET, VT_FLOAT_8,
    VT_FLT16_2, VT_FLT16_4,
};

static const uint8_t vt_dwords[] = {
    1, 2, 3, 4, 1, 1, 1, 2, 1, 1, 8, 1, 2
};

static const char *fetch_setup(Fetch *f)
{
    const R300State *st = f->st;
    unsigned cursor = 0;
    uint32_t off, avail;

    f->num_arrays = MIN(r300_reg(st, R_VAP_VTX_NUM_ARRAYS) & 0x1f, 16);
    for (unsigned i = 0; i < f->num_arrays; i++) {
        uint32_t r = R_VAP_VTX_NUM_ARRAYS + 4 + (i / 2) * 12;
        uint32_t fmt = r300_reg(st, r) >> (16 * (i % 2));

        f->array[i].stride = (fmt >> 8) & 0x7f;
        f->array[i].addr = r300_reg(st, r + 4 + 4 * (i % 2)) & ~3u;
        /* The swapper sits at the bus: what is in VRAM is read as it is. */
        if (!f->env->to_vram(f->env->opaque, f->array[i].addr, &off, &avail)) {
            f->array[i].swap = r300_reg(st, R_VAP_CNTL_STATUS) & 3;
        }
    }
    if (!f->immd && !f->num_arrays) {
        return "no vertex arrays";
    }
    f->vtx_size = r300_reg(st, R_VAP_VTX_SIZE) & 0x7f;

    for (unsigned k = 0; k < 16; k++) {
        uint32_t e = r300_reg(st, R_VAP_PROG_STREAM_CNTL_0 + 4 * (k / 2)) >>
                     (16 * (k % 2));

        /* elements without an array of their own share the last one */
        if (!f->immd && k < f->num_arrays) {
            cursor = 0;
        }
        cursor += (e >> 4) & 0xf;
        f->elem[k].type = e & 0xf;
        f->elem[k].dst = (e >> 8) & 0x1f;
        f->elem[k].is_signed = (e >> 14) & 1;
        f->elem[k].normalize = (e >> 15) & 1;
        f->elem[k].ext = r300_reg(st, R_VAP_PROG_STREAM_CNTL_EXT_0 +
                                      4 * (k / 2)) >> (16 * (k % 2));
        f->elem[k].array = MIN(k, MAX(f->num_arrays, 1) - 1);
        f->elem[k].offset = cursor;
        if (f->elem[k].type > VT_FLT16_4) {
            return "unknown vertex format";
        }
        cursor += vt_dwords[f->elem[k].type];
        f->num_elems = k + 1;
        if (e & (1u << 13)) {
            break;
        }
    }
    return NULL;
}

static float fixed(uint32_t v, unsigned bits, bool is_signed, bool normalize)
{
    float f = is_signed ? (float)sextract32(v, 0, bits)
                        : (float)extract32(v, 0, bits);

    if (normalize) {
        f /= (1u << (is_signed ? bits - 1 : bits)) - 1;
        f = fmaxf(f, -1.0f);
    }
    return f;
}

static void fetch_store(uint16_t ext, const float c[4], float *dst)
{
    for (int i = 0; i < 4; i++) {
        if ((ext >> (12 + i)) & 1) {
            unsigned s = (ext >> (3 * i)) & 7;

            dst[i] = s < 4 ? c[s] : s == 5 ? 1.0f : 0.0f;
        }
    }
}

static bool fetch_vertex(const Fetch *f, uint32_t vtx,
                         Vec4 in[R300_PVS_INPUTS])
{
    memset(in, 0, sizeof(Vec4) * R300_PVS_INPUTS);
    for (unsigned k = 0; k < f->num_elems; k++) {
        unsigned type = f->elem[k].type, dst = f->elem[k].dst;
        bool sgn = f->elem[k].is_signed, norm = f->elem[k].normalize;
        unsigned n = vt_dwords[type];
        union { uint32_t u[8]; float f[8]; } w;
        float c[4] = { 0, 0, 0, 1 };

        if (f->immd) {
            uint64_t at = (uint64_t)vtx * f->vtx_size + f->elem[k].offset;

            if (at + n > f->immd_dw) {
                return false;
            }
            memcpy(w.u, f->immd + at, n * 4);
        } else {
            unsigned a = f->elem[k].array;
            uint32_t addr = f->array[a].addr +
                            (vtx * f->array[a].stride + f->elem[k].offset) * 4;

            if (!f->env->read(f->env->opaque, addr, w.u, n * 4)) {
                return false;
            }
            for (unsigned i = 0; i < n; i++) {
                w.u[i] = r300_swap32(le32_to_cpu(w.u[i]),
                                      f->array[a].swap);
            }
        }
        if (dst >= R300_PVS_INPUTS) {
            continue;
        }
        switch (type) {
        case VT_FLOAT_1 ... VT_FLOAT_4:
            memcpy(c, w.f, n * 4);
            break;
        case VT_D3DCOLOR:
            for (int i = 0; i < 4; i++) {
                c[i == 3 ? 3 : 2 - i] = fixed(w.u[0] >> (8 * i), 8, sgn, true);
            }
            break;
        case VT_BYTE:
            for (int i = 0; i < 4; i++) {
                c[i] = fixed(w.u[0] >> (8 * i), 8, sgn, norm);
            }
            break;
        case VT_SHORT_2:
        case VT_SHORT_4:
            for (int i = 0; i < n * 2; i++) {
                c[i] = fixed(w.u[i / 2] >> (16 * (i % 2)), 16, sgn, norm);
            }
            break;
        case VT_VECTOR_3_TTT:
            for (int i = 0; i < 3; i++) {
                c[i] = fixed(w.u[0] >> (10 * i), 10, sgn, norm);
            }
            break;
        case VT_VECTOR_3_EET:
            c[0] = fixed(w.u[0], 11, sgn, norm);
            c[1] = fixed(w.u[0] >> 11, 11, sgn, norm);
            c[2] = fixed(w.u[0] >> 22, 10, sgn, norm);
            break;
        case VT_FLOAT_8:
            fetch_store(f->elem[k].ext, w.f, in[dst]);
            if (dst + 1 < R300_PVS_INPUTS) {
                fetch_store(f->elem[k].ext, w.f + 4, in[dst + 1]);
            }
            continue;
        case VT_FLT16_2:
        case VT_FLT16_4:
            for (int i = 0; i < n * 2; i++) {
                c[i] = r300_half((w.u[i / 2] >> (16 * (i % 2))) & 0xffff);
            }
            break;
        }
        fetch_store(f->elem[k].ext, c, in[dst]);
    }
    return true;
}

/* ---- from vertex program outputs to interpolants ---- */

typedef struct Routing {
    int8_t pos, psize, color[4];    /* output vectors, -1 if absent */
    unsigned num_scalars;           /* texture coordinates are one long list */
    uint8_t scalar[32];             /* output << 2 | component */
    unsigned num_varyings;
    struct {
        bool is_tex;
        uint32_t ip;                /* RS_IP_n */
    } vary[R300_MAX_VARYINGS];
} Routing;

static void draw_routing(const R300State *st, R300FsKey *key, Routing *r)
{
    uint32_t fmt0 = r300_reg(st, R_VAP_OUTPUT_VTX_FMT_0);
    uint32_t fmt1 = r300_reg(st, R_VAP_OUTPUT_VTX_FMT_1);
    unsigned count = (r300_reg(st, R_RS_INST_COUNT) & 0xf) + 1;
    int slot = 0;

    memset(r, 0, sizeof(*r));
    r->pos = slot++;
    r->psize = fmt0 & VTX_FMT_PT_SIZE ? slot++ : -1;
    for (int i = 0; i < 4; i++) {
        r->color[i] = (fmt0 >> (1 + i)) & 1 ? slot++ : -1;
    }
    for (int i = 0; i < 8; i++) {
        unsigned n = MIN((fmt1 >> (3 * i)) & 7, 4);

        for (unsigned c = 0; c < n; c++) {
            r->scalar[r->num_scalars++] = slot << 2 | c;
        }
        slot += n > 0;
    }

    memset(key->route, -1, sizeof(key->route));
    /* there are eight instructions, even if the count can say more */
    for (unsigned i = 0; i < MIN(count, 8); i++) {
        uint32_t inst = r300_reg(st, R_RS_INST_0 + 4 * i);

        for (int col = 0; col < 2; col++) {
            unsigned n = r->num_varyings;
            unsigned ip = col ? inst >> 11 : inst;

            if (!((inst >> (col ? 14 : 3)) & 1) || n == R300_MAX_VARYINGS) {
                continue;
            }
            r->vary[n].is_tex = !col;
            r->vary[n].ip = r300_reg(st, R_RS_IP_0 + 4 * (ip & 7));
            key->route[(inst >> (col ? 17 : 6)) & 0x1f] = n;
            r->num_varyings++;
        }
    }
    key->num_varyings = r->num_varyings;
}

#define VARY_ZERO   0x80
#define VARY_ONE    0x81
#define VARY_SPRITE 0x82            /* + component of the generated (s, t) */

/*
 * Where component c of varying k comes from: output << 2 | component, a
 * constant, or the coordinates the rasterizer generates for points and lines,
 * which follow the vertex's own. *color is the RS colour it belongs to.
 */
static uint8_t vary_source(const Routing *r, unsigned k, unsigned c,
                           int *color)
{
    uint32_t ip = r->vary[k].ip;

    *color = -1;
    if (r->vary[k].is_tex) {
        unsigned sel = (ip >> (13 + 3 * c)) & 7, s = (ip & 0x3f) + sel;

        if (sel >= 4) {
            return sel == 5 ? VARY_ONE : VARY_ZERO;
        }
        if (s < r->num_scalars) {
            return r->scalar[s];
        }
        s -= r->num_scalars;
        return s < 2 ? VARY_SPRITE + s : s == 3 ? VARY_ONE : VARY_ZERO;
    } else {
        /* COL_FMT: which channels are replaced with 0 or 1 */
        unsigned fmt = (ip >> 9) & 0xf, ptr = (ip >> 6) & 7;
        unsigned mode = c < 3 ? fmt >> 2 : fmt & 3;

        if (mode) {
            return mode == 2 ? VARY_ONE : VARY_ZERO;
        }
        if (ptr > 3) {
            return VARY_ZERO;
        }
        *color = ptr;
        return r->color[ptr] < 0 ? VARY_ZERO : r->color[ptr] << 2 | c;
    }
}

/* ---- primitives ---- */

/* The vertices that can provoke a flat colour, and which edges are drawn. */
typedef struct Prov {
    uint32_t v[4];                  /* first, second, third, last */
    uint8_t edges;                  /* bit n: from vertex n to n + 1 */
} Prov;

typedef struct Prims {
    unsigned verts;                 /* per primitive: 1, 2 or 3 */
    uint32_t count;
    uint32_t *idx;
    Prov *prov;
} Prims;

static void prim_add(Prims *p, uint32_t a, uint32_t b, uint32_t c, Prov prov)
{
    uint32_t v[3] = { a, b, c };

    memcpy(p->idx + p->count * p->verts, v, p->verts * sizeof(*v));
    p->prov[p->count++] = prov;
}

/* Split a primitive of n vertices up into points, lines or triangles. */
static bool prims_assemble(Prims *p, unsigned type, uint32_t n)
{
    memset(p, 0, sizeof(*p));
    p->idx = g_new(uint32_t, (size_t)n * 3 + 3);
    p->prov = g_new(Prov, (size_t)n + 1);
#define PROV(a, b, c, l, e) (Prov) { { a, b, c, l }, e }
    switch (type) {
    case 1:                             /* points */
        p->verts = 1;
        for (uint32_t i = 0; i < n; i++) {
            prim_add(p, i, 0, 0, PROV(i, i, i, i, 0));
        }
        break;
    case 2:                             /* lines */
        p->verts = 2;
        for (uint32_t i = 0; i + 1 < n; i += 2) {
            prim_add(p, i, i + 1, 0, PROV(i, i + 1, i + 1, i + 1, 1));
        }
        break;
    case 3:                             /* line strip */
    case 12:                            /* line loop */
        p->verts = 2;
        for (uint32_t i = 0; i + 1 < n; i++) {
            prim_add(p, i, i + 1, 0, PROV(i, i + 1, i + 1, i + 1, 1));
        }
        if (type == 12 && n > 2) {
            prim_add(p, n - 1, 0, 0, PROV(n - 1, 0, 0, 0, 1));
        }
        break;
    case 4:                             /* triangles */
    case 7:
        p->verts = 3;
        for (uint32_t i = 0; i + 2 < n; i += 3) {
            prim_add(p, i, i + 1, i + 2, PROV(i, i + 1, i + 2, i + 2, 7));
        }
        break;
    case 5:                             /* fan */
        p->verts = 3;
        for (uint32_t i = 1; i + 1 < n; i++) {
            prim_add(p, 0, i, i + 1, PROV(0, i, i + 1, i + 1, 7));
        }
        break;
    case 6:                             /* strip */
        p->verts = 3;
        for (uint32_t i = 0; i + 2 < n; i++) {
            unsigned odd = i & 1;

            prim_add(p, i + odd, i + 1 - odd, i + 2,
                     PROV(i, i + 1, i + 2, i + 2, 7));
        }
        break;
    case 13:                            /* quads */
        p->verts = 3;
        for (uint32_t i = 0; i + 3 < n; i += 4) {
            prim_add(p, i, i + 1, i + 2, PROV(i, i + 1, i + 2, i + 3, 3));
            prim_add(p, i, i + 2, i + 3, PROV(i, i + 1, i + 2, i + 3, 6));
        }
        break;
    case 14:                            /* quad strip */
        p->verts = 3;
        for (uint32_t i = 0; i + 3 < n; i += 2) {
            prim_add(p, i, i + 1, i + 3, PROV(i, i + 1, i + 2, i + 3, 3));
            prim_add(p, i, i + 3, i + 2, PROV(i, i + 1, i + 2, i + 3, 6));
        }
        break;
    case 15:                            /* polygon */
        /* "last" selects the first vertex, the others count from the second */
        p->verts = 3;
        for (uint32_t i = 1; i + 1 < n; i++) {
            prim_add(p, 0, i, i + 1,
                     PROV(1, 2, MIN(3, n - 1), 0,
                          (i == 1) | 2 | (i + 2 == n) << 2));
        }
        break;
    }
#undef PROV
    return p->count > 0;
}

static void prims_free(Prims *p)
{
    g_free(p->idx);
    g_free(p->prov);
}

/* ---- the vertex pipeline on the CPU ---- */

typedef struct Build {
    const R300State *st;
    R300Draw *d;
    Routing r;
    Vec4 (*out)[R300_PVS_OUTPUTS];  /* program outputs per vertex */
    Vec4 *pos;                      /* clip space position per vertex */
    float viewport[6];
    uint32_t vte;

    GArray *verts;                  /* Vec4, d->stride per vertex */
    GArray *tris, *lines;           /* uint32_t indices */
    uint32_t *plain;                /* vertex as shaded, or ~0: not emitted */

    uint32_t color_control;
    uint32_t clip;
    bool two_sided;
    bool flat;                      /* some colour is not interpolated */
    float stipple;                  /* pattern position, in subpixels */
} Build;

/* Window coordinates; valid only for a position that has been divided. */
static void window_xy(const float p[4], float *x, float *y)
{
    float w = p[3] != 0.0f ? p[3] : 1.0f;

    *x = (p[0] / w + 1.0f) * NDC_SCALE;
    *y = (1.0f - p[1] / w) * NDC_SCALE;
}

static void move_xy(float p[4], float x, float y)
{
    float w = p[3] != 0.0f ? p[3] : 1.0f;

    p[0] = (x / NDC_SCALE - 1.0f) * w;
    p[1] = (1.0f - y / NDC_SCALE) * w;
}

static void viewport_state(const R300State *st, float vp[6])
{
    uint32_t vte = r300_reg(st, R_VAP_VTE_CNTL);

    for (int i = 0; i < 6; i++) {
        vp[i] = (vte >> i) & 1 ? r300_regf(st, R_SE_VPORT_XSCALE + 4 * i)
                               : i % 2 ? 0.0f : 1.0f;
    }
}

static void viewport_transform(const Build *b, const float c[4], float p[4])
{
    const float *vp = b->viewport;

    if (!(b->vte & VTX_XY_FMT)) {
        /* Stay linear in clip space: the host clips and divides. */
        p[0] = vp[0] / NDC_SCALE * c[0] + (vp[1] / NDC_SCALE - 1.0f) * c[3];
        p[1] = -vp[2] / NDC_SCALE * c[1] + (1.0f - vp[3] / NDC_SCALE) * c[3];
        p[2] = vp[4] * c[2] + vp[5] * c[3];
        p[3] = c[3];
    } else {
        /* x and y are divided already; w may still correct perspective */
        float w = b->vte & VTX_W0_FMT ? c[3] : 1.0f / c[3];

        if (!(w > 0.0f) || !isfinite(w)) {
            w = 1.0f;
        }
        p[0] = ((vp[0] * c[0] + vp[1]) / NDC_SCALE - 1.0f) * w;
        p[1] = (1.0f - (vp[2] * c[1] + vp[3]) / NDC_SCALE) * w;
        p[2] = fminf(fmaxf(vp[4] * c[2] + vp[5], 0.0f), 1.0f) * w;
        p[3] = w;
    }
}

static float s312(uint32_t v)
{
    return (int16_t)v / 4096.0f;
}

/* Colour c of vertex v on a front or back face. */
static const float *face_color(const Build *b, uint32_t v, int c, bool back)
{
    static const float zero[4];
    int slot = b->r.color[c];

    if (back && b->two_sided && c < 2 && b->r.color[2 + c] >= 0) {
        slot = b->r.color[2 + c];
    }
    return slot < 0 ? zero : b->out[v][slot];
}

/* Append a vertex and return its index. sprite is the generated (s, t). */
static uint32_t emit_vertex(Build *b, uint32_t v, const Prov *prov, bool back,
                            const float *sprite)
{
    const R300State *st = b->st;
    const R300Draw *d = b->d;
    uint32_t n = b->verts->len, fog_sel = r300_reg(st, R_GB_SELECT) & 7;
    bool plain = !sprite && !b->flat && !(back && b->two_sided);
    Vec4 *o;

    if (plain && b->plain[v] != ~0u) {
        return b->plain[v];
    }
    g_array_set_size(b->verts, n + d->stride);
    o = &g_array_index(b->verts, Vec4, n);
    n /= d->stride;
    if (plain) {
        b->plain[v] = n;
    }
    memset(o, 0, d->stride * sizeof(*o));
    memcpy(o[0], b->pos[v], sizeof(*o));
    if (d->u.fog_blend & 1) {
        const float *p = b->pos[v];
        float f = fog_sel < 4 ? face_color(b, v, fog_sel, false)[3] :
                  fog_sel == 4 ? b->out[v][b->r.pos][3] :
                  p[2] / (p[3] != 0.0f ? p[3] : 1.0f);

        o[1][0] = f * r300_regf(st, R_GA_FOG_SCALE) +
                  r300_regf(st, R_GA_FOG_OFFSET);
    }
    for (unsigned k = 0; k < b->r.num_varyings; k++) {
        for (int c = 0; c < 4; c++) {
            int col;
            uint8_t s = vary_source(&b->r, k, c, &col);
            float x = 0.0f;

            if (col >= 0) {
                /* constant, flat or smooth, for RGB and alpha separately */
                unsigned mode = (b->color_control >> (4 * col +
                                                      (c == 3 ? 2 : 0))) & 3;
                uint32_t pv = prov->v[(b->color_control >> 16) & 3];

                if (mode == 0) {
                    uint32_t solid = r300_reg(st, c < 2 ? R_GA_SOLID_RG
                                                        : R_GA_SOLID_BA);
                    x = s312(c % 2 ? solid : solid >> 16);
                } else {
                    x = face_color(b, mode == 1 ? pv : v, col, back)[c];
                }
            } else if (s < VARY_ZERO) {
                x = b->out[v][s >> 2][s & 3];
            } else if (s >= VARY_SPRITE) {
                x = sprite ? sprite[s - VARY_SPRITE] : 0.0f;
            } else {
                x = s == VARY_ONE;
            }
            o[2 + k][c] = x;
        }
    }
    if (b->clip) {
        float *dist = o[2 + b->r.num_varyings];
        const float *c = b->out[v][b->r.pos];

        for (int i = 0; i < 8; i++) {
            dist[i] = 1.0f;
            if ((b->clip >> i) & 1) {
                const float *p = (const float *)st->pvs[R300_PVS_UCP + i];

                dist[i] = c[0] * p[0] + c[1] * p[1] + c[2] * p[2] + c[3] * p[3];
            }
        }
    }
    return n;
}

static float *vertex_pos(Build *b, uint32_t index)
{
    return g_array_index(b->verts, Vec4, (size_t)index * b->d->stride);
}

static void emit_quad(Build *b, const uint32_t q[4])
{
    uint32_t idx[6] = { q[0], q[1], q[2], q[0], q[2], q[3] };

    g_array_append_vals(b->tris, idx, 6);
}

/*
 * A point is a rectangle around its vertex, GA_POINT_SIZE large (in sixths of
 * a pixel, height in the low half), or as large as the vertex program says.
 * The generated texture coordinates run from (S0, T1) at the top left to
 * (S1, T0). Mac OS X presents the screen as one such point.
 */
static void emit_point(Build *b, uint32_t v, const Prov *prov, bool back)
{
    const R300State *st = b->st;
    uint32_t size = r300_reg(st, R_GA_POINT_SIZE);
    float hw = (size >> 16) / 12.0f, hh = (size & 0xffff) / 12.0f, x, y;
    float s0 = r300_regf(st, R_GA_POINT_S0);
    float t0 = r300_regf(st, R_GA_POINT_S0 + 4);
    float s1 = r300_regf(st, R_GA_POINT_S0 + 8);
    float t1 = r300_regf(st, R_GA_POINT_S0 + 12);
    uint32_t q[4];

    if (b->pos[v][3] <= 0.0f) {
        return;                         /* behind the eye */
    }
    if (b->r.psize >= 0) {
        uint32_t mm = r300_reg(st, R_GA_POINT_MINMAX);
        float s = b->out[v][b->r.psize][0];

        s = fminf(fmaxf(s, (mm & 0xffff) / 6.0f), (mm >> 16) / 6.0f);
        hw = hh = s / 2.0f;
    }
    window_xy(b->pos[v], &x, &y);
    for (int i = 0; i < 4; i++) {       /* clockwise from the top left */
        bool right = i == 1 || i == 2, bottom = i >= 2;
        float st2[2] = { right ? s1 : s0, bottom ? t0 : t1 };

        q[i] = emit_vertex(b, v, prov, back, st2);
        move_xy(vertex_pos(b, q[i]), right ? x + hw : x - hw,
                bottom ? y + hh : y - hh);
    }
    emit_quad(b, q);
}

/*
 * The first generated coordinate runs from GA_LINE_S0 to S1 along a line, or
 * counts the stipple pattern. Lines wider than a pixel become quads, widened
 * along the minor axis or, with END_TYPE 3, at right angles.
 */
static void emit_line(Build *b, uint32_t v0, uint32_t v1, const Prov *prov,
                      bool back)
{
    const R300State *st = b->st;
    uint32_t cntl = r300_reg(st, R_GA_LINE_CNTL);
    uint32_t config = r300_reg(st, R_GA_LINE_STIPPLE_CONFIG);
    union { uint32_t u; float f; } scale = { .u = config & ~3u };
    float hw = (cntl & 0xffff) / 12.0f, x0, y0, x1, y1, dx, dy, len;
    float s0[2] = { r300_regf(st, R_GA_LINE_S0) };
    float s1[2] = { r300_regf(st, R_GA_LINE_S1) };
    uint32_t q[4];

    window_xy(b->pos[v0], &x0, &y0);
    window_xy(b->pos[v1], &x1, &y1);
    dx = x1 - x0;
    dy = y1 - y0;
    len = sqrtf(dx * dx + dy * dy);
    if (scale.f != 0.0f) {
        if ((config & 3) == 1) {
            b->stipple = 0.0f;          /* restart for each line */
        }
        s0[0] = b->stipple * scale.f;
        b->stipple += len * 12.0f;
        s1[0] = b->stipple * scale.f;
    }
    if (hw <= 0.75f || b->pos[v0][3] <= 0.0f || b->pos[v1][3] <= 0.0f) {
        q[0] = emit_vertex(b, v0, prov, back, s0);
        q[1] = emit_vertex(b, v1, prov, back, s1);
        g_array_append_vals(b->lines, q, 2);
        return;
    }
    if (((cntl >> 16) & 3) == 3 && len > 0.0f) {
        float ox = -dy / len * hw;

        dy = dx / len * hw;
        dx = ox;
    } else if (fabsf(dx) >= fabsf(dy)) {
        dx = 0.0f;
        dy = hw;
    } else {
        dx = hw;
        dy = 0.0f;
    }
    for (int i = 0; i < 4; i++) {
        bool second = i >= 2;
        float k = i == 0 || i == 3 ? -1.0f : 1.0f;

        q[i] = emit_vertex(b, second ? v1 : v0, prov, back, second ? s1 : s0);
        move_xy(vertex_pos(b, q[i]), (second ? x1 : x0) + k * dx,
                (second ? y1 : y0) + k * dy);
    }
    emit_quad(b, q);
}

/* Counter-clockwise on the screen, as SU_CULL_MODE sees it. */
static bool tri_ccw(const Build *b, const uint32_t v[3])
{
    const float *p0 = b->pos[v[0]], *p1 = b->pos[v[1]], *p2 = b->pos[v[2]];

    /* the sign of the area, times w0 * w1 * w2, which clipping keeps > 0 */
    return p0[0] * (p1[1] * p2[3] - p2[1] * p1[3]) -
           p0[1] * (p1[0] * p2[3] - p2[0] * p1[3]) +
           p0[3] * (p1[0] * p2[1] - p2[0] * p1[1]) > 0.0f;
}

static void emit_triangle(Build *b, const uint32_t v[3], const Prov *prov)
{
    uint32_t cull = r300_reg(b->st, R_SU_CULL_MODE);
    uint32_t mode = r300_reg(b->st, R_GA_POLY_MODE);
    bool back = false;
    unsigned type = 2;

    if (b->two_sided || (mode & 3) == 1) {
        back = tri_ccw(b, v) != !(cull & 4);
        if ((cull >> back) & 1) {
            return;
        }
        if ((mode & 3) == 1) {
            type = (mode >> (back ? 7 : 4)) & 7;
        }
    }
    switch (type) {
    case 0:
        for (int i = 0; i < 3; i++) {
            emit_point(b, v[i], prov, back);
        }
        break;
    case 1:
        for (int i = 0; i < 3; i++) {
            if ((prov->edges >> i) & 1) {
                emit_line(b, v[i], v[(i + 1) % 3], prov, back);
            }
        }
        break;
    default:
        for (int i = 0; i < 3; i++) {
            uint32_t o = emit_vertex(b, v[i], prov, back, NULL);

            g_array_append_val(b->tris, o);
        }
        break;
    }
}

/* ---- vertex programs ---- */

static void vs_program(const R300State *st, R300VsProgram *p,
                       Vec4 consts[R300_PVS_CONSTS])
{
    uint32_t code = r300_reg(st, R_VAP_PVS_CODE_CNTL_0);
    uint32_t cc = r300_reg(st, R_VAP_PVS_CONST_CNTL);
    unsigned base = R300_PVS_CONST + (cc & 0xff), max = (cc >> 16) & 0xff;

    /* reads past the end of the program's constants give 0 */
    memset(consts, 0, R300_PVS_CONSTS * sizeof(Vec4));
    for (unsigned i = 0; i <= max && base + i < R300_PVS_VECS; i++) {
        memcpy(consts[i], st->pvs[base + i], sizeof(Vec4));
    }
    p->code = &st->pvs[R300_PVS_CODE];
    p->consts = consts;
    p->first = code & 0x3ff;
    p->last = (code >> 20) & 0x3ff;
    p->fc_opc = r300_reg(st, R_VAP_PVS_FLOW_CNTL_OPC);
    for (int i = 0; i < 16; i++) {
        p->fc_addrs[i] = r300_reg(st, R_VAP_PVS_FLOW_CNTL_ADDRS_0 + 4 * i);
        p->fc_loop[i] = r300_reg(st, R_VAP_PVS_FLOW_CNTL_LOOP_INDEX_0 + 4 * i);
    }
}

/*
 * Leave the vertex program to the host GPU if nothing after it needs whole
 * primitives: triangles that are filled and have smooth colours.
 */
static bool vs_on_gpu(const R300State *st, const R300VsProgram *p,
                      const Routing *r, const Prims *prims, R300Draw *d)
{
    uint32_t cc = r300_reg(st, R_GA_COLOR_CONTROL);
    unsigned fog_sel = r300_reg(st, R_GB_SELECT) & 7;
    R300VsKey *key;

    if (prims->verts != 3 || (r300_reg(st, R_GA_POLY_MODE) & 3) == 1 ||
        r->color[2] >= 0 || r->color[3] >= 0 ||
        (r300_reg(st, R_VAP_VTE_CNTL) & VTX_XY_FMT) ||
        !r300_vs_is_simple(p)) {
        return false;
    }
    key = g_new0(R300VsKey, 1);
    for (unsigned k = 0; k < r->num_varyings; k++) {
        for (int c = 0; c < 4; c++) {
            int col;

            key->vary[k][c] = vary_source(r, k, c, &col);
            if (key->vary[k][c] >= VARY_SPRITE) {
                key->vary[k][c] = VARY_ZERO;
            }
            if (col >= 0 && ((cc >> (4 * col + (c == 3 ? 2 : 0))) & 3) < 2) {
                g_free(key);
                return false;
            }
        }
    }
    key->num_insts = p->last - p->first + 1;
    memcpy(key->code, p->code + p->first, key->num_insts * sizeof(Vec4));
    key->num_varyings = r->num_varyings;
    key->clip_planes = d->fs.clip_planes;
    key->persp = 1;
    key->pos_out = r->pos;
    key->fog_src = 0xff;
    if (d->u.fog_blend & 1) {
        key->fog_src = fog_sel == 4 ? r->pos << 2 | 3 :
                       fog_sel > 4 ? 0xfe :
                       r->color[fog_sel] < 0 ? 0xff :
                       r->color[fog_sel] << 2 | 3;
    }
    d->vs = key;

    d->vsu = g_new0(R300VsUniforms, 1);
    memcpy(d->vsu->consts, p->consts, sizeof(d->vsu->consts));
    memcpy(d->vsu->ucp, st->pvs[R300_PVS_UCP], sizeof(d->vsu->ucp));
    viewport_state(st, d->vsu->vport);
    d->vsu->fog[0] = r300_regf(st, R_GA_FOG_SCALE);
    d->vsu->fog[1] = r300_regf(st, R_GA_FOG_OFFSET);
    return true;
}

/*
 * The distinct vertices a draw uses: list[] their numbers, and map[] from
 * position in the draw to position in list[]. Where many numbers have the same
 * hash, a vertex may be there more than once.
 */
static uint32_t unique_vertices(const uint32_t *order, uint32_t n,
                                uint32_t *list, uint32_t *map)
{
    unsigned bits = MAX(32 - clz32(n), 3) + 1;
    uint32_t mask = (1u << bits) - 1, count = 0;
    g_autofree uint32_t *slot = g_new(uint32_t, mask + 1);

    memset(slot, 0xff, (mask + 1) * sizeof(*slot));
    for (uint32_t i = 0; i < n; i++) {
        uint32_t h = (order[i] * 2654435761u) >> (32 - bits);

        for (int k = 0; k < 16 && slot[h] != ~0u && list[slot[h]] != order[i];
             k++) {
            h = (h + 1) & mask;
        }
        if (slot[h] == ~0u || list[slot[h]] != order[i]) {
            slot[h] = count;
            list[count++] = order[i];
        }
        map[i] = slot[h];
    }
    return count;
}

static const char *draw_vertices(const R300State *st, const R300DrawEnv *env,
                                 Fetch *f, unsigned type,
                                 const uint32_t *order, uint32_t n,
                                 const Routing *r, R300Draw *d)
{
    g_autofree uint32_t *list = g_new(uint32_t, n);
    g_autofree uint32_t *map = g_new(uint32_t, n);
    g_autofree Vec4 *consts = g_new(Vec4, R300_PVS_CONSTS);
    bool bypass = r300_reg(st, R_VAP_CNTL_STATUS) & VAP_PVS_BYPASS;
    uint32_t count = unique_vertices(order, n, list, map), num_out;
    uint64_t budget = VS_BUDGET;
    const char *err = NULL;
    R300VsProgram prog;
    Vec4 in[R300_PVS_INPUTS];
    Prims prims;
    Build b;

    vs_program(st, &prog, consts);

    /* Rectangles give three corners; the fourth completes the quad. */
    if (type == 8) {
        if (!prims_assemble(&prims, 13, n / 3 * 4)) {
            prims_free(&prims);
            return "no primitives";
        }
        num_out = n / 3 * 4;
    } else {
        if (!prims_assemble(&prims, type, n)) {
            prims_free(&prims);
            return "no primitives";
        }
        for (size_t i = 0; i < (size_t)prims.count * prims.verts; i++) {
            prims.idx[i] = map[prims.idx[i]];
        }
        for (uint32_t i = 0; i < prims.count; i++) {
            for (int k = 0; k < 4; k++) {
                prims.prov[i].v[k] = map[MIN(prims.prov[i].v[k], n - 1)];
            }
        }
        num_out = count;
    }

    if (type != 8 && !bypass && env->gpu_vertex_shading &&
        vs_on_gpu(st, &prog, r, &prims, d)) {
        unsigned nin = 0;

        d->vs->inputs = 0;
        for (unsigned k = 0; k < f->num_elems; k++) {
            unsigned dst = f->elem[k].dst;

            d->vs->inputs |= dst < 16 ? 1u << dst : 0;
            if (f->elem[k].type == VT_FLOAT_8 && dst < 15) {
                d->vs->inputs |= 2u << dst;
            }
        }
        nin = MAX(ctpop16(d->vs->inputs), 1);
        d->stride = nin;
        d->verts = g_new0(Vec4, (size_t)count * nin);
        for (uint32_t i = 0; i < count && !err; i++) {
            Vec4 *o = d->verts + (size_t)i * nin;

            if (!fetch_vertex(f, list[i], in)) {
                err = "vertex data not readable";
            }
            for (int k = 0; k < R300_PVS_INPUTS; k++) {
                if ((d->vs->inputs >> k) & 1) {
                    memcpy(*o++, in[k], sizeof(in[k]));
                }
            }
        }
        d->num_verts = count;
        d->num_tri_indices = prims.count * 3;
        d->indices = g_steal_pointer(&prims.idx);
        prims_free(&prims);
        return err;
    }

    b = (Build) {
        .st = st, .d = d, .r = *r,
        .out = g_malloc0_n(num_out, sizeof(*b.out)),
        .pos = g_new(Vec4, num_out),
        .plain = g_new(uint32_t, num_out),
        .verts = g_array_sized_new(false, false, sizeof(Vec4),
                                   num_out * d->stride),
        .tris = g_array_new(false, false, sizeof(uint32_t)),
        .lines = g_array_new(false, false, sizeof(uint32_t)),
        .vte = r300_reg(st, R_VAP_VTE_CNTL),
        .color_control = r300_reg(st, R_GA_COLOR_CONTROL),
        .clip = d->fs.clip_planes,
        .two_sided = r->color[2] >= 0 || r->color[3] >= 0,
        .stipple = r300_reg(st, R_GA_LINE_STIPPLE_VALUE) & 0xffffff,
    };
    viewport_state(st, b.viewport);
    memset(b.plain, 0xff, num_out * sizeof(*b.plain));
    for (int c = 0; c < 4; c++) {
        b.flat |= r->color[c] >= 0 &&
                  (((b.color_control >> (4 * c)) & 3) < 2 ||
                   ((b.color_control >> (4 * c + 2)) & 3) < 2);
    }

    for (uint32_t i = 0; i < (type == 8 ? n / 3 * 3 : count); i++) {
        Vec4 *out = b.out[type == 8 ? i / 3 * 4 + i % 3 : i];

        if (!fetch_vertex(f, type == 8 ? order[i] : list[i], in)) {
            err = "vertex data not readable";
            goto out;
        }
        if (bypass) {
            memcpy(out, in, sizeof(in));
        } else {
            r300_vs_run(&prog, in, out, &budget);
        }
        if (type == 8 && i % 3 == 2) {
            for (int k = 0; k < R300_PVS_OUTPUTS; k++) {
                for (int c = 0; c < 4; c++) {
                    out[16 + k][c] = out[k][c] + out[k - 32][c] -
                                     out[k - 16][c];
                }
            }
        }
    }
    for (uint32_t i = 0; i < num_out; i++) {
        viewport_transform(&b, b.out[i][r->pos], b.pos[i]);
    }

    for (uint32_t i = 0; i < prims.count; i++) {
        const uint32_t *v = prims.idx + (size_t)i * prims.verts;

        if (prims.verts == 3) {
            emit_triangle(&b, v, &prims.prov[i]);
        } else if (prims.verts == 2) {
            emit_line(&b, v[0], v[1], &prims.prov[i], false);
        } else {
            emit_point(&b, v[0], &prims.prov[i], false);
        }
        if (b.verts->len > MAX_EMIT) {
            err = "too much geometry";
            goto out;
        }
    }
    if (prims.verts != 3 || (r300_reg(st, R_GA_POLY_MODE) & 3) == 1) {
        d->cull &= 4;                   /* only polygons are culled */
    }
    d->num_tri_indices = b.tris->len;
    d->num_line_indices = b.lines->len;
    if (!d->num_tri_indices && !d->num_line_indices) {
        err = "everything was culled";
        goto out;
    }
    g_array_append_vals(b.tris, b.lines->data, b.lines->len);
    d->num_verts = b.verts->len / d->stride;
    d->verts = (Vec4 *)g_array_free(b.verts, false);
    d->indices = (uint32_t *)g_array_free(b.tris, false);
    b.verts = b.tris = NULL;

out:
    if (b.verts) {
        g_array_free(b.verts, true);
        g_array_free(b.tris, true);
    }
    g_array_free(b.lines, true);
    g_free(b.out);
    g_free(b.pos);
    g_free(b.plain);
    prims_free(&prims);
    return err;
}

/* ---- */

/*
 * Triangles are clipped to the guard band, which drivers that do not use it
 * set to the viewport. A pixel counts if its centre is inside.
 */
static const char *draw_guard_band(const R300State *st, R300Draw *d)
{
    static const uint16_t adj[2] = { R_VAP_GB_HORZ_CLIP_ADJ,
                                     R_VAP_GB_VERT_CLIP_ADJ };

    if (r300_reg(st, R_VAP_CLIP_CNTL) & VAP_CLIP_DISABLE) {
        return NULL;
    }
    for (int i = 0; i < 2; i++) {
        float half = fabsf(r300_regf(st, R_SE_VPORT_XSCALE + 8 * i) *
                           r300_regf(st, adj[i]));
        float mid = r300_regf(st, R_SE_VPORT_XSCALE + 8 * i + 4);

        /* neither a scale for this axis nor a guard band is infinite */
        if (((r300_reg(st, R_VAP_VTE_CNTL) >> (2 * i)) & 3) == 3 && half > 0) {
            float lo = ceilf(mid - half - 0.5f), hi = ceilf(mid + half - 0.5f);

            if (lo > d->scissor[i]) {
                d->scissor[i] = fminf(lo, R300_MAX_DIM);
            }
            if (hi < d->scissor[2 + i]) {
                d->scissor[2 + i] = fmaxf(hi, 0);
            }
        }
    }
    return d->scissor[0] < d->scissor[2] && d->scissor[1] < d->scissor[3]
           ? NULL : "outside of the viewport";
}

const char *r300_draw_build(const R300State *st, const R300DrawEnv *env,
                            uint32_t vf, const uint32_t *data, uint32_t ndata,
                            R300Draw *d)
{
    uint32_t n = VF_NUM_VERTICES(vf), written;
    g_autofree uint32_t *order = NULL;
    Fetch f = { .st = st, .env = env };
    const char *err;
    Routing r;

    memset(d, 0, sizeof(*d));
    if (!n) {
        return "no vertices";
    }
    draw_uniforms(st, &d->u);
    err = r300_fs_decode(st, &d->fs, &written);
    if (err) {
        return err;
    }
    err = draw_targets(st, env, written, d);
    if (err) {
        return err;
    }
    if ((VF_PRIM(vf) >= 4 && VF_PRIM(vf) <= 7) || VF_PRIM(vf) >= 13) {
        err = draw_guard_band(st, d);
        if (err) {
            return err;
        }
    }
    draw_textures(st, env, d);
    draw_routing(st, &d->fs, &r);
    d->fs.writes_depth &= d->u.depth_src;
    d->fs.clip_planes = r300_reg(st, R_VAP_CLIP_CNTL) & 0x3f;
    d->cull = r300_reg(st, R_SU_CULL_MODE) & 7;
    d->stride = 2 + r.num_varyings + (d->fs.clip_planes ? 2 : 0);

    order = g_new(uint32_t, n);
    if (VF_WALK(vf) == VF_WALK_INDICES) {
        bool wide = vf & VF_INDEX_32;

        if ((wide ? n : DIV_ROUND_UP(n, 2)) > ndata) {
            return "index buffer too short";
        }
        for (uint32_t i = 0; i < n; i++) {
            order[i] = wide ? data[i] :
                       (data[i / 2] >> (16 * (i % 2))) & 0xffff;
        }
    } else {
        for (uint32_t i = 0; i < n; i++) {
            order[i] = i;
        }
        if (VF_WALK(vf) == VF_WALK_VERTEX_EMBEDDED) {
            f.immd = data;
            f.immd_dw = ndata;
        }
    }
    err = fetch_setup(&f);
    if (!err) {
        err = draw_vertices(st, env, &f, VF_PRIM(vf), order, n, &r, d);
    }
    if (err) {
        r300_draw_clear(d);
    }
    return err;
}

void r300_draw_clear(R300Draw *d)
{
    g_clear_pointer(&d->vs, g_free);
    g_clear_pointer(&d->vsu, g_free);
    g_clear_pointer(&d->verts, g_free);
    g_clear_pointer(&d->indices, g_free);
}
