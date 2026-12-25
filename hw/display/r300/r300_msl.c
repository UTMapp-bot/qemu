/*
 * ATI R300 shaders as Metal shader source
 *
 * Render targets and the depth buffer are ordinary linear memory in the
 * card's formats, so blending, the depth and stencil tests and the logic
 * operations happen in the fragment function, which reads the old pixels
 * back from tile memory ([[color(n)]] arguments). Apple GPUs keep the
 * fragments of a pixel in order, so this is exact.
 *
 * What changes from draw to draw (blend modes, tests, constants) is uniform
 * data; what is left in the source is the program itself, the kinds of
 * textures and the formats of the targets.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "r300.h"
#include "r300_pvs.h"
#include "r300_us.h"

#define A(...)  g_string_append_printf(s, __VA_ARGS__)

static const char xyzw[] = "xyzw";

/* must match R300FsUniforms */
static const char fs_common[] =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct U {\n"
"    float4 c[32];\n"
"    float4 blend_color, fog_color;\n"
"    float4 border[16], tex_size[16];\n"
"    float4 poly_offset;\n"
"    int4 cliprect[4];\n"
"    uint4 out_sel[4];\n"
"    uint cblend, ablend, chanmask, rop;\n"
"    uint alpha_func, clip_rule, fog_blend, depth_src;\n"
"    uint zcntl, zscntl, zrefmask, flags;\n"
"    uint zclear;\n"
"};\n"
"static float mul0(float a, float b)\n"
"{\n"
"    return a == 0.0 || b == 0.0 ? 0.0 : a * b;\n"
"}\n"
"static float3 mul0(float3 a, float3 b)\n"
"{\n"
"    return select(a * b, float3(0.0), (a == 0.0) || (b == 0.0));\n"
"}\n"
"static float dot0(float3 a, float3 b)\n"
"{\n"
"    float3 p = mul0(a, b);\n"
"    return p.x + p.y + p.z;\n"
"}\n"
"static bool cmp(uint f, uint a, uint b)\n"
"{\n"
"    switch (f & 7) {\n"
"    case 0: return false;\n"
"    case 1: return a < b;\n"
"    case 2: return a <= b;\n"
"    case 3: return a == b;\n"
"    case 4: return a >= b;\n"
"    case 5: return a > b;\n"
"    case 6: return a != b;\n"
"    default: return true;\n"
"    }\n"
"}\n"
"static bool alpha_test(uint f, float a)\n"
"{\n"
"    float r = float(f & 0xff);\n"
"    a = rint(a * 255.0);\n"
"    if (!(f & 0x800)) return true;\n"
"    switch ((f >> 8) & 7) {\n"
"    case 0: return false;\n"
"    case 1: return a < r;\n"
"    case 2: return a == r;\n"
"    case 3: return a <= r;\n"
"    case 4: return a > r;\n"
"    case 5: return a != r;\n"
"    case 6: return a >= r;\n"
"    default: return true;\n"
"    }\n"
"}\n"
"static float fog(constant U &u, float f)\n"
"{\n"
"    switch ((u.fog_blend >> 1) & 3) {\n"
"    case 0: return saturate(1.0 - f);\n"
"    case 1: return saturate(exp(-f));\n"
"    case 2: return saturate(exp(-f * f));\n"
"    default: return u.fog_color.w;\n"
"    }\n"
"}\n"
"static bool clipped(constant U &u, float2 pos)\n"
"{\n"
"    int2 p = int2(pos);\n"
"    uint in = 0;\n"
"    if (u.clip_rule == 0xffff) return false;\n"
"    for (uint i = 0; i < 4; i++) {\n"
"        int4 r = u.cliprect[i];\n"
"        in |= uint(all(p >= r.xy) && all(p <= r.zw)) << i;\n"
"    }\n"
"    return !((u.clip_rule >> in) & 1);\n"
"}\n"
/* Share of the filter footprint inside of the texture along one axis. */
"static float inside(float c, float n, bool lin)\n"
"{\n"
"    if (!lin) return c >= 0.0 && c < 1.0 ? 1.0 : 0.0;\n"
"    float p = c * n - 0.5, i = floor(p), f = p - i;\n"
"    return (i >= 0.0 && i < n ? 1.0 - f : 0.0) +\n"
"           (i + 1.0 >= 0.0 && i + 1.0 < n ? f : 0.0);\n"
"}\n"
"static float3 bfactor(uint f, float4 s, float4 d, float4 k)\n"
"{\n"
"    switch (f & 63) {\n"
"    case 32: return 0.0;\n"
"    case 34: return s.xyz;\n"
"    case 35: return 1.0 - s.xyz;\n"
"    case 36: return d.xyz;\n"
"    case 37: return 1.0 - d.xyz;\n"
"    case 38: return s.w;\n"
"    case 39: return 1.0 - s.w;\n"
"    case 40: return d.w;\n"
"    case 41: return 1.0 - d.w;\n"
"    case 42: return min(s.w, 1.0 - d.w);\n"
"    case 43: return k.xyz;\n"
"    case 44: return 1.0 - k.xyz;\n"
"    case 45: return k.w;\n"
"    case 46: return 1.0 - k.w;\n"
"    default: return 1.0;\n"
"    }\n"
"}\n"
"static float3 bcombine(uint f, float3 s, float3 sf, float3 d, float3 df)\n"
"{\n"
"    float3 r;\n"
"    switch (f & 7) {\n"
"    case 4: return min(s, d);\n"
"    case 5: return max(s, d);\n"
"    case 0: case 1: r = s * sf + d * df; break;\n"
"    case 2: case 3: r = s * sf - d * df; break;\n"
"    default: r = d * df - s * sf; break;\n"
"    }\n"
"    return f & 1 ? r : saturate(r);\n"
"}\n"
"static bool bdiscard(uint m, float4 s)\n"
"{\n"
"    bool c0 = all(s.xyz == 0.0), c1 = all(s.xyz == 1.0);\n"
"    switch (m & 7) {\n"
"    case 1: return s.w == 0.0;\n"
"    case 2: return c0;\n"
"    case 3: return c0 && s.w == 0.0;\n"
"    case 4: return s.w == 1.0;\n"
"    case 5: return c1;\n"
"    case 6: return c1 && s.w == 1.0;\n"
"    default: return false;\n"
"    }\n"
"}\n"
/* All colours here are in the order C0 to C3; levels: steps per channel. */
"static float4 blend(constant U &u, float4 s, float4 d, float4 k,\n"
"                    float4 levels)\n"
"{\n"
"    float4 r = s;\n"
"    s = saturate(s);\n"
"    if (u.rop & 4) {\n"
"        uint c = u.rop >> 8;\n"
"        uint4 a = uint4(rint(s * levels)), b = uint4(rint(d * levels));\n"
"        uint4 x = (c & 8 ? a & b : 0) | (c & 4 ? a & ~b : 0) |\n"
"                  (c & 2 ? ~a & b : 0) | (c & 1 ? ~a & ~b : 0);\n"
"        r = float4(x & uint4(levels)) / max(levels, 1.0);\n"
"    } else if (u.cblend & 1) {\n"
"        if (bdiscard(u.cblend >> 3, s)) return d;\n"
"        uint cb = u.cblend, ab = u.ablend;\n"
"        r.xyz = bcombine(cb >> 12, s.xyz,\n"
"                         bfactor(cb >> 16, s, d, k), d.xyz,\n"
"                         bfactor(cb >> 24, s, d, k));\n"
/* for alpha, the saturate factor is 1 and the others use alpha alone */
"        float4 sa = s.wwww, da = d.wwww, ka = k.wwww;\n"
"        uint sf = (ab >> 16) & 63, df = (ab >> 24) & 63;\n"
"        r.w = bcombine(ab >> 12, sa.xyz,\n"
"                       sf == 42 ? float3(1.0) : bfactor(sf, sa, da, ka),\n"
"                       da.xyz,\n"
"                       df == 42 ? float3(1.0) : bfactor(df, sa, da, ka)).x;\n"
"    }\n"
"    return r;\n"
"}\n"
"static float4 out_sel(float4 c, uint4 sel)\n"
"{\n"
"    float4 r;\n"
"    for (uint i = 0; i < 4; i++) {\n"
"        r[i] = sel[i] == 0 ? c.w : sel[i] == 1 ? c.x : sel[i] == 2 ? c.y : c.z;\n"
"    }\n"
"    return r;\n"
"}\n"
"static float4 chanmask(uint m, float4 s, float4 d)\n"
"{\n"
"    return select(d, s, bool4(m & 1, m & 2, m & 4, m & 8));\n"
"}\n"
"static uint sop(uint op, uint s, uint ref)\n"
"{\n"
"    switch (op & 7) {\n"
"    case 1: return 0;\n"
"    case 2: return ref;\n"
"    case 3: return min(s + 1, 255u);\n"
"    case 4: return s ? s - 1 : 0;\n"
"    case 5: return ~s & 0xff;\n"
"    case 6: return (s + 1) & 0xff;\n"
"    case 7: return (s - 1) & 0xff;\n"
"    default: return s;\n"
"    }\n"
"}\n"
/*
 * The depth and stencil tests on a buffer word; returns the new word. The
 * offset is added in whole steps, after the conversion to an integer.
 */
"static uint ztest(constant U &u, uint w, float z, float zo, bool front,\n"
"                  bool z16, thread bool &pass)\n"
"{\n"
"    uint zmax = z16 ? 0xffff : 0xffffff;\n"
"    uint zold = z16 ? w : w >> 8, sold = z16 ? 0 : w & 0xff;\n"
"    int zi = int(min(uint(rint(saturate(z) * float(zmax))), zmax)) +\n"
"             int(rint(clamp(zo, -1.0, 1.0) * float(zmax)));\n"
"    uint zn = uint(clamp(zi, 0, int(zmax))), zr = zold, sn = sold;\n"
"    uint sf = u.zscntl >> (!front && (u.zcntl & 16) ? 15 : 3);\n"
"    uint ref = u.zrefmask & 0xff, mask = (u.zrefmask >> 8) & 0xff;\n"
"    uint wmask = (u.zrefmask >> 16) & 0xff;\n"
"    bool sten = (u.zcntl & 1) && !z16, zen = u.zcntl & 2;\n"
"    if (u.flags & 4) {\n"
"        pass = true;\n"
"        return z16 ? u.zclear & 0xffff : u.zclear;\n"
"    }\n""    pass = false;\n"
"    if (sten && !cmp(sf, ref & mask, sold & mask)) {\n"
"        sn = sop(sf >> 3, sold, ref);\n"
"    } else if (!zen || cmp(u.zscntl, zn, zold)) {\n"
"        pass = true;\n"
"        if (zen && (u.zcntl & 4)) zr = zn;\n"
"        if (sten) sn = sop(sf >> 6, sold, ref);\n"
"    } else if (sten) {\n"
"        sn = sop(sf >> 9, sold, ref);\n"
"    }\n"
"    return z16 ? zr : (zr << 8) | (sold & ~wmask) | (sn & wmask);\n"
"}\n";

/*
 * Per view: the pixel as Metal reads it (p) in the order C0 to C3, the way
 * back (q is in the order C0 to C3), the steps per channel, and which of C0 to
 * C3 the bits of the channel mask enable, if not in that order.
 */
static const struct {
    const char *load, *store, *levels, *mask;
} views[CBV__MAX] = {
    [CBV_8888] = { "p", "q", "float4(255.0)" },
    [CBV_565] = { "float4(p.zyx, 1.0)", "float4(q.zyx, 1.0)",
                  "float4(31.0, 63.0, 31.0, 0.0)" },
    [CBV_1555] = { "p.zyxw", "q.zyxw", "float4(31.0, 31.0, 31.0, 1.0)" },
    [CBV_4444] = { "p.wzyx", "q.wzyx", "float4(15.0)" },
    [CBV_I8] = { "p.xxxx", "q.zzzz", "float4(255.0)" },
    [CBV_UV88] = { "p.yxxy", "q.zxzx", "float4(255.0)" },
    [CBV_16] = { "float4(p.x, 0.0, 0.0, 1.0)", "q", "float4(65535.0)" },
    [CBV_16_16] = { "float4(p.xy, 0.0, 1.0)", "q", "float4(65535.0)",
                    "(m >> 2 & 1) | (m & 1) << 1" },
    [CBV_16_16_16_16] = { "p", "q", "float4(65535.0)" },
    [CBV_16F] = { "float4(p.x, 0.0, 0.0, 1.0)", "q" },
    [CBV_16F_16F] = { "float4(p.xy, 0.0, 1.0)", "q", NULL,
                      "(m >> 2 & 1) | (m & 1) << 1" },
    [CBV_16F_16F_16F_16F] = { "p", "q" },
    [CBV_32F] = { "float4(p.x, 0.0, 0.0, 1.0)", "q" },
    [CBV_32F_32F] = { "float4(p.x, 0.0, p.y, 1.0)", "q.xzxz", NULL,
                      "(m >> 2 & 1) | (m & 1) << 2" },
    [CBV_32F_32F_32F_32F] = { "p", "q" },
};

static void fs_texture(GString *s, const R300FsKey *key, uint32_t inst)
{
    unsigned src = US_TEX_SRC(inst), dst = US_TEX_DST(inst);
    unsigned n = US_TEX_UNIT(inst), op = US_TEX_OP(inst);
    const R300FsUnit *unit = &key->unit[n];
    const char *coord = unit->dim ? "k.xyz" : "k.xy";
    static const char *const comp[] = {
        "h.x", "h.y", "h.z", "h.w", "0.0", "1.0", "0.0", "0.0",
    };

    if (op == US_TEX_NOP) {
        return;
    }
    if (op == US_TEX_KIL) {
        A("    dead = dead || any(r%u < 0.0);\n", src);
        return;
    }
    if (unit->dim == R300_DIM_NONE) {
        A("    r%u = float4(0.0, 0.0, 0.0, 1.0);\n", dst);
        return;
    }
    A("    {\n        float4 k = r%u, h;\n", src);
    if (op == US_TEX_PROJ) {
        A("        k.xyz /= k.w;\n");
    }
    for (int i = 0; i < 3; i++) {
        if ((unit->border >> (3 + i)) & 1) {
            A("        k.%c = abs(k.%c);\n", xyzw[i], xyzw[i]);
        }
        if ((unit->clamp >> i) & 1) {
            A("        k.%c = saturate(k.%c);\n", xyzw[i], xyzw[i]);
        }
    }
    A("        h = t%u.sample(s%u, %s, bias(u.tex_size[%u].w%s));\n", n, n,
      coord, n, op == US_TEX_BIAS ? " + k.w" : "");
    if (unit->border & 7) {
        /*
         * There are no samplers with arbitrary border colours. This one
         * reads 0 outside, and the border is added for that share.
         */
        A("        {\n"
          "            float3 n = u.tex_size[%u].xyz;\n"
          "            float3 dx = dfdx(k.xyz) * n, dy = dfdy(k.xyz) * n;\n"
          "            float l = 0.5 * log2(max(max(dot(dx, dx), dot(dy, dy)), 1.0));\n"
          "            float share = 1.0;\n"
          "            n = max(floor(n / exp2(floor(l))), 1.0);\n", n);
        for (int i = 0; i < 3; i++) {
            if ((unit->border >> i) & 1) {
                A("            share *= inside(k.%c, n.%c, %s);\n",
                  xyzw[i], xyzw[i], unit->border & 0x40 ? "true" : "false");
            }
        }
        A("            h += u.border[%u] * (1.0 - share);\n        }\n", n);
    }
    A("        r%u = float4(%s, %s, %s, %s);\n    }\n", dst,
      comp[unit->swizzle[0]], comp[unit->swizzle[1]],
      comp[unit->swizzle[2]], comp[unit->swizzle[3]]);
}

static const char *fs_source(char buf[16], unsigned addr)
{
    snprintf(buf, 16, addr & US_SRC_CONST ? "u.c[%u]" : "r%u", addr & 0x1f);
    return buf;
}

static void fs_rgb_arg(GString *s, char name, uint32_t inst, int k)
{
    static const char *const base[4] = { "xyz", "xxx", "yyy", "zzz" };
    unsigned sel = US_ARG_SEL(inst, k), mod = US_ARG_MOD(inst, k);

    A("        float3 %c = %s%s", name, mod & US_ARG_NEG ? "-" : "",
      mod & US_ARG_ABS ? "abs(" : "(");
    if (sel < US_RGB_ALPHA0) {
        A("c%u.%s", sel / 4, base[sel % 4]);
    } else if (sel < US_RGB_PRESUB) {
        A("float3(a%u.w)", sel - US_RGB_ALPHA0);
    } else if (sel < US_RGB_PRESUB_ALPHA) {
        A("ps.%s", base[sel - US_RGB_PRESUB]);
    } else if (sel < US_RGB_GBR0) {
        A("float3(%s)", sel == US_RGB_PRESUB_ALPHA ? "pa" :
          sel == US_RGB_ZERO ? "0.0" : sel == US_RGB_ONE ? "1.0" : "0.5");
    } else if (sel < US_RGB_BRG0) {
        A("c%u.yzx", sel - US_RGB_GBR0);
    } else if (sel < US_RGB_ABG0) {
        A("c%u.zxy", sel - US_RGB_BRG0);
    } else {
        sel -= US_RGB_ABG0;
        A("float3(a%u.w, c%u.zy)", sel, sel);
    }
    A(");\n");
}

static void fs_alpha_arg(GString *s, char name, uint32_t inst, int k)
{
    unsigned sel = US_ARG_SEL(inst, k), mod = US_ARG_MOD(inst, k);

    A("        float %c = %s%s", name, mod & US_ARG_NEG ? "-" : "",
      mod & US_ARG_ABS ? "abs(" : "(");
    if (sel < US_A_ALPHA0) {
        A("c%u.%c", sel / 3, xyzw[sel % 3]);
    } else if (sel < US_A_PRESUB) {
        A("a%u.w", sel - US_A_ALPHA0);
    } else if (sel < US_A_PRESUB_ALPHA) {
        A("ps.%c", xyzw[sel - US_A_PRESUB]);
    } else {
        A("%s", sel == US_A_PRESUB_ALPHA ? "pa" : sel == US_A_ZERO ? "0.0" :
          sel == US_A_ONE ? "1.0" : "0.5");
    }
    A(");\n");
}

/* Assign v.xyz (or v.w) to the components of dst in mask. */
static void fs_write(GString *s, const char *dst, unsigned index,
                     unsigned mask, char v)
{
    for (int i = 0; i < 3; i++) {
        if ((mask >> i) & 1) {
            A("        %s%u.%c = %c.%c;\n", dst, index, xyzw[i], v, xyzw[i]);
        }
    }
}

static void fs_alu(GString *s, const uint32_t k[4])
{
    static const char *const presub[2][4] = {
        { "1.0 - 2.0 * c0.xyz", "c1.xyz - c0.xyz", "c1.xyz + c0.xyz",
          "1.0 - c0.xyz" },
        { "1.0 - 2.0 * a0.w", "a1.w - a0.w", "a1.w + a0.w", "1.0 - a0.w" },
    };
    static const char *const omod[8] = {
        "1.0", "2.0", "4.0", "8.0", "0.5", "0.25", "0.125", "1.0",
    };
    uint32_t ri = k[2], ai = k[3];
    const char *rgb, *alpha;
    char b[16];

    A("    {\n");
    for (int i = 0; i < 3; i++) {
        A("        float4 c%d = %s;", i, fs_source(b, US_SRC(k[0], i)));
        A(" float4 a%d = %s;\n", i, fs_source(b, US_SRC(k[1], i)));
    }
    A("        float3 ps = %s;\n        float pa = %s;\n",
      presub[0][US_PRESUB(ri)], presub[1][US_PRESUB(ai)]);
    for (int i = 0; i < 3; i++) {
        fs_rgb_arg(s, "ABC"[i], ri, i);
        fs_alpha_arg(s, "abc"[i], ai, i);
    }
    A("        float dp = %s;\n",
      US_OP(ri) == US_RGB_D2A ? "mul0(A.x, B.x) + mul0(A.y, B.y) + C.z" :
      US_OP(ri) == US_RGB_DP4 ? "dot0(A, B) + mul0(a, b)" : "dot0(A, B)");
    switch (US_OP(ai)) {
    case US_A_MAD:
        alpha = "mul0(a, b) + c";
        break;
    case US_A_DP:
        alpha = "dp";
        break;
    case US_A_MIN:
        alpha = "min(a, b)";
        break;
    case US_A_MAX:
        alpha = "max(a, b)";
        break;
    case US_A_CND:
        alpha = "c > 0.5 ? a : b";
        break;
    case US_A_CMP:
        alpha = "c >= 0.0 ? a : b";
        break;
    case US_A_FRC:
        alpha = "a - floor(a)";
        break;
    case US_A_EX2:
        alpha = "exp2(a)";
        break;
    case US_A_LN2:
        alpha = "log2(abs(a))";
        break;
    case US_A_RCP:
        alpha = "1.0 / a";
        break;
    case US_A_RSQ:
        alpha = "1.0 / sqrt(abs(a))";
        break;
    default:
        alpha = "0.0";
        break;
    }
    switch (US_OP(ri)) {
    case US_RGB_MAD:
        rgb = "mul0(A, B) + C";
        break;
    case US_RGB_DP3:
    case US_RGB_DP4:
    case US_RGB_D2A:
        rgb = "float3(dp)";
        break;
    case US_RGB_MIN:
        rgb = "min(A, B)";
        break;
    case US_RGB_MAX:
        rgb = "max(A, B)";
        break;
    case US_RGB_CND:
        rgb = "select(B, A, C > 0.5)";
        break;
    case US_RGB_CMP:
        rgb = "select(B, A, C >= 0.0)";
        break;
    case US_RGB_FRC:
        rgb = "A - floor(A)";
        break;
    case US_RGB_REPL_ALPHA:
        rgb = "float3(v.w)";
        break;
    default:
        rgb = "float3(0.0)";
        break;
    }
    A("        float4 v;\n        v.w = %s;\n        v.xyz = %s;\n", alpha,
      rgb);
    A("        v *= float4(float3(%s), %s);\n", omod[US_OMOD(ri)],
      omod[US_OMOD(ai)]);
    if (US_CLAMP(ri)) {
        A("        v.xyz = saturate(v.xyz);\n");
    }
    if (US_CLAMP(ai)) {
        A("        v.w = saturate(v.w);\n");
    }
    fs_write(s, "r", US_DST(k[0]), US_RGB_WMASK(k[0]), 'v');
    fs_write(s, "o", US_RGB_TARGET(k[0]), US_RGB_OMASK(k[0]), 'v');
    if (US_ALPHA_WMASK(k[1])) {
        A("        r%u.w = v.w;\n", US_DST(k[1]));
    }
    if (US_ALPHA_OMASK(k[1])) {
        A("        o%u.w = v.w;\n", US_ALPHA_TARGET(k[1]));
    }
    if (US_ALPHA_OMASK_W(k[1])) {
        A("        ow = v.w;\n");
    }
    A("    }\n");
}

static void vertex_output(GString *s, unsigned num_varyings, bool clip)
{
    A("struct VO {\n    float4 pos [[position, invariant]];\n"
      "    float4 aux [[user(aux)]];\n");
    for (unsigned i = 0; i < num_varyings; i++) {
        A("    float4 v%u [[user(v%u)]];\n", i, i);
    }
    if (clip) {
        A("    float clip [[clip_distance]] [6];\n");
    }
    A("};\n");
}

char *r300_msl_fragment(const R300FsKey *key, bool early_z)
{
    static const char *const dims[] = { "texture2d", "texture3d",
                                        "texturecube" };
    GString *s = g_string_new(fs_common);
    const uint32_t *tex = key->tex;
    const uint32_t (*alu)[4] = key->alu;
    unsigned nt = key->num_targets;
    bool z = key->depth_bpp;

    /* vertices from the CPU */
    vertex_output(s, key->num_varyings, key->clip_planes);
    A("vertex VO v(uint i [[vertex_id]], const device float4 *in [[buffer(0)]])\n"
      "{\n    const device float4 *p = in + i * %u;\n    VO o;\n"
      "    o.pos = p[0];\n    o.aux = p[1];\n",
      2 + key->num_varyings + (key->clip_planes ? 2 : 0));
    for (unsigned i = 0; i < key->num_varyings; i++) {
        A("    o.v%u = p[%u];\n", i, 2 + i);
    }
    if (key->clip_planes) {
        A("    for (uint k = 0; k < 6; k++) o.clip[k] = p[%u + k / 4][k %% 4];\n",
          2 + key->num_varyings);
    }
    A("    return o;\n}\n");

    A("struct FI {\n    float4 pos [[position]];\n    float4 aux [[user(aux)]];\n");
    for (unsigned i = 0; i < key->num_varyings; i++) {
        A("    float4 v%u [[user(v%u)]];\n", i, i);
    }
    A("};\nstruct FO {\n");
    for (unsigned i = 0; i < nt; i++) {
        A("    float4 c%u [[color(%u)]];\n", i, i);
    }
    if (z) {
        A("    uint z [[color(%u)]];\n", nt);
    }
    A("};\nfragment FO f(FI in [[stage_in]], bool front [[front_facing]],\n"
      "              constant U &u [[buffer(0)]],\n"
      "              device atomic_uint *zpass [[buffer(1)]]");
    for (unsigned i = 0; i < nt; i++) {
        A(",\n              float4 d%u [[color(%u)]]", i, i);
    }
    if (z) {
        A(",\n              uint dz [[color(%u)]]", nt);
    }
    for (unsigned i = 0; i < R300_NUM_TEX; i++) {
        if (((key->units >> i) & 1) && key->unit[i].dim != R300_DIM_NONE) {
            A(",\n              %s<float> t%u [[texture(%u)]], "
              "sampler s%u [[sampler(%u)]]", dims[key->unit[i].dim], i, i, i,
              i);
        }
    }
    A(")\n{\n    FO dst;\n");
    for (unsigned i = 0; i < nt; i++) {
        A("    dst.c%u = d%u;\n", i, i);
    }
    if (z) {
        A("    dst.z = dz;\n");
    }
    A("    FO res = dst;\n"
      "    float ow = in.pos.z, zo = 0.0;\n"
      "    bool dead = clipped(u, in.pos.xy), pass = true;\n");
    if (z) {
        A("    if (u.flags & (front ? 1 : 2)) {\n"
          "        float slope = max(abs(dfdx(in.pos.z)), abs(dfdy(in.pos.z)));\n"
          "        float2 po = front ? u.poly_offset.xy : u.poly_offset.zw;\n"
          "        zo = po.x * slope + po.y;\n"
          "    }\n");
        if (early_z && !key->writes_depth && key->units) {
            /*
             * Skip the program if no pixel of the quad can change anything.
             * A stencil operation may have to run for a failed fragment, but
             * then the word differs.
             */
            A("    {\n"
              "        bool p;\n"
              "        uint w = ztest(u, dst.z, in.pos.z, zo, front, %s, p);\n"
              "        if (quad_all(dead || (!p && w == dst.z))) return res;\n"
              "    }\n", key->depth_bpp == 2 ? "true" : "false");
        }
    }
    for (unsigned i = 0; i < R300_NUM_TEMPS; i++) {
        if (key->route[i] >= 0) {
            A("    float4 r%u = in.v%d;\n", i, key->route[i]);
        } else {
            A("    float4 r%u = 0.0;\n", i);
        }
    }
    for (unsigned i = 0; i < R300_NUM_TARGETS; i++) {
        A("    float4 o%u = float4(0.0, 0.0, 0.0, 1.0);\n", i);
    }
    for (unsigned n = 0; n < key->num_nodes; n++) {
        for (unsigned i = 0; i < key->node_tex[n]; i++) {
            fs_texture(s, key, *tex++);
        }
        for (unsigned i = 0; i < key->node_alu[n]; i++) {
            fs_alu(s, *alu++);
        }
    }
    A("    if (u.fog_blend & 1) {\n"
      "        float f = fog(u, in.aux.x);\n");
    for (unsigned i = 0; i < R300_NUM_TARGETS; i++) {
        A("        o%u.xyz = mix(u.fog_color.xyz, o%u.xyz, f);\n", i, i);
    }
    A("    }\n"
      "    if (dead || !alpha_test(u.alpha_func, saturate(o0.w))) return dst;\n");
    if (z) {
        A("    res.z = ztest(u, dst.z, %s, zo, front, %s, pass);\n",
          key->writes_depth ? "ow" : "in.pos.z",
          key->depth_bpp == 2 ? "true" : "false");
    }
    A("    if (!pass) return res;\n"
      "    if (u.flags & 8) atomic_fetch_add_explicit(zpass, 1, memory_order_relaxed);\n");
    for (unsigned i = 0; i < nt; i++) {
        const char *load = views[key->target_view[i]].load;
        const char *store = views[key->target_view[i]].store;
        const char *levels = views[key->target_view[i]].levels;
        const char *mask = views[key->target_view[i]].mask;

        A("    {\n        float4 p = dst.c%u, d = %s;\n"
          "        float4 q = out_sel(o%d, u.out_sel[%u]);\n", i, load,
          key->target_src[i], i);
        if (levels) {
            /* the constant of the one channel formats is the green one */
            A("        q = blend(u, q, d, %s%s, %s);\n", "u.blend_color",
              key->target_view[i] == CBV_I8 ? ".yyyy" : "", levels);
        }
        A("        uint m = u.chanmask;\n"
          "        q = chanmask(%s, q, d);\n"
          "        res.c%u = %s;\n    }\n", mask ?: "m", i, store);
    }
    A("    return res;\n}\n");
    return g_string_free(s, false);
}

/* ---- vertex programs ---- */

static const char vs_common[] =
"#include <metal_stdlib>\n"
"using namespace metal;\n"
/* 0 times anything is 0, infinity and NaN included */
"static float4 mul0(float4 a, float4 b)\n"
"{\n"
"    return select(a * b, float4(0.0), (a == 0.0) || (b == 0.0));\n"
"}\n"
"static float dot0(float4 a, float4 b)\n"
"{\n"
"    return dot(mul0(a, b), float4(1.0));\n"
"}\n"
"struct VU { float4 c[256]; float4 ucp[6]; float4 vp0, vp1; float4 fog; };\n"
"static float4 rel(constant VU &u, int i)\n"
"{\n"
"    return i >= 0 && i < 256 ? u.c[i] : float4(0.0);\n"
"}\n"
"static float pow_ff(float b, float e)\n"
"{\n"
"    if (b == 0.0) return e < 0.0 ? INFINITY : 0.0;\n"
"    if (e == 0.0) return 1.0;\n"
"    return b < 0.0 ? -pow(-b, e) : pow(b, e);\n"
"}\n"
"static float4 exp_dx(float a)\n"
"{\n"
"    return float4(exp2(floor(a)), a > 128.0 ? 0.0 : a - floor(a), exp2(a), 1.0);\n"
"}\n"
"static float4 log_dx(float a)\n"
"{\n"
"    if (a == 0.0) return float4(-FLT_MAX, 1.0, -FLT_MAX, 1.0);\n"
"    int e;\n"
"    float m = frexp(abs(a), e);\n"
"    return float4(float(e - 1), m * 2.0, log2(abs(a)), 1.0);\n"
"}\n"
"static float4 light(float a, float b, float c)\n"
"{\n"
"    return float4(1.0, max(b, 0.0),\n"
"                  b > 0.0 ? pow_ff(max(a, 0.0), clamp(c, -128.0, 128.0)) : 0.0, 1.0);\n"
"}\n"
"static float mclamp(float4 a, float4 b, float4 c)\n"
"{\n"
"    float4 m = mul0(a, b);\n"
"    float x = m.x;\n"
"    return c.w < m.w ? c.w : c.x >= x ? c.x : x;\n"
"}\n";

/* an unswizzled operand */
static void vs_operand(GString *s, uint32_t src)
{
    static const char *const reg[4] = { "t", "in", "u.c", "at" };
    static const uint16_t size[4] = { PVS_TEMPS, R300_PVS_INPUTS,
                                      R300_PVS_CONSTS, PVS_ALT_TEMPS };
    unsigned type = PVS_SRC_TYPE(src), i = PVS_SRC_OFFSET(src);

    if (PVS_SRC_ADDR_MODE(src) & PVS_ADDR_A0) {
        A("rel(u, %u + a0.%c)", i, xyzw[PVS_SRC_ADDR_SEL(src)]);
    } else if (i < size[type]) {
        A("%s[%u]", reg[type], i);
    } else {
        A("float4(0.0)");
    }
}

static void vs_source(GString *s, char name, uint32_t src)
{
    static const char *const comp[8] = { "x.x", "x.y", "x.z", "x.w", "0.0",
                                         "1.0", "0.0", "0.0" };

    A("    x = ");
    vs_operand(s, src);
    A(";\n    %s%c = ", name == 'M' ? "float4 " : "", name);
    if (src & PVS_SRC_ABS) {
        A("abs(");
    }
    A("float4(%s, %s, %s, %s)", comp[PVS_SRC_SWIZZLE(src, 0)],
      comp[PVS_SRC_SWIZZLE(src, 1)], comp[PVS_SRC_SWIZZLE(src, 2)],
      comp[PVS_SRC_SWIZZLE(src, 3)]);
    if (src & PVS_SRC_ABS) {
        A(")");
    }
    if ((src >> 25) & 0xf) {
        A(" * float4(%s, %s, %s, %s)", PVS_SRC_NEGATE(src, 0) ? "-1.0" : "1.0",
          PVS_SRC_NEGATE(src, 1) ? "-1.0" : "1.0",
          PVS_SRC_NEGATE(src, 2) ? "-1.0" : "1.0",
          PVS_SRC_NEGATE(src, 3) ? "-1.0" : "1.0");
    }
    A(";\n");
}

/* A math instruction on a, b, c, which are expressions. */
static void vs_math(GString *s, char dst, unsigned op, const char *a,
                    const char *b, const char *c)
{
    A("    %c = ", dst);
    switch (op) {
    case ME_EXP_BASE2_DX:
        A("exp_dx(%s)", a);
        break;
    case ME_LOG_BASE2_DX:
        A("log_dx(%s)", a);
        break;
    case ME_EXP_BASEE_FF:
        A("exp(%s)", a);
        break;
    case ME_LIGHT_COEFF_DX:
        A("light(%s, %s, %s)", a, b, c);
        break;
    case ME_POWER_FUNC_FF:
        A("pow_ff(%s, %s)", a, c);
        break;
    case ME_RECIP_DX:
        A("(%s == 0.0 ? FLT_MAX : 1.0 / %s)", a, a);
        break;
    case ME_RECIP_FF:
        A("(%s == 0.0 ? 0.0 : 1.0 / %s)", a, a);
        break;
    case ME_RECIP_SQRT_DX:
        A("(%s == 0.0 ? FLT_MAX : 1.0 / sqrt(abs(%s)))", a, a);
        break;
    case ME_RECIP_SQRT_FF:
        A("(%s == 0.0 ? 0.0 : 1.0 / sqrt(abs(%s)))", a, a);
        break;
    case ME_MULTIPLY:
        A("mul0(float4(%s), float4(%s)).x", a, b);
        break;
    case ME_EXP_BASE2_FULL_DX:
        A("exp2(%s)", a);
        break;
    case ME_LOG_BASE2_FULL_DX:
        A("(%s == 0.0 ? -FLT_MAX : log2(abs(%s)))", a, a);
        break;
    case ME_POWER_FUNC_FF_CLAMP_B:
        A("(%s < %s ? 0.0 : pow_ff(%s, %s))", a, b, a, c);
        break;
    case ME_POWER_FUNC_FF_CLAMP_B1:
        A("(%s < %s ? 0.0 : %s > 1.0 ? 1.0 : pow_ff(%s, %s))", a, b, a, a, c);
        break;
    case ME_POWER_FUNC_FF_CLAMP_01:
        A("(%s <= 0.0 ? 0.0 : %s > 1.0 ? 1.0 : pow_ff(%s, %s))", a, a, a, c);
        break;
    case ME_SIN:
        A("sin(clamp(%s, -M_PI_F, M_PI_F))", a);
        break;
    case ME_COS:
        A("cos(clamp(%s, -M_PI_F, M_PI_F))", a);
        break;
    default:
        A("float4(0.0)");
        break;
    }
    A(";\n");
}

static void vs_vector(GString *s, unsigned op)
{
    static const char *const f[] = {
        [VE_DOT_PRODUCT] = "float4(dot0(A, B))",
        [VE_MULTIPLY] = "mul0(A, B)",
        [VE_ADD] = "A + B",
        [VE_MULTIPLY_ADD] = "mul0(A, B) + C",
        [VE_DISTANCE_VECTOR] = "float4(1.0, mul0(A, B).y, A.z, B.w)",
        [VE_FRACTION] = "A - floor(A)",
        [VE_MAXIMUM] = "max(A, B)",
        [VE_MINIMUM] = "min(A, B)",
        [VE_SET_GREATER_THAN_EQUAL] = "float4(A >= B)",
        [VE_SET_LESS_THAN] = "float4(A < B)",
        [VE_MULTIPLYX2_ADD] = "2.0 * mul0(A, B) + C",
        [VE_MULTIPLY_CLAMP] = "float4(mclamp(A, B, C))",
        [VE_FLT2FIX_DX] = "floor(A)",
        [VE_FLT2FIX_DX_RND] = "floor(A + 0.5)",
    };

    A("    R = %s;\n", op < ARRAY_SIZE(f) && f[op] ? f[op] : "float4(0.0)");
}

static void vs_write(GString *s, uint32_t d0)
{
    unsigned type = PVS_DST_TYPE(d0), i = PVS_DST_OFFSET(d0);
    unsigned mask = (d0 >> 20) & 0xf;
    const char *reg;

    switch (type) {
    case PVS_DST_A0:
        reg = "a0";
        break;
    case PVS_DST_TEMP:
        reg = i < PVS_TEMPS ? "t" : NULL;
        break;
    case PVS_DST_OUT:
    case PVS_DST_OUT_REPL_X:
        reg = i < R300_PVS_OUTPUTS ? "o" : NULL;
        break;
    case PVS_DST_ALT:
        reg = i < PVS_ALT_TEMPS ? "at" : NULL;
        break;
    default:
        reg = NULL;
        break;
    }
    if (!reg) {
        return;
    }
    for (int k = 0; k < 4; k++) {
        if (!((mask >> k) & 1)) {
            continue;
        }
        if (type == PVS_DST_A0) {
            A("    a0.%c = int(clamp(floor(R.%c), -256.0, 255.0));\n",
              xyzw[k], xyzw[k]);
        } else {
            A("    %s[%u].%c = R.%c;\n", reg, i, xyzw[k],
              type == PVS_DST_OUT_REPL_X ? 'x' : xyzw[k]);
        }
    }
}

static void vs_inst(GString *s, const uint32_t d[4])
{
    uint32_t d0 = d[0];
    unsigned op = PVS_DST_OPCODE(d0);

    vs_source(s, 'A', d[1]);
    vs_source(s, 'B', d[2]);
    if (!pvs_is_dual(d0)) {
        vs_source(s, 'C', d[3]);
    } else {
        A("    C = 0.0;\n");
    }
    if (d0 & PVS_DST_MATH) {
        vs_math(s, 'R', op, "A.w", "B.w", "C.w");
        if (d0 & PVS_DST_ME_SAT) {
            A("    R = saturate(R);\n");
        }
        vs_write(s, d0);
        return;
    }
    if (d0 & PVS_DST_MACRO) {
        op = op & 1 ? VE_MULTIPLYX2_ADD : VE_MULTIPLY_ADD;
    }
    vs_vector(s, op);
    if (d0 & PVS_DST_VE_SAT) {
        A("    R = saturate(R);\n");
    }
    if (pvs_is_dual(d0)) {
        uint32_t src = d[3];
        char comp = xyzw[PVS_DUAL_COMP(src)];

        /* all operands are read before anything is written */
        A("    {\n");
        vs_source(s, 'M', src & ~(3u << 27) & ~(0x3fu << 19));
        vs_math(s, 'M', PVS_DUAL_OPCODE(src), "M.x", "M.y", "M.y");
        if (d0 & PVS_DST_ME_SAT) {
            A("    M = saturate(M);\n");
        }
        vs_write(s, d0);
        A("    at[%u].%c = M.%c;\n    }\n", PVS_DUAL_DST(src), comp, comp);
        return;
    }
    vs_write(s, d0);
}

char *r300_msl_vertex(const R300VsKey *key)
{
    GString *s = g_string_new(vs_common);
    unsigned slot = 0;

    vertex_output(s, key->num_varyings, key->clip_planes);
    A("vertex VO v(uint i [[vertex_id]], const device float4 *vin [[buffer(0)]],\n"
      "            constant VU &u [[buffer(1)]])\n"
      "{\n"
      "    float4 in[16] = {}, t[%d] = {}, at[%d] = {}, o[16] = {};\n"
      "    float4 x, A, B, C, R;\n"
      "    int4 a0 = 0;\n"
      "    VO r;\n", PVS_TEMPS, PVS_ALT_TEMPS);
    for (unsigned i = 0; i < R300_PVS_INPUTS; i++) {
        if ((key->inputs >> i) & 1) {
            A("    in[%u] = vin[i * %u + %u];\n", i, ctpop16(key->inputs),
              slot++);
        }
    }
    for (unsigned i = 0; i < key->num_insts; i++) {
        vs_inst(s, key->code[i]);
    }
    A("    x = o[%u];\n"
      "    r.pos = float4((u.vp0.x * x.x + u.vp0.y * x.w) / %d.0 - x.w,\n"
      "                   x.w - (u.vp0.z * x.y + u.vp0.w * x.w) / %d.0,\n"
      "                   u.vp1.x * x.z + u.vp1.y * x.w, x.w);\n",
      key->pos_out, R300_MAX_DIM / 2, R300_MAX_DIM / 2);
    A("    r.aux = 0.0;\n");
    if (key->fog_src == 0xfe) {
        A("    r.aux.x = r.pos.z / (r.pos.w != 0.0 ? r.pos.w : 1.0) * u.fog.x +\n"
          "              u.fog.y;\n");
    } else {
        A("    r.aux.x = ");
        if (key->fog_src == 0xff) {
            A("0.0");
        } else {
            A("o[%u].%c", key->fog_src >> 2, xyzw[key->fog_src & 3]);
        }
        A(" * u.fog.x + u.fog.y;\n");
    }
    for (unsigned k = 0; k < key->num_varyings; k++) {
        for (int c = 0; c < 4; c++) {
            uint8_t v = key->vary[k][c];

            A("    r.v%u.%c = ", k, xyzw[c]);
            if (v & 0x80) {
                A("%s;\n", v == 0x81 ? "1.0" : "0.0");
            } else {
                A("o[%u].%c;\n", v >> 2, xyzw[v & 3]);
            }
        }
    }
    if (key->clip_planes) {
        for (int i = 0; i < 6; i++) {
            if ((key->clip_planes >> i) & 1) {
                A("    r.clip[%d] = dot(x, u.ucp[%d]);\n", i, i);
            } else {
                A("    r.clip[%d] = 1.0;\n", i);
            }
        }
    }
    A("    return r;\n}\n");
    return g_string_free(s, false);
}
