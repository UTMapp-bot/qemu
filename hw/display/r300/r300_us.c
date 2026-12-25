/*
 * ATI R300 fragment shader (US): decoder and interpreter
 *
 * The program is up to four nodes of texture instructions followed by ALU
 * instructions. An ALU instruction has an RGB and an alpha half, each with
 * three source addresses, a "pre-subtract" of the first two, operand selects,
 * an output modifier and a clamp.
 *
 * Based on r300_us.c of https://github.com/linuxkid473/ppc-osx-vgpu by
 * Bruno Castelló.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/bswap.h"
#include "r300.h"
#include "r300_us.h"

const char *r300_fs_decode(const R300State *st, R300FsKey *key,
                           uint32_t *targets_written)
{
    uint32_t config = r300_reg(st, R_US_CONFIG);
    uint32_t offset = r300_reg(st, R_US_CODE_OFFSET);
    unsigned nodes = US_NUM_NODES(config);
    unsigned alu_off = offset & 0x3f, tex_off = (offset >> 13) & 0x1f;

    key->num_nodes = nodes;
    *targets_written = 0;

    for (unsigned n = 0; n < nodes; n++) {
        /* the last node is always in US_CODE_ADDR_3 */
        uint32_t a = r300_reg(st, R_US_CODE_ADDR_0 + 4 * (4 - nodes + n));
        unsigned alu = alu_off + (a & 0x3f), nalu = ((a >> 6) & 0x3f) + 1;
        unsigned tex = tex_off + ((a >> 12) & 0x1f);
        unsigned ntex = ((a >> 17) & 0x1f) + 1;

        if (n == 0 && !(config & US_FIRST_NODE_HAS_TEX)) {
            ntex = 0;
        }
        if (alu + nalu > R300_MAX_ALU || tex + ntex > R300_MAX_TEX_INST ||
            key->num_alu + nalu > R300_MAX_ALU ||
            key->num_tex + ntex > R300_MAX_TEX_INST) {
            return "fragment program runs past the instruction memory";
        }
        key->node_tex[n] = ntex;
        key->node_alu[n] = nalu;
        for (unsigned i = 0; i < ntex; i++) {
            uint32_t t = r300_reg(st, R_US_TEX_INST_0 + 4 * (tex + i));
            unsigned op = US_TEX_OP(t);

            if (op > US_TEX_BIAS) {
                return "unknown texture instruction";
            }
            if (op != US_TEX_NOP && op != US_TEX_KIL) {
                key->units |= 1u << US_TEX_UNIT(t);
            }
            key->tex[key->num_tex++] = t;
        }
        for (unsigned i = 0; i < nalu; i++) {
            uint32_t *k = key->alu[key->num_alu++];

            k[0] = r300_reg(st, R_US_ALU_RGB_ADDR_0 + 4 * (alu + i));
            k[1] = r300_reg(st, R_US_ALU_ALPHA_ADDR_0 + 4 * (alu + i));
            k[2] = r300_reg(st, R_US_ALU_RGB_INST_0 + 4 * (alu + i));
            k[3] = r300_reg(st, R_US_ALU_ALPHA_INST_0 + 4 * (alu + i));
            if (US_RGB_OMASK(k[0])) {
                *targets_written |= 1u << US_RGB_TARGET(k[0]);
            }
            if (US_ALPHA_OMASK(k[1])) {
                *targets_written |= 1u << US_ALPHA_TARGET(k[1]);
            }
            key->writes_depth |= US_ALPHA_OMASK_W(k[1]);
        }
    }
    return NULL;
}

static float us_arg_mod(float v, unsigned mod)
{
    v = mod & US_ARG_ABS ? fabsf(v) : v;
    return mod & US_ARG_NEG ? -v : v;
}

static float us_presub(unsigned op, float s0, float s1)
{
    switch (op) {
    case 0:
        return 1.0f - 2.0f * s0;
    case 1:
        return s1 - s0;
    case 2:
        return s1 + s0;
    default:
        return 1.0f - s0;
    }
}

/* c is the component of the RGB half that is being computed */
static float us_rgb_arg(unsigned sel, int c, const float *cs[3],
                        const float *as[3], const float ps[3], float psa)
{
    if (sel < US_RGB_ALPHA0) {
        return cs[sel / 4][sel % 4 ? sel % 4 - 1 : c];
    } else if (sel < US_RGB_PRESUB) {
        return as[sel - US_RGB_ALPHA0][3];
    } else if (sel < US_RGB_PRESUB_ALPHA) {
        sel -= US_RGB_PRESUB;
        return ps[sel ? sel - 1 : c];
    } else if (sel == US_RGB_PRESUB_ALPHA) {
        return psa;
    } else if (sel == US_RGB_ZERO) {
        return 0.0f;
    } else if (sel == US_RGB_ONE) {
        return 1.0f;
    } else if (sel == US_RGB_HALF) {
        return 0.5f;
    } else if (sel < US_RGB_BRG0) {
        return cs[sel - US_RGB_GBR0][(c + 1) % 3];
    } else if (sel < US_RGB_ABG0) {
        return cs[sel - US_RGB_BRG0][(c + 2) % 3];
    }
    sel -= US_RGB_ABG0;
    return c == 0 ? as[sel][3] : cs[sel][3 - c];
}

static float us_alpha_arg(unsigned sel, const float *cs[3],
                          const float *as[3], const float ps[3], float psa)
{
    if (sel < US_A_ALPHA0) {
        return cs[sel / 3][sel % 3];
    } else if (sel < US_A_PRESUB) {
        return as[sel - US_A_ALPHA0][3];
    } else if (sel < US_A_PRESUB_ALPHA) {
        return ps[sel - US_A_PRESUB];
    } else if (sel == US_A_PRESUB_ALPHA) {
        return psa;
    }
    return sel == US_A_ZERO ? 0.0f : sel == US_A_ONE ? 1.0f : 0.5f;
}

static float us_output(float v, uint32_t inst)
{
    static const float omod[8] = { 1, 2, 4, 8, 0.5f, 0.25f, 0.125f, 1 };

    v *= omod[US_OMOD(inst)];
    return US_CLAMP(inst) ? fminf(fmaxf(v, 0.0f), 1.0f) : v;
}

static void us_alu(const uint32_t k[4], float t[][4], const float consts[][4],
                   R300FsResult *res)
{
    const float *cs[3], *as[3];
    float ps[3], psa, r[3][3], a[3], dp, rr[3], ar;
    uint32_t ri = k[2], ai = k[3];

    for (int i = 0; i < 3; i++) {
        unsigned c = US_SRC(k[0], i), s = US_SRC(k[1], i);

        cs[i] = c & US_SRC_CONST ? consts[c & 0x1f] : t[c];
        as[i] = s & US_SRC_CONST ? consts[s & 0x1f] : t[s];
    }
    for (int c = 0; c < 3; c++) {
        ps[c] = us_presub(US_PRESUB(ri), cs[0][c], cs[1][c]);
    }
    psa = us_presub(US_PRESUB(ai), as[0][3], as[1][3]);
    for (int i = 0; i < 3; i++) {
        for (int c = 0; c < 3; c++) {
            r[i][c] = us_arg_mod(us_rgb_arg(US_ARG_SEL(ri, i), c, cs, as, ps,
                                            psa), US_ARG_MOD(ri, i));
        }
        a[i] = us_arg_mod(us_alpha_arg(US_ARG_SEL(ai, i), cs, as, ps, psa),
                          US_ARG_MOD(ai, i));
    }

    dp = r300_mul(r[0][0], r[1][0]) + r300_mul(r[0][1], r[1][1]);
    if (US_OP(ri) == US_RGB_D2A) {
        dp += r[2][2];
    } else {
        dp += r300_mul(r[0][2], r[1][2]);
        if (US_OP(ri) == US_RGB_DP4) {
            dp += r300_mul(a[0], a[1]);
        }
    }

    switch (US_OP(ai)) {
    case US_A_MAD:
        ar = r300_mul(a[0], a[1]) + a[2];
        break;
    case US_A_DP:
        ar = dp;
        break;
    case US_A_MIN:
        ar = fminf(a[0], a[1]);
        break;
    case US_A_MAX:
        ar = fmaxf(a[0], a[1]);
        break;
    case US_A_CND:
        ar = a[2] > 0.5f ? a[0] : a[1];
        break;
    case US_A_CMP:
        ar = a[2] >= 0.0f ? a[0] : a[1];
        break;
    case US_A_FRC:
        ar = a[0] - floorf(a[0]);
        break;
    case US_A_EX2:
        ar = exp2f(a[0]);
        break;
    case US_A_LN2:
        ar = log2f(fabsf(a[0]));
        break;
    case US_A_RCP:
        ar = 1.0f / a[0];
        break;
    case US_A_RSQ:
        ar = 1.0f / sqrtf(fabsf(a[0]));
        break;
    default:
        ar = 0.0f;
        break;
    }
    for (int c = 0; c < 3; c++) {
        switch (US_OP(ri)) {
        case US_RGB_MAD:
            rr[c] = r300_mul(r[0][c], r[1][c]) + r[2][c];
            break;
        case US_RGB_DP3:
        case US_RGB_DP4:
        case US_RGB_D2A:
            rr[c] = dp;
            break;
        case US_RGB_MIN:
            rr[c] = fminf(r[0][c], r[1][c]);
            break;
        case US_RGB_MAX:
            rr[c] = fmaxf(r[0][c], r[1][c]);
            break;
        case US_RGB_CND:
            rr[c] = r[2][c] > 0.5f ? r[0][c] : r[1][c];
            break;
        case US_RGB_CMP:
            rr[c] = r[2][c] >= 0.0f ? r[0][c] : r[1][c];
            break;
        case US_RGB_FRC:
            rr[c] = r[0][c] - floorf(r[0][c]);
            break;
        case US_RGB_REPL_ALPHA:
            rr[c] = ar;
            break;
        default:
            rr[c] = 0.0f;
            break;
        }
    }

    for (int c = 0; c < 3; c++) {
        float v = us_output(rr[c], ri);

        if ((US_RGB_WMASK(k[0]) >> c) & 1) {
            t[US_DST(k[0])][c] = v;
        }
        if ((US_RGB_OMASK(k[0]) >> c) & 1) {
            res->color[US_RGB_TARGET(k[0])][c] = v;
        }
    }
    ar = us_output(ar, ai);
    if (US_ALPHA_WMASK(k[1])) {
        t[US_DST(k[1])][3] = ar;
    }
    if (US_ALPHA_OMASK(k[1])) {
        res->color[US_ALPHA_TARGET(k[1])][3] = ar;
    }
    if (US_ALPHA_OMASK_W(k[1])) {
        res->depth = ar;
    }
}

/* A texture instruction for the four pixels of a quad. */
static void us_tex(const R300FsKey *key, uint32_t inst,
                   float t[4][R300_NUM_TEMPS][4], R300SampleFn sample,
                   void *opaque, R300FsResult res[4])
{
    unsigned src = US_TEX_SRC(inst), unit = US_TEX_UNIT(inst);
    unsigned op = US_TEX_OP(inst);
    float c[4][4], bias[4] = { 0 }, hw[4][4];

    if (op == US_TEX_NOP) {
        return;
    }
    for (int p = 0; p < 4; p++) {
        memcpy(c[p], t[p][src], sizeof(c[p]));
        for (int i = 0; i < 4; i++) {
            if (op == US_TEX_KIL) {
                res[p].kill |= c[p][i] < 0.0f;
            } else if (op == US_TEX_PROJ && i < 3) {
                c[p][i] /= c[p][3];
            }
        }
        if (op == US_TEX_BIAS) {
            bias[p] = c[p][3];
        }
    }
    if (op == US_TEX_KIL) {
        return;
    }
    sample(opaque, unit, c, bias, hw);
    for (int p = 0; p < 4; p++) {
        for (int i = 0; i < 4; i++) {
            unsigned s = key->unit[unit].swizzle[i];

            t[p][US_TEX_DST(inst)][i] = s < 4 ? hw[p][s] : s == 5 ? 1.0f : 0.0f;
        }
    }
}

void r300_fs_run(const R300FsKey *key, const float consts[][4],
                 const float varyings[4][R300_MAX_VARYINGS][4],
                 const float depth[4], R300SampleFn sample, void *opaque,
                 R300FsResult res[4])
{
    float t[4][R300_NUM_TEMPS][4] = { 0 };
    const uint32_t *tex = key->tex;
    const uint32_t (*alu)[4] = key->alu;

    memset(res, 0, 4 * sizeof(*res));
    for (int p = 0; p < 4; p++) {
        res[p].depth = depth[p];
        for (int i = 0; i < R300_NUM_TARGETS; i++) {
            res[p].color[i][3] = 1.0f;
        }
        for (int i = 0; i < R300_NUM_TEMPS; i++) {
            if (key->route[i] >= 0) {
                memcpy(t[p][i], varyings[p][key->route[i]], sizeof(t[p][i]));
            }
        }
    }
    for (int n = 0; n < key->num_nodes; n++) {
        for (int i = 0; i < key->node_tex[n]; i++) {
            us_tex(key, *tex++, t, sample, opaque, res);
        }
        for (int i = 0; i < key->node_alu[n]; i++, alu++) {
            for (int p = 0; p < 4; p++) {
                us_alu(*alu, t[p], consts, &res[p]);
            }
        }
    }
}
