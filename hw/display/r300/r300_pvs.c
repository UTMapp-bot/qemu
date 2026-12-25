/*
 * ATI R300 programmable vertex shader (PVS)
 *
 * Instruction semantics follow AMD's "R5xx Acceleration" guide, 7.5.5 (flow
 * control), 7.5.7 (vector engine) and 7.5.8 (math engine).
 *
 * Based on r300_pvs.c of https://github.com/linuxkid473/ppc-osx-vgpu by
 * Bruno Castelló.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <float.h>
#include <math.h>
#include "qemu/bswap.h"
#include "r300.h"
#include "r300_pvs.h"

typedef struct PvsLoop {
    unsigned fc;                    /* flow control instruction */
    unsigned count;                 /* iterations left */
    int saved_al;
} PvsLoop;

typedef struct PvsCtx {
    const R300VsProgram *p;
    const float (*in)[4];
    float (*out)[4];
    float temp[PVS_TEMPS][4];
    float alt[PVS_ALT_TEMPS][4];
    int a0[4];
    int al;                         /* index of the innermost loop */
    PvsLoop loop[16];
    unsigned nloop;
    unsigned jsr[16];
    unsigned njsr;
} PvsCtx;

void r300_state_write(R300State *st, uint32_t addr, uint32_t val)
{
    assert(addr < R300_REG_SPACE);
    st->regs[addr / 4] = val;
    switch (addr) {
    case R_VAP_PVS_UPLOAD_ADDRESS:
        st->pvs_addr = val & 0xfff;
        st->pvs_comp = 0;
        break;
    case R_VAP_PVS_UPLOAD_DATA:
    case R_VAP_PVS_UPLOAD_DATA_2:
        if (st->pvs_addr < R300_PVS_VECS) {
            st->pvs[st->pvs_addr][st->pvs_comp] = val;
        }
        if (++st->pvs_comp == 4) {
            st->pvs_comp = 0;
            st->pvs_addr++;
        }
        break;
    }
}

static const float *pvs_operand(PvsCtx *c, unsigned type, unsigned mode,
                                unsigned sel, unsigned offset)
{
    static const float zero[4];
    int i = offset;

    if (mode & PVS_ADDR_A0) {
        i += c->a0[sel];
    } else if (mode & PVS_ADDR_LOOP) {
        i += c->al;
    }
    if (i < 0) {
        return zero;
    }
    switch (type) {
    case PVS_SRC_TEMP:
        return i < PVS_TEMPS ? c->temp[i] : zero;
    case PVS_SRC_INPUT:
        return i < R300_PVS_INPUTS ? c->in[i] : zero;
    case PVS_SRC_CONST:
        return i < R300_PVS_CONSTS ? c->p->consts[i] : zero;
    default:
        return i < PVS_ALT_TEMPS ? c->alt[i] : zero;
    }
}

static const float *pvs_src_vector(PvsCtx *c, uint32_t s)
{
    return pvs_operand(c, PVS_SRC_TYPE(s), PVS_SRC_ADDR_MODE(s),
                       PVS_SRC_ADDR_SEL(s), PVS_SRC_OFFSET(s));
}

static float pvs_swizzle(const float *v, unsigned sel)
{
    return sel < 4 ? v[sel] : sel == 5 ? 1.0f : 0.0f;
}

static void pvs_src(PvsCtx *c, uint32_t s, float o[4])
{
    const float *v = pvs_src_vector(c, s);

    for (int i = 0; i < 4; i++) {
        float x = pvs_swizzle(v, PVS_SRC_SWIZZLE(s, i));

        if (s & PVS_SRC_ABS) {
            x = fabsf(x);
        }
        o[i] = PVS_SRC_NEGATE(s, i) ? -x : x;
    }
}

static float pvs_pow(float base, float e)
{
    /* the special cases, in the documented order */
    if (base == 0.0f) {
        return e < 0.0f ? INFINITY : 0.0f;
    }
    if (e == 0.0f) {
        return 1.0f;
    }
    return base < 0.0f ? -powf(-base, e) : powf(base, e);
}

/* The math engine works on the W channels of its operands. */
static void pvs_math(unsigned op, float a, float b, float c, float r[4])
{
    float x;

    switch (op) {
    case ME_EXP_BASE2_DX:
        r[0] = exp2f(floorf(a));
        r[1] = a > 128.0f ? 0.0f : a - floorf(a);
        r[2] = exp2f(a);
        r[3] = 1.0f;
        return;
    case ME_LOG_BASE2_DX:
        if (a == 0.0f) {
            r[0] = r[2] = -FLT_MAX;
            r[1] = 1.0f;
        } else {
            int e;

            r[1] = frexpf(fabsf(a), &e) * 2.0f;
            r[0] = e - 1;
            r[2] = log2f(fabsf(a));
        }
        r[3] = 1.0f;
        return;
    case ME_LIGHT_COEFF_DX:
        r[0] = r[3] = 1.0f;
        r[1] = fmaxf(b, 0.0f);
        r[2] = b > 0.0f ? pvs_pow(fmaxf(a, 0.0f),
                                  fminf(fmaxf(c, -128.0f), 128.0f)) : 0.0f;
        return;
    case ME_EXP_BASEE_FF:
        x = expf(a);
        break;
    case ME_POWER_FUNC_FF:
        x = pvs_pow(a, c);
        break;
    case ME_RECIP_DX:
        x = a == 0.0f ? FLT_MAX : 1.0f / a;
        break;
    case ME_RECIP_FF:
        x = a == 0.0f ? 0.0f : 1.0f / a;
        break;
    case ME_RECIP_SQRT_DX:
        x = a == 0.0f ? FLT_MAX : 1.0f / sqrtf(fabsf(a));
        break;
    case ME_RECIP_SQRT_FF:
        x = a == 0.0f ? 0.0f : 1.0f / sqrtf(fabsf(a));
        break;
    case ME_MULTIPLY:
        x = r300_mul(a, b);
        break;
    case ME_EXP_BASE2_FULL_DX:
        x = exp2f(a);
        break;
    case ME_LOG_BASE2_FULL_DX:
        x = a == 0.0f ? -FLT_MAX : log2f(fabsf(a));
        break;
    case ME_POWER_FUNC_FF_CLAMP_B:
        x = a < b ? 0.0f : pvs_pow(a, c);
        break;
    case ME_POWER_FUNC_FF_CLAMP_B1:
        x = a < b ? 0.0f : a > 1.0f ? 1.0f : pvs_pow(a, c);
        break;
    case ME_POWER_FUNC_FF_CLAMP_01:
        x = a <= 0.0f ? 0.0f : a > 1.0f ? 1.0f : pvs_pow(a, c);
        break;
    case ME_SIN:
        x = sinf(fminf(fmaxf(a, -(float)M_PI), (float)M_PI));
        break;
    case ME_COS:
        x = cosf(fminf(fmaxf(a, -(float)M_PI), (float)M_PI));
        break;
    default:
        x = 0.0f;
        break;
    }
    r[0] = r[1] = r[2] = r[3] = x;
}

static void pvs_vector(unsigned op, const float *a, const float *b,
                       const float *c, float r[4])
{
    switch (op) {
    case VE_DOT_PRODUCT:
        r[0] = r300_mul(a[0], b[0]) + r300_mul(a[1], b[1]) +
               r300_mul(a[2], b[2]) + r300_mul(a[3], b[3]);
        r[1] = r[2] = r[3] = r[0];
        return;
    case VE_DISTANCE_VECTOR:
        r[0] = 1.0f;
        r[1] = r300_mul(a[1], b[1]);
        r[2] = a[2];
        r[3] = b[3];
        return;
    case VE_MULTIPLY_CLAMP: {
        float x = r300_mul(a[0], b[0]);

        if (c[3] < r300_mul(a[3], b[3])) {
            x = c[3];
        } else if (c[0] >= x) {
            x = c[0];
        }
        r[0] = r[1] = r[2] = r[3] = x;
        return;
    }
    }
    for (int i = 0; i < 4; i++) {
        switch (op) {
        case VE_MULTIPLY:
            r[i] = r300_mul(a[i], b[i]);
            break;
        case VE_ADD:
            r[i] = a[i] + b[i];
            break;
        case VE_MULTIPLY_ADD:
            r[i] = r300_mul(a[i], b[i]) + c[i];
            break;
        case VE_FRACTION:
            r[i] = a[i] - floorf(a[i]);
            break;
        case VE_MAXIMUM:
            r[i] = fmaxf(a[i], b[i]);
            break;
        case VE_MINIMUM:
            r[i] = fminf(a[i], b[i]);
            break;
        case VE_SET_GREATER_THAN_EQUAL:
            r[i] = a[i] >= b[i];
            break;
        case VE_SET_LESS_THAN:
            r[i] = a[i] < b[i];
            break;
        case VE_MULTIPLYX2_ADD:
            r[i] = 2.0f * r300_mul(a[i], b[i]) + c[i];
            break;
        case VE_FLT2FIX_DX:
            r[i] = floorf(a[i]);
            break;
        case VE_FLT2FIX_DX_RND:
            r[i] = floorf(a[i] + 0.5f);
            break;
        default:
            r[i] = 0.0f;
            break;
        }
    }
}

static void pvs_saturate(float r[4])
{
    for (int i = 0; i < 4; i++) {
        r[i] = fminf(fmaxf(r[i], 0.0f), 1.0f);
    }
}

static void pvs_write(PvsCtx *c, uint32_t d0, const float r[4])
{
    unsigned type = PVS_DST_TYPE(d0), mode = PVS_DST_ADDR_MODE(d0);
    int i = PVS_DST_OFFSET(d0);
    float *dst = NULL;

    if (type == PVS_DST_A0) {
        for (int k = 0; k < 4; k++) {
            if (PVS_DST_WE(d0, k)) {
                /* written this way round so that a NaN ends up as -256 */
                float f = floorf(r[k]);
                c->a0[k] = f >= 255.0f ? 255 : f > -256.0f ? (int)f : -256;
            }
        }
        return;
    }
    if (mode & PVS_ADDR_A0) {
        i += c->a0[PVS_DST_ADDR_SEL(d0)];
    } else if (mode & PVS_ADDR_LOOP) {
        i += c->al;
    }
    if (i < 0) {
        return;
    }
    switch (type) {
    case PVS_DST_TEMP:
        dst = i < PVS_TEMPS ? c->temp[i] : NULL;
        break;
    case PVS_DST_OUT:
    case PVS_DST_OUT_REPL_X:
        dst = i < R300_PVS_OUTPUTS ? c->out[i] : NULL;
        break;
    case PVS_DST_ALT:
        dst = i < PVS_ALT_TEMPS ? c->alt[i] : NULL;
        break;
    }
    if (!dst) {
        return;
    }
    for (int k = 0; k < 4; k++) {
        if (PVS_DST_WE(d0, k)) {
            dst[k] = type == PVS_DST_OUT_REPL_X ? r[0] : r[k];
        }
    }
}

static void pvs_exec(PvsCtx *c, const uint32_t d[4])
{
    uint32_t d0 = d[0];
    unsigned op = PVS_DST_OPCODE(d0);
    bool dual = pvs_is_dual(d0);
    float a[4], b[4], cc[4] = { 0 }, r[4], m[4];

    pvs_src(c, d[1], a);
    pvs_src(c, d[2], b);
    if (!dual) {
        pvs_src(c, d[3], cc);
    }
    if (d0 & PVS_DST_MATH) {
        pvs_math(op, a[3], b[3], cc[3], r);
        if (d0 & PVS_DST_ME_SAT) {
            pvs_saturate(r);
        }
        pvs_write(c, d0, r);
        return;
    }
    if (d0 & PVS_DST_MACRO) {
        op = op & 1 ? VE_MULTIPLYX2_ADD : VE_MULTIPLY_ADD;
    }
    pvs_vector(op, a, b, cc, r);
    if (d0 & PVS_DST_VE_SAT) {
        pvs_saturate(r);
    }
    if (dual) {
        /* the third source is a math instruction writing alternate temps */
        uint32_t s = d[3];
        const float *v = pvs_src_vector(c, s);
        float x = pvs_swizzle(v, PVS_SRC_SWIZZLE(s, 0));
        float y = pvs_swizzle(v, PVS_SRC_SWIZZLE(s, 1));
        unsigned comp = PVS_DUAL_COMP(s);

        if (s & PVS_SRC_ABS) {
            x = fabsf(x);
            y = fabsf(y);
        }
        x = PVS_SRC_NEGATE(s, 0) ? -x : x;
        y = PVS_SRC_NEGATE(s, 1) ? -y : y;
        pvs_math(PVS_DUAL_OPCODE(s), x, y, y, m);
        if (d0 & PVS_DST_ME_SAT) {
            pvs_saturate(m);
        }
        pvs_write(c, d0, r);
        c->alt[PVS_DUAL_DST(s)][comp] = m[comp];
        return;
    }
    pvs_write(c, d0, r);
}

/* The instruction that runs after pc. */
static unsigned pvs_next(PvsCtx *c, unsigned pc)
{
    const R300VsProgram *p = c->p;

    if (c->nloop) {
        PvsLoop *l = &c->loop[c->nloop - 1];

        if (PVS_FC_LAST(p->fc_addrs[l->fc]) == pc) {
            c->al += (int8_t)(p->fc_loop[l->fc] >> 8);
            if (--l->count) {
                return PVS_FC_RETURN(p->fc_addrs[l->fc]);
            }
            c->al = l->saved_al;
            c->nloop--;
            return pc + 1;
        }
    }
    if (c->njsr && PVS_FC_LAST(p->fc_addrs[c->jsr[c->njsr - 1]]) == pc) {
        return PVS_FC_RETURN(p->fc_addrs[c->jsr[--c->njsr]]);
    }
    for (unsigned k = 0; k < 16; k++) {
        uint32_t a = p->fc_addrs[k];
        unsigned op = (p->fc_opc >> (2 * k)) & 3;

        if (op == PVS_FC_NOP || PVS_FC_ACT(a) != pc) {
            continue;
        }
        if (op == PVS_FC_JUMP) {
            return PVS_FC_TARGET(a);
        }
        if (op == PVS_FC_LOOP) {
            if (!PVS_FC_TARGET(a) || c->nloop == ARRAY_SIZE(c->loop)) {
                return pc + 1;
            }
            c->loop[c->nloop++] = (PvsLoop) {
                .fc = k, .count = PVS_FC_TARGET(a), .saved_al = c->al,
            };
            c->al = p->fc_loop[k] & 0xff;
            return PVS_FC_RETURN(a);
        }
        if (c->njsr == ARRAY_SIZE(c->jsr)) {
            return pc + 1;
        }
        c->jsr[c->njsr++] = k;
        return PVS_FC_TARGET(a);
    }
    return pc + 1;
}

bool r300_vs_is_simple(const R300VsProgram *p)
{
    if (p->fc_opc || p->first > p->last || p->last >= R300_PVS_INSTS) {
        return false;
    }
    for (unsigned pc = p->first; pc <= p->last; pc++) {
        uint32_t d0 = p->code[pc][0];
        unsigned nsrc = pvs_is_dual(d0) ? 2 : 3;

        /* addressing with A0 works for constants only */
        if (PVS_DST_ADDR_MODE(d0) & PVS_ADDR_A0) {
            return false;
        }
        for (unsigned i = 0; i < nsrc; i++) {
            uint32_t src = p->code[pc][1 + i];

            if ((PVS_SRC_ADDR_MODE(src) & PVS_ADDR_A0) &&
                PVS_SRC_TYPE(src) != PVS_SRC_CONST) {
                return false;
            }
        }
        if (nsrc == 2 && (PVS_SRC_ADDR_MODE(p->code[pc][3]) & PVS_ADDR_A0)) {
            return false;
        }
    }
    return true;
}

void r300_vs_run(const R300VsProgram *p, const float in[R300_PVS_INPUTS][4],
                 float out[R300_PVS_OUTPUTS][4], uint64_t *budget)
{
    PvsCtx c = { .p = p, .in = in, .out = out };
    unsigned pc = p->first;

    while (pc <= p->last && pc < R300_PVS_INSTS && *budget) {
        --*budget;
        pvs_exec(&c, p->code[pc]);
        pc = p->fc_opc ? pvs_next(&c, pc) : pc + 1;
    }
}
